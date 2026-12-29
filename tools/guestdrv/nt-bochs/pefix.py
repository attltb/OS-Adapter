#!/usr/bin/env python3
"""pefix.py <image> — set OS / subsystem version 5.1 (XP) and the PE checksum (kernel images want it right)."""
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, 'rb').read())
pe = struct.unpack_from('<I', b, 0x3C)[0]
opt = pe + 24
assert struct.unpack_from('<H', b, opt)[0] == 0x10B, 'PE32 only'
struct.pack_into('<HH', b, opt + 40, 5, 1)          # Major/MinorOperatingSystemVersion
struct.pack_into('<HH', b, opt + 48, 5, 1)          # Major/MinorSubsystemVersion
struct.pack_into('<H', b, opt + 70, struct.unpack_from('<H', b, opt + 70)[0] & ~0x0100 & ~0x0040)  # no NX_COMPAT / DYNAMIC_BASE (XP)
ck = opt + 64
struct.pack_into('<I', b, ck, 0)
s = 0
data = bytes(b) + (b'\0' if len(b) & 1 else b'')
for (w,) in struct.iter_unpack('<H', data):
    s += w
    s = (s & 0xFFFF) + (s >> 16)
s = (s & 0xFFFF) + (s >> 16)
struct.pack_into('<I', b, ck, (s + len(b)) & 0xFFFFFFFF)
open(p, 'wb').write(b)
