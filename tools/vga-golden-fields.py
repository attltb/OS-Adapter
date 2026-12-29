#!/usr/bin/env python3
"""vga-golden-fields.py — say WHICH field a golden mismatch is in.

A row count answers "how many rows differ" and hides "how many things are
wrong".  Measured on vgamset: 26 rows differed before a fix and 26 after,
because one unmodelled field (`over=`, the overscan raster) differs on every
row while the fix corrected the picture on six of them.  The count could not
move, so it stopped carrying information.

So classify each differing row by which FIELD carries the difference, in the
verifier's authority order — rb (write path) -> dims (mode programming) ->
crc (scan-out) -> over (raster reporting).  A row is attributed to its
highest-authority differing field, which is the layer to look at first; the
per-field totals then separate "one gap on many rows" from "many bugs".

This changes no assertion.  Every field is still compared and every differing
row is still counted; only the summary is resolved.

    tools/vga-golden-fields.py <golden.txt> <ours.txt>
"""
import re
import sys

# Row identity = tag + index; the rest is the measurement.  Fields are matched
# by name where the report labels them, and positionally for the two that it
# prints bare (the WxH geometry and the trailing crc), which is how the
# scenarios have always written them.
FIELDS = [
    # `rc` sits above regs: a mode the firmware REFUSES is upstream of whatever
    # it would have programmed.  It was unnamed at first and therefore silently
    # absorbed — vbiosreg's 640x400x8 row (ours rc=014F, oracle rc=004F: our
    # VBIOS does not offer the mode at all) did not appear in the diff, which is
    # the worst kind of miss because the row LOOKS judged.
    ("rc",   re.compile(r'\brc=([0-9A-F]+)')),
    ("regs", re.compile(r'\bregs=([0-9A-F/]+)')),
    # `p=` is the same channel as `regs=` under vgafuzz's name: the register state
    # read BACK after the perturbation, i.e. what the card actually kept.  It was
    # unnamed here and therefore absorbed, and the absorption hid a real
    # difference on every text-mode row — 79 of them, all SR04 bit0 (ours 0x02,
    # oracle 0x03) — because those rows differ in `crc` too and were filed under
    # scan-out.  A register disagreement filed as a scan-out bug sends the next
    # session to the wrong layer.  `\b` keeps this off `map=3`, which is the other
    # column in this suite that ends in `p=`.
    ("p",    re.compile(r'\bp=([0-9A-F/]+)')),
    # The CRTC timing chain, as a blob.  Judged since 2026-07-29 — see below.
    ("crtc", re.compile(r'\bcrtc=([0-9A-F/]+)')),
    # The S3 EXTENDED files, from vbiosreg-trio64.  `xcr` is exactly the set our
    # generated mode tables program, so it is the sharpest form of "is the byte
    # our table writes the byte the real ROM wrote"; `xsr` is SR10-1F, where
    # this chip's DCLK PLL lives.  Both are firmware state and both are judged —
    # a new column that is not in ORDER below is silently ABSORBED into the row
    # ahead of it, which is how a row can look judged and assert nothing.
    ("xcr",  re.compile(r'\bxcr=([0-9A-F/]+)')),
    ("xsr",  re.compile(r'\bxsr=([0-9A-F/]+)')),
    # MISC (0x3CC) and the attribute file AR00-AR14, both from vbiosreg.  They
    # are register state like `regs`, and they are here because the defect that
    # started the Cirrus VBIOS rewrite lived in exactly the two columns nothing
    # reported: clext left AR10's blink bit and AR13's pan value standing from
    # the previous mode and never wrote MISC at all.
    ("misc", re.compile(r'\bmisc=([0-9A-F]+)')),
    ("attr", re.compile(r'\battr=([0-9A-F/]+)')),
    ("hdr",  re.compile(r'\bhdr=([0-9A-F]+)')),
    # The S3 ViRGE axes (vgamset-virge / vgarender-virge).  Register state, so
    # they sit with `crtc` in the authority order rather than with the picture:
    # CR67 selects the pixel format AND, in its low nibble, whether the mode runs
    # through the streams processor at all, so a row where it differs cannot have
    # its downstream columns interpreted.  CR13/CR51 are the CRTC offset pair,
    # reported raw — see vgarendv.c for why they are NOT multiplied into a
    # "stride" column (the streams path does not take its pitch from them).
    ("cr67", re.compile(r'\bcr67=([0-9A-F]+)')),
    ("cr13", re.compile(r'\bcr13=([0-9A-F]+)')),
    ("cr51", re.compile(r'\bcr51=([0-9A-F]+)')),
    ("rb",   re.compile(r'\brb=([0-9A-F,]+)')),
    # VRAM read back through the aperture after the render axis paints it.  Same
    # class as `rb` and judged just under it: raw VRAM bytes are hardware-defined,
    # so this must agree bit-for-bit, and it is the channel that survives at
    # 15/16bpp where a displayed-RGB CRC cannot (the two axes expand 5-bit fields
    # differently — we truncate, 86Box rounds).
    ("vcrc", re.compile(r'\bvcrc=([0-9A-F]+)')),
    ("dims", re.compile(r'\s([0-9A-F]{4}x[0-9A-F]{4})(?!\S)')),
    ("over", re.compile(r'\bover=([0-9A-F]{4}x[0-9A-F]{4})')),
    ("crc",  re.compile(r'\bcrc=([0-9A-F]+)')),
    # The render axis's screen CRC.  Hex only, deliberately: that axis prints
    # `scrc=-` for 15/16bpp, where a displayed-RGB comparison measures the two
    # axes' 5-bit expansion rules rather than the device.  A `-` matches nothing,
    # so the field is simply ABSENT on those rows and cannot be judged — which is
    # the intent.  Suppressing it by omission rather than by a special case here
    # keeps the "is this column meaningful" decision in the scenario that knows.
    ("scrc", re.compile(r'\bscrc=([0-9A-F]+)')),
    ("bands", re.compile(r'\bbands=([0-9A-F,]+)')),
    # DIAGNOSTIC.  The render axis derives it from CR67 in the guest, so it can
    # only differ when cr67 already does — judging it would double-count that.
    ("bpp",  re.compile(r'\bbpp=([0-9]+)')),
    # How many capture rounds it took for the screen to stop moving (vgafuzz).
    # DIAGNOSTIC — see DIAG: two emulators have no reason to need the same number
    # of frames to produce a frame, and holding ours to the oracle's count would
    # be mirroring its render cadence.  What it is FOR is reading the crc column:
    # a row at the cap never settled, so its crc asserts nothing.
    ("s",    re.compile(r'\bs=([0-9A-F]+)')),
    ("strap", re.compile(r'\bstrap=([0-9A-F/]+)')),
    ("art",  re.compile(r'\bart=([0-9A-F/]+)')),
]
# VERDICT fields, authority order.  `regs` leads: it is the guest's read-back of
# the register state the picture was drawn FROM, so it sits upstream of every
# other channel — if the two axes disagree about what the card holds, nothing
# downstream (write path, geometry, scan-out) can be interpreted until that is
# settled.  A row attributed to `regs` means stop and look at the registers.
# `p` sits beside it for the same reason — same channel, vgafuzz's spelling.
# `misc`/`attr`/`crtc` follow as the rest of the mode-set register state.
ORDER = ["rc", "sl", "regs", "p", "misc", "attr", "crtc", "cr67", "cr13", "cr51",
         "xcr", "xsr", "hdr", "rb", "vcrc", "dims", "crc", "scrc", "bands"]
