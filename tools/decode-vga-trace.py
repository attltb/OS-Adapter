#!/usr/bin/env python3
"""decode-vga-trace.py — read a VGATRACE.BIN and say what the workload did.

This is the readable spec for the record format written by
src/guest/vga/vga_trace.c.  Two output modes:

  --dump      every record in order (raw evidence)
  (default)   the COVERAGE REPORT: the distinct feature values the workload
              actually used.  That report is the input to the device
              verifier's scenario list — the scenarios are derived from what
              apps do, not from a feature list somebody wrote from memory.

The report deliberately separates things that look alike in a register dump
but are different device features:

  * a CRTC write at line 0 (vblank)  vs  the same write mid-frame.  The first
    is a page flip / pan; the second is a split-screen or raster effect and
    needs a raster-anchored replay.  They are counted separately.
  * VRAM access CLASSES — the (write mode, chain, map mask, bit mask, ROP,
    set/reset...) tuple that decides how a byte becomes pixels.  Two apps with
    the same class exercise the same path; one scenario covers both.
  * the render path the device chose per frame, including which of the two
    Cirrus VRAM representations served it.

Usage:
  tools/decode-vga-trace.py VGATRACE.BIN [--dump] [--phase N] [--top N]
"""

import struct
import sys
from collections import Counter, defaultdict

HDR = struct.Struct("<4sIIIIIII")
REC = struct.Struct("<QIHBBIIII")

REGW, DACBURST, POLL, VRAM, VSPAN, MODE, BLT, FRAME, NOTE, RUN, MAP = range(1, 12)

KIND = {
    0: "none", 1: "s3", 2: "vbe", 3: "cirrus.text",
    4: "cirrus.planar16/IL", 5: "cirrus.planar16/LEGACY",
    6: "cirrus.packed8/IL", 7: "cirrus.packed8/LEGACY",
    8: "cirrus.packedSVGA", 9: "vga.gfx", 10: "vga.text",
}

# Register files, by the data port the write went to.
PORTF = {
    0xC5: "SR", 0xCF: "GR", 0xD5: "CR", 0xB5: "CR",
    0xC0: "AR", 0xC2: "MISC", 0xC6: "PELMASK", 0xC7: "PELRD",
    0xC8: "PELWR", 0xC9: "PELDATA", 0xC4: "SRIDX", 0xCE: "GRIDX",
    0xD4: "CRIDX", 0xB4: "CRIDX", 0xCC: "MISCR", 0xDA: "FCR", 0xBA: "FCR",
}

# CRTC registers whose mid-frame rewrite is a raster effect rather than a
# configuration change.  (Start address hi/lo, preset row scan, line compare,
# offset, overflow — the classic split/scroll set.)
RASTER_CR = {0x0C, 0x0D, 0x08, 0x18, 0x13, 0x07, 0x09}


def unpack_vram_key(b, d):
    return {
        "write_mode": b & 3,
        "shift_reg": (b >> 2) & 3,
        "chain4": (b >> 4) & 1,
        "chain_oe": (b >> 5) & 1,
        "odd_even": (b >> 6) & 1,
        "map_mode": (b >> 7) & 3,
        "map_mask": (b >> 9) & 0xF,
        "set_reset": (b >> 13) & 0xF,
        "en_sr": (b >> 17) & 0xF,
        "rop": (b >> 21) & 3,
        "rotate": (b >> 23) & 7,
        "read_mode": (b >> 26) & 1,
        "read_map": (b >> 27) & 3,
        "bitmask": d & 0xFF,
    }


