#!/bin/bash
#
# Make a BLANK guest disk image (raw .img — docs/platform/DESIGN-GUEST-DISK.md).
#
#   tools/make-guest-image.sh --size-mb N [--raw] OUTPUT
#
# Two shapes (experiment ini `[disk.<name>] blank_style`):
#
#   partitioned (default) — standard MBR bootstrap (tools/mbr-bootstrap.bin) +
#     one primary FAT partition from LBA 63 to the end (type 0x0E FAT16-LBA up to
#     2 GB, 0x0C FAT32-LBA above), freshly formatted, label "NO NAME", not active.
#     FreeDOS's installer needs this: on an unpartitioned target its Stage 000
#     falls back to FDRIVE=D: and Stage 400 aborts on the non-existent drive
#     (same on native QEMU — an installer UX assumption, not our emulation).
#     The bootstrap is there because MS-DOS SETUP edits the existing partition
#     and never writes one; without it the installed C: has a valid VBR and an
#     active partition but nothing to chainload it.
#
#   raw (--raw) — all zeros: no partition table, no filesystem, no 0x55AA — a
#     factory-new drive.  The guest installer must partition it.  Needed wherever
#     the installer's own partitioning path matters (Win95/98 Setup's FDISK and
#     its «large disk support» FAT32 branch only run on a virgin disk — measured
#     2026-08-04 against 86Box), and for an honest 4-way comparison (86Box starts
#     from a blank raw disk too).  Booting it fails (no boot signature) — expected.
#
# These are byte-for-byte the shapes the old «blank instance» region had, so an
# install scenario starts from the same disk as before.  The file is sparse.

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SIZE_MB=0
RAW=0
OUTPUT=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --size-mb)   SIZE_MB="$2"; shift 2 ;;
        --size-mb=*) SIZE_MB="${1#--size-mb=}"; shift ;;
        --raw)       RAW=1; shift ;;
        -h|--help)   sed -n '2,26p' "$0"; exit 0 ;;
        -*)          echo "ERROR: unknown option '$1'" >&2; exit 1 ;;
        *)           [ -z "$OUTPUT" ] || { echo "ERROR: too many arguments" >&2; exit 1; }
                     OUTPUT="$1"; shift ;;
    esac
done
[ -n "$OUTPUT" ] || { echo "usage: $0 --size-mb N [--raw] OUTPUT" >&2; exit 1; }
if ! [[ "$SIZE_MB" =~ ^[0-9]+$ ]] || [ "$SIZE_MB" -lt 16 ]; then
    echo "ERROR: --size-mb must be an integer >= 16, got '$SIZE_MB'" >&2; exit 1
fi

TOTAL=$(( SIZE_MB * 2048 ))
GAP=63
DATA=$(( TOTAL - GAP ))

rm -f "$OUTPUT"
truncate -s $(( TOTAL * 512 )) "$OUTPUT"

if [ "$RAW" = "1" ]; then
    echo "  [guest-image] $OUTPUT: ${SIZE_MB} MB raw (no partition table)"
    exit 0
fi

BOOTSTRAP="$ROOT/tools/mbr-bootstrap.bin"
[ -f "$BOOTSTRAP" ] || { echo "ERROR: missing $BOOTSTRAP (nasm -f bin tools/mbr-bootstrap.asm -o \$@)" >&2; exit 1; }
python3 - "$OUTPUT" "$DATA" "$BOOTSTRAP" <<'PY'
import struct, sys
output, data_sectors, bootstrap = sys.argv[1], int(sys.argv[2]), sys.argv[3]
ptype = 0x0E if data_sectors <= 4 * 1024 * 1024 else 0x0C   # FAT16-LBA ≤ 2 GB, else FAT32-LBA
mbr = bytearray(512)
boot = open(bootstrap, 'rb').read()
assert len(boot) == 446, "bootstrap must be 446 bytes, got %d" % len(boot)
mbr[0:446] = boot
e = bytearray(16)
e[0] = 0x00                       # not bootable — the OS installer sets it
e[1], e[2], e[3] = 1, 1, 0        # CHS start (0,1,1) = LBA 63 under 16 H / 63 SPT
e[4] = ptype
e[5], e[6], e[7] = 254, 63 | (0x3 << 6), 0xFF   # CHS end saturated (1023,254,63)
struct.pack_into('<I', e, 8, 63)
struct.pack_into('<I', e, 12, data_sectors)
mbr[446:462] = e
mbr[510], mbr[511] = 0x55, 0xAA
with open(output, 'r+b') as f:
    f.write(mbr)
PY

# No volume label: a freshly formatted, never-installed C: reads "NO NAME".
FAT_TMP=$(mktemp)
trap 'rm -f "$FAT_TMP"' EXIT
truncate -s $(( DATA * 512 )) "$FAT_TMP"
if [ "$DATA" -le $(( 4 * 1024 * 1024 )) ]; then FATBITS=16; else FATBITS=32; fi
mkfs.vfat -F "$FATBITS" "$FAT_TMP" >/dev/null
dd if="$FAT_TMP" of="$OUTPUT" bs=512 seek=$GAP conv=notrunc,sparse status=none
echo "  [guest-image] $OUTPUT: ${SIZE_MB} MB, MBR + FAT${FATBITS} at LBA 63"
