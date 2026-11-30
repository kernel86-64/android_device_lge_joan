#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Run explicitly as root with the matched test modules and camera bundle installed.
set -eu
if [ "$(id -u)" != 0 ]; then
    echo "The diagnostic provider requires an already rooted shell" >&2
    exit 1
fi
provider=/vendor/bin/hw/android.hardware.camera.provider-service.lineage
[ -x "$provider" ]
case "${LIBCAMERA_ANDROID_MAX_FPS:-}" in
    ""|30|60|120|240) ;;
    *) echo "Unsupported diagnostic FPS cap" >&2; exit 1 ;;
esac
# Binder dump recipients may close the supplied FD early. An adb-launched
# provider must survive EPIPE rather than disappear with all three cameras.
trap '' PIPE
stop cameraserver
stop vendor.camera.provider
for provider_pid in $(pidof android.hardware.camera.provider-service.lineage || true); do
    kill "$provider_pid"
done
for group in /dev/cpuset/camera-daemon /dev/cpuctl/top-app; do
    if [ -w "$group/cgroup.procs" ]; then
        echo "$$" > "$group/cgroup.procs"
    fi
done
if [ -n "${LIBCAMERA_ANDROID_MAX_FPS:-}" ]; then
    export LIBCAMERA_ANDROID_MAX_FPS
fi
start cameraserver
exec "$provider"