def class_str(k):
    """One line naming the device path a scenario has to reproduce."""
    bits = [f"wm{k['write_mode']}"]
    # ALPHANUMERIC (GR06 bit 0 clear).  Not in the recorder's class key — it is
    # read off the aperture-mapping records instead (see collect) — but it
    # belongs in the class NAME, because it decides how the same write becomes
    # pixels just as much as the write mode does.  Without it the runner had to
    # guess, and guessed `graphics` for everything: TB35 loads a font into
    # plane 2 WITHOUT leaving text mode, and the scenario reproduced that in
    # graphics mode 0Dh, so the half that matters — the text scan-out consuming
    # the glyphs — was never exercised (docs/device/DESIGN-VGA-VERIFIER.md, the
    # "클래스 키에 alpha/graphics 가 없다" limitation).
    #
    # Present = alphanumeric, absent = graphics, which is how every other flag
    # in this name reads.
    if k.get("alpha") == 0:
        bits.append("alpha")
    if k["shift_reg"] == 1:
        bits.append("shift.cga")
    elif k["shift_reg"] == 2:
        bits.append("shift.256")
    if k["chain4"]:
        bits.append("chain4")
    if k["chain_oe"]:
        bits.append("chainOE")
    if k["odd_even"]:
        bits.append("oe")
    bits.append(f"map={k['map_mode']}")
    bits.append(f"mask={k['map_mask']:x}")
    if k["en_sr"]:
        bits.append(f"sr={k['set_reset']:x}/{k['en_sr']:x}")
    if k["rop"]:
        bits.append(["", "and", "or", "xor"][k["rop"]])
    if k["rotate"]:
        bits.append(f"rot{k['rotate']}")
    if k["read_mode"]:
        bits.append("rdcmp")
    # The bit mask is a FEATURE, not 256 features.  GUI drawing varies it per
    # edge pixel (NeoPaint alone produced ~200 distinct values), which would
    # bury the class list in near-duplicates while saying only "partial masks
    # are used".  Bucket it; the raw value stays in the trace for anyone who
    # needs it.
    bm = k["bitmask"]
    bits.append("bm=00" if bm == 0 else "bm=ff" if bm == 0xFF else "bm=partial")
    return " ".join(bits)


def load(path):
    raw = open(path, "rb").read()
    magic, ver, rsz, ring, total, tsc_us, _, _ = HDR.unpack_from(raw, 0)
    if magic != b"VGTR":
        sys.exit(f"{path}: not a VGA trace (magic {magic!r})")
    if rsz != REC.size:
        sys.exit(f"{path}: record size {rsz} != decoder's {REC.size}")
    n = (len(raw) - HDR.size) // rsz
    recs = [REC.unpack_from(raw, HDR.size + i * rsz) for i in range(n)]
    if total > ring:                       # wrapped: rotate into time order
        cut = total % ring
        recs = recs[cut:] + recs[:cut]
    return recs, total, ring, tsc_us


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    opts = [a for a in sys.argv[1:] if a.startswith("--")]
    if not args:
        sys.exit(__doc__)
    recs, total, ring, tsc_us = load(args[0])
    top = 40
    for o in opts:
        if o.startswith("--top="):
            top = int(o.split("=")[1])

    if total > ring:
        print(f"!! ring wrapped: {total} records recorded, oldest "
              f"{total - ring} lost — shorten the recording or grow VGATR_N\n")

    if "--dump" in opts:
        for tsc, frame, line, typ, a, b, c, d, _ in recs:
            ln = "----" if line >= 0xFFFE else f"{line:4d}"
            if typ == REGW:
                f = PORTF.get(a, f"{a:02x}")
                ix = "" if b > 0xFF else f"[{b:02x}]"
                print(f"f{frame:<6d} l{ln}  {f}{ix} <= {c:02x}")
            elif typ == DACBURST:
                print(f"f{frame:<6d} l{ln}  DAC[{b // 3}..] {c}B crc={d:08x}")
            elif typ == POLL:
                print(f"f{frame:<6d} l{ln}  poll 3{a:02X} x{c}")
            elif typ == VRAM:
                k = unpack_vram_key(b, d)
                print(f"f{frame:<6d} l{ln}  VRAM {c}B  {class_str(k)}")
            elif typ == VSPAN:
                print(f"f{frame:<6d} l{ln}    span {b:05x}..{c:05x}")
            elif typ == MODE:
                print(f"f{frame:<6d} l{ln}  MODE {b & 0xFFFF}x{b >> 16} "
                      f"{KIND.get(a, a)} bpp={c & 0xFF} flags={c >> 16:04x} "
                      f"vtotal={d}us")
            elif typ == FRAME:
                pass
            elif typ == NOTE:
                print(f"f{frame:<6d} ----  == NOTE {b} ==")
            elif typ == MAP:
                print(f"f{frame:<6d} l{ln}  MAP {'TRAP' if a & 1 else 'DIRECT'}"
                      f"{'+rd' if a & 2 else ''} flags={b:03x} mask={c:x}")
            elif typ == RUN:
                f = PORTF.get(a, f"{a:02x}")
                l1 = "----" if _ >= 0xFFFE else f"{_}"
                print(f"f{frame:<6d} l{ln}  {f}[{b:02x}] STORM x{c} "
                      f"any={d & 0xFF:02x} all={(d >> 8) & 0xFF:02x} "
                      f"first={(d >> 16) & 0xFF:02x} last={d >> 24:02x} "
                      f"lines {ln}..{l1}")
        return

    cov = collect(recs)
    report(cov, total, top)


