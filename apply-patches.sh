#!/usr/bin/env bash
# Apply the joan patches to the other projects of a LineageOS 24.0 tree.
# Run from the top of the tree after repo sync. Patches already applied
# are skipped, so it is safe to run again after every sync.
#
# A patch directory with a BASE file is a commit series (the kernel): it is
# applied with git am on top of that commit, and TREE holds the tree the
# series must produce. BASE may also be an upstream commit whose tree is
# identical to the one the series was generated from: a fresh repo sync
# checks out the upstream clone, not the private snapshot the series was
# cut on, so matching the tree (not just the commit) is enough.
set -euo pipefail

TOP=${1:-$(pwd)}
PATCHES=$(cd "$(dirname "$0")" && pwd)/patches
status=0

apply_series() {
    local project=$1 dir=$PATCHES/$1 base tree base_tree head_tree
    base=$(<"$dir/BASE")
    tree=$(<"$dir/TREE")
    head_tree=$(git -C "$TOP/$project" rev-parse 'HEAD^{tree}')
    base_tree=$(git -C "$TOP/$project" rev-parse -q --verify "$base^{tree}" || true)

    if [[ $head_tree == "$tree" ]]; then
        echo "applied  $project (series)"
    elif [[ $(git -C "$TOP/$project" rev-parse HEAD) == "$base" ]] \
        || [[ -n $base_tree && $head_tree == "$base_tree" ]]; then
        git -C "$TOP/$project" -c user.name='kernel86-64' \
            -c user.email='87580651+kernel86-64@users.noreply.github.com' \
            am -q --keep-cr "$dir"/*.patch
        if [[ $(git -C "$TOP/$project" rev-parse 'HEAD^{tree}') != "$tree" ]]; then
            echo "FAILED   $project series applied but the result differs"
            status=1
            return
        fi
        echo "APPLY    $project ($(find "$dir" -name '*.patch' | wc -l) patches)"
    else
        echo "FAILED   $project is at neither $base nor its tree; run repo sync first"
        status=1
    fi
}

# Dependent raw patches need a whole-series check: a later patch can replace
# context from an earlier one, so testing each reverse patch alone is unsafe.
apply_worktree_series() {
    local project=$1 dir=$PATCHES/$1 base index patch
    local -a paths=()
    base=$(<"$dir/PATCH_BASE")
    index=$(mktemp)
    rm -f "$index"
    if ! GIT_INDEX_FILE="$index" git -C "$TOP/$project" read-tree "$base"; then
        echo "FAILED   $project base $base is unavailable; repo sync first"
        rm -f "$index"
        status=1
        return
    fi
    for patch in "$dir"/*.patch; do
        if ! GIT_INDEX_FILE="$index" git -C "$TOP/$project" apply --cached "$patch"; then
            echo "FAILED   $project series does not apply to its pinned base"
            rm -f "$index"
            status=1
            return
        fi
    done
    mapfile -d '' -t paths < <(GIT_INDEX_FILE="$index" git -C "$TOP/$project" diff --cached --name-only -z "$base")
    if GIT_INDEX_FILE="$index" git -C "$TOP/$project" diff --quiet -- "${paths[@]}"; then
        echo "applied  $project (worktree series)"
    elif git -C "$TOP/$project" diff --quiet "$base" -- "${paths[@]}"; then
        for patch in "$dir"/*.patch; do
            git -C "$TOP/$project" apply "$patch"
        done
        echo "APPLY    $project (worktree series)"
    else
        echo "FAILED   $project patched files match neither base nor complete series; preserve/reconcile local changes"
        status=1
    fi
    rm -f "$index"
}

while IFS= read -r dir; do
    project=${dir#"$PATCHES"/}
    # The manifest now fetches the complete, pinned joan kernel.
    # Retain the historical ACK series for reference only.
    if [[ $project == kernel/lge/joan-7.3 ]]; then
        expected=$(python3 -c 'import sys,xml.etree.ElementTree as E; print(next(p.get("revision") for p in E.parse(sys.argv[1]).getroot().findall("project") if p.get("path") == "kernel/lge/joan-7.3"))' "$(dirname "$0")/local_manifest.xml")
        if git -C "$TOP/$project" merge-base --is-ancestor "$expected" HEAD; then
            echo "pinned   $project ($expected)"
        else
            echo "FAILED   $project does not contain the pinned kernel; update the local manifest and repo sync"
            status=1
        fi
        continue
    fi
    if [[ ! -d $TOP/$project ]]; then
        echo "MISSING  $project (is this the top of a lineage-24.0 tree?)"
        status=1
    elif [[ -f $dir/PATCH_BASE ]]; then
        apply_worktree_series "$project"
    elif [[ -f $dir/BASE ]]; then
        apply_series "$project"
    else
        for patch in "$dir"/*.patch; do
            rel=${patch#"$PATCHES"/}
            if git -C "$TOP/$project" apply --reverse --check "$patch" 2>/dev/null; then
                echo "applied  $rel"
            elif git -C "$TOP/$project" apply --check "$patch" 2>/dev/null; then
                git -C "$TOP/$project" apply "$patch"
                echo "APPLY    $rel"
            else
                echo "FAILED   $rel (does not apply cleanly)"
                status=1
            fi
        done
    fi
done < <(find "$PATCHES" -name '*.patch' -printf '%h\n' | sort -u)

exit $status
