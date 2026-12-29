#!/bin/bash
# stage-freedos.sh — put the ready-to-use FreeDOS disk into an install folder's boot/.
#
# OS Adapter Manager's New Machine wizard offers «Install FreeDOS» (2026-11-18 user):
# the new machine's C: starts as a copy of a FreeDOS 1.4 hard disk the FreeDOS
# installer already ran on, its C: made for the whole size the user chose (the files are
# copied onto a new FAT16 — FAT32 above 2 GB — volume: src/ui/freedos_disk.c).  Nothing in that install depends on
# the machine: FDCONFIG.SYS is the generic boot menu, the mouse and CD drivers probe
# at every boot, and the one hardware line — `set BLASTER=A220 I5 D1 H5 P330` in
# FDAUTO.BAT — is a fixed default the installer writes on any PC.  The wizard
# rewrites that line to the sound card it was given (src/ui/manager_create.c).
#
# The payload is an OSAD (tools/osad.py — only the chunks that are not zero, no
# parent): 15 MB for the 512 MB disk, and no sparse-file trust in the host volume
# (ntfs3 cannot keep sparse files).  The VMM reads it (freedos_disk.c).
#
#   tools/stage-freedos.sh --dir DIR [--master PATH]
#     DIR    = an install folder's boot/ → DIR/FREEDOS/FDOS14.OSAD · BOOT32.BIN (+ SOURCE.txt)
#     master = an installed FreeDOS master (.osad or raw image); default below.
#
# REDISTRIBUTION: FreeDOS is GPL-2.0+ (kernel, FreeCOM, most of BIN) with a few
# packages under other free licences; source = https://www.freedos.org/ (the 1.4
# release's source ISO).  SOURCE.txt travels with the image and says so.
set -eu
cd "$(dirname "$0")/.."

OUTDIR="" MASTER=experiments/masters/installed/FREEDOS-cirrus-stock.osad
while [ $# -gt 0 ]; do
    case "$1" in
        --dir)    OUTDIR=$2; shift 2 ;;
        --master) MASTER=$2; shift 2 ;;
        *) echo "usage: $0 --dir DIR [--master PATH]"; exit 2 ;;
    esac
done
[ -n "$OUTDIR" ] || { echo "usage: $0 --dir DIR [--master PATH]"; exit 2; }
[ -e "$MASTER" ] || { echo "[freedos] no master $MASTER — New Machine will offer an empty disk only"; exit 2; }

# Cached by the master's content: expanding 512 MB and re-chunking it costs seconds.
CACHE=build/freedos-bundle
mkdir -p "$CACHE"
KEY=$(sha256sum "$MASTER" | cut -c1-16)
OSAD=$CACHE/FDOS14-$KEY.OSAD
if [ ! -f "$OSAD" ]; then
    TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
    python3 tools/osad.py copy-out "$MASTER" "$TMP/fd.img" >/dev/null
    python3 tools/osad.py make "$OSAD.tmp" "$TMP/fd.img" >/dev/null
    mv "$OSAD.tmp" "$OSAD"
fi

mkdir -p "$OUTDIR/FREEDOS"
cp "$OSAD" "$OUTDIR/FREEDOS/FDOS14.OSAD"
# the FAT32 boot sector SYS.COM writes (the same code — compared 2026-12-17)
cp tools/disks/freedos-dev/kernel/boot/fat32lba.bin "$OUTDIR/FREEDOS/BOOT32.BIN"
cat > "$OUTDIR/FREEDOS/SOURCE.txt" <<EOF
FreeDOS 1.4 — a hard disk the FreeDOS installer ran on (English, full base set).
OS Adapter's New Machine copies it to a new machine's C: (FDOS14.OSAD — OSAD delta
format, tools/osad.py) and sets FDAUTO.BAT's BLASTER line to the machine's sound card.
BOOT32.BIN is the FreeDOS kernel's FAT32 boot sector (boot/boot32lb.asm), for a C: over 2 GB.

FreeDOS is free software: the kernel, FreeCOM and most programs are GPL-2.0+; other
packages carry their own free licences (see C:\\FREEDOS\\APPINFO and C:\\FREEDOS\\DOC).
Source code: https://www.freedos.org/ (FreeDOS 1.4 source ISO).

Staged by tools/stage-freedos.sh from $(basename "$MASTER").
EOF
echo "[freedos] staged $OUTDIR/FREEDOS/FDOS14.OSAD ($(du -h "$OUTDIR/FREEDOS/FDOS14.OSAD" | cut -f1))"
