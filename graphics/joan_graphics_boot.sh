#!/system/bin/sh
# Select the supplied Qualcomm stack before Android graphics services start.
set -eu
exec >> /dev/joan-graphics-boot.log 2>&1
echo "GPU bringup $(cat /proc/uptime)"
# H932 (T-Mobile) uses its own signed Adreno 540 zap shader; bind-mount it over
# the default H930/US998 set so read-only EROFS /vendor needs no install-time mutation.
if grep -qi "H932" /proc/cmdline; then
    for s in b00 b01 b02 elf mdt; do
        src="/vendor/firmware/qcom/H932/a540_zap.$s"
        dst="/vendor/firmware/qcom/a540_zap.$s"
        if [ -s "$src" ] && [ -e "$dst" ]; then
            mount -o bind "$src" "$dst" 2>/dev/null || true
        fi
    done
fi
lsmod | grep -q "^msm_kgsl " || insmod /vendor/lib/modules/msm_kgsl.ko joan_trace=0
lsmod | grep -q "^cma_heap " || insmod /vendor/lib/modules/cma_heap.ko
lsmod | grep -q "^ion_legacy " || insmod /vendor/lib/modules/ion_legacy.ko
lsmod | grep -q "^sg " || insmod /vendor/lib/modules/sg.ko
ln -sfn /dev/block/platform/soc@0/1da4000.ufshc /dev/block/bootdevice
lsmod | grep -q "^qseecom_joan " || insmod /vendor/lib/modules/qseecom_joan.ko
lsmod | grep -q "^fpc1020_tee " || insmod /vendor/lib/modules/fpc1020_tee.ko
if [ -e /sys/bus/platform/drivers/adreno/5000000.gpu ]; then
    echo 5000000.gpu > /sys/bus/platform/drivers/adreno/unbind
fi
if [ ! -e /sys/bus/platform/drivers/kgsl-3d/5000000.gpu ]; then
    echo 5000000.gpu > /sys/bus/platform/drivers/kgsl-3d/bind
fi
# Match msm-adreno-tz's 10 ms polling cadence; simple_ondemand defaults to 50 ms
# (~3 full 60 Hz frames), which leaves Adreno stuck at 257 MHz on UI scroll bursts.
echo 10 > /sys/class/devfreq/5000000.gpu/polling_interval 2>/dev/null || true
chown system:graphics /dev/kgsl-3d0 /dev/ion
chmod 666 /dev/kgsl-3d0 /dev/ion
if [ -e /dev/qseecom ]; then
    chown system:drmrpc /dev/qseecom 2>/dev/null || true
    chmod 0660 /dev/qseecom 2>/dev/null || true
fi
for sg in /dev/sg*; do
    if [ -e "$sg" ]; then
        chown system:system "$sg" 2>/dev/null || true
        chmod 0660 "$sg" 2>/dev/null || true
    fi
done
for card in /sys/class/drm/card[0-9]*; do
    case "$(readlink "$card/device/driver" 2>/dev/null)" in
        */msm_dpu)
            ln -sf "/dev/dri/${card##*/}" /dev/dri/joan-display
            echo "Display ${card##*/}; KGSL ready"
            exit 0
            ;;
    esac
done
echo 'No display-only DRM device found' >&2
exit 1
