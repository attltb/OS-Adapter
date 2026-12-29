#!/usr/bin/env python3
"""Contact sheet: every step a scenario draws, both axes, on one page.

279 frame pairs is far past what anyone opens one at a time, and the question
"what is this test actually drawing?" is answered by seeing the whole run at
once — a step that draws nothing, a step that draws the same thing as the step
before it, a mode that never took effect, all of those are obvious in a strip
and invisible in a table of hashes.

Each row is one step: ours, the oracle, and the difference mask when they
disagree.  Rows that differ are marked, so the sheet doubles as the index into
which single frame is worth opening full size.

    tools/frame-sheet.py clsbisec
    tools/frame-sheet.py --all -o build/frames/sheets
"""

import argparse
import glob
import json
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

THUMB_W = 300           # per-panel width; three panels plus a label gutter
GUTTER = 78
PAD = 6
BG = (24, 24, 28)
FG = (232, 232, 236)
HOT = (255, 96, 96)


def load_axis(d):
    p = os.path.join(d, "frames.json")
    if not os.path.exists(p):
        return None
    with open(p) as f:
        man = json.load(f)
    return {k: v for k, v in man.items()
            if os.path.exists(os.path.join(d, k + ".png"))}


def panel(png, w, h, box_w, box_h):
    """Thumbnail letterboxed into a fixed box so rows line up."""
    im = Image.open(png).convert("RGB")
    im = im.crop((0, 0, min(w, im.width), min(h, im.height)))
    im.thumbnail((box_w, box_h), Image.NEAREST)
    out = Image.new("RGB", (box_w, box_h), BG)
    out.paste(im, ((box_w - im.width) // 2, (box_h - im.height) // 2))
    return out


def sheet(name, outdir):
    base = f"build/frames/{name}"
    A, B = load_axis(f"{base}/ours"), load_axis(f"{base}/86box")
    if not A or not B:
        print(f"{name}: no frames")
        return None

    stems = sorted(set(A) & set(B))
    if not stems:
        return None

    # Row height from the tallest aspect present, so a 320x200 and a 640x480
    # step share a grid without either being squashed.
    box_h = 0
    for s in stems:
        w, h = min(A[s]["img"][0], B[s]["img"][0]), min(A[s]["img"][1], B[s]["img"][1])
        box_h = max(box_h, int(THUMB_W * h / max(w, 1)))
    box_h = min(box_h, 240)

    rows = []
    for s in stems:
        w = min(A[s]["img"][0], B[s]["img"][0])
        h = min(A[s]["img"][1], B[s]["img"][1])
        pa = panel(f"{base}/ours/{s}.png", w, h, THUMB_W, box_h)
        pb = panel(f"{base}/86box/{s}.png", w, h, THUMB_W, box_h)

        na = np.asarray(pa.resize((w, h), Image.NEAREST))
        ia = np.asarray(Image.open(f"{base}/ours/{s}.png").convert("RGB"))[:h, :w]
        ib = np.asarray(Image.open(f"{base}/86box/{s}.png").convert("RGB"))[:h, :w]
        mask = ~(ia == ib).all(axis=2)
        frac = float(mask.mean())
        pd = Image.fromarray((mask.astype(np.uint8) * 255))
        pd = pd.convert("RGB")
        pd.thumbnail((THUMB_W, box_h), Image.NEAREST)
        box = Image.new("RGB", (THUMB_W, box_h), BG)
        box.paste(pd, ((THUMB_W - pd.width) // 2, (box_h - pd.height) // 2))

        label = f"{s}  {A[s]['img'][0]}x{A[s]['img'][1]}"
        if A[s]["img"] != B[s]["img"]:
            label += f"\n vs {B[s]['img'][0]}x{B[s]['img'][1]}"
        if frac:
            label += f"\n{frac*100:.1f}% diff"
        rows.append((label, pa, pb, box, frac))

    W = GUTTER + 3 * (THUMB_W + PAD) + PAD
    H = 30 + len(rows) * (box_h + PAD) + PAD
    sh = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(sh)
    d.text((PAD, 6), f"{name}    OURS    |    86Box ORACLE    |    DIFF", fill=FG)

    y = 30
    for label, pa, pb, pd, frac in rows:
        d.multiline_text((PAD, y + 4), label, fill=HOT if frac else FG, spacing=2)
        x = GUTTER
        for p in (pa, pb, pd):
            sh.paste(p, (x, y))
            x += THUMB_W + PAD
        y += box_h + PAD

    os.makedirs(outdir, exist_ok=True)
    out = os.path.join(outdir, f"{name}.png")
    sh.save(out)
    print(f"{out}  ({len(rows)} steps)")
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("scenario", nargs="*")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("-o", "--outdir", default="build/frames/sheets")
    args = ap.parse_args()

    names = args.scenario
    if args.all:
        names = sorted(os.path.basename(p) for p in glob.glob("build/frames/*")
                       if os.path.isdir(p) and os.path.basename(p) != "sheets")
    if not names:
        ap.error("need a scenario name or --all")

    for n in names:
        sheet(n, args.outdir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
