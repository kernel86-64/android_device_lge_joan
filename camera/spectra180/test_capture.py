#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Inspect CAMSS, or explicitly capture four fixed-parameter ISP test frames."""

import argparse
import collections
import datetime
import json
from pathlib import Path
import re
import shlex
import subprocess

DEVICE_TOOLS = "/data/local/tmp/joan-spectra-tools"


def adb(*args, timeout=15, check=True):
    result = subprocess.run(["adb", *args], check=False, timeout=timeout,
                            capture_output=True, text=True)
    if check and result.returncode:
        raise RuntimeError("ADB command failed: " + shlex.join(args) + "\n" +
                           result.stdout + result.stderr)
    return result


def shell(*args, timeout=15, check=True):
    path = DEVICE_TOOLS + ":/vendor/bin:/system/bin:/system/xbin"
    return adb("shell", shlex.join(["env", "PATH=" + path, *args]),
               timeout=timeout, check=check)


def topology(text):
    entities, links = {}, []
    current, pad = None, None
    for line in text.splitlines():
        match = re.match(r"(?:-\s*)?entity\s+\d+:\s+(.*?)\s+\(\d+ pads?", line.strip())
        if match:
            current = match[1]
            entities[current] = None
        match = re.search(r"device node name (\S+)", line)
        if match and current:
            entities[current] = match[1]
        match = re.match(r"\s*pad(\d+):", line)
        if match:
            pad = int(match[1])
        match = re.search(r'-> "(.*?)":(\d+) \[(.*?)\]', line)
        if match and current is not None and pad is not None:
            links.append((current, pad, match[1], int(match[2]), match[3]))
    return entities, links


def find_path(links, start, end):
    queue = collections.deque([(start, [])])
    seen = {start}
    while queue:
        entity, path = queue.popleft()
        if entity == end:
            return path
        for link in links:
            if link[0] == entity and link[2] not in seen:
                seen.add(link[2])
                queue.append((link[2], path + [link]))
    raise RuntimeError(f"No media path from {start} to {end}")


