#!/usr/bin/env bash
# read-guest-report.sh — pull the scenario report out of a guest disk image.
#
# The scenario binaries write their report to VGAREP.TXT on C: (vga_rep.h), so
# the result survives the run instead of living on a screen that can scroll,
# wrap, or be photographed a frame early.  This reads it back out with mtools —
# no loop mount, no root.
#
#   tools/read-guest-report.sh build/fixtures/installed-vgacase.img
#   tools/read-guest-report.sh build/86box-installed-vgacase.img > oracle.txt
#
# The FAT partition offset is derived from the image's own partition table, not
# hardcoded: the masters have been re-laid-out before and a stale constant reads
# a run of zeroes without saying anything.
set -u

img=${1:?usage: read-guest-report.sh <disk image> [file]}
file=${2:-VGAREP.TXT}

[ -f "$img" ] || { echo "read-guest-report: no such image: $img" >&2; exit 1; }

# Largest partition start = the guest FAT volume (the EFI/meta/MBR partitions of
# the OS Adapter layout all sit before it).
off=$(sfdisk -d "$img" 2>/dev/null |
      awk '/start=/{ s=$4; gsub(",","",s); if (s+0 > m) m = s+0 } END{ print m+0 }')
[ "${off:-0}" -gt 0 ] || { echo "read-guest-report: no partition found in $img" >&2; exit 1; }

MTOOLS_SKIP_CHECK=1 mcopy -n -i "$img"@@$((off * 512)) "::/$file" - 2>/dev/null ||
    { echo "read-guest-report: $file not found in $img" >&2; exit 1; }
