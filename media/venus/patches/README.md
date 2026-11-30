# V4L2 Codec2 source patches

Apply all four patches, in filename order, to external/v4l2_codec2 at
6685af1c65467d0b550d7b904418f65059bc3cbb before building the optional service:

```sh
for patch in device/lge/joan/media/venus/patches/000*.patch; do
    git -C external/v4l2_codec2 apply "$PWD/$patch" || break
done
```

0001 respects QUERYBUF allocation minima and handles allocation failure.
0002 adds vendor.v4l2_codec2.encoder.fixed_framerate (default false) to
retain the requested nominal rate instead of retuning clocks from adjacent
capture timestamp jitter. Explicit client frame-rate updates still work.
0003 adds DMA_BUF_IOCTL_SYNC around CPU bitstream reads for cached imported
output. Without it, fast clips can contain corrupt H.264 despite no codec error.
0004 adds vendor.v4l2_codec2.encoder.mmap_output (default false): permanent
V4L2 MMAP capture buffers plus small CPU-owned C2 packets avoid whole-buffer
cache maintenance and repeated multi-megabyte allocations.

Both options were enabled only in the RAM diagnostic service during tests.
Keep JOAN_ENABLE_VENUS_CODEC2 opt-in pending production service validation.
The composite debug service is not shipped. Strict full-file decoding is
required in addition to frame counts; see ../README.md for measured results.
