#!/usr/bin/env python3
"""tools/tests/device/dvdimg.py <out.iso> <gib> — sparse DVD test image for dvdtest.c: each marked
sector starts with «DVDT» + its LBA (BE32).  Marks: 17 · past layer 0 (0x210558 + 16) · past 4 GiB · last.
LBA 16 is an ISO9660 volume descriptor: the disk layer takes a USB volume for a CD by that signature."""
import struct, sys
out, gib = sys.argv[1], float(sys.argv[2])
total = int(gib * 1024**3) // 2048
marks = [17, 0x210568, (1 << 32) // 2048 + 64, total - 1]
with open(out, 'wb') as f:
    f.truncate(total * 2048)
    f.seek(16 * 2048)
    f.write(bytes([1]) + b'CD001' + bytes([1]) + bytes(2041))
    for lba in marks:
        if lba < total:
            f.seek(lba * 2048)
            f.write(b'DVDT' + struct.pack('>I', lba) + bytes(2040))
print(out, total, [hex(m) for m in marks])
