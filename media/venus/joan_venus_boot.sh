#!/vendor/bin/sh
# Firmware is mounted by late-fs before this post-fs-data service starts.
# Publish readiness only after the actual encoder node exists, irrespective
# of CAMSS/Venus video numbering. Software codecs stay available on failure.
setprop vendor.joan.venus.ready 0
if ! /vendor/bin/modprobe -a -d /vendor/lib/modules venus_core venus_dec venus_enc; then
    log -t joan_venus "Venus module loading failed; hardware codec remains offline"
    exit 1
fi
attempt=0
while [ "$attempt" -lt 20 ]; do
    for entry in /sys/class/video4linux/video*/name; do
        [ -r "$entry" ] || continue
        IFS= read -r name < "$entry"
        [ "$name" = "qcom-venus-encoder" ] || continue
        node=${entry%/name}
        node=/dev/${node##*/}
        [ -c "$node" ] || continue
        # ueventd owns later recreations; ensure this initial node is usable
        # before the Codec2 store caches its first device enumeration.
        chown system:camera "$node" || exit 1
        chmod 0660 "$node" || exit 1
        setprop vendor.joan.venus.ready 1
        log -t joan_venus "Venus ready at $node"
        exit 0
    done
    attempt=$((attempt + 1))
    sleep 1
done
log -t joan_venus "Timed out waiting for the Venus encoder node"
exit 1