def collect(recs):
    """Reduce a record list to the feature sets a scenario list is built from."""
    modes, classes, spans = [], Counter(), {}
    # Which mode was active when each class was exercised.  Without this a class
    # is a set of register values with no idea where it lived, and a catalogue
    # built from it can only guess a mode per format — so a bug that needs one
    # specific mode AND one specific write path together falls between the two
    # lists.  The trace has the answer in order; it just was not being kept.
    class_modes = defaultdict(Counter)
    cur_mode = None
    regs = defaultdict(Counter)          # file -> index -> count
    midframe = Counter()                 # (file, index) written while drawing
    dac_bursts, dac_bytes = 0, 0
    polls, frames = 0, 0
    ext_gr, ext_sr, ext_cr = set(), set(), set()
    height = 0
    last_class = None
    storms = {}
    maps = []
    cur_alpha = None          # GR06 bit 0 in force, from the MAP records
    alpha_guessed = 0         # bytes attributed with the fallback, not measured

    for tsc, frame, line, typ, a, b, c, d, _ in recs:
        if typ == MODE:
            modes.append((b & 0xFFFF, b >> 16, c & 0xFF, KIND.get(a, str(a)),
                          c >> 16, d))
            # Same key the generator dedups modes by, so the two agree.
            cur_mode = (b & 0xFFFF, b >> 16, KIND.get(a, str(a)), c >> 16)
            height = b >> 16
        elif typ == FRAME:
            frames += 1
        elif typ == POLL:
            polls += c
        elif typ == DACBURST:
            dac_bursts += 1
            dac_bytes += c
        elif typ == VRAM:
            k = unpack_vram_key(b, d)
            # GR06 bit 0 at the moment of the write.  The MAP record carries it
            # directly (it is one of the inputs to the trap decision) and is
            # emitted on every change, so the last one seen is the state in
            # force.  Before the first MAP — and in the two traces that have
            # none — fall back to the render kind the device reported for the
            # current mode, and COUNT that: a fallback is a weaker claim than a
            # measurement and the report says how many rows rest on one.
            if cur_alpha is not None:
                k["alpha"] = cur_alpha
            else:
                k["alpha"] = 0 if (cur_mode and "text" in cur_mode[2]) else 1
                alpha_guessed += c
            last_class = class_str(k)
            classes[last_class] += c
            spans.setdefault(last_class, [0xFFFFFFFF, 0])
            if cur_mode is not None:
                class_modes[last_class][cur_mode] += c
        elif typ == VSPAN:
            # Always emitted immediately after its VRAM record.
            s = spans.get(last_class)
            if s:
                s[0] = min(s[0], b)
                s[1] = max(s[1], c)
        elif typ == MAP:
            maps.append((a, b, c))
        elif typ == RUN:
            # A storm is a configuration cycle, not a raster effect: record it
            # as one covered feature with the value set it swept.
            f = PORTF.get(a, f"{a:02x}")
            if f == "GR" and b == 0x06:
                cur_alpha = (d >> 24) & 1        # the storm's LAST value
            regs[f][b] += c
            storms[(f, b)] = (storms.get((f, b), (0, 0))[0] + c,
                              storms.get((f, b), (0, 0))[1] | (d & 0xFF))
        elif typ == REGW:
            f = PORTF.get(a, f"{a:02x}")
            regs[f][b] += 1
            # GR06 bit 0 IS graphics_alpha, and every change of it is one of
            # these writes.  The MAP records look like the obvious source and
            # are not: they come from the legacy aperture path, which stops
            # being evaluated once the Cirrus engine owns 0xA0000, so the value
            # sticks at whatever it was when that path last ran.  Measured, it
            # sat at the BOOT value and reported 47 of Windows 3.1's 48 drawing
            # classes as alphanumeric.
            if f == "GR" and b == 0x06:
                cur_alpha = c & 1
            # Mid-frame = written while the beam is inside the visible area.
            if line < 0xFFFE and height and line < height and line > 0:
                if f == "CR" and b in RASTER_CR:
                    midframe[(f, b)] += 1
                elif f in ("AR", "SR", "GR"):
                    midframe[(f, b)] += 1
            if f == "GR" and b >= 0x09:
                ext_gr.add(b)
            if f == "SR" and b >= 0x07:
                ext_sr.add(b)
            if f == "CR" and b >= 0x19:
                ext_cr.add(b)

    return {
        "modes": modes, "classes": classes, "spans": spans,
        "class_modes": class_modes,
        "midframe": midframe, "storms": storms, "regs": regs,
        "dac_bursts": dac_bursts, "dac_bytes": dac_bytes,
        "polls": polls, "frames": frames, "maps": maps,
        "alpha_guessed": alpha_guessed,
        "ext_gr": ext_gr, "ext_sr": ext_sr, "ext_cr": ext_cr,
    }


