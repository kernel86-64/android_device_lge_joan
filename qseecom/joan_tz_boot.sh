#!/system/bin/sh
# Load TrustZone (QSEECOM) + UFS RPMB + FPC1020 fingerprint kernel modules
# early in post-fs so qseecomd and hardware gatekeeper are ready for early_hal.

# Optional "fpdata" mode invoked on boot (after init_user0):
# Bind-mount /data/vendor_de/0/fpdata onto /data/system/users/0/fpdata so the
# legacy fpctzapp TA gets its hardcoded /data/system/users/0/fpdata path while
# hal_fingerprint_default accesses fingerprint_vendor_data_file in Enforcing.
if [ "$1" = "fpdata" ]; then
    mkdir -p /data/vendor_de/0/fpdata /data/system/users/0/fpdata
    chown system:system /data/vendor_de/0/fpdata /data/system/users/0/fpdata
    chmod 0700 /data/vendor_de/0/fpdata /data/system/users/0/fpdata
    restorecon -R /data/vendor_de/0/fpdata 2>/dev/null || true
    if ! mountpoint -q /data/system/users/0/fpdata 2>/dev/null; then
        mount -o bind /data/vendor_de/0/fpdata /data/system/users/0/fpdata
    fi
    exit 0
fi

MODDIR="/vendor/lib/modules"

# Bind-mount the device's own /vendor/firmware_mnt/image (modem partition) over
# /vendor/firmware/qcom/msm8998/joan so every V30 variant loads its own signed
# PIL firmware (adsp, slpi_v2, modem, mba, wlanmdsp, venus, modem_pr).
# Critical for H932 (T-Mobile), whose TrustZone rejects H930-signed firmware.
if [ -r /vendor/firmware_mnt/image/modem.mdt ] && [ -d /vendor/firmware/qcom/msm8998/joan ]; then
    if ! mountpoint -q /vendor/firmware/qcom/msm8998/joan 2>/dev/null; then
        mount -o bind /vendor/firmware_mnt/image /vendor/firmware/qcom/msm8998/joan 2>/dev/null || true
    fi
fi

for m in cma_heap.ko ion_legacy.ko sg.ko qseecom_joan.ko fpc1020_tee.ko; do
    if [ -f "${MODDIR}/${m}" ]; then
        insmod "${MODDIR}/${m}" 2>/dev/null || true
    fi
done

# Provide Qualcomm legacy /dev/block/bootdevice symlink for qseecomd (libssd)
if [ -d /dev/block/platform/soc@0/1da4000.ufshc ]; then
    ln -sfn /dev/block/platform/soc@0/1da4000.ufshc /dev/block/bootdevice
fi

# Set permissions for QSEECOM, UFS RPMB sg node, and FPC1020 sysfs interface
if [ -e /dev/qseecom ]; then
    chown system:drmrpc /dev/qseecom 2>/dev/null || true
    chmod 0660 /dev/qseecom 2>/dev/null || true
fi

for sg in /dev/sg*; do
    if [ -e "${sg}" ]; then
        chown system:system "${sg}" 2>/dev/null || true
        chmod 0660 "${sg}" 2>/dev/null || true
    fi
done

FP_SYS="/sys/devices/virtual/input/lge_fingerprint"
if [ -d "${FP_SYS}" ]; then
    for attr in irq wakeup_enable hw_reset device_prepare regulator_enable pinctl_set clk_enable; do
        if [ -e "${FP_SYS}/${attr}" ]; then
            chown system:system "${FP_SYS}/${attr}" 2>/dev/null || true
            chmod 0660 "${FP_SYS}/${attr}" 2>/dev/null || true
        fi
    done
fi

exit 0
