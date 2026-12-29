#!/bin/bash
# tools/win-lib-disks.sh — one ini's library disks for a run on Windows (tools/wnew.sh · tools/wbox.sh §box-lib).
#
#   win-lib-disks.sh <ini> <libdir> [keep]   (Git Bash · from the repo root)
#   prints two lines:  HD=<KVM_HOST_DISKS list, Windows paths>   FV=<OSA_FOLDER_VOLUMES>
#
# tools/run-lib-disks.sh (in MSYS2) makes the list: kind = guest (doskit · winkit) = the image + a :cow overlay in
# <libdir>.  Picker-only ones (kind = media) go as their source folders (tools/config.py folder-volumes →
# OSA_FOLDER_VOLUMES · fs/volume.c §folder-vol) — no baked image needed; the Picker shows the volume and
# `<slot> = cd w98media:/…` refs find it.  Read-only (writes → <libdir>/overlay = OSA_MEDIA_OVERLAY_DIR).
set -u
R=$(cd "$(dirname "$0")/.." && pwd)
OSARUN=$("$R/tools/osa-tool.sh" osa-run) || exit 1
INI=${1:?ini}; LIBDIR=${2:?libdir}; KEEP=${3:-}
cd "$R" || exit 1
mkdir -p "$(dirname "$LIBDIR")"
LIST=$LIBDIR.disks
"$OSARUN" "cd '$(cygpath -u "$R")' && tools/run-lib-disks.sh --folders '$INI' '$LIBDIR' $KEEP > '$LIST' && tools/config.py folder-volumes '$INI' > '$LIBDIR.folders'" >&2 \
    || { echo "[lib] the library disks failed (above)" >&2; exit 1; }
RAW=$(tr -d '\r\n' < "$LIST")
[ -n "$RAW" ] || { echo "[lib] empty library list $LIST (an empty KVM_HOST_DISKS would mean «every disk»)" >&2; exit 1; }
# run-lib-disks.sh writes MSYS paths (/d/…/doskit.img:usb:cow=/c/…/doskit.img.cow) — the program wants Windows ones.
# An MSYS path has no «:» of its own, so the first «:» ends it; the VMM tells a drive letter's «:» from a tag's
# (host/disk_enum.c next_tag).
HD=""; FV=""
while IFS='|' read -r g lb d; do
    FV="${FV:+$FV;}$g|$lb|$(cygpath -m "${d%$'\r'}")"
done < "$LIBDIR.folders"
if [ "$RAW" != none ]; then
    IFS=, read -r -a TOKS <<< "$RAW"
    for t in "${TOKS[@]}"; do
        p=${t%%:*}
        # ★a library disk the guest writes (kind = guest: doskit · winkit) must come with its overlay — without one the
        #   guest writes the shared image on the data volume (11-27: a CRLF from config.py dropped the :cow= tags)
        case "$t" in *:cow=*|*:discard*) ;; *) echo "[lib] ★$p would be attached WITHOUT an overlay (no :cow= · not read-only) — refused" >&2; exit 1 ;; esac
        tags=${t#"$p"}; out=$(cygpath -m "$p")
        while [ -n "$tags" ]; do
            tags=${tags#:}; one=${tags%%:*}; tags=${tags#"$one"}
            case "$one" in cow=*) one="cow=$(cygpath -m "${one#cow=}")" ;; esac
            out="$out:$one"
        done
        HD="${HD:+$HD,}$out"
    done
fi
[ -n "$HD" ] || HD=none
echo "HD=$HD"
echo "FV=$FV"
