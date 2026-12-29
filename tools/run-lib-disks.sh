#!/usr/bin/env bash
# tools/run-lib-disks.sh — the KVM_HOST_DISKS list for one run, with every
# guest-attached library disk (kind = guest: doskit · winkit) given a per-ini
# copy-on-write OVERLAY (`:cow=<libdir>/<name>.cow` — it was a full RUN COPY until
# 2026-10-29, see §lib-cow below),
# and the overlay dir of the picker-only ones (kind = media) reset.
#
# Usage:  tools/run-lib-disks.sh [--folders] <ini> <libdir> [keep]
#   --folders leaves the picker-only disks (kind = media) out: the run attaches their source folders instead
#   (OSA_FOLDER_VOLUMES = the lines of `tools/config.py folder-volumes <ini>` joined with «;») — prun · make new · Windows.
#   prints the same comma list as `tools/config.py kvm-host-disks <ini>`, except
#   that each kind = guest library disk points at <libdir>/<basename> instead.
#   kind = media disks (osmedia, w9xmedia, media, …) stay where they are — the guest
#   never writes them: the VMM opens them read-only and puts guest writes into an
#   image inserted from one into <libdir>/overlay (DESIGN-MEDIA-LIBRARY.md §붙이는 규칙).
#
# Why (2026-10-23): those images are build OUTPUTS, rebuilt only when their
# source tree's content stamp moves — and the guest attaches them read-write.
# So whatever a run wrote (DUKE3D.CFG from SETUP, a game save, a floppy an
# installer wrote to) stayed in the shared image and leaked into the next run
# of ANY ini that attaches it: Cirrus's state showed up under Trio64, Trio64's
# under ViRGE.  Nothing ever flowed back to the source either, so the image had
# simply drifted away from what the source says.  The boot disk never had this
# problem — `make new` resets it at open (Makefile §KEEP).  This applies the
# same contract to the library disks:
#   (default)  fresh copy of the built image at open — the built image itself
#              is never attached, so it stays exactly what the source made
#   keep       reuse <libdir>'s copy as it stands (writes from earlier KEEP
#              runs of THIS ini persist) — unless the built image is newer
#              than the copy (its source changed and it was rebuilt), in which
#              case the copy is stale against the source and is refreshed
#
# Disks under experiments/masters/ (e.g. a repro set's frozen D:) get the same
# treatment.  Anything else (an installer ISO, a fixture image) passes through
# unchanged — it has no "pristine" to reset to here.
#
# Progress goes to stderr; stdout is only the list, so callers can $(...) it.
set -euo pipefail

FOLDERS=; [ "${1:-}" = --folders ] && { FOLDERS=--folders; shift; }
INI=${1:?usage: run-lib-disks.sh <ini> <libdir> [keep]}
LIBDIR=${2:?usage: run-lib-disks.sh <ini> <libdir> [keep]}
KEEP=${3:-}

cd "$(dirname "$0")/.."

# The overlay dir of the picker-only (kind = media) disks: guest writes into an image the
# picker inserted from one land here, never in the disk (DESIGN-MEDIA-LIBRARY.md §붙이는
# 규칙 Ⓓ — the VMM gets it as OSA_MEDIA_OVERLAY_DIR = <libdir>/overlay).  Same contract
# as the copies: reset at open, KEEP keeps it.  Made here, as the invoking user, so the
# files the VMM puts in it are the user's to delete.
mkdir -p "$LIBDIR"
if [ -n "$KEEP" ] && [ -d "$LIBDIR/overlay" ]; then
    [ -n "$(ls -A "$LIBDIR/overlay")" ] && echo "  [lib] KEEP: $LIBDIR/overlay (this ini's earlier media writes kept)" >&2
else
    rm -rf "$LIBDIR/overlay"
fi
mkdir -p "$LIBDIR/overlay"

LIST=$(tools/config.py kvm-host-disks "$INI" $FOLDERS)
[ "$LIST" = "none" ] && { echo none; exit 0; }
# Copied = the kind = guest library disks (a guest slot writes them directly) and disk images that are files of an
# asset (--raw: a FreeDOS setup wrote its temporary folder into freedos/FD14LITE.img, 10-23).  The
# kind = media ones are attached as they are, read-only (tagged :discard by config.py) or,
# media_writes = persist, read-write in place.
COPIED=" $(tools/config.py lib-copies "$INI" --raw | tr '\n' ' ') "
# §master-delta — a promoted master may carry a library disk's guest-written state as an
# .osad delta (ini key `state =`).  Its base is the frozen library version the delta was
# taken against (the delta's parent, experiments/masters/libbase/), not today's build.
declare -A STATE
while read -r img st; do [ -n "$img" ] && STATE[$img]=$st; done < <(tools/config.py lib-states "$INI")

out=()
IFS=',' read -r -a toks <<< "$LIST"
for t in "${toks[@]}"; do
    path=${t%%:*}; suf=${t#"$path"}         # suf = the tags (:usb · :discard), kept as they are
    # Masters (experiments/masters/…) are pristine by definition — the boot disk's
    # master is never attached either, only its run copy.  A repro set's frozen
    # library disk lives there too, and must not drift from its snapshot.
    if [[ $COPIED != *" $path "* && $path != experiments/masters/* ]]; then
        [[ $suf == *:discard* ]] && echo "  [lib] as is, read-only (writes -> overlay): $path" >&2
        out+=("$(realpath "$path")$suf"); continue
    fi
    [ -f "$path" ] || { echo "run-lib-disks: $path not built" >&2; exit 1; }
    mkdir -p "$LIBDIR"
    # §lib-cow (2026-10-29): no copy any more — the built image is attached read-only
    # and the guest's writes go to a copy-on-write overlay <libdir>/<name>.cow.{data,map}
    # (src/host/disk_blockdev.c).  A full copy was 5.8 GB for winkit, re-made on every
    # run and kept once per ini; the overlay costs what the guest wrote.  Same contract:
    # reset at open = the overlay is deleted, KEEP keeps it — unless the image was
    # rebuilt since (the overlay's sectors were written against the old contents).
    base=$(basename "$path"); ovl="$LIBDIR/$base.cow"
    rm -f "$LIBDIR/$base" "$LIBDIR/$base.tmp"      # the full copy of the old scheme
    st=${STATE[$path]:-}; attach=$path
    if [ -n "$st" ]; then
        [ -f "$st" ] || { echo "run-lib-disks: state $st not found" >&2; exit 1; }
        attach=$(tools/osad.py parent "$st") || { echo "run-lib-disks: $st has no base" >&2; exit 1; }
    fi
    if [ -n "$KEEP" ] && [ -f "$ovl.map" ] && [ ! "$attach" -nt "$ovl.map" ] \
       && { [ -z "$st" ] || [ ! "$st" -nt "$ovl.map" ]; }; then
        echo "  [lib] KEEP: $ovl (this ini's earlier writes kept)" >&2
    else
        why="reset at open"
        [ -n "$KEEP" ] && [ -f "$ovl.map" ] && why="KEEP, but the base or the saved state is newer — overlay reset"
        rm -f "$ovl.data" "$ovl.map"
        if [ -n "$st" ]; then
            tools/osad.py cow-from-delta "$st" "$ovl" || exit 1
            echo "  [lib] $why: $attach (read-only) + overlay $ovl from saved state $st" >&2
        else
            echo "  [lib] $why: $path (read-only) + overlay $ovl" >&2
        fi
    fi
    out+=("$(realpath "$attach")$suf:cow=$(realpath "$LIBDIR")/$base.cow")
done
(IFS=','; echo "${out[*]}")
