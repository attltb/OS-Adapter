#!/usr/bin/env bash
# tools/disks/build-fat32.sh <out.img> <size> <label> <content-dir> — a kind = guest, fs = fat32 disk:
# an MBR disk with one FAT32 (LBA, type 0C) partition holding <content-dir> as is.
#
# For Win95 OSR2 / Win98 guests only — MS-DOS 6.22, Win3.x and Win95 RTM do not read FAT32
# (those get build-fat16.sh).  Unlike FAT16 the partition runs to the disk's last LBA: type 0C
# tells Win9x to reach it by LBA (protected-mode IDE driver; INT 13h extensions in real mode), not
# by the BIOS's CHS geometry, so the 504 MiB CHS ceiling build-fat16.sh keeps does not apply.
# Keep a disk under 8 GiB (the 1024/255/63 CHS ceiling) all the same — past it a guest without
# INT 13h extensions in some path sees a truncated disk; split the content into more disks instead.
# CHS fields: the start in 16/63 (what a slave added to a frozen master gets, see build-fat16.sh),
# the end clipped to 1023/15/63 — the «beyond CHS» marker for that geometry.
# DISK_SIG · DISK_VOLSER (8 hex digits each) = the MBR signature and the volume serial; unset = random.
set -euo pipefail
[[ $# -eq 4 ]] || { echo "usage: $0 <out.img> <size> <label> <content-dir>" >&2; exit 2; }
OUT=$1; SIZE=$2; LABEL=$3; SRC=$4
START=63
TMP="$OUT.tmp"
rm -f "$TMP"
truncate -s "$SIZE" "$TMP"
TOTAL=$(( $(stat -c %s "$TMP") / 512 ))
(( TOTAL <= 1024 * 255 * 63 )) || { echo "build-fat32: $SIZE is past 8 GiB — split the disk" >&2; exit 1; }
PSECT=$(( (TOTAL - START) & ~1 ))              # even: mkfs.fat's block count is in KiB
printf 'label: dos\n%sunit: sectors\nstart=%d, size=%d, type=c\n' "${DISK_SIG:+label-id: 0x$DISK_SIG$'\n'}" "$START" "$PSECT" | sfdisk -q "$TMP" >/dev/null
python3 -I - "$TMP" "$START" "$(( START + PSECT - 1 ))" <<'PY'
import sys
f = open(sys.argv[1], 'r+b')
def chs(lba):
    c, r = divmod(lba, 16 * 63); h, s = divmod(r, 63)
    if c > 1023: c, h, s = 1023, 15, 62
    return bytes((h, ((c >> 2) & 0xC0) | (s + 1), c & 0xFF))
f.seek(446 + 1); f.write(chs(int(sys.argv[2])))
f.seek(446 + 5); f.write(chs(int(sys.argv[3])))
PY
mkfs.fat -F 32 ${DISK_VOLSER:+-i "$DISK_VOLSER"} -n "$LABEL" -h "$START" -g 16/63 --offset="$START" "$TMP" $(( PSECT / 2 )) >/dev/null
V="$TMP@@$(( START * 512 ))"
shopt -s dotglob nullglob
for e in "$SRC"/*; do
    MTOOLS_SKIP_CHECK=1 mcopy -s -i "$V" "$e" "::/$(basename "$e")"
done
free=$(MTOOLS_SKIP_CHECK=1 mdir -i "$V" :: | sed -n 's/^ *\([0-9 ]*\) bytes free.*/\1/p' | tr -d ' ')
mv -f "$TMP" "$OUT"
echo "build-fat32: $OUT ($SIZE, FAT32 LBA at LBA $START, label '$LABEL', $(( free / 1048576 )) MiB free)"
