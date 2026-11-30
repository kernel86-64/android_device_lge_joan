# Spectra180 hardware camera

Tested on 2026-11-30: VFE0 PIX captures real color NV12, and the matching
libcamera bundle drives Android Aperture preview, JPEG capture and 1080p
video recording. The other two cameras keep their RDI/SoftISP path.
See [the source/build notes](../libcamera-patches/README.md) for evidence,
rebuild instructions and current resolution/image-quality limits.

`JOAN_SPECTRA180_TEST` defaults to `color` in BoardConfig. `off` selects
RDI/SoftISP fallback at boot; `mono` is the neutral-chroma hardware diagnostic.
The kernel parameter controls topology and cannot change while bound.
Android property `vendor.joan.camera.hw_isp=1` selects PIX for IMX351 when
available. Changing that property requires restarting the camera provider.

Read-only inspection with an already rooted ADB connection:

```sh
python3 device/lge/joan/camera/spectra180/test_capture.py --output /tmp/joan-isp-inspect
```

Standalone capture, with the matching kernel and V4L2 tools available:

```sh
python3 device/lge/joan/camera/spectra180/test_capture.py --capture --output /tmp/joan-isp-capture
python3 device/lge/joan/camera/spectra180/test_capture.py --capture --test-pattern 2 --output /tmp/joan-isp-bars
```

The helper discovers the sensor-to-PIX route by entity names. It stops both
camera services, saves formats, links, PIX selections and sensor controls,
sets 2328x1744 RAW10 input / NV12 output, and captures four frames
with a 20-second timeout. It validates the exact output size, restores state
and restarts services. Restore failures are errors. Never hardcode video or
subdevice numbers: loading a new driver changes enumeration.

With the current exact-width PIX driver, expected dimensions are 2328x1744,
stride 2336; one frame is 6,110,976 bytes and four are 24,443,904 bytes.
Use negotiated video-format.txt as the authority. Check dmesg for CAMIF,
overflow, violation and SMMU faults as well as inspecting the image itself.
Diagnostic frame files remain under /data/local/tmp. No wipe/flash is done.

The kernel document `docs/joan-spectra180-bringup.md` explains the critical
CORE_CFG composite-update fix, per-WM DMA extents and register provenance.

## Asynchronous byte-buffer recording benchmark

`record_benchmark.cpp` isolates the camera completion callback from encoder
backpressure. The callback only hands the completed request to a bounded
(by the camera buffer pool) worker queue. Camera buffers stay mapped during
the run; the worker copies into MediaCodec and returns each request only
once its source pixels have been consumed. Visible pixels are copied once,
and only codec padding is cleared. The input stride is queried once after
the first input allocation. Output draining/muxing runs in another thread.
This remains a CPU-copy benchmark, not a Surface/zero-copy implementation.

It reports aggregate stage timing (mean, median, p95, maximum), encoder input
timeouts, pending queue depth, physical capture-sequence gaps, completed
frames, MP4 EOS and measured FPS from sensor timestamps. There is no
per-frame logging. Native compilation with warnings treated as errors passes;
device validation completed: the worker improved 720p throughput over the
old synchronous harness, but Camera2 Surface recording is now the primary
performance test. See the dated recording results in ../libcamera-patches/README.md.

Build just this executable against an existing matching camera build/install:

```sh
python3 device/lge/joan/camera/spectra180/build_record_benchmark.py \
  --ndk /path/to/android-ndk-r30 --android /path/to/lineage-24.0 \
  --libcamera-source /path/to/patched/libcamera_joan \
  --libcamera-build /path/to/libcamera-build/build \
  --libcamera-install /path/to/libcamera-build/install/vendor \
  --output /tmp/camera-record-async
```

No Soong, image packaging, flashing or phone access occurs in this build.
Runtime requires the matched libcamera/IPA bundle, sensor/CAMSS modes and an
already-available `c2.v4l2.avc.encoder`; the tool does not set these up.
Stop the camera provider and cameraserver before native camera acquisition,
and restore their previous states afterwards, including after timeout/errors.
Run with system libraries before vendor libraries in LD_LIBRARY_PATH to
avoid loading a vendor subset of libstagefright_foundation for framework media.
Use an external hard timeout; the internal 30-second capture deadline cannot
interrupt a stuck synchronous platform media call.

Invocation: `camera-record-async WIDTH HEIGHT FPS FRAMES OUTPUT.mp4 [BUFFERS]`.
The default pool is four buffers for comparison with the old synchronous
test; a separate eight-buffer run checks whether queue depth is limiting.
Use the non-verbose Codec2 daemon for every comparison. Compare the old
synchronous helper against the new worker with the same modes, buffer count,
bitrate, camera bundle and logging. Test 4K30, QHD60, 1080p120 and 720p240;
inspect packet timestamps and decode the entire result. Do not infer an
improvement until the A/B runs pass on device.

