#!/usr/bin/env bash
# Apply to a pristine checkout of the documented joan-android source revision.
set -euo pipefail
patch_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source_dir=${1:?Usage: apply.sh /path/to/libcamera_joan}
expected=1204a73eb436a4e395fca2198e479c411ee71491
if [[ $(git -C "$source_dir" rev-parse HEAD) != "$expected" ]]; then
    echo "Unexpected source revision; see README.md" >&2
    exit 1
fi
if [[ -n $(git -C "$source_dir" status --porcelain) ]]; then
    echo "Source checkout must be clean before applying patches" >&2
    exit 1
fi
# Validate the dependent series in a private index before touching the checkout.
check_index=$(mktemp)
trap 'rm -f -- "$check_index"' EXIT
GIT_INDEX_FILE="$check_index" git -C "$source_dir" read-tree HEAD
for patch in "$patch_dir"/*.patch; do
    GIT_INDEX_FILE="$check_index" git -C "$source_dir" apply --cached "$patch"
done
for patch in "$patch_dir"/*.patch; do
    git -C "$source_dir" apply "$patch"
done
