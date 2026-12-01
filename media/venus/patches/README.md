# V4L2 Codec2 source patches

The canonical series is in `device/lge/joan/patches/external/v4l2_codec2`.
Run the normal patch entry point from the Android tree after each repo sync:

```sh
device/lge/joan/apply-patches.sh
```

It applies the series to external/v4l2_codec2 at the pinned base
6685af1c65467d0b550d7b904418f65059bc3cbb and skips already applied patches.
No separate Codec2 repository or manual patch loop is required.

0001 respects QUERYBUF allocation minima and handles allocation failure.
0002 adds vendor.v4l2_codec2.encoder.fixed_framerate (default false) to
retain the requested nominal rate instead of retuning clocks from adjacent
capture timestamp jitter. Explicit client frame-rate updates still work.
0003 adds DMA_BUF_IOCTL_SYNC around CPU bitstream reads for cached imported
output. Without it, fast clips can contain corrupt H.264 despite no codec error.
0004 adds vendor.v4l2_codec2.encoder.mmap_output (default false): permanent
V4L2 MMAP capture buffers plus small CPU-owned C2 packets avoid whole-buffer
cache maintenance and repeated multi-megabyte allocations.

The default Venus product sets both options to the values used in the RAM
service. JOAN_ENABLE_VENUS_CODEC2=false disables the integration explicitly.
The temporary composite debug service is not shipped; normal AOSP software
codecs remain available alongside the vendor hardware service. Strict full-file
decoding is required in addition to frame counts; see ../README.md for results.


0005 declares the V2 AIDL service actually linked by Android 17 and probes
all existing video nodes, so CAMSS cold-boot numbering cannot hide Venus
above video9. PATCH_BASE makes apply-patches.sh compare the complete dependent
series instead of rejecting an earlier patch whose context a later one changed.
