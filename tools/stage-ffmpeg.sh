#!/bin/bash
# stage-ffmpeg.sh — the video-capture libraries into an install folder's boot/FFMPEG (§avlib).
#
# The VMM does not link FFmpeg · x264 · libFLAC: src/tools/avlib.c dlopens them when a
# recording starts.  So they are not in the appliance initramfs (which every boot reads
# off the boot disk) but here, and appliance/appliance-init puts boot/FFMPEG on
# LD_LIBRARY_PATH.  Missing = no video capture, nothing else.
#
# Usage: tools/stage-ffmpeg.sh --dir DIR      (DIR = an install folder's boot/)
set -eu
cd "$(dirname "$0")/.."
OUTDIR=""
while [ $# -gt 0 ]; do
    case "$1" in
        --dir) shift; OUTDIR=$1 ;;
        *) echo "usage: $0 --dir DIR"; exit 2 ;;
    esac
    shift
done
[ -n "$OUTDIR" ] || { echo "usage: $0 --dir DIR"; exit 2; }
L=/usr/lib/x86_64-linux-gnu
# the SONAMEs avlib.c opens — from the headers the VMM was built with, as its SO_* names are
ROOTS=$(printf '%s\n' '#include <libavutil/version.h>' '#include <libavcodec/version_major.h>' '#include <libavformat/version_major.h>' \
    '#include <stdint.h>' '#include <x264.h>' '#include <FLAC/export.h>' \
    'R libavutil LIBAVUTIL_VERSION_MAJOR' 'R libavcodec LIBAVCODEC_VERSION_MAJOR' 'R libavformat LIBAVFORMAT_VERSION_MAJOR' \
    'R libx264 X264_BUILD' 'R libFLAC FLAC_API_VERSION_CURRENT' | ${CC:-gcc} -E -P -x c - | awk -v L="$L" '$1=="R"{print L "/" $2 ".so." $3}')
[ "$(echo "$ROOTS" | wc -w)" = 5 ] || { echo "[ffmpeg] no development headers — video capture not staged" >&2; exit 1; }
D="$OUTDIR/FFMPEG"
rm -rf -- "$D"
mkdir -p "$D"
for r in $ROOTS; do
    [ -f "$r" ] || { echo "[ffmpeg] $r missing — video capture not staged" >&2; rm -rf -- "$D"; exit 1; }
    cp -L "$r" "$D/"
    # the closure — glibc and the loader are the VMM's own (already in the initramfs)
    ldd "$r" | awk '/=>/ {print $3}' | while read -r l; do
        case "$(basename "$l")" in
            libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|ld-linux*) continue ;;
        esac
        [ -f "$D/$(basename "$l")" ] || cp -L "$l" "$D/"
    done
done
echo "[ffmpeg] staged $D ($(du -sh "$D" | cut -f1), $(ls "$D" | wc -l) libraries)"
