# Experimental Venus / V4L2 Codec2

This integration is disabled by default. Selecting the product variable
`JOAN_ENABLE_VENUS_CODEC2=true` includes `venus.mk` in the normal build graph.
It selects the existing `external/v4l2_codec2` AIDL service and vendor
`libc2plugin_store`, plus an initial AVC-only codec list. This has not been
built or installed. XML, init, merged VINTF and executable file-context checks
passed; those checks do not validate C++ compilation or buffer interoperability.

The kernel needs the MSM8998 Venus port in `kernel/lge/joan-7.3`; its old
probe reset the test phone. Automatic Venus module loading is removed from
BoardConfig/init. On a future build with the kernel changes, first capture
logs and explicitly request the driver:

```
adb shell setprop vendor.joan.venus.enable 1
```

Wait for the modprobe to finish and inspect `/sys/class/video4linux/*/name`
for the Venus encoder and decoder, not just the existing CAMSS capture nodes.
Only after a successful probe, on a build including the optional service:

```
adb shell setprop vendor.joan.venus.codec2 1
```

The service override is disabled at boot and adds the camera group because
the device's V4L2 nodes are system:camera 0660. Its VINTF fragment comes only
from the package; do not merge another copy into the main manifest. Existing
software codecs remain available, but hardware codec selection and fallback
still need runtime testing. Both manual triggers are volatile.

Initial advertised limits are AVC up to 1920x1088/30, one encoder and one
decoder instance, with no measured performance-point or secure-codec claims.
These are conservative test limits, not a statement that hardware validation
has passed. Native portrait screen recordings above the advertised dimensions
should continue to use an appropriate software codec.

The pool mask follows v4l2_codec2's BLOB-backed configuration. The existing
framework AIDL input-surface setting is retained. Legacy Adreno gralloc buffer
layouts, stride/alignment and dma-buf imports need particular attention:
changing a codec XML file alone does not establish compatibility.

Start with short 720p AVC files and encode sessions, then test EOS, seeks,
camera recordings and repeated open/close. Kernel source notes are in
`kernel/lge/joan-7.3/docs/joan-venus-bringup.md`.
