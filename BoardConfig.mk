#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#
# LG V30 (joan, MSM8998) on a mainline-based kernel.
#

DEVICE_PATH := device/lge/joan
include $(DEVICE_PATH)/camera/joan-camera-defaults.mk

# The generic ramdisk's /adb_keys is a symlink into /product, which recovery
# does not mount. Replace it after assembling the recovery ramdisk so this
# host can authenticate immediately, even with encrypted or wiped userdata.
ifneq ($(wildcard $(DEVICE_PATH)/adb_keys),)
BOARD_RECOVERY_IMAGE_PREPARE = rm -f $(TARGET_RECOVERY_ROOT_OUT)/adb_keys && cp $(DEVICE_PATH)/adb_keys $(TARGET_RECOVERY_ROOT_OUT)/adb_keys
endif

BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# Architecture
TARGET_ARCH := arm64
TARGET_ARCH_VARIANT := armv8-a
TARGET_CPU_ABI := arm64-v8a
TARGET_CPU_VARIANT := cortex-a73

# Bootloader
TARGET_BOOTLOADER_BOARD_NAME := msm8998
TARGET_NO_BOOTLOADER := true
TARGET_OTA_ASSERT_DEVICE := v30,joan,h930,h930ds,h930g,h931,h932,h933,us998,vs996,ls998,v300,v300k,v300l,v300s

# Kernel
BOARD_KERNEL_BASE := 0x00000000
BOARD_KERNEL_PAGESIZE := 4096
BOARD_BOOT_HEADER_VERSION := 0
# LG's ABL loads the kernel at +0x8000; the ramdisk must sit past the
# ~40 MiB uncompressed kernel or ABL refuses the image, hence +0x04000000.
BOARD_MKBOOTIMG_ARGS := \
    --header_version $(BOARD_BOOT_HEADER_VERSION) \
    --kernel_offset 0x00008000 \
    --ramdisk_offset 0x04000000 \
    --tags_offset 0x00000100
BOARD_KERNEL_CMDLINE := \
    androidboot.hardware=joan \
    androidboot.boot_devices=soc@0/1da4000.ufshc \
    androidboot.super_partition=system \
    firmware_class.path=/vendor/firmware \
    loop.max_part=7 \
    msm.separate_gpu_kms=1 \
    kpti=off \
    log_buf_len=4M \
    loglevel=4 \
    androidboot.joan.logcat_kmsg=0
