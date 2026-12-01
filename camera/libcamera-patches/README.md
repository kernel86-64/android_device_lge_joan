# joan libcamera source and rebuild

The matching prebuilt bundle was rebuilt and tested on 2026-11-30. The main
IMX351 uses Spectra180 / VFE48 PIX to produce NV12; the other two cameras
retain RDI/SoftISP. CPU work on the main path is NV12 crop/scale, RGB output
conversion when requested, sparse 3A statistics and JPEG encoding. Direct NV12
output is supported; optional Venus integration remains under validation.
Bayer demosaic and white balance run in the hardware ISP.

Source: https://codeberg.org/scada/libcamera_joan.git, branch `joan-android`,
base `1204a73eb436a4e395fca2198e479c411ee71491`.

Clone that revision, then run `apply.sh /path/to/libcamera_joan`. It checks
the entire dependent series in a private index before changing the checkout.
Do not apply this series to AOSP's different `external/libcamera`.

- `0001`: refresh sensor geometry/pixel rate/line length on every configure,
  including the corresponding IPA IPC schema change.
- `0002`: validate additional Android video resolutions and actual 24/30/60
  FPS ranges. Default FPS cap remains 30; `LIBCAMERA_ANDROID_MAX_FPS=60` (also accepts 120 or 240) is
  an environment override at HAL startup. Patch 0011 also supports
  `vendor.joan.camera.max_fps` for the normal init provider. It does not
  make unsupported sensor or encoder modes work.
- `0003`: select the IMX351 PIX route with `vendor.joan.camera.hw_isp=1`
  (or `LIBCAMERA_JOAN_ISP=1`); process hardware NV12 without CPU demosaic,
  preserve per-frame IPA/request metadata and sensor AE, and apply IPA AWB
  through the PIX RED_BALANCE/BLUE_BALANCE Q7 controls. Undo applied gains
  in the sampled AWB statistics to avoid feedback resetting gains to unity.
  Both contiguous and libcamera's logically split Y/UV mappings are handled.
  A missing PIX entity falls back to the existing RDI path.

- `0004`: full sensor-size PIX compose/crop, system-heap CPU output buffers,
  direct NV12 with QCOM stride alignment, correct primary gralloc FD selection
  and VBLANK controls for requested frame durations. Snapshot sensor controls
  at capture, using direct readback without frame-start events, so requests
  with skipped sensor frames cannot read an uninitialized delayed-control slot.

## Rebuild only the native camera bundle

Install Meson, Ninja, CMake, pkg-config, make and Python Jinja2/PyYAML/PLY.
Put the Python environment's `bin` first in PATH: Meson invokes `python3`
for generators. Use Android NDK r30, revision 30.0.16248370, Linux x86_64:
https://developer.android.com/ndk/downloads/

Download libexif 0.6.25 from its release:
https://github.com/libexif/libexif/releases/tag/v0.6.25
The script verifies SHA-256
`62f74cf3bf673a6e24d2de68f6741643718541f83aca5947e76e3978c25dce83`.
It builds static PIC JPEG/NEON and libyuv from the local AOSP sources,
libexif from that archive, then the matched libcamera components. It does
not invoke Soong, package Android images or access the phone.

```sh
python3 device/lge/joan/camera/libcamera-patches/rebuild.py \
  --source /path/to/patched/libcamera_joan \
  --android /path/to/lineage-24.0 \
  --ndk /path/to/android-ndk-r30 \
  --exif-tar /path/to/libexif-0.6.25.tar.xz \
  --build /path/to/camera-build \
  --output /path/to/new-camera-bundle --jobs 4
```

Inspect the resulting six files and SHA256SUMS before replacing the
corresponding files under `prebuilts/libcamera`. Keep its sensor YAMLs and
configuration.yaml. A normal Android build uses those prebuilts directly;
it does not need the native rebuild script or NDK. Exact source revisions
for the checked-in binaries are in `prebuilts/libcamera/BUILD.json`.

Always replace libcamera.so, libcamera-base.so, the Android HAL,
ipa_softisp.so plus its signature and softisp_ipa_proxy together. Meson
**install** is required: copying uninstalled build libraries preserves a
RUNPATH marker that makes IPA resource lookup incorrectly use build paths.
The install step strips the binaries and signs the installed IPA afterwards.

## Device evidence and limits

Standalone test-module color capture: four complete 2320x1744 NV12 frames,
24,276,480 bytes. Matching libcamera path: 60 successful 1280x720 RGB frames
at about 30 sensor FPS, with request metadata. Android Aperture: live main
camera preview, saved JPEGs and a playable 1920x1080 H.264/AAC MP4. One
7.69-second recording contained 198 video frames (about 25.8 FPS average);
this is not a validated sustained 1080p30 encoder throughput claim.

