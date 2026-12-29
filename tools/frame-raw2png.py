#!/usr/bin/env python3
"""Turn the guest's frame dumps (F<nn>.RAW) into PNGs you can look at.

The scenario writes these with vga_dump.h through the unit tester's READ_RECT
command, so the bytes here are the same snapshot the screen CRC was computed
over — the picture and the hash cannot disagree about what was on screen.

Layout (little-endian), then raw B,G,R,X rows — the image rectangle since
version 2, the whole overscan rectangle in version 1:

    0  4  magic "OSAF"
    4  2  version
    6  2  step
    8 12  dims: image w,h / overscan w,h / image x,y

The X byte is 0 for a real pixel and 0xFF for one the device considered outside
the raster.  A dump of the whole overscan rectangle should contain none of the
latter, so any at all is reported rather than quietly rendered as black.

    tools/frame-raw2png.py build/frames/ours/F05.RAW
    tools/frame-raw2png.py build/frames/ours/*.RAW -o build/frames/ours
"""

import argparse
import json
import os
import struct
import sys

from PIL import Image

HDR = 20


def load(path):
    with open(path, "rb") as f:
        blob = f.read()

    if len(blob) < HDR or blob[:4] != b"OSAF":
        raise ValueError(f"{path}: not a frame dump (bad magic)")

    ver, step = struct.unpack_from("<HH", blob, 4)
    dims = struct.unpack_from("<6H", blob, 8)
    img_w, img_h, over_w, over_h, img_x, img_y = dims

    # v2 carries the image rectangle; v1 carried the whole overscan.  Falling
    # back on the byte count as well means an old dump still renders.
    pw, ph = (img_w, img_h) if ver >= 2 else (over_w, over_h)
    if len(blob) - HDR == over_w * over_h * 4:
        pw, ph = over_w, over_h
    elif len(blob) - HDR == img_w * img_h * 4:
        pw, ph = img_w, img_h
    want = pw * ph * 4
    got = len(blob) - HDR
    if got != want:
        # A short file means the run was cut off mid-dump.  Render what arrived
        # rather than refusing — a truncated frame still shows where it got to.
        print(f"  {os.path.basename(path)}: truncated, {got}/{want} bytes",
              file=sys.stderr)

    px = blob[HDR:HDR + min(got, want)]
    if len(px) < want:
        px = px + b"\x00" * (want - len(px))

    # B,G,R,X -> RGB.  PIL's BGRX raw decoder consumes the 4th byte as padding,
    # so the target mode is RGB (not RGBA) and no per-pixel Python is needed.
    im = Image.frombytes("RGB", (pw, ph), px, "raw", "BGRX")

    oor = px[3::4].count(0xFF)
    return {
        "step": step, "ver": ver, "img": (img_w, img_h), "over": (over_w, over_h),
        "off": (img_x, img_y), "image": im.convert("RGB"), "oor": oor,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("raw", nargs="+", help="F<nn>.RAW dumps")
    ap.add_argument("-o", "--outdir", help="where to write PNGs (default: alongside)")
    ap.add_argument("--crop", action="store_true",
                    help="crop to the active image using the dims in the header")
    args = ap.parse_args()

    print(f"{'file':14s} {'step':>4s} {'image':>10s} {'overscan':>10s} "
          f"{'offset':>9s}  out-of-range")
    rc = 0
    # The dims are needed again later to align the two axes (their image origins
    # differ), and the PNG cannot carry them.  A manifest beside the images
    # keeps the geometry with the pictures instead of in someone's head.
    manifest = {}
    for path in args.raw:
        try:
            fr = load(path)
        except (OSError, ValueError) as e:
            print(f"  {e}", file=sys.stderr)
            rc = 1
            continue

        im = fr["image"]
        if args.crop:
            x, y = fr["off"]
            w, h = fr["img"]
            if w and h and x + w <= im.width and y + h <= im.height:
                im = im.crop((x, y, x + w, y + h))

        outdir = args.outdir or os.path.dirname(path) or "."
        os.makedirs(outdir, exist_ok=True)
        out = os.path.join(outdir,
                           os.path.splitext(os.path.basename(path))[0] + ".png")
        im.save(out)

        manifest[os.path.splitext(os.path.basename(out))[0]] = {
            "step": fr["step"], "img": list(fr["img"]),
            "over": list(fr["over"]), "off": list(fr["off"]), "oor": fr["oor"],
        }
        print(f"{os.path.basename(path):14s} {fr['step']:4d} "
              f"{fr['img'][0]:5d}x{fr['img'][1]:<4d} "
              f"{fr['over'][0]:5d}x{fr['over'][1]:<4d} "
              f"{fr['off'][0]:4d},{fr['off'][1]:<4d} "
              f"{fr['oor'] if fr['oor'] else '-':>12}")

    if manifest:
        mdir = args.outdir or os.path.dirname(args.raw[0]) or "."
        with open(os.path.join(mdir, "frames.json"), "w") as f:
            json.dump(manifest, f, indent=1, sort_keys=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
