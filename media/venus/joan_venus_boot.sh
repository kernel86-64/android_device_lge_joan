#!/vendor/bin/sh
# Firmware is mounted by late-fs before this post-fs-data service starts.
# Publish readiness only after the actual encoder node exists, irrespective
# of CAMSS/Venus video numbering. Software codecs stay available on failure.
setprop vendor.joan.venus.ready 0
# Check before loading anything: a failed early probe cannot safely be retried.
for part in mdt b00 b01 b02 b03 b04; do
    if [ ! -r "/vendor/firmware/qcom/msm8998/joan/venus.$part" ]; then
        log -t joan_venus "Missing Venus firmware part $part; leaving hardware codec offline"
        exit 1
    fi
done
venus_device=/sys/bus/platform/devices/cc00000.video-codec
if [ -d /sys/module/venus_core ] && [ ! -L "$venus_device/driver" ]; then
    log -t joan_venus "Venus was already loaded but is unbound; refusing unsafe reprobe"
    exit 1
fi
# ueventd honors modules.blocklist. This explicit modprobe omits -b and loads
# the drivers once, after firmware is ready. Never write drivers_probe here.
if ! /vendor/bin/modprobe -a -d /vendor/lib/modules venus_core venus_dec venus_enc; then
    log -t joan_venus "Venus module loading failed; hardware codec remains offline"
    exit 1
fi
attempt=0
while [ "$attempt" -lt 20 ]; do
    dec_node=""
    enc_node=""
    for entry in /sys/class/video4linux/video*/name; do
        [ -r "$entry" ] || continue
        IFS= read -r name < "$entry"
        node=${entry%/name}
        node=/dev/${node##*/}
        [ -c "$node" ] || continue
        if [ "$name" = "qcom-venus-decoder" ]; then
            dec_node="$node"
        elif [ "$name" = "qcom-venus-encoder" ]; then
            enc_node="$node"
        fi
    done
    if [ -n "$dec_node" ] && [ -n "$enc_node" ]; then
        # ueventd owns later recreations; ensure both initial nodes are usable
        # before the Codec2 store caches its first device enumeration.
        chown system:camera "$dec_node" "$enc_node" || exit 1
        chmod 0660 "$dec_node" "$enc_node" || exit 1
        setprop vendor.joan.venus.ready 1
        log -t joan_venus "Venus ready at $dec_node and $enc_node"
        exit 0
    fi
    attempt=$((attempt + 1))
    sleep 1
done
log -t joan_venus "Timed out waiting for Venus decoder/encoder nodes"
exit 1