The PIX input now accepts full 4656x3492. Short 60-frame native NV12
capture tests passed at 3840x2160 ~30.18 FPS, 2560x1440 ~60.01 FPS,
1920x1080 ~120.63 FPS and 1280x720 ~240.11 FPS. QHD60 and 720p240
use optional narrower native sensor crops (`imx351.qhd60=1`, `imx351.hd240=1`,
with `imx351.video_fps=240`). These are not yet advertised Android high-speed
recording modes. Requested 1080p24/30/60 frame intervals were also tested.

Gamma is still linear and full black-level/CCM/lens-shading/stock tuning are
unfinished. Sensor AE and hardware AWB are present; image quality and AF
still need further validation. PIX/RDI cannot stream together on VFE0.

The phone test used a replacement CAMSS module against installed #43 and
RAM-only userspace overlays. The next image builds the same kernel changes
normally, selects color PIX by default and includes this prebuilt bundle.
`JOAN_SPECTRA180_TEST=off` disables PIX at boot for RDI/SoftISP fallback.
No userdata or credential data was changed.

## Experimental sensor mode build flags

Normal builds retain the sensor's default modes. For the tested high-FPS
sensor set, export `JOAN_CAMERA_VIDEO_FPS=240`, `JOAN_CAMERA_QHD60=true`
and `JOAN_CAMERA_HD240=true` before the normal Android build. QHD60 and
720p240 use narrower crops. `JOAN_CAMERA_FULL_FOV60=true` additionally
selects experimental full-field 2328x1744/60; exact-width capture now passes on device; measured delivery is about
51-53 FPS with 60-FPS sensor timing.
These flags do not enable Android constrained high-speed sessions or the
optional Venus service automatically. The current Android FPS cap is still
30, with `LIBCAMERA_ANDROID_MAX_FPS=60` (also accepts 120 or 240) as an explicit HAL startup opt-in.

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

0005 splits opt-in NV12 profiling into input/output mapping and output
DMA sync start. A six-second Camera2 Surface run returned 1094 encoded frames
with EOS and a strictly decoded MP4 (~179 FPS capture). Average output map
was ~311 us, output sync start ~6 us, and combined output processing ~2122 us.
Mapping/copying remains significant; the benchmark does not establish 240 FPS.
Profiling is disabled unless LIBCAMERA_JOAN_PROFILE is set in the HAL environment.

0006 keys cached mappings by every plane's DMA-buf device/inode and
offset/length instead of temporary FrameBuffer wrapper addresses. SharedFDs
retain underlying buffers; separate input/output caches are bounded to 32
entries and cleared on stop/configure. A six-second 720p Surface test reduced
mean output mapping from ~311 to ~23 us, and combined output processing
from ~2122 to ~1067 us. Overall capture remained ~175 FPS versus ~179 in
the preceding run; no recording FPS improvement is claimed. The MP4 decoded
without H.264 errors and packet PTS were strictly increasing.

0007 translates Android AE_TARGET_FPS_RANGE into libcamera
FrameDurationLimits (microseconds, reversed FPS endpoints). Previously the
HAL only echoed the requested rate in result metadata, leaving sensor
timing at its default. Invalid ranges are rejected; unsupported controls
are skipped. Native Camera2 Surface recordings at 1080p24/30/60 and 4K30
passed full decoding and monotonic packet PTS checks. Median packet rates
in the middle half were 24.00, 30.00, 60.00 and 29.99 FPS respectively;
whole-clip averages include startup/drain. Results are saved under
../spectra180/fps-control-results-20261130.json.

0008 caches NV12 gralloc plane descriptions in CameraDevice using all
handle FD device/inode identities plus pixel format/modifier and dimensions.
This avoids repeated legacy gralloc layout lock/unlock for cloned handles.
Cached planes retain image SharedFDs; the cache is bounded to 16 allocations
and cleared on configure/close. Other formats keep their previous path.
720p recording completed at ~171 FPS (no overall speedup demonstrated).
Subsequent 4K30 and 2328x1744/60 recordings across reconfiguration both
completed with EOS, fully decoded MP4s and strictly increasing packet PTS.
The speculative Codec2 coherent_input shortcut did not provide a repeatable
gain and was reverted; it is not part of this source series.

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
property for a process. Standalone libcamera defaults to off; normal joan
builds now enable the property through camera/joan-camera-defaults.mk.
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

0010 gives IMX351 AGC the absolute exposure range permitted by VBLANK,
instead of retaining the default fast mode's shutter ceiling after requesting
a slower frame rate. The direct-control path applies VBLANK changes first
and clamps exposure to that frame's VTS minus the sensor margin. This is
limited to the hardware ISP path; the other sensors keep their existing limits.

