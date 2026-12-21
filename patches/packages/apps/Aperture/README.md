# Aperture changes for joan

Base: LineageOS/android_packages_apps_Aperture commit
`479b2f3edff71b4a279fcfd9d5319b772276ce87`, pinned in both joan manifests.
The normal `device/lge/joan/apply-patches.sh` applies this directory after
syncing the Android tree. A separate Aperture fork or prebuilt APK repository
is not required. The camera frame-rate resource overlay is also tracked in
`overlay-lineage/packages/apps/Aperture/app/src/main/res/values/config.xml`.

- `0001`: allow automatic frame rate on cameras that have no fixed FPS range.
- `0002`: pass the selected video FPS range to CameraController's recorder
  target as well as Camera2 AE. Restore the unspecified [0,0] recorder range
  for auto; avoid setting an unchanged range, since the setter rebuilds
  VideoCapture. The API exists in the bundled CameraX 1.7.0-rc01 AAR.
- `0004`: use a 16:9 preview selector in all video modes, with an optional
  1280x720 16:9 cap for fixed video rates of 60 FPS or higher (opted in through
  `config_limitHighFrameRateVideoPreview` in joan's RRO); other camera modes
  restore the default preview selector. Supersedes the earlier `0003` patch.
  Device testing confirmed a separate 1280x720 preview and 2560x1440 recording
  Surface; the short QHD clip improved from ~30.44 to ~35.38 FPS, still below
  60.

The native wide-field QHD mode contains 2328-pixel source detail resampled
to 2560x1440. This app patch does not change that image processing, guarantee
60 FPS with preview enabled, or add constrained high-speed recording sessions.
See the main README for measured recording results and validation status.

For an existing build output, retain its SISO engine, build environment and
dependency tracking. Build just Aperture and its auto-generated vendor RRO;
do not switch the output to standalone Ninja or assemble partition images
from these APKs. Installable APKs are generated build artifacts, not sources
that need publishing in another repository.


Validation on 2026-12-01: an incremental SISO APK/RRO build passed, including
Kotlin compilation and R8. Compiled CameraActivity bytecode contains both
recorder target FPS API calls. Both generated APKs passed integrity,
zipalign and signature checks; the compiled RRO contains the expected QHD
and UHD frame-rate filters. Device installation and recording tests confirmed a 60 FPS / 24 Mbit/s
encoder configuration, but the actual QHD clip averaged about 30.44 FPS.
The static RRO was tested with a temporary single-file RAM bind mount,
since Android rejects its installation as a data update. Detailed results and artifact SHA-256
hashes are in `camera/spectra180/aperture-build-results-20261201.json` in
the device tree.
