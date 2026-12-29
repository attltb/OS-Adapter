#!/usr/bin/env python3
# xwd2png.py <in.xwd> <out.png> — xwd (ZPixmap · 24/32 bpp) 를 PNG 로 (ImageMagick 없이 · DOSBox-X 축 화면 · 12-14)
import struct, sys
from PIL import Image
d = open(sys.argv[1], 'rb').read()
h = struct.unpack('>25I', d[:100])
hsize, fmt, depth, w, ht = h[0], h[2], h[3], h[4], h[5]
byte_order, bpp, bpl, ncolors = h[7], h[11], h[12], h[19]
if fmt != 2 or bpp not in (24, 32): sys.exit('xwd2png: ZPixmap 24/32 bpp 만')
off = hsize + ncolors * 12
raw = d[off:off + bpl * ht]
mode = ('BGRX' if byte_order == 0 else 'XRGB') if bpp == 32 else ('BGR' if byte_order == 0 else 'RGB')
Image.frombuffer('RGB', (w, ht), raw, 'raw', mode, bpl, 1).save(sys.argv[2])
