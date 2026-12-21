#!/usr/bin/env bash
# Build both VANILLA and GMS (inline MindTheGapps) LineageOS 24.0 zips for joan.
# Dynamic partitions use read-only EROFS, so GApps must be built inline.
#
# Usage:
#   device/lge/joan/build-dual.sh                # build VANILLA + GMS
#   device/lge/joan/build-dual.sh --vanilla-only # build VANILLA only
#   device/lge/joan/build-dual.sh --gms-only     # build GMS only

set -euo pipefail

TOP="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
LUNCH_TARGET="${LUNCH_TARGET:-lineage_joan-cp2a-userdebug}"
JOBS="${JOBS:-10}"
GOMEMLIMIT_VAL="${GOMEMLIMIT:-16GiB}"
IO_READ_MAX="${IO_READ_MAX:-350M}"
IO_WRITE_MAX="${IO_WRITE_MAX:-120M}"
LOG_DIR="${LOG_DIR:-/tmp/joan-dual-build}"
STAGE_DIR="$LOG_DIR/stage"

if [[ -z "${IO_DEV:-}" ]]; then
    _src="$(findmnt -no SOURCE --target "$TOP" | sed 's/\[.*\]//')"
    _pk="$(lsblk -no PKNAME "$_src" 2>/dev/null | head -n 1 || true)"
    IO_DEV="${_pk:+/dev/$_pk}"
    IO_DEV="${IO_DEV:-$_src}"
fi

BUILD_VANILLA=1
BUILD_GMS=1
for arg in "$@"; do
    case "$arg" in
        --vanilla-only) BUILD_GMS=0 ;;
        --gms-only) BUILD_VANILLA=0 ;;
        -h|--help)
            sed -n '2,9p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

if [[ "$BUILD_GMS" -eq 1 && ! -f "$TOP/vendor/gapps/arm64/arm64-vendor.mk" ]]; then
    echo "ERROR: $TOP/vendor/gapps/arm64/arm64-vendor.mk not found." >&2
    echo "Clone MindTheGapps first:" >&2
    echo "  git clone --depth 1 -b cinnamonbun https://gitlab.com/MindTheGapps/vendor_gapps.git $TOP/vendor/gapps" >&2
    exit 1
fi

mkdir -p "$LOG_DIR" "$STAGE_DIR"
rm -f "$STAGE_DIR"/lineage-*-joan.zip "$STAGE_DIR"/lineage-*-joan.zip.sha256sum

run_variant() {
    local variant="$1"   # VANILLA or GMS
    local with_gms="$2"  # false or true
    local log_file="$LOG_DIR/build-${variant}.log"
    : > "$log_file"

    echo "=== Building joan ($variant, WITH_GMS=$with_gms, -j$JOBS, IO $IO_DEV R=$IO_READ_MAX W=$IO_WRITE_MAX) ==="
    echo "Log: $log_file"

    local -a io_args=()
    if [[ -n "$IO_DEV" && -b "$IO_DEV" ]]; then
        io_args=(-p IOAccounting=yes)
        [[ -n "$IO_READ_MAX" ]] && io_args+=(-p "IOReadBandwidthMax=$IO_DEV $IO_READ_MAX")
        [[ -n "$IO_WRITE_MAX" ]] && io_args+=(-p "IOWriteBandwidthMax=$IO_DEV $IO_WRITE_MAX")
    fi

    systemd-run --user --scope --unit="joan-${variant,,}-$(date +%s)" \
        -p MemoryHigh=25G -p MemoryMax=27G -p MemorySwapMax=18G \
        "${io_args[@]}" \
        -- nice -n10 ionice -c3 bash -lc "
set -euo pipefail
cd '$TOP'
export GOMEMLIMIT='$GOMEMLIMIT_VAL'
export USE_CCACHE=1
export CCACHE_EXEC=/home/kernel64/.local/bin/ccache
export CCACHE_DIR=/home/kernel64/.ccache
export DISABLE_AUTO_INSTALLCLEAN=true
export SOONG_INCREMENTAL_ANALYSIS=false
export WITH_GMS='$with_gms'
source build/envsetup.sh
lunch '$LUNCH_TARGET'
export USE_CCACHE=1
export CC_WRAPPER=/home/kernel64/.local/bin/ccache
if [[ '${SKIP_FIRST_INSTALLCLEAN:-0}' != '1' || '$variant' != 'VANILLA' ]]; then
    m installclean -j'$JOBS'
fi
m bacon -j'$JOBS'
" 2>&1 | tee "$log_file"

    local out_dir="$TOP/out/target/product/joan"
    local zip_path
    zip_path="$(ls -1t "$out_dir"/lineage-*-UNOFFICIAL-"$variant"-joan.zip | head -n 1)"
    if [[ -z "$zip_path" || ! -f "$zip_path" ]]; then
        echo "ERROR: Expected $variant zip not found in $out_dir" >&2
        exit 1
    fi

    cp -f "$zip_path" "$STAGE_DIR/"
    if [[ -f "${zip_path}.sha256sum" ]]; then
        cp -f "${zip_path}.sha256sum" "$STAGE_DIR/"
    fi
}

if [[ "$BUILD_VANILLA" -eq 1 ]]; then
    run_variant VANILLA false
fi

if [[ "$BUILD_GMS" -eq 1 ]]; then
    run_variant GMS true
fi

OUT_DIR="$TOP/out/target/product/joan"
cp -f "$STAGE_DIR"/lineage-*-joan.zip "$OUT_DIR/"
cp -f "$STAGE_DIR"/lineage-*-joan.zip.sha256sum "$OUT_DIR/" 2>/dev/null || true

echo ""
echo "=== Dual build complete ==="
ls -lh "$OUT_DIR"/lineage-*-UNOFFICIAL-*-joan.zip "$OUT_DIR"/lineage-*-UNOFFICIAL-*-joan.zip.sha256sum 2>/dev/null
