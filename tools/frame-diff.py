#!/usr/bin/env python3
"""Compare the two axes' frames and say HOW they differ, not just that they do.

Input is what tools/vga-frames.sh produced: build/frames/<scenario>/{ours,86box}
with the PNGs and the frames.json manifest beside them.

Alignment is at IDENTICAL SNAPSHOT COORDINATES, and that was worth measuring
rather than assuming.  86Box reports an image offset of (8,7) or (9,7) while we
report (0,0), which looks like it demands a shift — but cropping each axis at
its own reported origin makes a text frame differ in 16379 pixels, and comparing
both at (0,0) makes the same frame differ in ZERO.  The reported offset
describes where 86Box places the image inside its larger overscan buffer; the
readable pixels are anchored at (0,0) on both axes.  So the rectangle every
scenario already asks for, (0,0) sized to the image, is the right one.

The comparison is bounded to the smaller of the two image rectangles, which also
keeps it clear of the right/bottom edge where the oracle has no readable data.

Having aligned them, a bare "48% of pixels differ" is still only a detector.  So
each differing pair is put to a small family of explanations — is it shifted? is
it scaled? is it repeated? — and the best-fitting one is named.  A verdict of
"shifted by (dx,dy)" is a lead; "no simple transform" says the difference is in
the content and a human should look.

    tools/frame-diff.py clsbisec
    tools/frame-diff.py --all
    tools/frame-diff.py clsbisec --step 05 --save build/frames/clsbisec/diff
"""

import argparse
import glob
import json
import os
import sys

import numpy as np
from PIL import Image

# How far a proposed translation may be before it is treated as a coincidence.
# Real offset bugs are small — a border width, a row, a plane stride.
SHIFT = 64


def load_axis(d):
    mpath = os.path.join(d, "frames.json")
    if not os.path.exists(mpath):
        return None
    with open(mpath) as f:
        man = json.load(f)
    out = {}
    for stem, meta in man.items():
        png = os.path.join(d, stem + ".png")
        if not os.path.exists(png):
            continue
        out[stem] = (meta, png)
    return out


def active(meta, png, w, h):
    """The image rectangle at snapshot origin — see the note above on alignment."""
    im = np.asarray(Image.open(png).convert("RGB"))
    if h > im.shape[0] or w > im.shape[1]:
        return None
    return im[:h, :w]


def best_shift(a, b):
    """Best pure translation of b that explains a.

    Phase correlation, not a search.  Scanning +-40 pixels in both axes means
    6561 candidates against a quarter-million pixels each, which does not
    finish; one FFT proposes the displacement directly and then a single exact
    comparison decides whether it is real.  Proposing and verifying beats
    enumerating whenever the verification is decisive, and here it is: either
    the shifted images match pixel for pixel or they do not.
    """
    ga = a.astype(np.float64).mean(axis=2)
    gb = b.astype(np.float64).mean(axis=2)
    ga -= ga.mean()
    gb -= gb.mean()
    if not ga.any() or not gb.any():
        return 0.0, 0, 0

    F = np.fft.fft2(ga) * np.conj(np.fft.fft2(gb))
    mag = np.abs(F)
    mag[mag == 0] = 1.0
    corr = np.abs(np.fft.ifft2(F / mag))          # phase correlation

    h, w = corr.shape
    dy, dx = np.unravel_index(int(np.argmax(corr)), corr.shape)
    if dy > h // 2:
        dy -= h
    if dx > w // 2:
        dx -= w
    if abs(dx) > SHIFT or abs(dy) > SHIFT:
        return 0.0, 0, 0

    return exact_match(a, b, dx, dy), int(dx), int(dy)


def exact_match(a, b, dx, dy):
    """Fraction of pixels that agree once b is displaced by (dx,dy)."""
    h, w, _ = a.shape
    hh, ww = h - abs(dy), w - abs(dx)
    if hh <= 0 or ww <= 0:
        return 0.0
    ay0, by0 = max(0, dy), max(0, -dy)
    ax0, bx0 = max(0, dx), max(0, -dx)
    sa = a[ay0:ay0 + hh, ax0:ax0 + ww]
    sb = b[by0:by0 + hh, bx0:bx0 + ww]
    return float((sa == sb).all(axis=2).mean())