# Development builds (JOAN_DEBUG=true) record every boot's kernel log,
# logcat and pstore under /data/local/tmp/joan; release builds do not.
ifeq ($(JOAN_DEBUG),true)
BOARD_KERNEL_CMDLINE += androidboot.joan.bootlog=1
endif
# Stock sensor timings only; Android high-speed sessions remain experimental.
ifneq ($(strip $(JOAN_CAMERA_VIDEO_FPS)),)
ifneq ($(words $(JOAN_CAMERA_VIDEO_FPS)),1)
$(error JOAN_CAMERA_VIDEO_FPS must contain one value)
endif
ifeq ($(filter $(JOAN_CAMERA_VIDEO_FPS),0 60 120 240),)
$(error JOAN_CAMERA_VIDEO_FPS must be 0, 60, 120 or 240)
endif
BOARD_KERNEL_CMDLINE += imx351.video_fps=$(JOAN_CAMERA_VIDEO_FPS)
endif
# Shared defaults reproduce the tested sensor modes; explicit overrides remain supported.
ifeq ($(JOAN_CAMERA_WIDE_QHD),true)
ifeq ($(filter $(JOAN_CAMERA_VIDEO_FPS),60 120 240),)
$(error JOAN_CAMERA_WIDE_QHD requires JOAN_CAMERA_VIDEO_FPS=60, 120 or 240)
endif
endif
ifeq ($(JOAN_CAMERA_QHD60),true)
BOARD_KERNEL_CMDLINE += imx351.qhd60=1
endif
ifeq ($(JOAN_CAMERA_HD240),true)
BOARD_KERNEL_CMDLINE += imx351.hd240=1
endif
ifeq ($(JOAN_CAMERA_FULL_FOV60),true)
BOARD_KERNEL_CMDLINE += imx351.full_fov60=1
endif
# Spectra180 on IMX351; set off to fall back to the RDI/CPU ISP pipeline.
JOAN_SPECTRA180_TEST ?= color
ifneq ($(strip $(JOAN_SPECTRA180_TEST)),)
ifeq ($(JOAN_SPECTRA180_TEST),off)
BOARD_KERNEL_CMDLINE += qcom_camss.vfe48_isp=0
else ifeq ($(JOAN_SPECTRA180_TEST),mono)
BOARD_KERNEL_CMDLINE += qcom_camss.vfe48_isp=1
else ifeq ($(JOAN_SPECTRA180_TEST),color)
BOARD_KERNEL_CMDLINE += qcom_camss.vfe48_isp=2
else
$(error JOAN_SPECTRA180_TEST must be off, mono or color)
endif
endif
BOARD_KERNEL_IMAGE_NAME := Image.gz
BOARD_KERNEL_APPEND_DTBS := qcom/msm8998-lg-joan.dtb
TARGET_KERNEL_SOURCE := kernel/lge/joan
TARGET_KERNEL_CONFIG := joan_defconfig
# Set JOAN_BOOT_CONSOLE=true to build a kernel with fbcon/boot logs on screen.
ifeq ($(JOAN_BOOT_CONSOLE),true)
TARGET_KERNEL_CONFIG += joan_fbcon.config
endif
TARGET_KERNEL_VERSION := 7.4
# Resolve host Rust toolchain and bindgen (>= 0.72.1) for Linux 7.4+ Rust Binder.
# Soong replaces PATH with out/.path (disallowing rustc/bindgen by bare name),
# so locate them via $(wildcard ...) on standard locations and query by full path.
JOAN_RUSTC_PROBE := $(firstword $(wildcard $(HOME)/.rustup/toolchains/stable-*/bin/rustc $(HOME)/.cargo/bin/rustc /usr/local/bin/rustc /usr/bin/rustc))
JOAN_RUST_SYSROOT ?= $(if $(JOAN_RUSTC_PROBE),$(shell $(JOAN_RUSTC_PROBE) --print sysroot 2>/dev/null))
JOAN_RUSTC ?= $(if $(JOAN_RUST_SYSROOT),$(JOAN_RUST_SYSROOT)/bin/rustc,$(JOAN_RUSTC_PROBE))
JOAN_RUST_LIB_SRC ?= $(if $(JOAN_RUST_SYSROOT),$(JOAN_RUST_SYSROOT)/lib/rustlib/src/rust/library)
JOAN_BINDGEN ?= $(firstword $(wildcard $(HOME)/.cargo/bin/bindgen /usr/local/bin/bindgen /usr/bin/bindgen))
ifneq ($(JOAN_RUSTC),)
TARGET_KERNEL_ADDITIONAL_FLAGS += RUSTC=$(JOAN_RUSTC) HOSTRUSTC=$(JOAN_RUSTC)
endif
ifneq ($(JOAN_BINDGEN),)
TARGET_KERNEL_ADDITIONAL_FLAGS += BINDGEN=$(JOAN_BINDGEN)
endif
ifneq ($(JOAN_RUST_LIB_SRC),)
TARGET_KERNEL_ADDITIONAL_FLAGS += RUST_LIB_SRC=$(JOAN_RUST_LIB_SRC)
endif
# kbuild modules are installed by Lineage kernel.mk alongside in-tree modules.
TARGET_KERNEL_EXT_MODULE_ROOT := $(DEVICE_PATH)
TARGET_KERNEL_EXT_MODULES_USE_MO := true
TARGET_KERNEL_EXT_MODULES := \
    modules/ion_legacy:kbuild \
    modules/kgsl_joan:kbuild \
    qseecom/kmod:kbuild
# Modules: everything the kernel build produces goes to /vendor/lib/modules;
# init.joan.rc loads the firmware-dependent ones after /vendor is up.
BOARD_VENDOR_KERNEL_MODULES_LOAD := \
    ipa \
    hci_uart

TARGET_BOARD_PLATFORM := msm8998

