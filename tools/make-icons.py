#!/usr/bin/env python3
"""tools/make-icons.py — the programs' icons (2026-12-27 user: «A») from resources/icons/os-adapter-*.svg:
  resources/icons/*.ico             Windows (installer/windows · src/host/win)
  resources/icons/hicolor/          Linux: the icon theme tree the packages install under share/icons/
  resources/icons/os-adapter-setup.png   the installer's picture (Inno wizard, top right)
  src/host/win_icon.h               the Manager's window icon on X11 (Wayland takes it from the .desktop file)
The results are committed: run this again only after changing an SVG (python3-gi · gir1.2-rsvg-2.0 · cairo · Pillow).
id="detail" in an SVG = the small plug, left out at 24 px and below, where it is only a smudge."""
import io, os, re, shutil, struct
import gi
gi.require_version('Rsvg', '2.0')
from gi.repository import Rsvg
import cairo
from PIL import Image

D = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'resources', 'icons')
ICO = (16, 20, 24, 32, 40, 48, 64, 256)
PNG = (16, 24, 32, 48, 64, 128, 256)

def draw(svg, n):
    if n <= 24:
        svg = re.sub(r'<g id="detail">.*?</g></g>', '', svg, flags=re.S)
    k = 4 if n < 64 else 1                                  # small ones: drawn large, then averaged
    s = cairo.ImageSurface(cairo.FORMAT_ARGB32, n * k, n * k)
    r = Rsvg.Rectangle(); r.x = r.y = 0; r.width = r.height = n * k
    Rsvg.Handle.new_from_data(svg.encode()).render_document(cairo.Context(s), r)
    s.flush()
    im = Image.frombuffer('RGBa', (n * k, n * k), bytes(s.get_data()), 'raw', 'BGRa', s.get_stride(), 1)
    return im.resize((n, n), Image.BOX).convert('RGBA') if k > 1 else im.convert('RGBA')

def png(im):
    b = io.BytesIO(); im.save(b, 'PNG', optimize=True); return b.getvalue()

def dib(im):                                                # 32-bit BMP entry + its 1-bit mask
    n = im.width
    px = im.transpose(Image.FLIP_TOP_BOTTOM)
    row = (n + 31) // 32 * 4
    mask = b''.join(int(''.join('0' if px.getpixel((x, y))[3] else '1' for x in range(n)).ljust(row * 8, '0'), 2).to_bytes(row, 'big') for y in range(n))
    return struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, n * n * 4 + len(mask), 0, 0, 0, 0) + px.tobytes('raw', 'BGRA') + mask

# the .ico files have one layout, image for image: the installer turns its own icon inside the uninstaller into the
# «uninstall» one in place (os-adapter.iss UninstallerIcon) — so the PNG entries are padded to one length
big = {f: png(draw(open(os.path.join(D, f)).read(), 256)) for f in os.listdir(D) if f.endswith('.svg')}
pad = (max(map(len, big.values())) + 3) & ~3
shutil.rmtree(os.path.join(D, 'hicolor'), ignore_errors=True)
for f in sorted(os.listdir(D)):
    if not f.endswith('.svg'): continue
    name, svg = f[:-4], open(os.path.join(D, f)).read()
    ims = {n: draw(svg, n) for n in sorted({*ICO, *PNG})}
    ent = [(n, big[f].ljust(pad, b'\0') if n == 256 else dib(ims[n])) for n in ICO]
    off, head, body = 6 + 16 * len(ent), struct.pack('<HHH', 0, 1, len(ent)), b''
    for n, b in ent:
        head += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(b), off + len(body)); body += b
    open(os.path.join(D, name + '.ico'), 'wb').write(head + body)
    if name.endswith('-setup'): open(os.path.join(D, name + '.png'), 'wb').write(png(ims[256]))
    if name.endswith('-uninstall'): continue                # Linux has no uninstaller program
    for n in PNG:
        p = os.path.join(D, 'hicolor', f'{n}x{n}', 'apps'); os.makedirs(p, exist_ok=True)
        open(os.path.join(p, name + '.png'), 'wb').write(png(ims[n]))
    p = os.path.join(D, 'hicolor', 'scalable', 'apps'); os.makedirs(p, exist_ok=True)
    shutil.copyfile(os.path.join(D, f), os.path.join(p, name + '.svg'))
    if name.endswith('-manager'):
        px = struct.unpack('<4096I', ims[64].tobytes('raw', 'BGRA'))
        rows = ',\n'.join(','.join(f'0x{v:x}' for v in px[i:i + 16]) for i in range(0, 4096, 16))
        open(os.path.join(D, '..', '..', 'src', 'host', 'win_icon.h'), 'w').write(
            f'/* made by tools/make-icons.py from resources/icons/{f} — 64×64 ARGB */\n#pragma once\nstatic const unsigned int win_icon_argb[64 * 64] = {{\n{rows}\n}};\n')
