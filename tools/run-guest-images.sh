#!/usr/bin/env bash
# tools/run-guest-images.sh — the run copies of an ini's guest disk images
# (`[disk.<name>]`, docs/platform/DESIGN-GUEST-DISK.md).
#
# Usage:  tools/run-guest-images.sh <config.ini> <datadir> [keep]
#
# <datadir> is what the VMM gets as $OSA_POOL (dev-box: <run>.data beside the run
# image; the appliance's Data partition plays this role on real hardware).  Each
# `[disk.x]` becomes <datadir>/X.IMG:
#   image = <master .osad | .img>  → tools/osad.py copy-out (sparse expand / copy)
#   size_mb = N [blank_style]      → tools/make-guest-image.sh
#
# Reset at open, like the boot image and the library overlays (Makefile §KEEP):
# without `keep` every image is made fresh.  With `keep` an existing image is
# reused — unless its source changed (path · mtime · size, recorded in
# <image>.src): the ini now names a different disk, or a fixture was rebuilt in
# place; that one is remade, loudly.
#
# The masters are never written: copy-out makes a private copy.
#
# RUN_GUEST_COW=1 (tools/wnew.sh — Windows: NTFS has no reflink, and a 4 GB copy on an HDD took ~60 s per run):
# no copy.  <X.IMG>.cowbase names the read-only base (the master's expanded image in build/osad-cache — osad.py
# path · or the plain .img itself), the guest's writes go to <X.IMG>.cow.data / .map, and <X.IMG> is only a stand-in
# file (lock · .osaw · the name Setup shows) — src/guest/disk/disk.c §run-cow.  Reset = delete the overlay; `keep`
# keeps it while the source is the same.  A blank size_mb image is still made whole (nothing to share).
# RUN_GUEST_COW_MIN_MB=<n> — only sources of at least n MB go COW; smaller ones stay a plain copy (tools/wbox.sh: the
# scenario disk, which the harness reads back as a file · a copy of 64 MB is a second).
set -euo pipefail
INI=${1:?usage: run-guest-images.sh <ini> <datadir> [keep]}
DIR=${2:?usage: run-guest-images.sh <ini> <datadir> [keep]}
KEEP=${3:-}
cd "$(dirname "$0")/.."

mkdir -p "$DIR"
tools/config.py guest-images "$INI" | while IFS=$'\t' read -r name src size style; do
    out="$DIR/$name"
    # the source's identity includes its mtime+size: a fixture is rebuilt in place
    want="$src $size $style"
    [ "$src" != "-" ] && want="$want $(stat -L -c %Y:%s "$src")"
    cow=${RUN_GUEST_COW:-0}
    [ "$cow" = 1 ] && [ "$src" != "-" ] && [ "$(stat -L -c %s "$src")" -lt $(( ${RUN_GUEST_COW_MIN_MB:-0} << 20 )) ] && cow=0
    [ "$cow" = 1 ] && [ "$src" != "-" ] && want="$want cow"   # a stand-in + overlay is not a copy
    if [ -n "$KEEP" ] && [ -f "$out" ]; then
        # keep = the same source · copy or COW is not part of «the same» (a kept disk stays as it was made — remaking a copy
        #   as a COW stand-in would throw the machine's disk state away)
        if [ "$(sed 's/ cow$//' "$out.src" 2>/dev/null)" = "${want% cow}" ]; then
            echo "  [guest-img] $out kept (KEEP)" >&2
            continue
        fi
        echo "  [guest-img] ★$out: the ini now names a different disk ($want) — remade" >&2
    fi
    # .osaw = the image's write history (§pool-gen) — a remade copy starts a new one.
    # The image itself stays when a copy follows: copy-out writes only what the run changed (osad.py refresh · §disk-wear).
    { [ "$src" != "-" ] && [ "$cow" != 1 ]; } || rm -f "$out"
    rm -f "$out.src" "$out.osaw" "$out.cowbase" "$out.cowmaster" "$out.cow.data" "$out.cow.map"
    if [ "$src" != "-" ] && [ "$cow" = 1 ]; then
        # A small delta (a repro master — make-repro.sh: a few MB over its parent) is not expanded into a 4 GB cache
        # copy of its own: the base is its parent's, and its chunks pre-fill the overlay (osad.py cow-from-delta).
        # .cowmaster = the master whose content the base is (make-repro.sh makes the next delta against it).
        master=$src
        par=$(tools/osad.py parent "$src" 2>/dev/null || true)
        if [ -n "$par" ] && [ "$(stat -L -c %s "$src")" -lt $((256 << 20)) ]; then master=$par; fi
        base=$(tools/osad.py path "$master")                    # expands into the cache once (then reused)
        command -v cygpath >/dev/null && base=$(cygpath -m "$base")
        [ "$master" = "$src" ] || tools/osad.py cow-from-delta "$src" "$out.cow" >&2
        echo "$base" > "$out.cowbase"
        echo "$master" > "$out.cowmaster"
        echo "OS Adapter run stand-in: this disk = $base + the overlay $(basename "$out").cow.data/.map (run-guest-images.sh RUN_GUEST_COW)" > "$out"
        echo "  [guest-img] $out = $base + overlay (RUN_GUEST_COW)" >&2
    elif [ "$src" != "-" ]; then
        tools/osad.py copy-out "$src" "$out" >&2
        # The copy is the run's own disk: a read-only master (chmod a-w — a frozen bench master) must not hand its
        # mode to it, or the VMM opens the disk read-only and every guest write fails after the guest saw it done.
        chmod u+w "$out"
        echo "  [guest-img] $out ← $src" >&2
    else
        args=(--size-mb "$size")
        [ "$style" = "raw" ] && args+=(--raw)
        tools/make-guest-image.sh "${args[@]}" "$out" >&2
    fi
    printf '%s\n' "$want" > "$out.src"
done
