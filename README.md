# LineageOS 24.0 / Android 17 for LG V30 (joan)

An experimental mainline Linux 7.3 port for the LG V30 H930DS (MSM8998,
Adreno 540). The current default graphics stack is Qualcomm KGSL and legacy
ION with DRM/MSM DPU scanout and HWC3. Camera support is the source-built
`camera.joan` wrapper over supplied libcamera prebuilts, not LG's stock camera HAL.

**Status checked on 2026-11-29:** the H930DS boots an incrementally built
LineageOS 24.0 ZIP, currently with kernel `7.3.0+ #42`. It reaches the launcher
without overlayfs or a scratch partition, and existing ext4/FBE userdata has
been retained. This is a bring-up build with SELinux permissive and unresolved
intermittent reboots. Other V30 variants have not been hardware-validated.

## Working and partially validated hardware

| Area | Observed state |
|---|---|
| Boot / storage | Android 17 boots; ext4 userdata with file-based encryption; correct PIN and credential-encrypted user unlock were verified after restoring TZ listeners |
| Display | SW43402 OLED, brightness, AOD; current test kernel advertises 1440x2880 and 1080x2160 at about 60 Hz; active FHD and 420 dpi were observed in DisplayManager, including DOZE |
| GPU / compositor | Adreno 540, KGSL + ION, OpenGL ES 3.2 (`V@0490.0`), Vulkan 1.1.128, DRM/MSM DPU + joan HWC3; limited sleep/wake cycles passed, long-term stability remains open |
| Touch / buttons | Working, including wake/unlock; touch alignment across repeated resolution changes still needs a dedicated test |
| Wi-Fi | ath10k/WCN3990 connects and passes traffic; 2.4 and 5 GHz were tested |
| Bluetooth | Working through btqca/hci_uart; occasional `Frame reassembly failed (-84)` remains in the log |
| Modem | qcrild/netmgrd/QRTR; modem operation was tested and reported fully working by the owner; VoLTE remains untested because the test SIM does not support it; retain matching H930DS modem firmware |
| Audio | LG-V30 ALSA card, TFA9872 speaker and Android audio HAL; ES9218P Quad DAC controls and 24-bit path are present; headphone quality has not been validated by ear |
| Cameras | Three cameras through libcamera/CAMSS, preview and photos; BU24235 VCM and VL53L0X-assisted autofocus are integrated; camera video and screen recording were confirmed with the local Codec2 setting described below |
| Flashlight | Framework Quick Settings torch, strength slider and camera flash; implemented through the camera wrapper |
| Sensors | Six physical SLPI/IIO sensors are registered: accelerometer, gyro, magnetometer, pressure, light and proximity; live accel/light/proximity events were checked in this session |
| Vibration | DW7800 and `android.hardware.vibrator-service.joan` are working |
| TrustZone / PIN | QSEECom, eight listeners, UFS RPMB and hardware Gatekeeper; startup readiness/permissions matter, see below |
| Fingerprint | FPC1020 TEE HAL initializes and enrollment previously worked; the current handset intermittently reports hardware unavailable when touched; see limitations |
| USB / recovery | Configfs ADB and Lineage recovery sideload work; USB debugging requires enabling it in Settings on normal installs |
| Power / charging | PMI8998 fuel gauge/charging, zram, CPU/GPU scaling and DDR BWMON/OPP; full battery-life and long suspend validation remain open |

## Open issues and validation limits

- **Hardware video / Venus:** the old driver fails early firmware lookup;
  manually probing after vendor is mounted reset the test phone on 2026-11-29.
  MSM8998 fixes from the donor are now ported in source, with manual module
  loading and an opt-in V4L2 Codec2 integration. Only dry-run/static checks
  have passed; the port has not been built, installed or validated. See
  [media/venus/README.md](media/venus/README.md).
- **Intermittent reboots:** historically about every 30 minutes to two hours.
  KGSL/GPU hangs are a hypothesis, not an established cause. Host kernel/logcat
  capture is in progress; a successful short session does not close this issue.
- **Fingerprint on this handset:** the FPC HAL returns `FPC_ERROR_INPUT` on
  capture, and loading its user database also fails after the error. IRQ counts
  increase on touches and TZ listeners are healthy. A known intermittent flex
  connection on the test phone is suspected; software/TEE causes are not fully
  excluded. IRQ activity does not prove that image/SPI transfer is healthy.
  Do not delete enrolled fingerprints or security state to diagnose it.
- **TZ startup:** qseecomd can look running while all listener registrations
  have failed. This made a correct PIN appear wrong. Restarting only qseecomd
  restored unlock without changing credentials. The local readiness/ueventd
  fix is present in the current test build but is not in the pinned published
  code revision below yet.
