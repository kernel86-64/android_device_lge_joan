# SPDX-License-Identifier: Apache-2.0
# Enabled by the shared camera defaults; apply-patches.sh supplies the source fixes.
# inherit-product sets LOCAL_PATH to this subdirectory, not the device root.
JOAN_VENUS_PATH := device/lge/joan/media/venus
PRODUCT_SOONG_NAMESPACES += external/v4l2_codec2
PRODUCT_PACKAGES += \
    android.hardware.media.c2-service-v4l2 \
    libc2plugin_store.vendor

PRODUCT_COPY_FILES += \
    $(JOAN_VENUS_PATH)/media_codecs_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2.xml \
    $(JOAN_VENUS_PATH)/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    $(JOAN_VENUS_PATH)/joan-venus-codec2.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/joan-venus-codec2.rc \
    $(JOAN_VENUS_PATH)/joan_venus_boot.sh:$(TARGET_COPY_OUT_VENDOR)/bin/joan_venus_boot.sh \
    $(JOAN_VENUS_PATH)/codec2-extended-arm64.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/android.hardware.media.c2-extended-seccomp_policy

PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.v4l2_codec2.encoder.supported.h264=1 \
    ro.vendor.v4l2_codec2.decoder.supported.h264=1 \
    ro.vendor.v4l2_codec2.decoder.supported.hevc=1 \
    ro.vendor.v4l2_codec2.decoder.supported.vp9=1 \
    ro.vendor.v4l2_codec2.decoder.supported.vp8=1 \
    vendor.v4l2_codec2.decoder.venus_compat=1 \
    media.c2.hal.selection=aidl \
    debug.c2.use_dmabufheaps=0 \
    vendor.v4l2_codec2.encoder.fixed_framerate=1 \
    vendor.v4l2_codec2.encoder.mmap_output=1 \
    ro.vendor.v4l2_codec2.decode_concurrent_instances=1 \
    ro.vendor.v4l2_codec2.encode_concurrent_instances=4 \
    debug.stagefright.c2-poolmask=0xfc0000