def link_spec(link, enabled):
    return f'"{link[0]}":{link[1]} -> "{link[2]}":{link[3]} [{int(enabled)}]'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", action="store_true",
                        help="stop cameraserver temporarily and capture; inspection is the default")
    parser.add_argument("--pixel-format", choices=("NV12", "NM12"), default="NV12",
                        help="NV12 contiguous memory or NM12 independent Y/UV planes")
    parser.add_argument("--test-pattern", type=int, choices=range(5),
                        help="temporarily select the IMX351 hardware test-pattern menu value")
    parser.add_argument("--output", type=Path,
                        default=Path("spectra180-" + datetime.datetime.now().strftime("%Y%m%d-%H%M%S")))
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    summary = {"pixel_format": args.pixel_format}
    module_link = shell("readlink", "-f", "/sys/bus/platform/devices/ca00020.camss/driver/module", check=False)
    module_name = Path(module_link.stdout.strip()).name or "qcom_camss"
    if module_name not in ("qcom_camss", "qcom_camss_isp_test"):
        raise RuntimeError("Unexpected CAMSS module: " + module_name)
    summary["kernel_module"] = module_name
    for name, command in {
        "boot-id": ["cat", "/proc/sys/kernel/random/boot_id"],
        "cmdline": ["cat", "/proc/cmdline"],
        "isp-mode": ["cat", f"/sys/module/{module_name}/parameters/vfe48_isp"],
        "dmesg-before": ["dmesg"],
    }.items():
        result = shell(*command, check=False)
        (args.output / (name + ".txt")).write_text(result.stdout + result.stderr)
        if name == "isp-mode":
            summary["isp_mode"] = result.stdout.strip() if result.returncode == 0 else "unavailable"
    for tool in ("media-ctl", "v4l2-ctl"):
        summary[tool] = bool(shell("which", tool, check=False).stdout.strip())
    (args.output / "summary.json").write_text(json.dumps(summary, indent=2))
    print(json.dumps(summary, indent=2))
    if not all(summary[t] for t in ("media-ctl", "v4l2-ctl")):
        if args.capture:
            raise RuntimeError("Capture tools missing; explicit Spectra test builds install them")
        return

    media = None
    for index in range(16):
        candidate = f"/dev/media{index}"
        result = shell("media-ctl", "-d", candidate, "-p", check=False)
        if result.returncode == 0 and "qcom-camss" in result.stdout:
            media, text = candidate, result.stdout
            (args.output / "topology-before.txt").write_text(text)
            break
    if media is None:
        raise RuntimeError("qcom-camss media device not found")
    if not args.capture:
        return
    if summary["isp_mode"] not in ("1", "2"):
        raise RuntimeError("Boot the new opt-in ISP kernel before capturing; no services were stopped")
    if shell("id", "-u").stdout.strip() != "0":
        raise RuntimeError("Capture requires an already-root ADB session")

    entities, links = topology(text)
    sensor = next((n for n in entities if n.startswith("imx351 ")), None)
    pix = "msm_vfe0_pix"
    if not sensor or pix not in entities:
        raise RuntimeError("IMX351/VFE0 PIX not found; no services were stopped")
    path = find_path(links, sensor, pix)
    capture = next((l for l in links if l[0] == pix and entities[l[2]]), None)
    if not capture:
        raise RuntimeError("PIX capture node not found")
    video = entities[capture[2]]
    selected = path + [capture]
    destinations = {(l[2], l[3]) for l in selected}
    sources = {(l[0], l[1]) for l in selected}
    mutable = [l for l in links if "IMMUTABLE" not in l[4]
               and ((l[2], l[3]) in destinations or (l[0], l[1]) in sources)]
    camera_running = shell("getprop", "init.svc.cameraserver").stdout.strip() == "running"
    provider_running = shell("getprop", "init.svc.vendor.camera.provider").stdout.strip() == "running"
    remote = "/data/local/tmp/joan-spectra-" + args.output.name + ".nv12"
    saved_formats = []
    saved_controls = {}
    try:
        if camera_running:
            shell("stop", "cameraserver")
        if provider_running:
            shell("stop", "vendor.camera.provider")
        result = shell("v4l2-ctl", "-d", entities[sensor],
                       "--get-ctrl=vertical_blanking,exposure")
        for name in ("vertical_blanking", "exposure"):
            match = re.search(rf"\b{name}:\s*(\d+)", result.stdout)
            if not match:
                raise RuntimeError(f"Could not save sensor control {name}")
            saved_controls[name] = int(match[1])
        if args.test_pattern is not None:
            result = shell("v4l2-ctl", "-d", entities[sensor], "--get-ctrl=test_pattern")
            match = re.search(r"test_pattern:\s*(\d+)", result.stdout)
            if not match:
                raise RuntimeError("Could not save sensor test pattern")
            saved_controls["test_pattern"] = int(match[1])
        (args.output / "controls-before.json").write_text(json.dumps(saved_controls, indent=2))
        subdev_pads = dict.fromkeys(
            pad for link in selected for pad in ((link[0], link[1]), (link[2], link[3]))
            if pad[0] != capture[2])
        for entity, pad in subdev_pads:
            address = f'"{entity}":{pad}'
            result = shell("media-ctl", "-d", media, "--get-v4l2", address)
            # Bounds are read-only; preserve the active format and selections.
            active = re.search(r"\[(.*?)\]", result.stdout, re.S)
            if not active:
                raise RuntimeError(f"Could not save format of {address}")
            values = re.sub(r"(?:crop|compose)\.bounds:[^\n]*", "", active[1])
            values = re.sub(r"@\d+/\d+", "", values)
            values = re.sub(r"\bstream:\d+\s*", "", values)
            if entity != pix:
                # Sensor/intermediate selections may be read-only; format
                # restoration itself chooses their original hardware window.
                values = re.sub(r"\b(?:crop|compose):\([^)]*\)/\d+x\d+", "", values)
            saved_formats.append(address + " [" + " ".join(values.split()) + "]")
        (args.output / "formats-before.json").write_text(json.dumps(saved_formats, indent=2))
        for link in mutable:
            shell("media-ctl", "-d", media, "-l", link_spec(link, False))
        for link in mutable:
            if link in selected:
                shell("media-ctl", "-d", media, "-l", link_spec(link, True))
        # Setting each sink propagates the format within that subdevice.
        sensor_pad = f'"{sensor}":{path[0][1]}'
        shell("media-ctl", "-d", media, "-V",
              sensor_pad + " [fmt:SRGGB10_1X10/2328x1744 field:none]")
        actual = shell("media-ctl", "-d", media, "--get-v4l2", sensor_pad).stdout
        match = re.search(r"fmt:(S(?:RGGB|GRBG|BGGR|GBRG)10_1X10)/2328x1744", actual)
        if not match:
            raise RuntimeError("Sensor did not select the expected binned RAW10 format")
        specs = [f'"{l[2]}":{l[3]} [fmt:{match[1]}/2328x1744 field:none]' for l in path]
        shell("media-ctl", "-d", media, "-V", ", ".join(specs))
        if args.test_pattern is not None:
            shell("v4l2-ctl", "-d", entities[sensor], f"--set-ctrl=test_pattern={args.test_pattern}")
        # Read back negotiated dimensions/strides instead of assuming crop alignment.
        shell("v4l2-ctl", "-d", video,
              f"--set-fmt-video=width=2328,height=1744,pixelformat={args.pixel_format}")
        result = shell("v4l2-ctl", "-d", video, "--get-fmt-video")
        (args.output / "video-format.txt").write_text(result.stdout)
        actual_format = re.search(r"Pixel Format\s*:\s*'([^']+)'", result.stdout)
        planes = re.search(r"Number of planes\s*:\s*(\d+)", result.stdout)
        expected_planes = 2 if args.pixel_format == "NM12" else 1
        if (not actual_format or actual_format[1] != args.pixel_format or
                not planes or int(planes[1]) != expected_planes):
            raise RuntimeError("Driver did not accept the requested pixel format/plane count")
        result = shell("timeout", "20", "v4l2-ctl", "-d", video, "--stream-mmap=4",
                       "--stream-count=4", "--stream-to=" + remote,
                       timeout=25, check=False)
        (args.output / "capture.txt").write_text(result.stdout + result.stderr)
        summary["capture_exit"] = result.returncode
        if result.returncode:
            raise RuntimeError("Capture failed; inspect capture.txt and dmesg-after.txt")
        adb("pull", remote, str(args.output / "frames.nv12"), timeout=30)
        plane_sizes = re.findall(r"Size Image\s*:\s*(\d+)",
                                 (args.output / "video-format.txt").read_text())
        if not plane_sizes:
            raise RuntimeError("Could not determine negotiated frame size")
        summary["captured_bytes"] = (args.output / "frames.nv12").stat().st_size
        summary["plane_sizes"] = [int(value) for value in plane_sizes]
        summary["expected_bytes"] = 4 * sum(summary["plane_sizes"])
        if summary["captured_bytes"] != summary["expected_bytes"]:
            raise RuntimeError(f"Incomplete capture: {summary['captured_bytes']} bytes, "
                               f"expected {summary['expected_bytes']}; v4l2-ctl may return 0 on timeout")
        print("Captured frames; inspect buffer size, luma/chroma and errors before Android integration")
    finally:
        errors = []
        for spec in saved_formats:
            try:
                shell("media-ctl", "-d", media, "-V", spec)
            except Exception as error:
                errors.append(str(error))
        for name, value in saved_controls.items():
            try:
                shell("v4l2-ctl", "-d", entities[sensor], f"--set-ctrl={name}={value}")
            except Exception as error:
                errors.append(str(error))
        # Disable first, then restore originals, avoiding competing enabled inputs.
        for enabled in (False, True):
            for link in mutable:
                if enabled and "ENABLED" not in link[4]:
                    continue
                try:
                    shell("media-ctl", "-d", media, "-l", link_spec(link, enabled))
                except Exception as error:
                    errors.append(str(error))
        if provider_running:
            try:
                shell("start", "vendor.camera.provider")
            except Exception as error:
                errors.append(str(error))
        if camera_running:
            try:
                shell("start", "cameraserver")
            except Exception as error:
                errors.append(str(error))
        result = shell("dmesg", check=False)
        (args.output / "dmesg-after.txt").write_text(result.stdout + result.stderr)
        summary["restore_errors"] = errors
        (args.output / "summary.json").write_text(json.dumps(summary, indent=2))
        if errors:
            raise RuntimeError("State restoration failed: " + "; ".join(errors))


if __name__ == "__main__":
    main()