# `sl=` (vbiosreg legacy rows) is INT 10h AH=12h BL=30h's answer — AL=0x12 back
# means the firmware accepts a text scan-line request (200/350/400).  Judged,
# and next to `rc` because it is the same kind of fact: what the firmware said
# it could do, before any register is read.  "Silently ignored the request" and
# "told the caller it cannot" are different firmwares, and only the second one
# leaves a caller able to cope.
# `over=` is reported but NOT judged.  It is 86Box's computed overscan raster,
# and 86Box does not display it: enable_overscan defaults to 0, and with it off
# vid_svga.c zeroes x_add/y_add and blits the IMAGE out of the middle of the
# buffer (vid_svga.c:2164-2172), so the window is exactly the image on both axes
# — our inis already set `overscan = off` to match.  Holding our device to a
# number the oracle computes and never shows would be mirroring the emulator
# rather than the hardware, which is the one thing this verifier must not do.
#
# This removes no guest-observable assertion: the field never described anything
# a program running on the machine could see.  It is still printed, and still
# counted below as a DIAGNOSTIC, so the day it starts meaning something the
# number is already there.  The real gap it hints at — we do not model the
# border region at all, and real VGA fills it with AR11 — stays open and needs
# an oracle that actually draws it.
# `strap=` (vbiosreg-trio64, CR36/CR37) is DIAGNOSTIC for the same reason
# `over=` is: the real Trio64 ROM overwrites CR36 with the result of its own
# memory sizing (2MB) while our VBIOS answers the strap the card actually has
# (4MB, which is also what the 4MB BAR decodes and what the oracle's card is
# configured with).  That divergence is on every row by design, and a judged
# column that always differs stops carrying information — exactly the failure
# the field-resolved summary at the top of this file exists to avoid.  It is
# still printed, so the day the two agree the number is already there.
# `art=` (vbiosreg-trio64, CR40/CR5C) is DIAGNOSTIC because the divergence is
# the ORACLE's, proven by A/B: 86Box installs its mono-range (0x3a0-0x3bf) I/O
# handler only inside the 0x3C2 write path, so at power-on — where MISC bit0
# says mono — it drops the VBIOS's first CRTC unlock, which a real VGA and our
# device both decode.  Emulating that gap on our side reproduces 86Box's exact
# values, which is the measurement that settles it.  See vbregt64.c.
DIAG = ["over", "s", "strap", "art", "bpp"]
# `crtc=` was a DIAGNOSTIC until 2026-07-29, and the reason it was one has since
# been removed rather than overruled.  The argument was that two firmwares may
# legitimately pick a different refresh rate, blanking window or retrace
# position for the same mode, so holding our VBIOS to the real ROM's whole
# timing chain would be mirroring that ROM rather than being correct — and
# measured, ours and the GD5446 ROM did differ on CR00-CR07 and CR10-CR16 across
# nearly every mode while CR01/CR12, the DISPLAYED size, agreed everywhere.
#
# That was true of tables inherited from QEMU, which really were somebody else's
# timing opinion.  It is not true of what is there now: the Cirrus mode tables
# are GENERATED from the ROM's own per-mode register dump
# (tools/gen-cirrus-modes.py), so agreement is not mirroring, it is the design
# invariant — a difference in this column means the generation drifted from the
# dump, or something wrote over the mode set afterwards.  Both are defects, and
# both are invisible in `regs=`, which carries only the eleven datapath
# registers.  Promoted to a verdict field on the run where all 21 rows matched
# byte for byte.
# A row may declare that its SCREEN channel has no oracle, by printing the token
# `noracle`.  Then dims/crc/bands are counted as diagnostics for that row only
# and `rb` is still judged.  The declaration lives in the scenario, next to the
# code that creates the state and the reason it cannot be oracled — vgatrans's
# blanked-screen step, where 86Box sets dots_per_clock=1 and reports an 80x400
# image for a 720x400 raster.  A row that can never match is worse than useless
# in a golden: it is a permanent red that hides the next real regression.
NORACLE = re.compile(r'(?<![A-Za-z])noracle(?![A-Za-z])')
SCREEN = ["dims", "crc", "scrc", "bands"]
ROW = re.compile(r'^(\[[A-Z0-9]+\]\s+\S+)')
# A row starts with an index token; a line whose first token is `name=...` is a
# CONTINUATION of the row above (vgatrans prints its per-band CRCs that way).
# Folding it back means the bands land on their own row instead of looking like
# five rows the other side never produced.
# The index may carry a one-letter CLASS prefix.  It did not always, and the
# hex-only version silently folded every prefixed row into the one above it:
# vgacase's per-MODE rows are `M00`..`M1A`, and because `M` is not a hex digit
# all thirteen of them were appended to the last class row as continuation text.
# They were never compared as rows — thirteen mode comparisons collapsed into
# one, and the row count that the suite reports was wrong by the same amount.
# Found when those rows gained a `regs=` column: the judge reported 1 differing
# row where 13 differ, because there was only 1 row.
#
# Deliberately narrow.  A continuation line here is `name=value...` (vgatrans's
# per-band CRCs) or a bare word (srfeat's `raster CR0C ...`), and both must keep
# folding — so the prefix is a single UPPERCASE letter followed by hex, which
# neither can spell.
# ★A row label that does NOT match this is not an error — it is folded into the
# PREVIOUS row as a continuation, silently, and its fields then lose to that
# row's identically-named ones because fields() takes the first match.  Measured
# 2026-08-04: five new vbiosreg rows labelled `L03+00`-style were absorbed whole
# and the judge reported "0 rows differ" while the two axes plainly disagreed.
# Same failure shape as an unregistered column (see ORDER above), one level up.
# Row labels: optional leading letter, then 1-3 hex digits, then whitespace.
INDEX = re.compile(r'^\[[A-Z0-9]+\]\s+[A-Z]?[0-9A-F]{1,3}(\s|$)')