def report(cov, total, top=40):
    modes, classes, spans = cov["modes"], cov["classes"], cov["spans"]
    midframe, storms = cov["midframe"], cov["storms"]
    dac_bursts, dac_bytes = cov["dac_bursts"], cov["dac_bytes"]
    polls, frames = cov["polls"], cov["frames"]
    ext_gr, ext_sr, ext_cr = cov["ext_gr"], cov["ext_sr"], cov["ext_cr"]

    print(f"records {total}  frames {frames}  3DA polls {polls}"
          f"  ({polls / frames:.0f}/frame)" if frames else f"records {total}")
    print()

    print("== modes / render paths used ==")
    seen = []
    for w, h, bpp, kind, flags, vt in modes:
        line = f"{w:>5}x{h:<5} {kind:<24} bpp={bpp:<3} flags={flags:04x} vtotal={vt}us"
        if line not in seen:
            seen.append(line)
    for s in seen:
        print("  " + s)
    print(f"  ({len(modes)} mode changes)")
    # Say which one the app SETTLED on.  The list above is de-duplicated, so its
    # last line is the last distinct mode ever seen — not the final one, and
    # reading it that way sent me chasing a Cirrus 256-colour desktop that was
    # actually rendering through the right path all along.
    if modes:
        w, h, bpp, kind, flags, vt = modes[-1]
        print(f"  final: {w}x{h} {kind} flags={flags:04x}")
    print()

    print("== VRAM access classes (the scenarios that must exist) ==")
    # `alpha` in a class name is GR06 bit 0, tracked from the GR06 writes.  Say
    # when any of it was inferred instead of read: a class whose alpha came
    # from the render kind is a weaker row than one whose alpha was measured,
    # and silently mixing the two is how a guess becomes a fact.
    if cov.get("alpha_guessed"):
        pct = 100.0 * cov["alpha_guessed"] / (sum(classes.values()) or 1)
        print(f"  (alpha inferred from the render kind for {pct:.1f}% of bytes"
              f" — before the first GR06 write)")
    for key, n in classes.most_common(top):
        lo, hi = spans.get(key, [0, 0])
        print(f"  {n:>10}B  {key}")
        if hi:
            print(f"              span {lo:05x}..{hi:05x}")
    if len(classes) > top:
        print(f"  ... {len(classes) - top} more classes")
    print()

    print("== mid-frame register writes (raster effects — need raster anchors) ==")
    if not midframe:
        print("  none")
    for (f, i), n in midframe.most_common(20):
        print(f"  {n:>8}x  {f}[{i:02x}]")
    print()

    print("== aperture mapping (DIRECT periods are recorder blind spots) ==")
    seen_m = []
    for st, fl, mm in cov["maps"]:
        line = (f"  {'TRAP' if st & 1 else 'DIRECT'}{'+rd' if st & 2 else '':<4}"
                f" chain4={fl & 1} packed={(fl >> 1) & 1} scaled={(fl >> 2) & 1}"
                f" gfx={(fl >> 3) & 1} map={(fl >> 4) & 3} mask={mm:x}")
        if line not in seen_m:
            seen_m.append(line)
    for line in seen_m or ["  none"]:
        print(line)
    print(f"  ({len(cov['maps'])} transitions)")
    print()

    print("== register-write storms (per-pixel / per-scanline cycling) ==")
    if not storms:
        print("  none")
    for (f, i), (n, anyv) in sorted(storms.items(), key=lambda kv: -kv[1][0])[:12]:
        print(f"  {n:>10}x  {f}[{i:02x}]  values seen (OR) {anyv:02x}")
    print()

    print("== palette ==")
    print(f"  {dac_bursts} bursts, {dac_bytes} bytes"
          + ("  (fades / palette animation)" if dac_bursts > 8 else ""))
    print()

    print("== extended registers touched ==")
    print(f"  GR>=09: {sorted(hex(x) for x in ext_gr)}")
    print(f"  SR>=07: {sorted(hex(x) for x in ext_sr)}")
    print(f"  CR>=19: {sorted(hex(x) for x in ext_cr)}")
    blt = sorted(x for x in ext_gr if 0x20 <= x <= 0x3F)
    print(f"  BLT engine (GR20-3F): {'USED ' + str([hex(x) for x in blt]) if blt else 'not used'}")


if __name__ == "__main__":
    main()