- **Sensors:** a constructor race caused `Pure virtual function called!` and
  restarted the whole multihal. The source fix is published. It has not recurred
  in the current observed boot; repeated cold-start and all-six-sensor sampling
  coverage are still needed.
- **GNSS:** the donor GNSS 2.1 HAL now registers and connects to QMI LOC
  on the test phone. A dynamically loaded dependency (`libdataitems.so`) and
  `/dev/socket/location` init directory were missing; both are corrected in
  sources and tested on-device using RAM-only overrides. Tracking starts
  and the modem returns measurement indications, but indoor testing yielded
  zero satellites and no real fix. Assisted GPS is disabled on the test phone;
  the proprietary XTRA/PSDS assistance path is not integrated. These fixes
  still need a normal build/cold-boot test and an outdoor satellite fix.
  **IMS/VoLTE** is not validated.
  **USB-C role/alt-mode switching** is not ported.
- **Camera quality:** main IMX351 now uses hardware Spectra180 with full-size
  input and validated short 4K/high-FPS capture tests; stock tuning and
  end-to-end recording throughput are unfinished. Wide/front
  retain SoftISP. See the camera section below for current validation.
  Camera and screen recording now work in the running session with
  `debug.stagefright.c2inputsurface=-1`, also added to local `device.mk`.
  This uses the framework AIDL GraphicBufferSource instead of an absent OMX
  HAL. A 1080x2160 H.264 screen recording was inspected successfully.
  Switching to video still causes one camera-session recovery: the wrapper
  substitutes a zero shutter timestamp without fixing SENSOR_TIMESTAMP.
  A local source correction keeps both timestamps equal; only its dry run
  has been checked, and it is not installed on the phone.
- **Widevine L1:** not integrated. The available donor contains a software L3
  CDM, with no hardware OEMCrypto library found. Working QSEECom/Gatekeeper
  does not establish a provisioned Widevine L1 or a protected video path.
  A local software L3 integration now installs that CDM, DRM 1.3 service,
  compatibility libraries, init and VINTF fragment. ELF/symbol, init and
  merged-manifest checks pass; runtime registration, provisioning and DRM
  playback remain untested because no real build or installation was done.
- **Security:** SELinux is permissive. Hardware Gatekeeper and fingerprint use
  TrustZone, but the product selects the AOSP reference KeyMint service;
  hardware-backed Android KeyMint/attestation is not a completed port.
- **Mesa:** freedreno was an alternate OpenGL ES 3.1 path; it is not the current
  default and does not provide Adreno 540 Vulkan/Turnip support.

## GPU stack

