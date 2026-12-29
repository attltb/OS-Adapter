#!/bin/bash
# build-86box-disk.sh — our guest's C: image as the disk the 86Box oracle attaches
# (docs/oracle/ORACLE-86BOX.md).
#
# Usage:  tools/build-86box-disk.sh <c-image> [out.img]
#
# The C: image is already the guest's whole disk, MBR first
# (docs/platform/DESIGN-GUEST-DISK.md) — it is copied verbatim; one ledger, the
# guest's own MBR and boot code included.  Two things are added for 86Box:
#
#   · geometry: 86Box sizes a disk as C*H*S with no separate LBA count, and DOS's
#     own INT 13h CHS math reads the sectors per track / heads out of the BPB —
#     so the BPB of the first partition decides spt/heads (the period standard
#     63/16 when there is no formatted partition yet: an FDISK-only disk, or a
#     blank one — the same triple 86run.sh creates blank targets with).
#   · zero padding up to a whole cylinder, so 86Box's C/H/S covers every sector.
#
# Prints `86Box HDD geometry → Cylinders=C  Heads=H  Sectors=S` (86run.sh parses it).
set -euo pipefail
IMG=${1:?usage: build-86box-disk.sh <c-image> [out.img]}
OUT=${2:-build/86box-$(basename "${IMG%.*}").img}
[ -f "$IMG" ] || { echo "no such image: $IMG"; exit 2; }

python3 - "$IMG" "$OUT" <<'PY'
import os, shutil, struct, subprocess, sys
img, out = sys.argv[1:]
total = os.path.getsize(img) // 512
with open(img, 'rb') as f:
    mbr = f.read(512)
    spt, hds, why = 63, 16, "period standard (no formatted partition)"
    if mbr[510:512] == b'\x55\xaa':
        for i in range(4):
            e = mbr[446 + i * 16: 462 + i * 16]
            ptype, lba = e[4], struct.unpack_from('<I', e, 8)[0]
            if ptype == 0 or lba == 0:
                continue
            f.seek(lba * 512)
            vbr = f.read(512)
            if vbr[510:512] == b'\x55\xaa':
                s, h = struct.unpack_from('<HH', vbr, 24)
                if 1 <= s <= 63 and 1 <= h <= 255:
                    spt, hds, why = s, h, f"BPB of partition {i + 1}"
            break
cyl = (total + hds * spt - 1) // (hds * spt)
disksec = cyl * hds * spt
subprocess.run(["cp", "--sparse=always", img, out], check=True)
with open(out, 'r+b') as f:
    f.truncate(disksec * 512)
print(f"[86box-disk] wrote {out} ({total} sectors, padded to {disksec}) — geometry from {why}")
print(f"[86box-disk] 86Box HDD geometry → Cylinders={cyl}  Heads={hds}  Sectors={spt}")
PY
