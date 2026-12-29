#!/usr/bin/env python3
"""tools/fat-edit.py — the few mtools verbs the fixture scripts use, for a host without mtools (Windows · 박스 러너 0b).

    fat-edit.py offset <image>                 the first partition's byte offset (MBR) — what `sfdisk -d` gave
    fat-edit.py put <image>@@<off> <src> <dst> copy a host file into the FAT volume (overwrite)   ≈ mcopy -o -i
    fat-edit.py get <image>@@<off> <path>      write a file of the volume to stdout               ≈ mtype -i / mcopy -n … -

Paths inside the volume are `::/NAME` (mtools spelling) or `/NAME`.  Needs pyfatfs (pip install pyfatfs "setuptools<81")."""
import struct, sys, warnings
warnings.filterwarnings('ignore')


def vol(spec):
    img, _, off = spec.partition('@@')
    from pyfatfs.PyFatFS import PyFatFS
    return PyFatFS(img, offset=int(off or 0), preserve_case=True)


def inner(p):
    return '/' + (p[3:] if p.startswith('::/') else p.lstrip(':/'))


def main(a):
    if a[0] == 'offset':
        mbr = open(a[1], 'rb').read(512)
        starts = [struct.unpack_from('<I', mbr, 446 + 16 * i + 8)[0] for i in range(4) if mbr[446 + 16 * i + 4]]
        print(starts[-1] * 512 if starts else 0)        # the last entry, like the awk over `sfdisk -d`
    elif a[0] == 'put':
        fs = vol(a[1])
        data = open(a[2], 'rb').read()
        dst = inner(a[3])
        if fs.exists(dst):
            fs.remove(dst)
        with fs.openbin(dst, 'w') as f:
            f.write(data)
        fs.close()
    elif a[0] == 'get':
        fs = vol(a[1])
        with fs.openbin(inner(a[2]), 'r') as f:
            sys.stdout.buffer.write(f.read())
        fs.close()
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:]) if len(sys.argv) > 2 else sys.exit(__doc__)
