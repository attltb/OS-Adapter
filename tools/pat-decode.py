#!/usr/bin/env python3
"""Read the test pattern's self-labels out of a frame and say where things sat.

The pattern draws each 51x37 block's column and row as two glyphs (vga_pat.h),
so a frame states its own coordinates.  This reads them back.

That is the difference between a detector and a witness.  "48% of pixels differ"
is a detector; decoding the labels turns the same frame into

    block 4 is at x=45 where it should be at x=206  ->  displaced -161, wrapping

which is a measurement, and it is what isolated the start-address unit defect in
one pass: the oracle moved (-1,-2) per step while we moved (+158,-1)/(-162,0),
a 4x difference that reads straight off as "dword units versus byte units".

Two modes:

    tools/pat-decode.py <frame.png>                 what this frame says
    tools/pat-decode.py <a.png> <b.png>             how b is displaced from a

Scale is detected, not assumed: mode 13h scans out at 640x400 for a 320x200
pattern, so the glyphs come back doubled.  Whichever of 1x/2x yields more whole
labels wins — guessing from the image size would be wrong for a mode whose
raster we are in the middle of doubting.
"""

import argparse
import re
import sys
from collections import Counter

import numpy as np
from PIL import Image

HDR = "tools/tests/device/vga_pat.h"
CH = "0123456789ABCDEFGHIJKL"


def load_pattern_consts(path=HDR):
    """Take the geometry from the header, so the tool cannot drift from what
    the guest actually drew."""
    src = open(path).read()
    font = [[int(v) for v in re.findall(r"\d+", m)]
            for m in re.findall(r"\{([^}]*)\},\s*/\*", src)]
    font = [f for f in font if len(f) == 6][:22]
    g = lambda n, d: int(re.search(rf"#define {n}\s+(\d+)", src).group(1)) if \
        re.search(rf"#define {n}\s+(\d+)", src) else d
    return font, g("PAT_BW", 51), g("PAT_BH", 37), \
        g("PAT_LBL_X", 5), g("PAT_LBL_Y", 7), g("PAT_SCALE", 2)


def templates(font, scale, margin=0):
    """Glyph plus its cleared margin.

    Glyph-only templates match up to `margin` pixels early: the margin is
    background, so a glyph whose left column is blank also matches one step to
    the left.  That showed up as a constant (-2,-2) on every label — harmless
    when comparing two frames, since it cancels, but wrong when a single frame
    is checked against where the pattern PUT the block.  Including the margin
    pins the match.
    """
    out = []
    gw, gh = 4 * scale + 2 * margin, 6 * scale + 2 * margin
    for g in range(len(font)):
        t = np.zeros((gh, gw), dtype=bool)
        for gy in range(6):
            for gx in range(4):
                if (font[g][gy] >> (3 - gx)) & 1:
                    t[margin + gy * scale:margin + (gy + 1) * scale,
                      margin + gx * scale:margin + (gx + 1) * scale] = True
        out.append(t)
    return out


def find_labels(img, T, scale, margin=0):
    """Every position where a glyph matches EXACTLY, then pairs 10px apart."""
    br = img.astype(np.int32).sum(axis=2) > 500
    H, W = br.shape
    gh, gw = T[0].shape
    if H <= gh or W <= gw:
        return {}
    pos = {}
    for g, t in enumerate(T):
        acc = np.zeros((H - gh, W - gw), dtype=np.int32)
        for dy in range(gh):
            for dx in range(gw):
                acc += (br[dy:dy + H - gh, dx:dx + W - gw] == t[dy, dx])
        for y, x in np.argwhere(acc == gh * gw):
            pos[(int(x), int(y))] = g
    out = {}
    step = 5 * scale          # glyph pitch inside a label: 4 wide + a 1px gap
    for (x, y), g in pos.items():
        partner = (x + step, y)
        if partner in pos:
            out[CH[g] + CH[pos[partner]]] = (x + margin, y + margin)
    return out


def decode(path, consts):
    font, bw, bh, lx, ly, scale = consts
    im = np.asarray(Image.open(path).convert("RGB"))
    best = None
    for step in (1, 2):
        sub = im[::step, ::step]
        labels = find_labels(sub, templates(font, scale), scale)
        if best is None or len(labels) > len(best[1]):
            best = (step, labels, sub.shape)
    return best


def ideal(label, bw, bh, lx, ly):
    """Where the pattern PUT that block, if nothing moved it."""
    c, r = CH.index(label[0]), CH.index(label[1])
    return c * bw + lx, r * bh + ly


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("frame", nargs="+")
    ap.add_argument("--header", default=HDR)
    args = ap.parse_args()

    consts = load_pattern_consts(args.header)
    font, bw, bh, lx, ly, scale = consts

    decoded = []
    for f in args.frame[:2]:
        step, labels, shape = decode(f, consts)
        # Keep only labels on the dominant grid alignment.  Two things fall out
        # together: the step-number label, which is drawn at a fixed screen
        # position rather than in a block and decodes as a phantom block, and
        # any single mis-decode.  The alignment is taken from the data, not
        # assumed, because the detector carries a constant bias — a glyph whose
        # left column is blank also matches a step early — and a bias shared by
        # every label is not a displacement.
        if labels:
            phase = Counter(((x % bw), (y % bh)) for x, y in labels.values())
            (px, py), _ = phase.most_common(1)[0]
            labels = {k: v for k, v in labels.items()
                      if v[0] % bw == px and v[1] % bh == py}
        decoded.append((f, step, labels))
        print(f"{f}: {shape[1]}x{shape[0]} at 1/{step}, {len(labels)} labels")
        if not labels:
            print("  (none — wrong mode, or the pattern was not drawn)")

    if len(decoded) == 1:
        _, _, L = decoded[0]
        if not L:
            return 0
        raw = Counter()
        for k, (x, y) in L.items():
            ix, iy = ideal(k, bw, bh, lx, ly)
            raw[(x - ix, y - iy)] += 1
        (bx, by), nb = raw.most_common(1)[0]
        print(f"\n기준선 (최빈 정렬, 검출기 편향 포함): ({bx:+d},{by:+d}) x{nb}")
        print("블록별 기준선 대비 편차 — 전부 0 이면 배치가 균일하다:")
        odd = [(k, L[k][0] - ideal(k, bw, bh, lx, ly)[0] - bx,
                   L[k][1] - ideal(k, bw, bh, lx, ly)[1] - by) for k in sorted(L)]
        odd = [t for t in odd if t[1] or t[2]]
        if not odd:
            print(f"  균일 — {len(L)} 블록 전부 (0,0)")
        else:
            for k, dx, dy in odd[:12]:
                print(f"  {k}  ({dx:+d},{dy:+d})")
            print(f"  ★{len(odd)} / {len(L)} 블록이 어긋나 있다")
        return 0

    (fa, _, A), (fb, _, B) = decoded
    common = sorted(set(A) & set(B))
    print(f"\n공통 라벨 {len(common)}  —  두 번째가 첫 번째 대비 얼마나 움직였나")
    if not common:
        print("  (겹치는 라벨 없음: 배치가 통째로 달라 라벨 단위 비교가 성립하지 않는다)")
        return 0
    off = Counter((B[k][0] - A[k][0], B[k][1] - A[k][1]) for k in common)
    for (dx, dy), n in off.most_common(5):
        print(f"  (dx={dx:+d},dy={dy:+d})  x{n}")
    if len(off) > 1:
        print("  ★변위가 하나가 아니다 — 되감김이나 부분 이동."
              " 균일 이동이면 값이 하나로 나온다.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