The default stack pairs [kgsl_joan](https://github.com/kernel86-64/kgsl_joan)
(`joan-7.3`) and [ion_legacy](https://github.com/kernel86-64/ion_legacy) with
Qualcomm userspace supplied by the vendor tree. `msm.separate_gpu_kms=1`
lets KGSL own the GPU while DRM/MSM owns the display. The product installs
allocator 2.0, mapper 2.1 and `android.hardware.composer.hwc3-service.drm_joan`;
`libui.legacy_gralloc` is enabled for system and vendor libui.

`joan_graphics_boot.sh` prepares modules/permissions and selects
`/dev/dri/joan-display`. The buffer-info adapter fixes RGB565 scanout colours.
The KGSL port skips the unusable 27 MHz slumber OPP, avoids secured per-context
SMMU writes, and reinitializes the GPMU after an RBBM reset. These bring-up fixes
do not establish that GPU-related reboots have been eliminated.

## Building

You need a normal LineageOS 24.0 build environment
([LineageOS build guide](https://wiki.lineageos.org/build_guides)).

```sh
mkdir lineage && cd lineage
repo init -u https://github.com/kernel86-64/android_device_lge_joan.git \
  -b lineage-24.0 -m reproducible-manifest.xml --git-lfs
repo sync -c -j8

# Fixes outside the device tree (recovery, USB, Wi-Fi HAL, Bluetooth,
# graphics allocator/composer, OTA tooling). Re-run
# after every repo sync.
device/lge/joan/apply-patches.sh

source build/envsetup.sh
lunch lineage_joan-cp2a-userdebug
m bacon
```

`reproducible-manifest.xml` freezes all 1,245 projects to the exact commits
in this source snapshot, including the complete kernel, vendor blobs and
external modules. Apply the tracked platform patches after syncing. The device
project is pinned to `ae4de5df7c8a798dab2c335cc491a382888aa9c4`; the later
manifest/documentation commit does not change build inputs.
The published VINTF layout passed checkvintf and was tested on H930DS. The
sensor lifetime fix is in this revision and the current phone is running a
later local build; repeated restart testing is still pending. A separate build
from an empty checkout has not been run.

The device pin includes the published camera patch series, matching native
camera prebuilts, media profiles, frame-rate menu overlay and Aperture
recorder-target fix. Aperture itself stays at its pinned LineageOS base;
`apply-patches.sh` applies our three tracked Aperture patches. No additional
Aperture fork or APK repository is required. Experimental camera modes still
require the documented opt-in flags. Live RAM-only module/provider tests are
separate from validation of a complete rebuilt image.

`local_manifest.xml` remains available for development with the upstream
LineageOS manifest. It pins the device dependencies and patched projects,
but other platform projects follow upstream; use the full manifest above
to reproduce this snapshot.

Subsequent builds must reuse the existing `out` and ccache. Do not run
`clean`, `clobber`, `installclean`, or remove build state unless the user
explicitly requests it. Use the same SISO build path for builds and tests;
do not run standalone Ninja against this `out`. Before running an incremental
build, inspect a dry run for the specific changed targets. Keep normal build
targets and their dependency tracking; do not manually assemble images from
cached intermediates. If the plan schedules a broad platform rebuild, resolve
the cause before proceeding.
The `m bacon` example above is for a new checkout.

The manifest pins the complete `port-7.3-android` joan kernel from
`kernel86-64/android_kernel_lge_joan` and the external KGSL and ION sources.
Lineage's `TARGET_KERNEL_EXT_MODULES` builds and installs `msm_kgsl.ko`,
`ion_legacy.ko`, `qseecom_joan.ko` and `fpc1020_tee.ko` alongside in-tree
modules, including `sg.ko` with the legacy UFS RPMB ioctl. External module
objects live under `out/.../KERNEL_OBJ/external`, so sources remain read-only
in the Android build sandbox. No module or HAL
needs to be copied from a developer's `/tmp` or flashed by hand.

The old ACK kernel series under `patches/kernel/lge/joan-7.3` is historical;
`apply-patches.sh` skips it and checks the pinned kernel instead. When
updating an existing checkout, replace `.repo/local_manifests/joan.xml`
with the current `local_manifest.xml`, then sync the new module projects.

The output is `out/target/product/joan/lineage-24.0-*-UNOFFICIAL-joan.zip`,
together with `boot.img` and `recovery.img`. The camera remains the in-tree
`camera.joan` wrapper over the supplied libcamera prebuilts, with VCM and
VL53L0X autofocus support. TZ userspace and graphics blobs come from the
vendor tree. FBE and the partition layout are unchanged.

The RPM interconnect caches acknowledged average-bandwidth votes by node
and context. This removes redundant synchronous RPM messages from CPU OPP
changes. Initial zero votes and retries after failed writes are preserved;
provider reprobe clears the cache validity.

`power/powerhint.json` also enables standard ADPF CPU hint sessions. HWUI
and SurfaceFlinger report their frame work durations, and the Power HAL
adjusts per-thread uclamp requests against the target duration. Stale votes
expire during inactivity. Both clients are enabled in `device.mk`; no
private vendor scheduler interface is required for the CPU hint path.

On the tested H930DS, `fastboot boot` omitted the usual LG boot parameters
and reported `LG-H930` instead of `LG-H930DS`; the modem then rejected its
model information. Normal boot restored the H930DS parameters and working
Wi-Fi/modem. Check `ro.boot.vendor.lge.model.name` when comparing boot paths.

### Display resolution

The SW43402 source exposes two physical 60 Hz modes to DRM and HWC:
1440x2880 (preferred, 560 dpi) and 1080x2160 (420 dpi). The density mapping
keeps the logical UI size unchanged. Android's existing Display > Screen
resolution page handles the two modes without a device-specific Settings fork.

FHD uses the panel's `0x3d=1` scaler command, DSC slices of 540x16 and the
timings from LG's downstream
[`dsi-panel-sw43402-dynamic-resolution-switching-dv4_0.dtsi`](https://github.com/LineageOS/android_kernel_lge_msm8998/blob/lineage-22.2/arch/arm64/boot/dts/lge/dsi-panel-sw43402-dynamic-resolution-switching-dv4_0.dtsi).
The MSM DSI host validates per-mode DSC templates without changing the active
configuration, then selects the template during the mode commit. QHD retains
the existing 720x16 slices and panel-on sequence.

Both the updated kernel and vendor display configuration are required.
The local source passed checkpatch, density XML validation, comparison with
LG's timing tables and a targeted kernel dry run. A later test build (#42)
advertises both modes and is running FHD at 420 dpi, including AOD/DOZE.
Repeated switches, touch alignment and long suspend/resume still need testing.
These kernel/density changes are not part of the published pinned snapshot yet;
720x1440 is not implemented. The existing Settings page expects two resolutions.

### Brightness

The current overlay and running display report a positive linear minimum
of `0.003937`. HWC applies its HLG transfer function and the panel driver applies
the joan DBV lookup table. Keep both the positive minimum and the transfer
function: changing either alters the slider and can blank the display at low
levels. The panel backlight range ends at 255; display-off is separate.

The stock physical-nits calibration is disabled because it describes a
different backlight pipeline. `configs/displayconfig/display_port_0.xml`
stores floating-point lux/linear-brightness targets, converted from the
former backlight targets with the inverse HLG function. This avoids the
quantization of low levels in the legacy 8-bit automatic-brightness table.
Measuring the current panel pipeline is required before enabling physical
nits calibration again.

### Firmware selection

The read-only `modem` partition is mounted at `/vendor/firmware_mnt`.
Remoteproc firmware, `modem_pr` carrier configuration, WLAN DSP firmware,
WLAN board data and IPA firmware are linked to its `image/` directory.
Keep the device's matching H930DS firmware partition installed: a vendor
image must not replace it with a US998 set. The vendor image includes the
mountpoint and the AOSP supplicant configuration template.

After filesystem services and Android are ready, `joan_rprocs.sh` starts
ADSP/audio, registers ath10k, then starts the modem. The modem boot depends
on the MMSS QoS-monitor clocks staying enabled (`gcc_mmss_qm_ahb_clk` and
`gcc_mmss_qm_core_clk` are marked `CLK_IS_CRITICAL`), on the userspace
`pd-mapper` for the ADSP/SLPI/modern protection domains, and on `rmtfs`
being able to write the modem's EFS. Startup does not bind-mount firmware,
preassign MSA memory or force remoteproc crashes/retries.

The 7.3 build was verified on an H930DS using the phone's own firmware
partition: MPSS runs without resets, Wi-Fi scans, connects and passes
traffic, the modem registers on the network, the three cameras and the
torch, audio and the sensors work. VoLTE, mobile data throughput and
long suspend/resume stability still need testing.

## Installing and updating

Use matching LG/official Lineage firmware partitions for your hardware variant.
The port was tested on H930DS only. Back up modem/modemst1/modemst2/fsg/fsc/persist
before firmware migration; they contain device-specific calibration and IMEI.
Do not replace them with another variant's images.

For an update of an already working mainline LineageOS 24.0 installation,
install its matching recovery and sideload the complete OTA ZIP. **Do not format
userdata for a routine update.** Current updates and the scratch-removal test
preserved ext4/FBE and the existing PIN. First migration from stock or official
LineageOS using the old ICE encryption scheme is a separate procedure that may
require a backed-up Format Data; it is not the update procedure above.

A full ZIP may leave old overlayfs data in scratch. Such files can override a
new image or conflict with its VINTF declarations. On this test phone they
caused duplicate gralloc HALs, incorrect vibrator init contents and an audio
library mismatch. The phone now boots without any overlay mounts; scratch was
removed while preserving all other logical partition extents. No overlay is
required for normal use once changes are built into the images. `adb remount`
can create scratch again; avoid it while verifying a clean installed baseline.

Never clear Gatekeeper, `/data/system_de/0/spblob`, keystore or fingerprint
user.db as a workaround for Wrong PIN or hardware unavailable. Service presence
and `ro.crypto.state=encrypted` alone do not prove that credential unlock works.

## Debugging

- Builds are userdebug with SELinux permissive while the port is in bring-up.
- Release builds keep no logs. Build with `JOAN_DEBUG=true` in the
  environment for a development build: it turns adb on at boot and saves
  the kernel log, logcat and pstore of every boot under
  `/data/local/tmp/joan/` (readable from recovery).
- The modem, ADSP and SLPI states are visible in
  `/sys/class/remoteproc/remoteproc*/state`; `rmtfs` and `pd-mapper` must be
  running before `joan_rprocs.sh` starts the modem.
- If you put your ADB public key in `device/lge/joan/adb_keys` before
  building (it is gitignored), recovery and Android trust your machine
  without tapping Allow, even after a data wipe.

## Repositories

| Path | Repository |
|---|---|
| `device/lge/joan` | [android_device_lge_joan](https://github.com/kernel86-64/android_device_lge_joan) |
| `kernel/lge/joan-7.3` | [android_kernel_lge_joan](https://github.com/kernel86-64/android_kernel_lge_joan), pinned `port-7.3-android` revision |
| `vendor/lge/joan` | [proprietary_vendor_lge_joan](https://github.com/kernel86-64/proprietary_vendor_lge_joan) |
| libcamera prebuilts | in-tree `prebuilts/libcamera`, built from libcamera with the joan pipeline |
| KGSL / ION (default, experimental) | [kgsl_joan](https://github.com/kernel86-64/kgsl_joan) (branch `joan-7.3`) and [ion_legacy](https://github.com/kernel86-64/ion_legacy) |

## Credits

- ShapeShifter499's mainline Linux port for the V30
  ([linux-lg-v30-joan](https://github.com/ShapeShifter499/linux-lg-v30-joan)),
  which the kernel is based on, and the postmarketOS community.
- The LineageOS joan / joan-common maintainers, for the overlays and
  configuration reused here.
- The Linux, Mesa, libcamera and AOSP projects.

### Camera video modes and Spectra180

Updated 2026-11-30: IMX351 uses Spectra180 / VFE48 PIX for hardware
RAW10-to-NV12, including full 4656x3492 sensor input and hardware scale/crop.
Wide/front retain RDI/SoftISP. The matching six-file native libcamera bundle,
source patch series and rebuild recipe are under
[camera/libcamera-patches](camera/libcamera-patches/README.md).

Short native NV12 capture tests completed 60 frames without errors at
3840x2160 ~30.18 FPS, 2560x1440 ~60.01 FPS, 1920x1080 ~120.63 FPS and
1280x720 ~240.11 FPS. Requested 1080p24/30/60 timing was also checked.
QHD60 and 720p240 use narrower sensor crops. These are capture results,
not a claim of sustained Android app recording at those rates.

The [Venus Codec2 integration](media/venus/README.md) encoded
60 synthetic frames and EOS through Android MediaCodec for all four sizes.
A real-camera byte-buffer harness produced fully decoded AVC MP4s at
4K (~20.6 FPS average), QHD (~39.4 FPS), 1080p (~76.2 FPS), and 720p
(~102.7 FPS). Capture-to-codec copies and frame drops still limit throughput.
The IPA crash with skipped frames was fixed by snapshotting controls at
capture and reading back actual sensor controls without frame-start events.
The production vendor service is now installed and started by default;
a fresh-image cold boot of this integration remains to be validated.

Experimental full-field 2328x1744/60 sensor timing was added separately.
Exact 2328x1744 capture is verified; the dated recording follow-up below
separates sensor timing from delivered frame rates.

Normal images select color PIX (`JOAN_SPECTRA180_TEST=off` restores RDI).
High-FPS sensor/crop modes are now selected by the shared build defaults. Gamma is
linear; black-level/CCM/lens-shading, AF/image-quality tuning, high-speed
Android sessions and sustained recording performance are unfinished.
Testing used replacement modules and RAM-only overlays on installed #43;
no userdata or FBE credentials were changed.

DDR transition investigation has started. The kernel retains the normal
1555-MHz request ceiling and adds a root-only diagnostic active/sleep request
pair, disabled by default. Diagnostic kernel #44-k64 was built and tested:
paired 1804000-kHz requests and subsequent lower requests completed in short
and RAM-load tests. Physical DDR frequency has not been measured, and the
production 1804-MHz limit has not been enabled. See tools/ddr/README.md and the
kernel's Documentation/admin-guide/joan-ddr-testing.rst.

## Recording follow-up, 2026-11-30

Exact 2328x1744 full-field NV12 capture now passes on device, with about
51-53 delivered FPS in the native 60-frame test. The requested sensor timing
is 60 FPS; this is not a measured sustained 60-FPS recording result.

Camera2 Surface input to Venus works in a RAM-only diagnostic service.
QHD60 produced a fully decoded MP4 at about 59.2 FPS. A short 720p240 run
reached about 220.8 FPS with a fully decoded MP4; subsequent runs were
slower (about 154-202 FPS). Stable 240-FPS recording is not established.
An earlier 1080p120 attempt ended in a spontaneous reboot before the file
was safely saved. Later MMAP tests completed all four sizes with fully decoded MP4s:
4K capture ~31.08, 1080p ~114.65, 2328x1744 ~59.25, QHD ~59.27 FPS.
These are short capture-rate measurements; whole-track rates include startup/drain.
The HAL now applies requested AE FPS ranges: middle packet rates verified
at 1080p24/30/60 and 4K30 were 24/30/60/29.99 FPS.

Codec2 patches keep the client frame rate fixed when explicitly requested,
synchronize DMA bitstream reads and optionally use a permanent V4L2 MMAP
output ring with small CPU-owned compressed packets. Earlier fast clips
with incoherent DMA output were corrupt and are not validation evidence.
The MSM8998 kernel votes the existing 533-MHz OPP for high encoding loads.
An opt-in LIBCAMERA_JOAN_PROFILE=1 aggregate profile attributes about 4 ms
per 720p frame to NV12 mapping, synchronization, copying and statistics.
Direct ISP capture into Surface buffers is the next experiment, not yet
implemented. No constrained high-speed sessions/batching are advertised.

Spontaneous resets remain unresolved; the latest resets have no captured
panic/pstore identifying their cause. The production vendor Codec2 service
still needs validation; the debug composite service is not shipped.

### Framework restart observed on 2026-11-30

At 23:02:34 Minsk time, system_server aborted with Scudo
`invalid chunk state when deallocating`. The stack runs through
TaskSnapshot.writeToParcel/removeReference, HardwareBuffer.close, GraphicBuffer
destruction, mapper@2.1 freeBuffer and the legacy gralloc.msm8998.so
BufferManager::FreeBuffer/ReleaseBuffer. Android restarted while the kernel
boot ID remained unchanged. This is separate from a full spontaneous kernel
reset; the source of the invalid heap state is not established or fixed.

A later manual camera-provider exit was identified as SIGPIPE from an early
closed diagnostic dump FD, causing CameraX to see zero cameras and Aperture
to crash. The debug launcher now ignores SIGPIPE; normal inspection saves
the full dump before truncating it on the host. A controlled Zygote restart
subsequently reloaded the new Venus media profiles, and CameraX now lists
UHD/QHD/FHD/HD/SD. No reboot of the kernel or userdata change was required.

### Wide-field 1440p60 is resampled, not native QHD

The optional wide-field mode reads **2328x1312** from the stock binned
sensor window, crops four rows to **2328x1308** for aspect ratio, and
resamples NV12 to **2560x1440**. It preserves the wide 16:9 sensor field
of view rather than using the narrow native QHD center crop. The file is
2560x1440, but its source detail is 2328 pixels wide: this is not fully
native 2K/QHD. Bayer processing remains in Spectra; libyuv performs this
small YUV upsample on the CPU. The sensor's native 2328x1744 4:3 mode is
a separate mode and is not relabeled as QHD.

Enable with JOAN_CAMERA_WIDE_QHD=true and JOAN_CAMERA_VIDEO_FPS=60, 120
or 240 for normal builds, or vendor.joan.camera.wide_qhd=1 before restarting
the provider during RAM tests. LIBCAMERA_JOAN_WIDE_QHD=1 overrides the
property for a process. Normal joan builds now enable this mode by default.
With wide QHD enabled, the QHD
pipeline prefers the binned source, including for lower requested rates.
Native full-readout QHD30 requires disabling both the wide resample and
the optional native QHD ROI; frame rate selection alone does not switch
readout families. QHD output metadata is limited to 60 FPS.

A four-second Camera2 Surface test completed 237 encoded frames with EOS,
~59.635 FPS capture, no camera/mux errors and full error-free decoding.
Provider logs confirm 2328x1312 capture and (0,2)/2328x1308 resampling; real
frames were inspected without the original ROI row artifacts. This is a
short single-Surface test, not sustained Aperture preview-plus-recording
validation. Color calibration, low-light exposure and AF remain unfinished.


### Aperture recorder frame-rate follow-up (2026-11-30)

The wide-field QHD mode above is **2328-pixel source detail resampled to
2560x1440**, not native QHD. A separate Aperture preview-plus-recording
trial selected 1440p60 but configured the H.264 encoder for **30 FPS and
12 Mbit/s**. Its 171-frame clip averaged about 15.84 FPS over packet
timestamps and decoded without errors. This does not meet the 60 FPS
single-Surface benchmark; sustained 1440p60 in Aperture remains unfinished.

The tracked Aperture patch now passes the selected frame-rate range to
CameraController.videoCaptureTargetFrameRate as well as Camera2 AE. Auto
resets the recorder target to CameraX's unspecified [0,0] range. The setter
is skipped when unchanged to avoid recreating VideoCapture unnecessarily.
The API was checked in the bundled CameraX 1.7.0-rc01 AAR, and the patch
series reproduces the local source from its pinned base.

On 2026-12-01, an incremental SISO build of only the Aperture APK and its
auto-generated vendor RRO, including their required dependencies, completed
successfully. Kotlin compilation and R8 passed; disassembly of the compiled
CameraActivity confirms the recorder FPS getter/setter calls. Both APKs passed
ZIP integrity, 16 KiB zipalign and signature verification, with the same
certificate as the previous locally built APKs. The compiled RRO contains
QHD `60|-120` and UHD `-60|-120` filters. Source hashes remained unchanged
during the build. APK hashes and validation results are recorded in
[camera/spectra180/aperture-build-results-20261201.json](camera/spectra180/aperture-build-results-20261201.json).
On-device validation on 2026-12-01: Aperture installed as a data update with
its existing signing certificate and retained app data. Android rejects data
updates of this static RRO, so the built overlay APK was temporarily bind-mounted
from RAM over its vendor path. Reinstalling the target app refreshed the idmap;
resource lookup confirmed all QHD/UHD filters. The RAM mount is lost on reboot;
a normal image build includes the same RRO without this testing step.

The encoder now receives 60 FPS and 24 Mbit/s, and camera metadata reports
[60,60] with 16.663 ms frames. However, the actual 2560x1440 H.264 recording
contained 352 frames in 11.564 seconds: about 30.44 FPS by packet timestamps,
with a 30.01 FPS median interval and a 50.122 ms maximum gap. Video decoded
fully without errors; AAC audio was present and timestamps increased strictly.
This improves on the earlier ~15.84 FPS result but does not establish sustained
1440p60 in Aperture. The additional 1600x1200 preview stream remains a candidate
for further performance investigation, not a proven root cause.


### Optional HD preview during high-frame-rate recording (2026-12-01)

Aperture patch 0003 adds the opt-in resource
`config_limitHighFrameRateVideoPreview`. Joan enables it in its existing RRO.
For fixed video rates of 60 FPS or higher, CameraX prefers a 1280x720 16:9
preview. Other modes restore CameraX's default preview selector. The cached
selector avoids unnecessary Preview recreation. The recording resolution
and the 2328-pixel source detail of wide QHD remain as described above.

The native camera bundle was not changed for this app experiment. An
incremental SISO APK/RRO build passed (153 steps, 132.20 seconds). The built
app and RAM-bound RRO report the flag as true; CameraService confirms the
1280x720 preview alongside the 2560x1440 recording Surface. A 406-frame
H.264/AAC clip averaged about 35.38 FPS by video packet timestamps, with a
30.02 FPS median interval and a 33.50 ms maximum gap. All timestamps increased
and full strict decoding passed. This improves the preceding 30.44 FPS result,
but **Aperture QHD60 is still not sustained 60 FPS**. A same-session native
single-Surface retest reported ~52.11 FPS capture, 206 encoded frames and EOS.
Further NV12 postprocessing and throughput investigation remains necessary.


On-device menu cycling also confirmed only 24/30/60 FPS for QHD and 24/30
FPS for UHD, with no invalid 120-FPS QHD or 60/120-FPS UHD choices. At UHD30,
the default 1600x1200 preview was restored as intended. All three Aperture
patches pass the existing-tree reverse checks used by apply-patches.sh;
the dependent series was also checked against the pinned clean Aperture base.
The phone was left in QHD60 mode after testing. Continuous reboot logging
remains active; no kernel reboot was required for these APK/RRO tests.


### Photo exposure and native JPEG failures (2026-12-01)

Photo mode exposed an AE control/metadata mismatch: a requested exposure near
327 ms was reported with a ~33 ms frame, while the actual sensor was clamped
near 33 ms at 1x gain. The photo template also used the unrestricted [2,240]
FPS range. Patch 0012 now defaults ordinary photo preview to [30,30], pairs
the next calculated exposure/gain with its frame timing, and reports sampled
sensor controls. A tested result reported 33.138 ms exposure and 33.324 ms
frame duration consistently. Explicit video HFR ranges remain available.

The first full-resolution still capture exposed two independent provider
aborts: legacy gralloc_open returned -22 when allocating the intermediate
NV12 buffer; after that was bypassed, an advertised 160x89 thumbnail hit the
thumbnailer's even-dimension assertion. Patch 0013 uses the existing libcamera
source pool, fixes padded NV12 stride handling for JPEG/thumbnail rows, and
advertises even thumbnail sizes with graceful handling of invalid requests.

Three real 4656x3492 JPEGs (about 3.6-5.2 MB) decoded fully without provider
failure, including after switching video and photo modes. Photo resolution
was preserved. A QHD60 single-Surface video smoke test completed with EOS and
full decoding, reporting ~50.85 FPS capture. These changes do not establish
sustained 60 FPS recording in Aperture or stock-quality photo rendering.

Before patch 0014, photo preview ran at about **16 FPS**. Profiling a full-resolution run found
~19.68 ms input map/sync, ~24.93 ms output conversion, ~1.05 ms statistics,
~17.18 ms sync completion and ~0.16 ms signalling: about **63 ms per frame**.
The full 16-MP NV12 path and its CPU/cache work remain a performance issue.
Gamma, color, residual flicker and AF tuning are unfinished. The native bundle
and source series are matched; phone testing used RAM-only library overlays.


### Photo preview DMA synchronization follow-up (2026-12-01)

Patch 0014 removes duplicate input DMA-buf synchronization only for the
internally allocated V4L2 MMAP capture pool: vb2_dma_sg already synchronizes
for CPU access before DQBUF and for device access at QBUF. Imported RAW/client
inputs retain explicit synchronization, as do all output buffers. Setting
LIBCAMERA_JOAN_FORCE_INPUT_SYNC=1 restores the explicit input path for diagnosis.

With full 4656x3492 sensor readout preserved, photo preview measured **30.01
FPS** over 153 frames/5.099 seconds, up from about 16 FPS. Another 4656x3492
JPEG (4,582,547 bytes) decoded fully. Switching the live sensor test pattern
from the real scene to bars and back confirmed fresh frames; test_pattern
was restored to zero. No kernel changes or partition writes were needed.

Aperture QHD60 preview plus recording improved to **43.15 FPS average** in
an 11.46-second H.264/AAC clip (495 video frames); timestamps increased and
strict full decoding passed. This remains below sustained 60 FPS. Wide QHD
still resamples a 2328-pixel-wide source to 2560x1440 as described above.
Gamma, color, residual flicker and AF tuning remain unfinished. The phone
uses the matched native bundle through RAM overlays; the source/prebuilts
include it for subsequent builds. Measurements are recorded in
`camera/spectra180/photo-sync-results-20261201.json`.


### Normal-build camera and encoder integration (2026-12-01)

The shared camera defaults now reproduce the tested development configuration:
IMX351 video cap 240, QHD60/HD240/full-field modes, wide resampled QHD, and
Venus Codec2 packaging. No per-build JOAN_* exports are needed. JPEG/AE/preview
fixes are included through the matched libcamera prebuilts; all three Aperture
patches and all five Codec2 patches are applied by the normal apply-patches.sh
step. The camera-daemon cpuset includes all eight CPUs, matching runtime tests.

Venus modules now load at post-fs-data after firmware is mounted; the hardware
service starts only after the actual encoder node is ready. It registers the
vendor AIDL V2 /default store alongside AOSP /software, so no replacement of
the software service or debug composite executable is needed. The service
retains minijail with a V4L2 event-loop extension policy. Its VINTF fragment
merged successfully with the existing vendor manifest/fragments.

This removes manual boot properties and RAM-library mounts from the intended
normal-image workflow. Full-image compilation and a cold boot of this new
service setup have not yet been verified. Earlier device measurements still
apply only to the tested runtime setup: photo preview ~30 FPS; Aperture QHD60
~43 FPS average, not sustained 60 FPS. ISP image tuning and random resets
remain open issues. See media/venus/README.md for startup details.


The 2026-12-01 graph-only verification used --skip-ninja, so Android
compilation and image packaging were disabled. Its Soong analysis process
was killed after reporting memory stalls; a successful regenerated graph is
not claimed. Separately, the actual product configuration resolved all 787
copy inputs to existing source files, including the five Venus install inputs.
Full-image build and cold-boot verification remain necessary.


A subsequent read-only check on the phone found that an early Venus probe
failed with ENOENT before firmware was mounted, leaving the device unbound
and BIMC sync_state pending. A live retry subsequently
hung the phone without an observed BIMC clock-change request. Automatic
reprobe has therefore been removed. modules.blocklist prevents early ueventd
loading, and the boot helper checks firmware before the first explicit load.
It refuses to retry an already loaded but unbound driver. No DDR frequency changes were made for this diagnosis.


### DDR diagnostic kernel and transition tests (2026-12-01)

Only the kernel Image.gz/joan DTB were built with two jobs. The installed
#44-k64 uses internal release 7.3.0+ for existing-module compatibility; the
normal full-build defconfig keeps -k64. Boot header, cmdline and ramdisk were
preserved and partition readback verified. Four invalid test pairs were
rejected; normal mode is 0,0 with the existing 1555-MHz ceiling.

Paired 1804000-kHz active/sleep requests returned to 1555000 successfully,
including after about a minute of RAM writes. For dynamic-downshift isolation,
a temporary DTB disabled Venus and all seven ICC providers synchronized.
With graphics stopped, a further minute at high requests returned to normal
dynamic requests down to 312500 kHz. A 128-MiB pattern copied/hashed 44 times
had no mismatches; RAM working set was 256 MiB, not the entire physical RAM.
Physical clock frequency was not measured, so these results do not certify
DDR at 1804 MHz or justify removing the production limit.

GPU hangs with a NULL-PC Oops occurred with the GUI active, including before
any high request; the GUI dynamic test also failed during its high hold.
Headless results must not be relabeled as GUI stability or a DDR fix. The
standard DTB, CPU limits and mode 0,0 were restored after testing and Android
booted again. See tools/ddr/kernel-results-20261201.json. A full Android image
and the new vendor Codec2 init integration remain unvalidated by this test.
