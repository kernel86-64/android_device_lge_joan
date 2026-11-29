# Joan device settings and Quick Settings

`JoanDeviceParts` provides the ES9218P Quad DAC tile/settings and retains the
legacy custom flashlight tile. Status updated 2026-11-29 for LineageOS 24.0 /
Android 17 on the H930DS mainline port.

## Current user interface

The **framework Quick Settings flashlight tile is the default** and now supports
a strength slider through the camera HAL. The joan camera wrapper implements
torch and strength forwarding; the former statement that the camera provider
has no torch API is obsolete. Boot migration restores the framework flashlight
tile while retaining the Quad DAC tile and other user tile choices.

The Quad DAC tile follows enabled, disabled and unplugged states using the
Lineage component name. Its icon and translated labels were recovered from the
official `lineage-22.2-20261018-nightly-joan-signed.zip` system_ext image. Original
UI reference:
[Lineage QuadDACTileService](https://github.com/LineageOS/android_hardware_lge/blob/lineage-22.2/dac_panel/src/org/lineageos/settings/device/dac/QuadDACTileService.java).

## Audio path and validation

The backend uses AudioManager parameters handled by `audio.primary.joan`.
Changing the route puts the frontend in standby under existing stream/device
locks; the next write reopens QUAT MI2S or WCD9340 bypass. Quad DAC playback
requires the kernel S24_LE/32-bit-slot support. Digital filter, headphone type
and analog attenuation controls are exposed; the default attenuation is -14 dB.
Saved mixer settings are restored after the delayed ADSP sound card appears.

Audio services and controls work in the current installed baseline. This is
not an acoustic validation: headphone output quality has not been checked by
ear. Route toggling under playback, jack removal/reinsertion and long-running
playback still need systematic tests.

## Legacy custom torch tile

The retained custom tile drives the PMI8998 continuous brightness interface,
not flash strobe current. Its five steps are 20/40/60/80/100% of max_brightness,
with the DT continuous-current limit at 200 mA. Only its chosen level persists;
reboot must leave the LED off. This tile is not required for the standard
framework torch or camera flash, which now have their own HAL support.

## Building and testing

The app is part of the normal joan product. Reuse the existing out/ccache and
standard dependency graph; inspect a narrow dry run before building the
`JoanDeviceParts` target. Do not use an obsolete machine-specific flash script,
clean the tree, or manually pack cached images. No build or flash is implied by
this documentation update.

Hardware checks: headphones enable Quad DAC, toggling during playback does not
hang, QUAT reports S24_LE at 48 kHz, torch levels differ, preferences persist,
and reboot leaves the LED off. Camera flash and framework torch should be
checked separately. See the device README for current project-wide limitations.
