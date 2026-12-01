# SPDX-License-Identifier: Apache-2.0
# Shared by product and BoardConfig: keep userspace caps and sensor modes aligned.
# These reproduce the current bring-up configuration, not guaranteed frame rates.
JOAN_CAMERA_VIDEO_FPS ?= 240
JOAN_CAMERA_QHD60 ?= true
JOAN_CAMERA_HD240 ?= true
JOAN_CAMERA_FULL_FOV60 ?= true
# 2328x1312 -> crop 2328x1308 -> upscale 2560x1440; not native QHD detail.
JOAN_CAMERA_WIDE_QHD ?= true
JOAN_ENABLE_VENUS_CODEC2 ?= true