# Partitions
# No metadata partition: /metadata is a tmpfs (init.joan.rc) for aconfig.
BOARD_USES_METADATA_PARTITION := true
# A-only device (the platform defaults to A/B).
AB_OTA_UPDATER := false
BOARD_BOOTIMAGE_PARTITION_SIZE := 41943040
BOARD_CACHEIMAGE_PARTITION_SIZE := 536870912
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 41943040
BOARD_FLASH_BLOCK_SIZE := 0x40000
BOARD_HAS_LARGE_FILESYSTEM := true

# Dynamic partitions are retrofitted inside the LG system partition, exactly
# like the LineageOS 22.2 joan builds, so the same flashing flow applies.
BOARD_SUPER_PARTITION_METADATA_DEVICE := system
BOARD_SUPER_PARTITION_SIZE := 5863636992
BOARD_SUPER_PARTITION_GROUPS := qti_dynamic_partitions
BOARD_QTI_DYNAMIC_PARTITIONS_PARTITION_LIST := odm product system system_ext vendor
BOARD_QTI_DYNAMIC_PARTITIONS_SIZE := 5859442688
-include vendor/lineage/config/BoardConfigReservedSize.mk

TARGET_USERIMAGES_USE_EXT4 := true
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_ODMIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_PRODUCTIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_SYSTEM_EXTIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_EROFS_COMPRESSOR := lz4hc,9
BOARD_EROFS_PCLUSTER_SIZE := 262144

TARGET_COPY_OUT_ODM := odm
TARGET_COPY_OUT_PRODUCT := product
TARGET_COPY_OUT_SYSTEM_EXT := system_ext
TARGET_COPY_OUT_VENDOR := vendor

# Graphics (Mesa freedreno + drm_hwcomposer + minigbm)
BOARD_USE_CUSTOMIZED_MESA := true

# Recovery
TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/rootdir/etc/fstab.joan
TARGET_RECOVERY_PIXEL_FORMAT := RGBX_8888
TARGET_USERIMAGES_USE_F2FS := true

# Releasetools
TARGET_RELEASETOOLS_EXTENSIONS := $(DEVICE_PATH)/releasetools

# SELinux
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/private

# VINTF
# Legacy allocator/mapper are installed as joan-legacy-gralloc.xml by the
# Adreno product. Do not also merge them into the main device manifest.
DEVICE_MANIFEST_FILE := $(DEVICE_PATH)/manifest.xml $(DEVICE_PATH)/configs/gnss/gnss.xml $(DEVICE_PATH)/configs/widevine/widevine.xml
DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE := $(DEVICE_PATH)/framework_compatibility_matrix.xml

# Wi-Fi (ath10k-snoc, upstream nl80211)
WPA_SUPPLICANT_VERSION := VER_0_8_X
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
BOARD_HOSTAPD_DRIVER := NL80211
# Selects the qcwcn (Qualcomm legacy) backend of libwifi-hal, which the AIDL
# android.hardware.wifi-service uses. Scans/association are handled by
# wificond/wpa_supplicant; QCA vendor offloads require separate validation.
BOARD_WLAN_DEVICE := qcwcn
# Single-mode V3 HAL (no legacy V1 chip-mode reconfigure / HAL stop+start on
# SoftAP toggle), with mutually exclusive STA and AP so ath10k never hits
# single-channel STA+AP conflicts while SoftAP uses a dedicated virtual wlan1.
WIFI_HAL_INTERFACE_COMBINATIONS := {{{STA}, 1}, {{P2P}, 1}}, {{{AP}, 1}}

# Bluetooth (WCN3990 via hci_qca, Linux HCI user channel)
BOARD_HAVE_BLUETOOTH := true

# LineageOS Charging Control (PMI8998 SMB2 bypass charging)
$(call soong_config_set,lineage_health,charging_control_charging_path,/sys/class/power_supply/pmi8998-charger/charging_enabled)
$(call soong_config_set,lineage_health,charging_control_charging_enabled,1)
$(call soong_config_set,lineage_health,charging_control_charging_disabled,0)
$(call soong_config_set_bool,lineage_health,charging_control_supports_bypass,true)
$(call soong_config_set_bool,lineage_health,charging_control_supports_toggle,true)

# Proprietary firmware extracted from the phone
-include vendor/lge/joan/BoardConfigVendor.mk