On wide QHD60, sensor exposure reached 2762 lines instead of the previous
1364, with VBLANK 1470 (2782 total rows, 20-row margin). A six-second Surface
recording completed 357 encoded frames/EOS at ~59.018 FPS capture and fully
decoded. Additional 1080p30 and 720p240 requests completed with monotonic PTS
and full decoding; 720p capture remained ~196 FPS, not stable 240 FPS.
This validates shutter range and frame timing; scene movement/occlusion
prevented a controlled visual brightness comparison. It does not complete
gamma, black-level/CCM calibration or guarantee correct color.

0011 reads vendor.joan.camera.max_fps when LIBCAMERA_ANDROID_MAX_FPS is
unset. Default stays 30; accepted development caps are 60/120/240. The
explicit JOAN_CAMERA_VIDEO_FPS build opt-in sets this property, so the normal
init provider does not require the manual launcher's environment for HFR
metadata. The diagnostic launcher preserves an unset environment override.
On-device verification used property 240 with only LIBCAMERA_JOAN_PROFILE
in the provider environment; camera metadata exposed fixed 60/120/240
ranges subject to actual per-resolution frame durations. This does not
add constrained high-speed sessions or guarantee sustained requested rates.


## Photo AE and full-resolution JPEG follow-up (2026-12-01)

- `0012`: default photo preview to fixed 30 FPS while retaining the advertised
  explicit HFR ranges; emit newly calculated automatic exposure/gain with the
  matching next-frame VBLANK; sample exposure/gain/VBLANK for result metadata.
  Without frame-start events these are capture-completion readbacks, not a
  guarantee of the exact register latch instant.
- `0013`: obtain internal NV12 JPEG sources from libcamera's system-heap pool,
  expose logical Y/UV views, and preserve the configured stride in JPEG and
  thumbnail processing. Advertise even thumbnail dimensions; reject invalid
  thumbnail geometry without aborting the provider. Legacy gralloc allocation
  failures return errors instead of aborting the camera service.

Three 4656x3492 JPEGs decoded fully, including a capture after PHOTO -> VIDEO
-> PHOTO. The provider survived all captures. A short QHD60 single-Surface
recording also completed with EOS and decoded fully (~50.85 FPS capture).
Before patch 0014, photo preview was about 15.5-15.7 FPS: a measured full-resolution
NV12 processing interval was about 63 ms. Gamma/color calibration, residual
flicker, AF and preview throughput remain unfinished. See
`camera/spectra180/photo-results-20261201.json` in the device tree.


## MMAP input synchronization follow-up (0014, 2026-12-01)

The Simple pipeline explicitly marks only its internally allocated V4L2 MMAP
capture pool as already synchronized for CPU access. In this kernel,
vb2_dma_sg_finish() synchronizes before DQBUF and vb2_dma_sg_prepare()
synchronizes for the device at QBUF. Nv12Processor reads the buffer before
inputBufferReady requeues it, so repeating the same operations through the
exported DMA-buf FD added about 37 ms per full-resolution frame. Imported
RAW/client inputs and unmarked inputs retain explicit DMA-buf sync; output
write synchronization is unchanged. No kernel cache maintenance is disabled.
LIBCAMERA_JOAN_FORCE_INPUT_SYNC=1 forces the explicit input path for diagnosis.

Full-resolution photo preview measured 30.01 FPS over 153 frames/5.099 seconds.
A further 4656x3492 JPEG decoded fully. A live scene -> sensor color bars ->
scene check confirmed fresh input frames; the test pattern was restored to
zero. Aperture QHD60 recording averaged 43.15 FPS, with increasing packet PTS
and full strict decoding, still below sustained 60 FPS. See
../spectra180/photo-sync-results-20261201.json. Color/gamma and AF remain
unfinished; these checks do not establish stock-quality image tuning.

## Multithreaded NV12 scaling follow-up (0015, 2026-12-01)

`0015` parallelizes `libyuv::NV12Scale` in `Nv12Processor` across up to 4
threads (3 persistent worker threads + caller thread, lazily started and joined
on `stop()`/`~Nv12Processor()`) by splitting frames (`>= 640x480`) into equal
even-aligned horizontal bands with identical vertical scale ratios and whole UV
rows (zero seams, keeping `kFilterBilinear`):
- Wide QHD (`2328x1308 -> 2560x1440`, plus `1080p`/`720p` preview): 3 bands
  (`436 -> 480/360/240` Y rows, `218 -> 240/180/120` UV rows).
- Native `4K`, `1440p`, `1080p`, `720p`, `2328x1744`: 4 bands.
- Also skips allocating the unused intermediate `state.scaled` buffer for
  direct `formats::NV12` outputs.

Rebuilt into `prebuilts/libcamera` with `rebuild.py`; on-device Aperture
wide-QHD60 FPS re-measurement is pending once the test handset is charged.