def classify(a, b):
    """Name the relationship between two aligned images."""
    if a.shape != b.shape:
        return f"치수 불일치 {a.shape[1]}x{a.shape[0]} vs {b.shape[1]}x{b.shape[0]}", 1.0

    same = (a == b).all(axis=2)
    frac = 1.0 - float(same.mean())
    if frac == 0.0:
        return "동일", 0.0

    m, dx, dy = best_shift(a, b)
    if (dx or dy) and m > 0.98:
        return f"평행이동 ({dx:+d},{dy:+d}) 일치 {m*100:.1f}%", frac

    # Horizontal / vertical doubling: does one axis's image match the other
    # stretched or squeezed by 2?  Cheap to test and it is the shape the
    # "shrunk and repeated" family takes.
    h, w, _ = a.shape
    for name, cand in (
        ("가로 2배확대", np.repeat(b[:, : w // 2], 2, axis=1)),
        ("가로 2배축소", np.repeat(b, 2, axis=1)[:, :w]),
        ("세로 2배확대", np.repeat(b[: h // 2, :], 2, axis=0)),
        ("가로 2회반복", np.tile(b[:, : w // 2], (1, 2))),
    ):
        if cand.shape == a.shape:
            mm = float((a == cand).all(axis=2).mean())
            if mm > 0.95:
                return f"{name} 일치 {mm*100:.1f}%", frac

    rows = np.where(~same.all(axis=1))[0]
    cols = np.where(~same.all(axis=0))[0]
    return (f"단순변환 없음 (다른 행 {rows.min()}..{rows.max()}, "
            f"열 {cols.min()}..{cols.max()})"), frac


def run(name, only=None, save=None):
    base = f"build/frames/{name}"
    A = load_axis(f"{base}/ours")
    B = load_axis(f"{base}/86box")
    if not A or not B:
        print(f"{name}: 프레임 없음 "
              f"(ours={'있음' if A else '없음'} 86box={'있음' if B else '없음'})")
        return 0

    print(f"=== {name}")
    ndiff = 0
    for stem in sorted(set(A) & set(B)):
        if only and stem[1:] != only:
            continue
        ma, pa = A[stem]
        mb, pb = B[stem]
        w = min(ma["img"][0], mb["img"][0])
        h = min(ma["img"][1], mb["img"][1])
        ia, ib = active(ma, pa, w, h), active(mb, pb, w, h)
        if ia is None or ib is None:
            print(f"  {stem}  헤더 치수가 스냅샷을 벗어남")
            continue

        verdict, frac = classify(ia, ib)
        geom = ""
        if ma["img"] != mb["img"]:
            geom = f"  [지오메트리 {ma['img'][0]}x{ma['img'][1]} vs {mb['img'][0]}x{mb['img'][1]}]"
        flag = " " if frac == 0 else "!"
        print(f" {flag}{stem}  {frac*100:5.2f}%  {verdict}{geom}")
        if frac:
            ndiff += 1
        if save and frac and ia.shape == ib.shape:
            os.makedirs(save, exist_ok=True)
            d = (~(ia == ib).all(axis=2)).astype(np.uint8) * 255
            Image.fromarray(d).save(os.path.join(save, f"{stem}.diff.png"))
    print(f"  → {ndiff} / {len(set(A) & set(B))} 단계가 다름")
    return ndiff


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("scenario", nargs="*")
    ap.add_argument("--all", action="store_true", help="every scenario under build/frames")
    ap.add_argument("--step", help="only this step label, e.g. 05")
    ap.add_argument("--save", help="write difference masks here")
    args = ap.parse_args()

    names = args.scenario
    if args.all:
        names = sorted(os.path.basename(p) for p in glob.glob("build/frames/*")
                       if os.path.isdir(p))
    if not names:
        ap.error("scenario 또는 --all 필요")

    for n in names:
        run(n, args.step, args.save)
    return 0


if __name__ == "__main__":
    sys.exit(main())
