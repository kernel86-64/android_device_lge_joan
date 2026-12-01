#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

def FullOTA_InstallEnd(info):
    # Keep the automatic-sideload recovery in sync with the installed ROM.
    # H932 zap shader selection is handled at runtime via bind-mount in
    # joan_graphics_boot.sh so read-only EROFS /vendor is never mutated at install.
    info.script.AppendExtra(
        'assert(package_extract_file("recovery.img", "/dev/block/by-name/recovery"));'
    )
