#!/usr/bin/env python3
"""tools/exfat-add.py — put whole files into a FRESH exFAT volume image, without root.

    tools/exfat-add.py <volume.img> <file> [<file> ...]

For the appliance's Data partition (docs/platform/DESIGN-GUEST-DISK.md): the guest
disk images go there, the build machine has no exFAT FUSE driver, and mounting needs
root.  So this writes the directory entries itself — the narrow case only:

  · the volume was just made by mkfs.exfat (root directory has free entries, nothing
    allocated past mkfs's own bitmap / up-case / root clusters);
  · each file goes into the ROOT directory as ONE contiguous cluster run, marked
    NoFatChain (exFAT spec §7.6.2 — a contiguous file needs no FAT chain), so only the
    allocation bitmap and the directory change;
  · names are ASCII (the up-case table's ASCII rows are the identity on A-Z).

Only non-zero 1 MiB blocks are written (the volume image is sparse, so the rest reads
as zeros already).  Verify with `fsck.exfat -n <volume.img>`.
"""
import os
import struct
import sys
import time

BLK = 1 << 20


def u16(b, o): return struct.unpack_from("<H", b, o)[0]
def u32(b, o): return struct.unpack_from("<I", b, o)[0]
def u64(b, o): return struct.unpack_from("<Q", b, o)[0]


def entry_checksum(buf):
    c = 0
    for i, b in enumerate(buf):
        if i in (2, 3):
            continue
        c = (((c & 1) << 15) | (c >> 1)) + b & 0xFFFF
    return c


def name_hash(name):
    h = 0
    for ch in name.upper():
        for b in struct.pack("<H", ord(ch)):
            h = (((h & 1) << 15) | (h >> 1)) + b & 0xFFFF
    return h


def dos_time(t):
    lt = time.localtime(t)
    return ((lt.tm_year - 1980) << 25 | lt.tm_mon << 21 | lt.tm_mday << 16
            | lt.tm_hour << 11 | lt.tm_min << 5 | lt.tm_sec // 2)


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    vol, files = sys.argv[1], sys.argv[2:]
    f = open(vol, "r+b")
    bs = f.read(512)
    if bs[3:11] != b"EXFAT   ":
        sys.exit(f"{vol}: not an exFAT volume")
    sec = 1 << bs[0x6C]
    clus = sec << bs[0x6D]
    heap_off = u32(bs, 0x58) * sec
    nclus = u32(bs, 0x5C)
    root = u32(bs, 0x60)

    def coff(c):
        return heap_off + (c - 2) * clus

    # root directory: assume mkfs's single cluster (it is, for a fresh volume)
    f.seek(coff(root))
    rd = bytearray(f.read(clus))
    bmp_first = bmp_len = None
    for i in range(0, clus, 32):
        if rd[i] == 0x81:
            bmp_first, bmp_len = u32(rd, i + 20), u64(rd, i + 24)
    if bmp_first is None:
        sys.exit(f"{vol}: no allocation bitmap entry in the root directory")
    f.seek(coff(bmp_first))
    bmp = bytearray(f.read(bmp_len))

    def used(c):
        return bmp[(c - 2) >> 3] >> ((c - 2) & 7) & 1

    nxt = 2
    for c in range(2, nclus + 2):
        if used(c):
            nxt = c + 1
    for path in files:
        name = os.path.basename(path)
        if not name.isascii() or not 0 < len(name) <= 255:
            sys.exit(f"{name}: ASCII names only")
        size = os.path.getsize(path)
        need = max(1, (size + clus - 1) // clus)
        first = nxt
        if first + need > nclus + 2:
            sys.exit(f"{vol}: no room for {name} ({size} bytes)")
        for c in range(first, first + need):
            bmp[(c - 2) >> 3] |= 1 << ((c - 2) & 7)
        nxt = first + need
        # data
        with open(path, "rb") as src:
            off = 0
            while off < size:
                b = src.read(BLK)
                if b.count(0) != len(b):
                    f.seek(coff(first) + off)
                    f.write(b)
                off += len(b)
        # entry set
        nn = (len(name) + 14) // 15
        ents = bytearray(32 * (2 + nn))
        t = dos_time(os.path.getmtime(path))
        e = ents
        e[0] = 0x85
        e[1] = 1 + nn
        struct.pack_into("<H", e, 4, 0x20)                 # archive
        struct.pack_into("<III", e, 8, t, t, t)
        e[32] = 0xC0
        e[33] = 0x03                                       # AllocationPossible | NoFatChain
        e[35] = len(name)
        struct.pack_into("<H", e, 36, name_hash(name))
        struct.pack_into("<Q", e, 40, size)                # ValidDataLength
        struct.pack_into("<I", e, 52, first)
        struct.pack_into("<Q", e, 56, size)                # DataLength
        for k in range(nn):
            o = 64 + 32 * k
            e[o] = 0xC1
            part = name[15 * k:15 * k + 15]
            e[o + 2:o + 2 + 2 * len(part)] = part.encode("utf-16-le")
        struct.pack_into("<H", e, 2, entry_checksum(e))
        # free run in the root directory
        need_b = len(ents)
        pos = None
        run = 0
        for i in range(0, clus, 32):
            if rd[i] < 0x80:                               # unused / end-of-directory
                run += 32
                if run == need_b:
                    pos = i + 32 - need_b
                    break
            else:
                run = 0
        if pos is None:
            sys.exit(f"{vol}: root directory full")
        rd[pos:pos + need_b] = ents
        print(f"  [exfat-add] {name}: {size} bytes, clusters {first}..{first + need - 1}")
    f.seek(coff(root))
    f.write(rd)
    f.seek(coff(bmp_first))
    f.write(bmp)
    f.close()


if __name__ == "__main__":
    main()
