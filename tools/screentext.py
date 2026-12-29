#!/usr/bin/env python3
"""텍스트 모드 스크린샷에서 «화면에 실제로 있는 바이트» 를 복원한다.

720x400 텍스트 모드가 1280x800 안에 1:1 로 중앙 배치되므로, 9x16 셀의 앞 8열을
VBIOS 의 8x16 ROM 폰트와 대조하면 코드 페이지 값이 그대로 나온다.  한글은 EUC-KR
2 바이트가 CP437 글리프 두 개로 그려진 것이므로, 복원한 바이트열을 EUC-KR 로 디코드하면
원래 메시지가 된다.
"""
import os, sys
from PIL import Image

ROM  = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../build/trio64vbios-64k.bin")
BASE = 0x8840
d = open(ROM, "rb").read()
font = [d[BASE + c*16 : BASE + c*16 + 16] for c in range(256)]

im = Image.open(sys.argv[1]).convert("L")
W, H = im.size
ox, oy = (W - 720)//2, (H - 400)//2
px = im.load()

def cell_bits(cx, cy):
    bits = []
    for r in range(16):
        v = 0
        for c in range(8):
            v = (v << 1) | (1 if px[ox + cx*9 + c, oy + cy*16 + r] > 96 else 0)
        bits.append(v)
    return bytes(bits)

def best(b):
    bo, bs = 0x20, -1
    for c in range(256):
        s = sum(bin(~(b[r] ^ font[c][r]) & 0xFF).count("1") for r in range(16))
        if s > bs: bs, bo = s, c
    return bo, bs

for cy in range(25):
    raw = bytearray()
    for cx in range(80):
        code, score = best(cell_bits(cx, cy))
        raw.append(code)
    if all(c in (0x20, 0x00) for c in raw):
        continue
    line = bytes(raw).rstrip(b" ")
    try:
        txt = line.decode("euc-kr")
    except UnicodeDecodeError:
        txt = line.decode("euc-kr", errors="replace")
    print(f"{cy:2d}| {txt}")
    print(f"  | hex {line.hex()}")
