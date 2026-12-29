#!/usr/bin/env bash
# tools/disks/build-fat16.sh <out.img> <size> <label> <content-dir> — a kind = guest disk:
# an MBR disk with one FAT16 partition holding <content-dir> as is.
#
# FAT16, not FAT32: MS-DOS 6.22 (and Windows 3.1 on it) reads only FAT12/16.
# Partition at LBA 63, type 06, with 16/63 geometry and ENDING INSIDE 1024x16x63 (504 MiB) — what
# DOS FDISK writes on a BIOS that gives the drive no translation, so every guest we run (FreeDOS,
# MS-DOS 6.22, Win3.x, Win9x) mounts it and DOS reaches all of it.  DOS reads a type-06 partition by
# INT 13h CHS in the BIOS's geometry (not the BPB's), and a slave added to a frozen master keeps
# translation NONE (CMOS 0x39 follows the battery) -> 1024/16/63.  Measured 2026-10-26: with the
# partition running to the disk's last LBA, MS-DOS got "Sector not found" on the last 8 MiB of a
# 512M doskit.  A bigger <size> leaves the rest of the disk unpartitioned.
# Names land as they are in the folder: give top-level entries their DOS names
# (GAMES, SETUP-CF) — a lowercase or long name gets a VFAT LFN and DOS sees the ~1 alias.
# DISK_SIG · DISK_VOLSER (8 hex digits each) = the MBR signature and the volume serial; unset = random.
set -euo pipefail
[[ $# -eq 4 ]] || { echo "usage: $0 <out.img> <size> <label> <content-dir>" >&2; exit 2; }
OUT=$1; SIZE=$2; LABEL=$3; SRC=$4
START=63
TMP="$OUT.tmp"
rm -f "$TMP"
truncate -s "$SIZE" "$TMP"
# Whole 16/63 cylinders: 86Box sizes a disk as C*H*S only, so a size that 16*63 does not divide
# (512M) made config.py hand it another shape (2048/16/32) while the BPB and our IDENTIFY say
# 16/63 — DOS on 86Box then got "Sector not found" (2026-10-29).  The tail is unpartitioned anyway.
TOTAL=$(( $(stat -c %s "$TMP") / 512 / (16 * 63) * (16 * 63) ))
truncate -s $(( TOTAL * 512 )) "$TMP"
CHS_END=$(( 1024 * 16 * 63 ))                  # first LBA INT 13h CHS cannot reach (translation NONE)
END=$(( TOTAL < CHS_END ? TOTAL : CHS_END ))
PSECT=$(( END - START ))
printf 'label: dos\n%sunit: sectors\nstart=%d, size=%d, type=6\n' "${DISK_SIG:+label-id: 0x$DISK_SIG$'\n'}" "$START" "$PSECT" | sfdisk -q "$TMP" >/dev/null
# sfdisk fills the entry's CHS fields from its own 255/63 guess — rewrite them in 16/63.
python3 -I - "$TMP" "$START" "$(( END - 1 ))" <<'PY'
import sys
f = open(sys.argv[1], 'r+b')
def chs(lba):
    c, r = divmod(lba, 16 * 63); h, s = divmod(r, 63)
    return bytes((h, ((c >> 2) & 0xC0) | (s + 1), c & 0xFF))
f.seek(446 + 1); f.write(chs(int(sys.argv[2])))
f.seek(446 + 5); f.write(chs(int(sys.argv[3])))
PY
# mkfs.fat's block count is in KiB; an odd sector count loses its last sector.
# (The image runs past the partition, so mkfs.fat warns about the block count — expected.)
mkfs.fat -F 16 ${DISK_VOLSER:+-i "$DISK_VOLSER"} -n "$LABEL" -h "$START" -g 16/63 --offset="$START" "$TMP" $(( PSECT / 2 )) \
    2> >(grep -v "block count mismatch" >&2) >/dev/null
V="$TMP@@$(( START * 512 ))"
shopt -s dotglob nullglob
for e in "$SRC"/*; do
    MTOOLS_SKIP_CHECK=1 mcopy -s -i "$V" "$e" "::/$(basename "$e")"
done
free=$(MTOOLS_SKIP_CHECK=1 mdir -i "$V" :: | sed -n 's/^ *\([0-9 ]*\) bytes free.*/\1/p' | tr -d ' ')
mv -f "$TMP" "$OUT"
echo "build-fat16: $OUT ($SIZE, FAT16 at LBA $START, label '$LABEL', $(( free / 1048576 )) MiB free)"