## Camera2 Surface recording with mapping cache (2026-11-30)

Four-second native Camera2 tests used actual encoder input Surfaces, the
patched libcamera bundle and a RAM composite Codec2 service. All four MP4s
fully decoded with ffmpeg -xerror; packet PTS increased strictly and EOS
arrived without codec, camera or mux errors. Results are saved in
recording-results-20261130.json. Measured capture rates were 4K ~31.08,
1080p ~114.65, 2328x1744 ~59.25, and QHD ~59.27 FPS. Track averages include
startup/drain and were ~29.0, ~99.7, ~59.3, ~59.7 FPS respectively. These
short runs do not establish thermal stability or sustained 1080p120.
Android FPS selection was found not to reach libcamera controls; these
runs used the selected sensor mode's default timing, pending that HAL fix.

## Reproduce Camera2 Surface recording

`surface_record_benchmark.cpp` is the native NDK Camera2 test used for the
Surface results above. It opens camera ID 0, requests a fixed AE FPS range,
connects the camera directly to the c2.v4l2.avc.encoder input Surface, and
muxes AVC into MP4 at 24 Mbit/s. It waits for EOS and fsyncs the completed
file before stopping the codec. Expected abort callbacks during shutdown
are ignored. The reported capture rate includes startup transients; inspect
packet intervals separately. This tool neither configures the driver nor
installs/enables a Codec2 service.

```sh
python3 device/lge/joan/camera/spectra180/build_surface_record_benchmark.py \
  --ndk /path/to/android-ndk-r30 --android /path/to/lineage-24.0 \
  --output /tmp/camera-surface-record
```

Run on the already configured diagnostic device with camera services running:
`camera-surface-record WIDTH HEIGHT FPS SECONDS OUTPUT.mp4`. The internal
duration is limited to 20 seconds; use an external hard timeout too, since
platform shutdown can block. Camera ID 0 must be the intended main sensor.
The binary requires existing libbinder_ndk at build time and uses system
media/Camera2 libraries at runtime. No Soong or image build is invoked.

`--pixel-format NM12` tests independent NV12M memory planes; default NV12
retains contiguous capture. The helper validates the accepted fourcc and
plane count, then sums every plane's negotiated sizeimage when checking
file length. NV12M and contiguous NV12 test bars matched all 6,090,048
visible Y/UV bytes of the first frame; row padding is excluded from that
comparison. Four frames of each format completed without restore errors.
NV12M alone does not implement capture into padded Android Surface buffers.

After the NV12M kernel change, the unchanged Android NV12 Surface path
recorded QHD60 at ~59.76 FPS capture with EOS, a fully decoded MP4 and
strictly increasing PTS. See nv12m-results-20261130.json.

## Manual provider diagnostics

`start_debug_provider.sh` runs on a rooted device with an already installed
matching camera bundle/modules. It replaces the existing provider, applies
camera-daemon/top-app task groups and starts cameraserver. Run it explicitly
under nohup with stdout/stderr redirected to a file. The default FPS cap is
30; the operator may export LIBCAMERA_ANDROID_MAX_FPS=60 (or 120/240) separately.
No file installation, persistent property, flash or userdata change is made.

The script ignores SIGPIPE before exec. A manual provider previously died
when a diagnostic consumer closed its Binder dump FD early, causing CameraX
to see zero cameras and Aperture to crash. Capture full dumps to a file;
inspect/truncate the saved file on the host. This is a diagnostic launcher,
not a replacement for the production init service.

## Native QHD ROI image correction

Real-scene inspection found strong row artifacts in the experimental native
2560x1440 sensor ROI at (1048,1026), through both hardware and software ISP.
Sensor test bars alone did not reveal the problem. Changing the ROI to
(1048,1024), preserving its dimensions, removed those regular stripes.
A Camera2 Surface QHD60 run then returned 237 encoded frames/EOS with no
camera/mux errors, ~60.016 FPS capture and a fully decoded MP4. Inspecting
real image content is required alongside frame counts/codec syntax checks.
This native ROI narrows field of view; the planned wide-field alternative
uses 2328x1312 sensor pixels resampled to 2560x1440, not native QHD detail.
Color/black-level calibration and AF remain unfinished.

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
property for a process. Default is off. With the opt-in enabled, the QHD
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

The FPS cap can also come from vendor.joan.camera.max_fps (default 30).
JOAN_CAMERA_VIDEO_FPS in an explicit development build now sets that
property. An explicit LIBCAMERA_ANDROID_MAX_FPS still takes precedence;
the manual launcher leaves it unset when the operator did not supply it.
