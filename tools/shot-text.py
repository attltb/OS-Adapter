#!/usr/bin/env python3
"""Decode a VGA text-mode screenshot back into text.

WHY.  The 86Box axis has no console — its only output is the screen, so every
comparison so far ended with a human reading hex out of a PNG.  One app is fine;
eight apps at twenty rows and two CRCs each is three hundred transcriptions, and
that is a defect generator, not a measurement.

This is not OCR.  A text-mode screen is a grid of cells, each one a glyph from a
known 8x16 font drawn in two colours, so every cell can be matched EXACTLY
against the font table — a cell either is a glyph bitmap or it is not.  The font
comes from the project's own copy of the standard IBM VGA font
(src/guest/vga/vga_fonts.c, vgafont16), which is what both BIOSes use for
printable ASCII.

    tools/shot-text.py build/verify/a_pop.86box.png
    tools/shot-text.py shot.png --grep '^\\[APPSCEN\\]'

Validate it before trusting it: run it on OUR axis's screenshot, where the same
report also exists in the log, and diff.  `--selftest ours.png ours.txt` does
exactly that.
"""

import argparse
import re
import sys

FONT_C = "src/guest/vga/vga_fonts.c"


def load_font16(path):
    """Parse `const UINT8 vgafont16[256 * 16] = { ... };` into 256 bitmaps."""
    src = open(path, encoding="utf-8", errors="replace").read()
    start = src.index("vgafont16")
    body = src[src.index("{", start) + 1: src.index("};", start)]
    vals = [int(v, 16) for v in re.findall(r"0x([0-9a-fA-F]{2})", body)]
    if len(vals) < 256 * 16:
        raise SystemExit("font table short: %d bytes" % len(vals))
    return [tuple(vals[c * 16:(c + 1) * 16]) for c in range(256)]


def decode(png, font, cell_w=9, cell_h=16):
    from PIL import Image

    img = Image.open(png).convert("RGB")
    w, h = img.size
    cols, rows = w // cell_w, h // cell_h
    px = img.load()

    # The glyph is in columns 0..7 of each cell; column 8 is padding (replicated
    # only for the line-drawing range, which a report never uses).
    table = {}
    for code, bits in enumerate(font):
        table.setdefault(bits, code)

    out = []
    for r in range(rows):
        line = []
        for c in range(cols):
            x0, y0 = c * cell_w, r * cell_h
            # Two colours per cell; the more common one is the background.
            hist = {}
            for y in range(cell_h):
                for x in range(8):
                    p = px[x0 + x, y0 + y]
                    hist[p] = hist.get(p, 0) + 1
            if len(hist) == 1:
                line.append(" ")
                continue
            bg = max(hist, key=hist.get)
            bits = []
            for y in range(cell_h):
                b = 0
                for x in range(8):
                    if px[x0 + x, y0 + y] != bg:
                        b |= 0x80 >> x
                bits.append(b)
            code = table.get(tuple(bits))
            if code is None:
                line.append("�")           # unmatched cell — say so loudly
            elif 32 <= code < 127:
                line.append(chr(code))
            elif code == 0:
                line.append(" ")
            else:
                line.append("�")
        out.append("".join(line).rstrip())
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("png", nargs="?")
    ap.add_argument("--font", default=FONT_C)
    ap.add_argument("--grep", help="keep only lines matching this regex")
    ap.add_argument("--selftest", nargs=2, metavar=("PNG", "TXT"),
                    help="decode PNG and require every TXT line to appear in it")
    args = ap.parse_args()

    font = load_font16(args.font)

    if args.selftest:
        png, txt = args.selftest
        got = decode(png, font)
        want = [l.rstrip() for l in open(txt, encoding="utf-8", errors="replace")
                if l.strip()]
        joined = "\n".join(got)
        missing = [l for l in want if l.strip() and l not in joined]
        print("decoded %d rows; %d/%d reference lines found"
              % (len(got), len(want) - len(missing), len(want)))
        for m in missing[:10]:
            print("  MISSING:", m)
        return 1 if missing else 0

    if not args.png:
        ap.error("need a PNG (or --selftest)")

    rows = decode(args.png, font)
    # A guest line longer than 80 columns occupies TWO screen rows, and the
    # continuation carries no tag — filtering by tag alone silently truncates
    # every long line at column 80 (measured: srfeat's CRCs came out as "crc=3").
    # Rejoin first, then filter.  Same lesson as vga-report.py on our own axis.
    logical = []
    for r in rows:
        if r.startswith("[") or not logical:
            logical.append(r)
        else:
            logical[-1] += r
    for line in logical:
        if args.grep and not re.search(args.grep, line):
            continue
        print(line.rstrip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
