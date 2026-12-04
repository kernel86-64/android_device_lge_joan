#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

# Bring-up: su must be set before common.mk is inherited, which is where it
# is tested.
WITH_SU := true

# Variant selection: set WITH_GMS=true to bundle MindTheGapps inline
# (dynamic partitions use read-only EROFS, so flashable GApps zips cannot
# modify /product or /system_ext after installation).
ifeq ($(WITH_GMS),true)
ifeq ($(wildcard vendor/gapps/arm64/arm64-vendor.mk),)
$(error WITH_GMS=true requested, but vendor/gapps/arm64/arm64-vendor.mk is missing)
endif
TARGET_UNOFFICIAL_BUILD_ID ?= GMS
else
TARGET_UNOFFICIAL_BUILD_ID ?= VANILLA
endif

# Inherit some common Lineage stuff.
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# Inherit from joan device
$(call inherit-product, device/lge/joan/device.mk)

ifeq ($(WITH_GMS),true)
$(call inherit-product, vendor/gapps/arm64/arm64-vendor.mk)
endif

# Device identifier. This must come after all inclusions
PRODUCT_DEVICE := joan
PRODUCT_NAME := lineage_joan
PRODUCT_BRAND := lge
PRODUCT_MODEL := LG V30
PRODUCT_MANUFACTURER := LGE

PRODUCT_GMS_CLIENTID_BASE := android-lge
PRODUCT_RELEASE_NAME := V30
PRODUCT_AAPT_CONFIG := normal
PRODUCT_AAPT_PREF_CONFIG := 560dpi