def load(path):
    out, order, last = {}, [], None
    with open(path, encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.rstrip("\n")
            m = ROW.match(line)
            if not m:
                continue
            if INDEX.match(line) or last is None:
                key = m.group(1)
                if key not in out:
                    out[key] = line
                    order.append(key)
                last = key
            else:
                out[last] += "  " + line.split("]", 1)[1].strip()
    return out


def fields(line):
    got = {}
    for name, rx in FIELDS:
        m = rx.search(line)
        if m:
            got[name] = m.group(1)
    return got


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip())
        return 2
    g, o = load(sys.argv[1]), load(sys.argv[2])

    counts = {k: 0 for k in ORDER}
    diag = {k: 0 for k in DIAG + ["noracle"]}
    other = 0
    rows = []
    shared = [k for k in g if k in o]
    for key in shared:
        if g[key] == o[key]:
            continue
        gf, of = fields(g[key]), fields(o[key])
        # Either side may carry the declaration: it is the scenario that makes
        # it, and the golden was frozen from a run of that same scenario.
        judged = ORDER
        if NORACLE.search(g[key]) or NORACLE.search(o[key]):
            judged = [n for n in ORDER if n not in SCREEN]
            if any(n in gf and n in of and gf[n] != of[n] for n in SCREEN):
                diag["noracle"] += 1
        diff = [n for n in judged if n in gf and n in of and gf[n] != of[n]]
        for n in DIAG:
            if n in gf and n in of and gf[n] != of[n]:
                diag[n] += 1
        if diff:
            counts[diff[0]] += 1          # highest authority wins
            rows.append((diff[0], g[key], o[key]))
        elif judged is ORDER and not any(n in gf and n in of for n in DIAG):
            other += 1                    # differs, and not only in a diag field
            rows.append(("기타", g[key], o[key]))

    only_g = sorted(set(g) - set(o))
    only_o = sorted(set(o) - set(g))

    parts = [f"{n} {counts[n]}" for n in ORDER if counts[n]]
    if other:
        parts.append(f"\uae30\ud0c0 {other}")
    ndiff = sum(counts.values()) + other + len(only_g) + len(only_o)
    dparts = [f"{n} {diag[n]}" for n in DIAG + ["noracle"] if diag[n]]
    # ONE authoritative count.  The caller used to derive it from raw diff lines,
    # which double-counts a row whose continuation line also differs — vgatrans
    # read as 10 differing rows where 5 rows differ, each on two lines.
    print(f"{ndiff} \ud589 \ucc28\uc774" +
          ("  [" + " / ".join(parts) + "]" if parts else "") +
          "   (\uad8c\uc704 \uc21c\uc11c " + ">".join(ORDER) + ")" +
          ("  \u00b7 \uc9c4\ub2e8\ub9cc: " + " / ".join(dparts) if dparts else ""))
    for _f, gl, ol in rows[:4]:
        print("  < " + gl)
        print("  > " + ol)
    if only_g:
        print(f"\uace8\ub4e0\uc5d0\ub9cc \uc788\ub294 \ud589 {len(only_g)}: {' '.join(only_g[:4])}")
    if only_o:
        print(f"\uc6b0\ub9ac\uc5d0\ub9cc \uc788\ub294 \ud589 {len(only_o)}: {' '.join(only_o[:4])}")
    return 1 if ndiff else 0


if __name__ == "__main__":
    sys.exit(main())
