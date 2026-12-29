"""fatw.py <img> ls [DIR] | get <PATH> | put <PATH> <text-with-\\n> | putfile <PATH> <file> | rm <PATH> — FAT12/16/32 in the first partition of a raw image.
put rewrites an EXISTING file in place (its cluster chain must be long enough) — enough for SCENE.BAT.
rm only marks the entry deleted (its clusters leak — test disks only).  Windows box-check (tools/win-box-check.sh) — no mtools there."""
import sys, struct

class CowRead:
    """§run-cow image (<img>.cowbase names the read-only base · writes in <img>.cow.data · one bit per sector in <img>.cow.map) —
    read-only view of base + overlay (disk_blockdev.c).  12-19: wbox makes the Win98 machines' C: this way · the harness reads qconsole.log."""
    def __init__(self, img):
        base = open(img + '.cowbase', encoding='utf-8').read().strip()
        self.b = open(base, 'rb'); self.d = open(img + '.cow.data', 'rb'); self.m = open(img + '.cow.map', 'rb').read(); self.pos = 0
    def seek(self, o, w=0): self.pos = o if w == 0 else self.pos + o
    def read(self, n):
        out = bytearray()
        while n > 0:
            s = self.pos // 512; k = min(n, 512 - self.pos % 512)
            src = self.d if s // 8 < len(self.m) and (self.m[s // 8] >> (s % 8)) & 1 else self.b
            src.seek(self.pos); out += src.read(k); self.pos += k; n -= k
        return bytes(out)
    def write(self, b): raise IOError('COW image: read-only here')
    def flush(self): pass

def open_fs(img):
    import os
    f = CowRead(img) if os.path.exists(img + '.cowbase') else open(img, 'r+b')
    mbr = f.read(512)
    lba = struct.unpack_from('<I', mbr, 446 + 8)[0]
    if mbr[446 + 4] == 0xEE:  # GPT: first entry
        f.seek(512); hdr = f.read(512); el = struct.unpack_from('<Q', hdr, 72)[0]
        f.seek(el * 512); e = f.read(128); lba = struct.unpack_from('<Q', e, 32)[0]
    base = lba * 512
    f.seek(base); bs = f.read(512)
    bps, spc, rsv, nf, rootn, tot16, _, fs16 = struct.unpack_from('<HBHBHHBH', bs, 11)
    fs = fs16 or struct.unpack_from('<I', bs, 36)[0]
    tot = tot16 or struct.unpack_from('<I', bs, 32)[0]
    rootsec = (rootn * 32 + bps - 1) // bps
    data = rsv + nf * fs + rootsec
    ncl = (tot - data) // spc
    kind = 12 if ncl < 4085 else 16 if ncl < 65525 else 32
    return dict(f=f, base=base, bps=bps, spc=spc, rsv=rsv, fs=fs, rootn=rootn, rootoff=base + (rsv + nf * fs) * bps,
                data=base + data * bps, kind=kind, root32=struct.unpack_from('<I', bs, 44)[0] if kind == 32 else 0)

def fat_next(v, c):
    f = v['f']; fo = v['base'] + v['rsv'] * v['bps']
    if v['kind'] == 16: f.seek(fo + c * 2); n = struct.unpack('<H', f.read(2))[0]; return n if n < 0xFFF8 else None
    if v['kind'] == 32: f.seek(fo + c * 4); n = struct.unpack('<I', f.read(4))[0] & 0x0FFFFFFF; return n if n < 0x0FFFFFF8 else None
    f.seek(fo + c * 3 // 2); w = struct.unpack('<H', f.read(2))[0]; n = (w >> 4) if c & 1 else (w & 0xFFF); return n if n < 0xFF8 else None

def chain(v, c):
    out = []
    while c and c >= 2 and len(out) < 1 << 20: out.append(c); c = fat_next(v, c)
    return out

def clsz(v): return v['spc'] * v['bps']
def cloff(v, c): return v['data'] + (c - 2) * clsz(v)

def dir_entries(v, c):  # c = 0 → root (FAT12/16)
    f = v['f']
    if c == 0 and v['kind'] != 32: offs = [(v['rootoff'], v['rootn'] * 32)]
    else: offs = [(cloff(v, x), clsz(v)) for x in chain(v, c or v['root32'])]
    for o, n in offs:
        f.seek(o); b = f.read(n)
        for i in range(0, n, 32):
            e = b[i:i + 32]
            if e[0] == 0: return
            if e[0] == 0xE5 or e[11] == 0x0F: continue
            nm = e[:8].decode('latin1').rstrip(); ex = e[8:11].decode('latin1').rstrip()
            yield (nm + ('.' + ex if ex else '')), e, o + i

def find(v, path):
    c = 0; ent = None
    for part in [p for p in path.upper().replace('/', '\\').split('\\') if p]:
        for nm, e, o in dir_entries(v, c):
            if nm == part:
                ent = (e, o); c = struct.unpack_from('<H', e, 26)[0] | (struct.unpack_from('<H', e, 20)[0] << 16); break
        else: return None
    return ent

def get(v, path):
    r = find(v, path)
    if not r: return None
    e, _ = r; size = struct.unpack_from('<I', e, 28)[0]
    c = struct.unpack_from('<H', e, 26)[0] | (struct.unpack_from('<H', e, 20)[0] << 16)
    out = b''
    for x in chain(v, c):
        v['f'].seek(cloff(v, x)); out += v['f'].read(clsz(v))
        if len(out) >= size: break
    return out[:size]

def put(v, path, data):
    r = find(v, path)
    if not r: raise SystemExit('fatw: no such file ' + path)
    e, eo = r
    c = struct.unpack_from('<H', e, 26)[0] | (struct.unpack_from('<H', e, 20)[0] << 16)
    ch = chain(v, c)
    if len(ch) * clsz(v) < len(data): raise SystemExit('fatw: chain too short (%d B) for %d B' % (len(ch) * clsz(v), len(data)))
    for i, x in enumerate(ch):
        piece = data[i * clsz(v):(i + 1) * clsz(v)]
        if not piece: break
        v['f'].seek(cloff(v, x)); v['f'].write(piece)
    v['f'].seek(eo + 28); v['f'].write(struct.pack('<I', len(data)))
    v['f'].flush()
    if get(v, path) != data: raise SystemExit('fatw: read-back mismatch')

if __name__ == '__main__':
    v = open_fs(sys.argv[1]); op = sys.argv[2]
    if op == 'ls':
        r = find(v, sys.argv[3]) if len(sys.argv) > 3 else None
        c = (struct.unpack_from('<H', r[0], 26)[0] | (struct.unpack_from('<H', r[0], 20)[0] << 16)) if r else 0
        for nm, e, _ in dir_entries(v, c): print(nm, struct.unpack_from('<I', e, 28)[0])
    elif op == 'get':
        d = get(v, sys.argv[3]); sys.stdout.buffer.write(d if d is not None else b'(none)\n')
    elif op == 'put':
        put(v, sys.argv[3], sys.argv[4].replace('\\n', '\r\n').encode('cp949'))
        print('ok')

def rm(v, path):
    r = find(v, path)
    if not r: return False
    v['f'].seek(r[1]); v['f'].write(b'\xE5'); v['f'].flush(); return True   # clusters leak (test disks only)

if __name__ == '__main__' and sys.argv[2] == 'rm':
    print('removed' if rm(open_fs(sys.argv[1]), sys.argv[3]) else 'absent')
if __name__ == '__main__' and sys.argv[2] == 'putfile':
    put(open_fs(sys.argv[1]), sys.argv[3], open(sys.argv[4], 'rb').read()); print('ok')
