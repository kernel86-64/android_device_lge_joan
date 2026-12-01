#!/usr/bin/env python3
"""Capture SMD RPM requests/returns without changing clock or bandwidth votes."""
import argparse
import json
from pathlib import Path
import shlex
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--serial', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--seconds', type=int, default=30)
    args = parser.parse_args()
    if not 1 <= args.seconds <= 3600:
        parser.error('--seconds must be between 1 and 3600')
    args.output.mkdir(parents=True, exist_ok=False)
    adb = ['adb', '-s', args.serial]
    group = 'joan_ddr_' + str(time.time_ns())
    root = '/sys/kernel/tracing'
    instance = root + '/instances/' + group
    process = None

    def shell(script, check=True):
        return subprocess.run(adb + ['shell', 'sh', '-s'], input=script,
                              text=True, capture_output=True, timeout=15,
                              check=check)

    probes = [
        f'p:{group}/clock_req qcom_icc_rpm_set_bus_rate '
        'resource=+0(%x0):x32 id=+4(%x0):u32 context=%x1:u32 rate_khz=%x2:u32',
        f'r:{group}/clock_done qcom_icc_rpm_set_bus_rate ret=$retval:s32',
        f'p:{group}/rpm_req qcom_rpm_smd_write '
        'context=%x1:u32 resource=%x2:x32 id=%x3:u32 '
        'key=+0(%x4):x32 bytes=+4(%x4):u32 value_lo=+8(%x4):x32',
        f'r:{group}/rpm_done qcom_rpm_smd_write ret=$retval:s32',
    ]
    metadata = {'serial': args.serial, 'trace_group': group,
                'requested_seconds': args.seconds, 'frequency_writes': False,
                'note': 'Rates are RPM requests, not measured physical DDR clocks. '
                        'value_lo is only the low 32 bits for 64-bit bandwidth payloads.'}
    try:
        metadata['boot_id'] = shell('cat /proc/sys/kernel/random/boot_id\n').stdout.strip()
        for name, command in [
            ('kernel.txt', 'uname -a; cat /proc/cmdline\n'),
            ('battery.txt', 'dumpsys battery\n'),
            ('interconnect-before.txt', 'cat /sys/kernel/debug/interconnect/interconnect_summary\n'),
            ('dmesg-before.txt', 'dmesg\n'),
        ]:
            (args.output / name).write_text(shell(command).stdout)
        setup = 'set -e\nmkdir ' + instance + '\n'
        setup += 'echo 128 > ' + instance + '/buffer_size_kb\n'
        setup += 'echo mono > ' + instance + '/trace_clock\n'
        for probe in probes:
            setup += 'echo ' + shlex.quote(probe) + ' >> ' + root + '/kprobe_events\n'
        setup += 'echo 1 > ' + instance + '/events/' + group + '/enable\n'
        setup += 'echo 1 > ' + instance + '/tracing_on\n'
        shell(setup)
        reader_started = time.monotonic()
        print('RPM trace active; no clock/bandwidth changes. Output: ' + str(args.output), flush=True)
        with (args.output / 'trace.txt').open('wb') as out, (args.output / 'trace-stderr.txt').open('wb') as err:
            process = subprocess.Popen(adb + ['exec-out', 'timeout', str(args.seconds),
                                              'cat', instance + '/trace_pipe'], stdout=out, stderr=err)
            process.wait(timeout=args.seconds + 10)
        metadata['reader_exit'] = process.returncode
        metadata['reader_seconds'] = time.monotonic() - reader_started
        # timeout(1) normally exits 124; a disconnect can end the reader early.
        metadata['boot_id_after'] = shell('cat /proc/sys/kernel/random/boot_id\n', check=False).stdout.strip()
        for name, command in [
            ('interconnect-after.txt', 'cat /sys/kernel/debug/interconnect/interconnect_summary\n'),
            ('dmesg-after.txt', 'dmesg\n'),
        ]:
            (args.output / name).write_text(shell(command, check=False).stdout)
    finally:
        if process and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        cleanup = 'echo 0 > ' + instance + '/tracing_on\n'
        cleanup += 'echo 0 > ' + instance + '/events/' + group + '/enable\n'
        for probe in reversed(probes):
            event = probe.split()[0].split(':', 1)[1]
            cleanup += 'echo ' + shlex.quote('-:' + event) + ' >> ' + root + '/kprobe_events\n'
        cleanup += 'rmdir ' + instance + '\n'
        try:
            result = shell(cleanup, check=False)
            metadata['cleanup_exit'] = result.returncode
            (args.output / 'cleanup-stderr.txt').write_text(result.stderr)
        except (subprocess.SubprocessError, OSError) as exc:
            metadata['cleanup_error'] = str(exc)
        (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    print('RPM trace saved. Cleanup status is recorded in metadata.json.', flush=True)


if __name__ == '__main__':
    main()
