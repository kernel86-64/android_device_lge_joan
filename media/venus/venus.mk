# SPDX-License-Identifier: Apache-2.0
# Experimental: include only after explicitly enabling JOAN_ENABLE_VENUS_CODEC2.
# Apply media/venus/patches first; keep disabled until camera Surface validation.
PRODUCT_SOONG_NAMESPACES += external/v4l2_codec2
PRODUCT_PACKAGES += \
    android.hardware.media.c2-service-v4l2 \
    libc2plugin_store.vendor

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/media/venus/media_codecs_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2.xml \
    $(LOCAL_PATH)/media/venus/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml \
    $(LOCAL_PATH)/media/venus/joan-venus-codec2.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/joan-venus-codec2.rc

PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.v4l2_codec2.encoder.supported.h264=1 \
    media.c2.hal.selection=aidl \
    debug.c2.use_dmabufheaps=1 \
    vendor.v4l2_codec2.encoder.fixed_framerate=1 \
    vendor.v4l2_codec2.encoder.mmap_output=1 \
    ro.vendor.v4l2_codec2.decode_concurrent_instances=1 \
    ro.vendor.v4l2_codec2.encode_concurrent_instances=1 \
    debug.stagefright.c2-poolmask=0xfc0000
