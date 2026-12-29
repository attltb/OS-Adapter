#!/usr/bin/env python3
"""iso-put.py <in.iso> <out.iso> <PATH/IN/ISO> <file> — replace one file of a small ISO 9660 + Joliet CD (build-win.sh).
The new data goes over the old when it fits in its sectors, else to the end; both trees' records get the place and size."""
import sys

SEC = 2048
def main(src, dst, path, new):
    img, data = bytearray(open(src, 'rb').read()), open(new, 'rb').read()
    le = lambda o: int.from_bytes(img[o:o + 4], 'little')
    def both(o, v): img[o:o + 8] = v.to_bytes(4, 'little') + v.to_bytes(4, 'big')
    recs = []
    def walk(ext, size, parts, joliet):
        o, end = ext * SEC, ext * SEC + size
        while o < end:
            n = img[o]
            if not n: o = (o // SEC + 1) * SEC; continue
            raw = bytes(img[o + 33:o + 33 + img[o + 32]])
            name = raw.decode('utf-16-be', 'replace') if joliet else raw.decode('latin-1')
            if raw not in (b'\0', b'\1') and name.split(';')[0].upper() == parts[0]:
                if len(parts) > 1: walk(le(o + 2), le(o + 10), parts[1:], joliet)
                else: recs.append(o)
            o += n
    v, vds = 16, []
    while img[v * SEC] != 255:
        if img[v * SEC] in (1, 2):
            r = v * SEC + 156; vds.append(v * SEC)
            walk(le(r + 2), le(r + 10), path.upper().split('/'), img[v * SEC] == 2)
        v += 1
    if len(recs) != len(vds) or len({le(o + 2) for o in recs}) != 1:
        sys.exit(f'iso-put: {path}: {len(recs)} records in {len(vds)} trees')
    ext, old = le(recs[0] + 2), le(recs[0] + 10)
    room = -(-old // SEC) * SEC
    if len(data) > room:
        img += bytes(-len(img) % SEC); ext = len(img) // SEC; room = -(-len(data) // SEC) * SEC; img += bytes(room)
        for d in vds: both(d + 80, len(img) // SEC)
    img[ext * SEC:ext * SEC + room] = data + bytes(room - len(data))
    for o in recs: both(o + 2, ext); both(o + 10, len(data))
    open(dst, 'wb').write(img)
    print(f'iso-put: {path} {old} → {len(data)} bytes at sector {ext}')
main(*sys.argv[1:])
