# Venus / V4L2 Codec2 on joan

Enabled by default through `camera/joan-camera-defaults.mk`. The normal build
installs the upstream vendor AIDL service, allocator plugin, AVC capabilities,
recording profiles and both seccomp policies. Run `apply-patches.sh` after each
repo sync; it applies the complete pinned Codec2 series automatically.
No extra repository, per-build flags, root debug service or RAM overlays are
required by this configuration. `JOAN_ENABLE_VENUS_CODEC2=false` is the opt-out.

At post-fs-data, `joan_venus_boot` loads venus_core/venus_dec/venus_enc after
firmware is mounted. The installed modules.blocklist prevents ueventd from loading Venus early.
The helper checks all firmware parts before explicit modprobe (without -b).
An already loaded but unbound Venus driver is left offline: a live retry
hung the phone during investigation, so drivers_probe is never written.
It waits up to 20 seconds for the named encoder node,
then publishes `vendor.joan.venus.ready=1` to start the vendor service. Failure
leaves hardware encoding offline while AOSP software codecs remain available.
The service registers AIDL V2 IComponentStore/default; AOSP's software instance
is retained. Only hardware AVC encoding is enabled; hardware decoding has not
been validated. The Codec2 scanner now checks all existing /dev/video nodes
rather than silently missing codec nodes above video9. The added seccomp
policy permits the V4L2/libchrome event loop without disabling minijail.

Source checks cover the whole patch series on a clean checkout and on repeat
invocations, preservation of unrelated local edits, C++ syntax, init rc syntax
and a successful vendor VINTF merge. These are configuration/source checks;
a fresh full-image build and cold boot of this service integration have not
yet been run. The recording measurements below came from the earlier RAM
service and must not be presented as validation of the new init service.

## Earlier driver and recording measurements

The MSM8998 Venus driver now probes with the 7.3 source port. Android
MediaCodec testing exposed a static-session DMABUF registration ordering
bug: the capture queue must import every buffer before LOAD_RESOURCES.
The kernel fix waits for the complete imported capture pool. Codec2 also
uses QUERYBUF's minimum plane allocation size, and handles allocation
failure without dereferencing a null block.

`debug.c2.use_dmabufheaps=1` selects the system heap. The legacy ION shim
routes masks containing BIT(27), including Codec2's default all-heaps mask,
to the 32-MB QSEECOM CMA pool; four 8-MB 4K bitstream allocations exhaust it.
This switch leaves TrustZone allocations unchanged. AIDL transport and
H.264 encoder support are enabled explicitly by venus.mk.

On 2026-11-30 a native test daemon registered through an existing framework
AIDL instance in RAM; this debug harness is not shipped. Android MediaCodec
encoded all 60 synthetic input frames and delivered EOS at 3840x2160/30,
2560x1440/60, 1920x1080/120 and 1280x720/240. These short tests establish
buffer interoperability, not sustained real-time throughput. AVC encoder
XML bounds cover these test requests; no performance points are declared.
Decoder limits remain initial and unvalidated.

A camera-to-MediaCodec byte-buffer test produced a fully decodable 4K MP4:
150/150 frames, no codec/mux errors, seven dropped capture requests, 7.29 s
(about 20.6 FPS). QHD completed 180 frames at ~39.4 FPS, 1080p completed
240 at ~76.2 FPS, and 720p completed 480 at ~102.7 FPS. The high-FPS IPA
control-history crash was fixed; all four camera clips finished with EOS. That harness uses CPU copies and does not establish stable 4K30. Proper vendor service packaging and Aperture integration remain to be validated;
the native Camera2 Surface diagnostic works (see the follow-up below). Keep this opt-in.

Normal builds now load the driver and start the service automatically.
The manual `vendor.joan.venus.enable=1` trigger remains available for diagnosis.
`vendor.joan.venus.ready` is a volatile readiness result, not a persistent
switch to set before probing. Discover encoder/decoder nodes through
`/sys/class/video4linux/*/name`; node numbers can change. The service's
VINTF fragment comes from its package: do not add a second main-manifest
entry. Do not restart servicemanager/vold to refresh a manifest on a live
FBE device. Kernel notes: `docs/joan-venus-bringup.md` in the 7.3 tree.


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
panic/pstore identifying their cause. The temporary composite service is not
shipped. The normal vendor service is now configured as described above;
cold-boot validation is still pending.

## Aperture resolution profiles

With JOAN_ENABLE_VENUS_CODEC2 enabled, media_profiles_V1_0.xml supplies AVC
recording profiles for camera 0: 480p/720p/1080p30, QHD60 and UHD30. Other
cameras retain up to 1080p30 profiles; this is configuration, not a new
throughput certification for the RDI/SoftISP sensors. No constrained high-speed
profiles are declared. AAC stays mono/44.1 kHz/96 kbit/s. AOSP's native
MediaProfiles parser successfully read all entries on device. NDK codec
capability queries confirmed that Venus advertises QHD60/UHD30 while the
software AVC encoder cannot encode these dimensions.

Aperture uses CameraX EncoderProfiles in addition to camera stream metadata.
Having a resolution in HAL metadata alone does not ensure a quality menu item.
The profiles were previously absent, and CameraX listed only FHD/HD/SD.
The Aperture source overlay enables QHD60 and removes 120 FPS for QHD and
60/120 FPS for UHD. It takes effect in the next normal Android build.

For the RAM test, Android's preloaded CamcorderProfile cached the old profiles
in Zygote. A controlled framework-only restart reloads the XML while retaining
test modules/RAM mounts; ordinary full kernel reboot would discard the RAM
files. Never restart servicemanager/vold to refresh this configuration.

After the controlled framework restart, actual Aperture/CameraX logs listed
UHD (3840x2160) and QHD (2560x1440), alongside FHD/HD/SD. This validates
profile visibility; multi-stream recording through the app still needs its
own throughput validation. The FPS-pruning resource overlay is source-only
until the next normal image build; use UHD30 and QHD60 in the RAM test.

The default Venus package carries the tested encoder settings:
fixed_framerate=1 and mmap_output=1, alongside system DMA heaps and AIDL
transport. This preserves the RAM tests' clock policy and coherent MMAP
bitstream path. The normal patch entry point applies the source series before building.
The vendor service is enabled by default; cold-boot validation remains pending.
