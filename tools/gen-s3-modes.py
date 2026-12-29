#!/usr/bin/env python3
"""Generate the S3 mode tables for the vgasrc S3 backends (ViRGE/DX, Trio64).

Input: docs/s3<card>-vbios-regdump.log — the register-file dump produced by
tools/tests/device/s3vdump.c running under the REAL VBIOS of that chip
(recipe: experiments/ini/video/s3vdump.ini / s3vdump-trio64.ini).  The dump
records, per video mode, every register value the VBIOS programmed; those
VALUES are facts about the hardware programming model and feed the tables
below.  No VBIOS code is copied.

Output: third_party/seabios/vgasrc/s3<card>modes.inc — mode table arrays in
the clext.c format (u16 (val<<8)|idx pairs, 0xffff-terminated), deduplicated
by content, plus the <card>_modes[] descriptor table and the legacy
switchback list.

Usage: tools/gen-s3-modes.py [--card virge|trio64]   (paths default per card)
"""

import argparse
import re
import sys
from pathlib import Path

# Extended CRTC registers included in the per-mode programming list.
# Excluded on purpose:
#   0x2D-0x30  chip-ID (read-only identity)
#   0x36,0x37  memory/config strap (power-on state, VBIOS leaves as-is)
#   0x38,0x39  register locks (the backend unlocks explicitly)
#   0x59,0x5A  linear-FB base = PCI BAR0 mirror — the BAR moves at POST,
#              programming the dump's snapshot value would pin a stale base
EXT_REGS = list(range(0x31, 0x36)) + list(range(0x3A, 0x40)) + \
    list(range(0x40, 0x59)) + list(range(0x5B, 0x70))

# Trio64 excludes two more.  CR6B/CR6C are the SECOND linear-FB base mirror on
# this chip — 86Box returns crtc[0x59]/crtc[0x5A] for them unconditionally
# (vid_s3.c:3580-3597, "Phoenix S3 video BIOS'es seem to expect CRTC registers
# 6B and 6C to be mirrors of 59 and 5A"), and the dump duly shows CR6B = 0xE0 =
# CR59 in every single mode.  Baking that into the table would pin whatever base
# the BAR happened to have when the dump was taken, which is the exact reason
# 0x59/0x5A are excluded already.
EXT_REGS_TRIO64 = [i for i in EXT_REGS if i not in (0x6B, 0x6C, 0x41, 0x52)]
# ...and CR41/CR52 as well (§refresh).  They are the BIOS's refresh-select
# INPUTS, not mode state: the real ROM clears them once at POST (c000:0e9d) and
# only READS them at mode set (c000:10c9), picking each mode's timing from a
# per-resolution index in them.  A table that programmed them would wipe
# whatever selected the refresh — the Windows 3.1 driver's `refresh=` key, or
# the configured power-on value — on every mode set.

MM = {0x00: "MM_TEXT", 0x03: "MM_PLANAR", 0x04: "MM_PACKED", 0x06: "MM_DIRECT"}

# Per-card parameters.  BOTH cards carry SR00-04 plus the extended sequencer
# file SR10-1F.  That is where the DCLK PLL lives (SR12 = n | r<<5, SR13 = m —
# 86Box vid_s3.c:5150 and our vga_dot_clock()), and it is programmed PER MODE:
# leaving it out gives every mode the same degenerate 14.3 MHz dot clock.
# SR05-07 do not exist on either chip (they read 0xFF) and SR08 is the extension
# lock, which the backends manage themselves — so the range skips 0x05-0x0F
# rather than covering it with zeroes.
#
# ★The ViRGE carried SR00-04 ONLY until 2026-08-01, on the strength of a dump
# that read 0x00 across SR10-1F in all 28 of its modes.  That zero was OURS: the
# 07-23 dump ran on a device that was dropping every S3 SR 0x10-0x1F write (the
# §s3-seq-low defect, fixed while bringing up the Trio64).  The re-dump under
# the same real ROM shows ten distinct SR12/SR13 pairs across the mode set.  The
# lesson is in the recipe, not the number: a dump taken through a device with a
# hole in it records the hole as a fact about the hardware.
CARDS = {
    "virge": dict(
        title="S3 ViRGE/DX (86c375)",
        log="docs/ref/vbios/s3virge-vbios-regdump.log",
        out="third_party/seabios/vgasrc/s3virgemodes.inc",
        recipe="experiments/ini/video/s3vdump.ini",
        prefix="s3",
        table="s3virge_modes",
        struct="s3_mode_s",
        seq_regs=list(range(5)) + list(range(0x10, 0x20)),
        ext_regs=EXT_REGS,
        # YCharSize the real ROM reports on 4F01 (8) — hand-set in the .inc by
        # 389c67ed; docs/device/VBE-ROM-DIFF.md «YCharSize».
        ychar8=(0x102, 0x103, 0x10d, 0x10e, 0x10f, 0x113, 0x114, 0x115),
        packed=True,        # §rom-size — see the trio64 entry
    ),
    "trio64": dict(
        refresh=True,       # §refresh — per-mode timing variants (rset blocks)
        title="S3 Trio64 (86c764)",
        log="docs/ref/vbios/s3trio64-vbios-regdump.log",
        out="third_party/seabios/vgasrc/s3trio64modes.inc",
        recipe="experiments/ini/video/s3vdump-trio64.ini",
        prefix="t64",
        table="s3trio64_modes",
        struct="s3trio64_mode_s",
        seq_regs=list(range(5)) + list(range(0x10, 0x20)),
        ext_regs=EXT_REGS_TRIO64,
        # YCharSize the real ROM reports on 4F01 for these VESA modes (8, not the
        # 16 the rule below would give) — 389c67ed set them by hand in the .inc;
        # docs/device/VBE-ROM-DIFF.md «YCharSize (800x600 계열)».
        ychar8=(0x102, 0x103, 0x113, 0x114, 0x115),
        # §rom-size — the real 86c764 ROM is 32 KB and every KB over it is upper
        # memory a DOS guest loses (Super Tetris menu ghost, experiments/
        # st-trio64-ghost.ini — 2026-11-02 정리로 지움, git 이력).  So the SEQ/CRTC/GR files go out as ONE shared
        # index list per register file + a u8 value array per mode, instead of
        # u16 (val<<8)|idx pairs: every mode programs the same index sequence,
        # and the pairs repeated it 41 times.  Same registers, same order.
        packed=True,
    ),
}


def parse_log(path):
    text = Path(path).read_text()

    # --- 4F01 mode info blocks ---
    mib = {}
    for m in re.finditer(
            r"mib mode=([0-9a-f]{4}) rc=004f attr=([0-9a-f]{4}) winA=\S+ "
            r"gran=([0-9a-f]{4}) wsz=\S+ segA=([0-9a-f]{4}) pitch=([0-9a-f]{4}) "
            r"res=([0-9a-f]{4})x([0-9a-f]{4}) bpp=([0-9a-f]{2}) banks=\S+ "
            r"mm=([0-9a-f]{2})", text):
        mode = int(m.group(1), 16)
        mib[mode] = dict(attr=int(m.group(2), 16), gran=int(m.group(3), 16),
                         seg=int(m.group(4), 16), pitch=int(m.group(5), 16),
                         w=int(m.group(6), 16), h=int(m.group(7), 16),
                         bpp=int(m.group(8), 16), mm=int(m.group(9), 16))

    # --- per-mode register files ---
    regs = {}   # mode -> {'MISC': v, 'SR': {i: v}, 'CR': {...}, 'GR': .., 'AR': ..}
    # Native INT10 numbers get their OWN dict, keyed by AL.  They must not share
    # `regs`: 0x03/0x12/0x13 live there as the legacy switchback source, the
    # native range starts at 0x20, and one flat namespace would make "which
    # entry is the switchback" depend on probe order.
    nregs = {}
    # §refresh — `rset mode=XXXX k=KK` blocks: the same mode set again with
    # refresh index k in every CR41/CR52 field.  Keyed mode -> k -> file, and
    # matched FIRST: the `set mode=` search below would otherwise see the
    # tail of "rset mode=..." and file the dump under the plain mode.
    rregs = {}
    cur = None
    for line in text.splitlines():
        mrs = re.search(r"rset mode=([0-9a-f]{4}) k=([0-9a-f]{2}) .* rc=004f$", line)
        if mrs:
            cur = rregs.setdefault(int(mrs.group(1), 16), {}).setdefault(
                int(mrs.group(2), 16), {"SR": {}, "CR": {}, "GR": {}, "AR": {}})
            continue
        if re.search(r"rset mode=", line):
            cur = None
            continue
        ms = re.search(r"set mode=([0-9a-f]{4})"
                       r"(?: rc=004f| \(legacy\)| \(native\))", line)
        if ms:
            key = int(ms.group(1), 16)
            table = nregs if line.endswith("(native)") else regs
            cur = table.setdefault(key, {"SR": {}, "CR": {}, "GR": {}, "AR": {}})
            continue
        if cur is None:
            continue
        # ANCHORED, and it has to be.  The native-probe SIGNATURE lines end in
        # `MISC=xx` too, and an unanchored search let every one of them
        # overwrite the MISC of whichever mode was dumped last.  It cancelled
        # out for as long as the last such line happened to belong to a native
        # alias OF that mode — and stopped cancelling the moment the probe
        # gained a register dump of its own, which is how it was found.
        mm2 = re.match(r"\[S3VD\] MISC=([0-9a-f]{2})\s*$", line)
        if mm2:
            cur["MISC"] = int(mm2.group(1), 16)
            continue
        mr = re.search(r"\[S3VD\] (SR|CR|CX|GR|AR) ([0-9a-f]{2}):((?: [0-9a-f]{2})+)",
                       line)
        if mr:
            kind = {"CX": "CR"}.get(mr.group(1), mr.group(1))
            base = int(mr.group(2), 16)
            for i, b in enumerate(mr.group(3).split()):
                cur[kind][base + i] = int(b, 16)

    # --- native-number probe: match to VESA modes by register signature ---
    # A native number is USUALLY an alias of a VESA mode, and then it just rides
    # on that mode's row (the `mode` field).  Two things break that:
    #   - a SECOND native number for a mode that already has one.  The first
    #     claims the row, so the second needs a row of its own.
    #   - a native number matching no VESA mode at all.
    # Both get emitted as native-only rows; `alias_of` records which case, so
    # the report can say so instead of implying the mode was dropped.
    native = {}     # vesa -> native al  (the alias that claimed the row)
    unmatched = []  # native al that needs a row of its own
    alias_of = {}   # native al -> the vesa mode it duplicates (if any)
    for m in re.finditer(
            r"native al=([0-9a-f]{2}) CR01=([0-9a-f]{2}) CR07=([0-9a-f]{2}) "
            r"CR12=([0-9a-f]{2}) CR13=([0-9a-f]{2}) CR31=([0-9a-f]{2}) "
            r"CR3A=([0-9a-f]{2}) CR67=([0-9a-f]{2}) SR01=([0-9a-f]{2}) "
            r"MISC=([0-9a-f]{2})", text):
        al = int(m.group(1), 16)
        sig = tuple(int(g, 16) for g in m.groups()[1:])
        hit = None
        for mode, r in regs.items():
            if mode < 0x100:
                continue
            rs = (r["CR"].get(1), r["CR"].get(7), r["CR"].get(0x12),
                  r["CR"].get(0x13), r["CR"].get(0x31), r["CR"].get(0x3A),
                  r["CR"].get(0x67), r["SR"].get(1), r.get("MISC"))
            if rs == sig:
                hit = mode
                break
        if hit is not None and hit not in native:
            native[hit] = al
        else:
            unmatched.append(al)
            if hit is not None:
                alias_of[al] = hit
    return mib, regs, nregs, native, unmatched, alias_of, rregs


# §refresh — which CR41/CR52 field the ROM reads for a mode, by width
# (86c764x1 c000:10c9 compares the mode's resolution id against 640/800/1024
# and falls through to 1280).  0 = the mode has no refresh list.
RCLASS = {640: 1, 800: 2, 1024: 3, 1280: 4}
# Registers a variant may NOT carry: the selector inputs themselves.
REFRESH_INPUTS = {("CR", 0x41), ("CR", 0x52)}


def refresh_variants(rk):
    """rk = {k: register file} for one mode.  Returns [(kmin, [(file, idx,
    val)...]), ...]: each distinct timing the ROM chose as k rose, stored as its
    difference from the k=0 file of the same run.  The ROM takes the highest
    list entry whose index is <= k, so a variant holds from its kmin up to the
    next one.  file: 0 = MISC, 1 = SEQ, 2 = CRTC."""
    if 0 not in rk:
        return []
    base = rk[0]
    out, last = [], ()
    for k in sorted(rk):
        if k == 0:
            continue
        r = rk[k]
        d = []
        if r.get("MISC") != base.get("MISC"):
            d.append((0, 0, r["MISC"]))
        for kind, f in (("SR", 1), ("CR", 2)):
            for i in sorted(r[kind]):
                if (kind, i) in REFRESH_INPUTS:
                    continue
                if r[kind][i] != base[kind].get(i):
                    d.append((f, i, r[kind][i]))
        for kind in ("GR", "AR"):
            if any(r[kind].get(i) != base[kind].get(i) for i in r[kind]):
                raise SystemExit("refresh variant k=%d changes %s — the variant "
                                 "format carries MISC/SEQ/CRTC only" % (k, kind))
        d = tuple(d)
        if d != last:
            out.append((k, list(d)))
            last = d
    return [(k, d) for k, d in out if d]


def crtc_pairs(r, ext_regs):
    """Standard CRTC 00-18 (CR11 write-protect handled by ordering) + ext."""
    cr = r["CR"]
    pairs = [(0x11, cr[0x11] & 0x7F)]                    # unlock CR00-07
    pairs += [(i, cr[i]) for i in range(0x19) if i != 0x11]
    pairs.append((0x11, cr[0x11]))                       # final (protect) value
    pairs += [(i, cr[i]) for i in ext_regs if i in cr]
    return pairs


def seq_pairs(r, seq_regs):
    return [(i, r["SR"][i]) for i in seq_regs if i in r["SR"]]


def gr_pairs(r):
    return [(i, r["GR"][i]) for i in range(9)]


def attr_bytes(r):
    return [r["AR"][i] for i in range(0x15)]


def derive_geometry(r):
    """Read a mode's shape back out of the registers it programs.

    The VESA modes do not need this — VBE 4F01 states their geometry and the
    dump records it.  The NATIVE-only numbers have no 4F01 to ask, and they are
    not optional: the Windows 3.1 S3 driver reaches 1152x864 through native
    0x4E, which this ROM gives no VESA number at all, and a VBIOS missing it
    leaves the card in a state that ends as a garbled 720x400 screen.

    Deriving is only safe because it is CHECKED: main() runs this against all
    22 VESA modes, where the answer is known independently, and refuses to emit
    anything if a single one disagrees.  A rule that reproduces every mode the
    ROM documents is a rule, not a guess.

    Returns (memmodel, width, height, depth, cheight).
    """
    cr, sr, gr, ar = r["CR"], r["SR"], r["GR"], r["AR"]

    # Horizontal display end: CR01 plus bit 8 in CR5D (S3 §crtc-ext).
    hde = cr[0x01] | (0x100 if cr.get(0x5D, 0) & 0x02 else 0)
    # Vertical display end: CR12 plus bit 8/9 in CR07 and bit 10 in CR5E.
    vde = (cr[0x12] | (0x100 if cr[0x07] & 0x02 else 0)
                    | (0x200 if cr[0x07] & 0x40 else 0)
                    | (0x400 if cr.get(0x5E, 0) & 0x02 else 0))
    # Scan lines per row: CR09's maximum-scan-line field, which is how BOTH a
    # text cell and a line-doubled graphics mode are expressed (320x200 hicolor
    # is MSL=1 on this ROM, not the CR09 bit7 flag).  Rounded to NEAREST, not
    # truncated: the ViRGE's 132x43 programs 386 display lines over a 9-line
    # cell — 42.9 rows — and the ROM answers 43.  Truncating loses that row and
    # rounding up loses the Trio64's 132x43, which programs 345 over 8.
    msl = (cr[0x09] & 0x1F) + 1
    rows = (vde + 1 + msl // 2) // msl
    if cr[0x09] & 0x80:                     # CR09 bit7 = double scan
        rows //= 2
    if cr.get(0x42, 0) & 0x20:              # CR42 bit5 = interlaced
        rows *= 2

    # Alphanumeric is GR06 bit0 AND AR10 bit0 — both, the rule
    # project_vga_render_selection_text_gate settled.
    if not (gr[0x06] & 0x01) and not (ar[0x10] & 0x01):
        return ("MM_TEXT", hde + 1, rows, 4, msl)

    if not (sr[0x04] & 0x08):               # SR04 bit3 = chain-4 off -> planar
        return ("MM_PLANAR", (hde + 1) * 8, rows, 4, 16)

    # Packed/direct.  The pixel depth is the card's, in CR67's high nibble, and
    # the same nibble decides whether the dot clock was doubled for this mode
    # (86Box vid_s3.c:3835-3846 — the list is literal, and 32bpp is not in it),
    # which is what makes CR01 count twice as many characters as pixels.
    depth = {0x0: 8, 0x1: 8, 0x3: 15, 0x5: 16, 0x7: 24, 0xd: 32}.get(
        cr.get(0x67, 0) >> 4, 8)
    # ...except that on this card CR67 is not the last word for the 8bpp case.
    # `enhanced_8bpp_modes` is CR3A bit4 (86Box vid_s3.c:3848), and with it
    # CLEAR the card falls back to the shared VGA renderer, where GR05 picks
    # 4bpp — which is exactly what the ROM's own 4F01 reports for the OEM modes
    # 0x202/0x204/0x208.  Those three are register-identical to their 8bpp
    # neighbours 0x203/0x205/0x209 apart from CR3A and CR31, so the bit is the
    # whole difference, and the check below is what surfaced it.
    if depth == 8 and not (cr.get(0x3A, 0) & 0x10):
        depth = 4
    width = (hde + 1) * 8
    if (cr.get(0x67, 0) >> 4) in (3, 5, 7):
        width //= 2
    return ("MM_PACKED" if depth <= 8 else "MM_DIRECT", width, rows, depth, 16)


class Dedup:
    def __init__(self, ctype, prefix, fmt):
        self.ctype, self.prefix, self.fmt = ctype, prefix, fmt
        self.arrays = {}    # content tuple -> name
        self.taken = set()  # names handed out, for collision suffixes
        self.decls = []

    def add(self, content, hint):
        content = tuple(content)
        if content in self.arrays:
            return self.arrays[content]
        # The hint is the mode's GEOMETRY, and geometry does not identify a
        # register file: the ROM's unadvertised OEM numbers (0x202 vs 0x203 and
        # friends) are the same WxHxdepth with a different CR3A/CR31, so two
        # distinct contents want the same name.  C says nothing useful about
        # that — it reports "redefinition" from inside a generated file — so
        # disambiguate here instead.
        base = name = "%s_%s" % (self.prefix, hint)
        n = 1
        while name in self.taken:
            n += 1
            name = "%s_v%d" % (base, n)
        self.taken.add(name)
        self.arrays[content] = name
        self.decls.append((name, content))
        return name

    def emit(self, out):
        for name, content in self.decls:
            vals = ", ".join(self.fmt(v) for v in content)
            out.append("static %s %s[] VAR16 = {\n    %s\n};"
                       % (self.ctype, name, wrap(vals)))


def wrap(s, width=72, indent="    "):
    words = s.split(", ")
    lines, cur = [], ""
    for w in words:
        if cur and len(cur) + len(w) + 2 > width:
            lines.append(cur + ",")
            cur = w
        else:
            cur = cur + ", " + w if cur else w
    lines.append(cur)
    return ("\n" + indent).join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--card", default="virge", choices=sorted(CARDS))
    ap.add_argument("--log")
    ap.add_argument("--out")
    args = ap.parse_args()

    card = CARDS[args.card]
    log = args.log or card["log"]
    out_path = args.out or card["out"]
    pfx = card["prefix"]

    mib, regs, nregs, native, unmatched, alias_of, rregs = parse_log(log)
    refresh = card.get("refresh", False)
    rfxs = Dedup("u8", pfx + "rfx", lambda v: "0x%02x" % v)

    def rfx_name(mode, width, hint):
        """§refresh blob: rclass, nvar, then per variant kmin, n, n*(file,
        idx, val).  "0" when the mode has no variants."""
        if not refresh or mode not in rregs:
            return "0"
        var = refresh_variants(rregs[mode])
        if not var:
            return "0"
        rc = RCLASS.get(width, 0)
        if not rc:
            raise SystemExit("mode 0x%03x (%d wide) has refresh variants but no "
                             "CR41/CR52 field is known for its width" % (mode, width))
        # §rom-size — one key byte per entry: a CRTC index as is (all < 0x80),
        # a SEQ index | 0x80 (all < 0x20), MISC = 0xff.
        blob = [rc, len(var)]
        for k, d in var:
            blob += [k, len(d)]
            for f, i, v in d:
                key = 0xFF if f == 0 else (0x80 | i) if f == 1 else i
                assert f != 2 or i < 0x80
                blob += [key, v]
        return rfxs.add(blob, hint)

    vesa_modes = sorted(m for m in regs if m >= 0x100 and m in mib)
    legacy = sorted(m for m in regs if m < 0x100)

    pair_fmt = lambda v: "0x%04x" % v
    packed = card.get("packed", False)
    if packed:
        bfmt = lambda v: "0x%02x" % v
        seqs = Dedup("u8", pfx + "seq", bfmt)
        crtcs = Dedup("u8", pfx + "crtc", bfmt)
        grs = Dedup("u8", pfx + "grdc", bfmt)
    else:
        seqs = Dedup("u16", pfx + "seq", pair_fmt)
        crtcs = Dedup("u16", pfx + "crtc", pair_fmt)
        grs = Dedup("u16", pfx + "grdc", pair_fmt)
    idx_lists = {}      # register file -> the one index sequence (packed form)

    def regfile(kind, pairs):
        """The content one register file contributes: u16 pairs + 0xffff, or
        (packed) the values alone — after checking the index sequence is the
        one every other mode of this file uses, since the values mean nothing
        without it."""
        if not packed:
            return [(v << 8) | i for i, v in pairs] + [0xFFFF]
        idx = [i for i, _ in pairs]
        if idx_lists.setdefault(kind, idx) != idx:
            raise SystemExit("packed %s: index sequence differs between modes "
                             "(%s vs %s) — cannot share one list"
                             % (kind, idx_lists[kind], idx))
        return [v for _, v in pairs]
    ars = Dedup("u8", pfx + "attr", lambda v: "0x%02x" % v)

    # ── the derivation check ──────────────────────────────────────────────
    # derive_geometry() is about to author the geometry of the native-only
    # modes, where nothing states it.  Prove the rule first against every mode
    # where the answer IS stated (VBE 4F01), and refuse to emit on a single
    # disagreement — a table full of derived numbers is only worth having if
    # the derivation is known to reproduce the documented ones.
    bad = []
    for mode in vesa_modes:
        mi = mib[mode]
        mm, w, h, depth, _ch = derive_geometry(regs[mode])
        want = (MM[mi["mm"]], mi["w"], mi["h"], mi["bpp"])
        if (mm, w, h, depth) != want:
            bad.append("  0x%03x: derived %s %dx%d %dbpp, 4F01 says %s %dx%d %dbpp"
                       % (mode, mm, w, h, depth, want[0], want[1], want[2], want[3]))
    if bad:
        print("geometry derivation disagrees with VBE 4F01 — refusing to emit:")
        print("\n".join(bad))
        return 1

    rows = []
    for mode in vesa_modes:
        r, mi = regs[mode], mib[mode]
        hint = "%dx%dx%d" % (mi["w"], mi["h"], mi["bpp"])
        if mi["mm"] == 0x00:                      # text: WxH are char cells
            hint = "%dx%dtext" % (mi["w"], mi["h"])
        sname = seqs.add(regfile("seq", seq_pairs(r, card["seq_regs"])), hint)
        cname = crtcs.add(regfile("crtc", crtc_pairs(r, card["ext_regs"])), hint)
        gname = grs.add(regfile("grdc", gr_pairs(r)), hint)
        aname = ars.add(attr_bytes(r), hint)
        mm = MM[mi["mm"]]
        depth = mi["bpp"]
        cheight = 8 if ((mm == "MM_TEXT" and mi["h"] > 25)
                        or mode in card.get("ychar8", ())) else 16
        sstart = "SEG_CTEXT" if mm == "MM_TEXT" else "SEG_GRAPH"
        nat = native.get(mode, 0xFF)              # 0xff = no native alias
        rfx = (", " + rfx_name(mode, mi["w"], hint)) if refresh else ""
        rows.append(
            "    {0x%02x, 0x%03x, {%s, %d, %d, %d, 8, %d, %s}, 0x%02x,\n"
            "     %s, %s, %s, %s%s},"
            % (nat, mode, mm, mi["w"], mi["h"], depth, cheight, sstart,
               r["MISC"], sname, cname, gname, aname, rfx))

    # Native-only modes: numbers the real VBIOS answers on INT10 AH=00 that it
    # gives no VESA number to, so nothing above emitted them.  They are not
    # decoration — 1152x864 is only reachable this way and the Windows 3.1 S3
    # driver uses it.  Geometry comes from derive_geometry(), which the check
    # above just validated against every mode the ROM documents.
    for al in sorted(a for a in nregs if a not in native.values()):
        r = nregs[al]
        mm, w, h, depth, cheight = derive_geometry(r)
        hint = ("%dx%dtext" % (w, h)) if mm == "MM_TEXT" else "%dx%dx%d" % (w, h, depth)
        hint = "n%02x_%s" % (al, hint)     # never collide with a VESA array name
        sname = seqs.add(regfile("seq", seq_pairs(r, card["seq_regs"])), hint)
        cname = crtcs.add(regfile("crtc", crtc_pairs(r, card["ext_regs"])), hint)
        gname = grs.add(regfile("grdc", gr_pairs(r)), hint)
        aname = ars.add(attr_bytes(r), hint)
        sstart = "SEG_CTEXT" if mm == "MM_TEXT" else "SEG_GRAPH"
        rows.append(
            "    {0x%02x, 0xffff, {%s, %d, %d, %d, 8, %d, %s}, 0x%02x,\n"
            "     %s, %s, %s, %s%s},"
            % (al, mm, w, h, depth, cheight, sstart,
               r["MISC"], sname, cname, gname, aname,
               # a duplicate alias of a VESA mode is that mode, refresh list
               # included; a native-only number has no rset dump
               (", " + (rfx_name(alias_of[al], w, hint) if al in alias_of else "0"))
               if refresh else ""))

    # Legacy switchback: the extended-register state the real VBIOS programs
    # for standard VGA modes (mode 03 here; 12/13 dumps confirm it is
    # mode-invariant).  Standard registers are stdvga_set_mode's job.
    sb = regs[legacy[0]]["CR"]
    sb_pairs = [(v << 8) | i for i, v in
                [(i, sb[i]) for i in card["ext_regs"] if i in sb]] + [0xFFFF]
    # Same for the extended SEQUENCER file, where the card has one.  Only the
    # 0x08-and-up half: SR00-04 is stdvga_set_mode's job, exactly as CR00-18 is.
    sbseq = regs[legacy[0]]["SR"]
    sbs = [i for i in card["seq_regs"] if i >= 0x08 and i in sbseq]
    sbs_pairs = ([(sbseq[i] << 8) | i for i in sbs] + [0xFFFF]) if sbs else []

    out = []
    out.append("// %s mode tables — GENERATED FILE, do not"
               " edit.\n//\n"
               "// Source of facts: %s (register\n"
               "// values observed from the real VBIOS; recipe ="
               " %s),\n"
               "// regenerated by tools/gen-s3-modes.py --card %s.\n"
               % (card["title"], log, card["recipe"], args.card))
    if packed:
        out.append("\n/* §rom-size — the index sequence each register file is programmed in;\n"
                   " * the per-mode arrays below hold only the values, in this order. */")
        for kind in ("seq", "crtc", "grdc"):
            out.append("static u8 %s%s_idx[] VAR16 = {\n    %s\n};"
                       % (pfx, kind, wrap(", ".join("0x%02x" % i for i in idx_lists[kind]))))
    seqs.emit(out)
    crtcs.emit(out)
    grs.emit(out)
    ars.emit(out)
    if refresh:
        out.append("\n/* §refresh — per-mode timing variants the real ROM selects from"
                   " CR41/CR52\n * (rclass, nvar, then per variant: kmin, n,"
                   " n x (key, val) — key = CRTC idx, SEQ idx|0x80, MISC 0xff). */")
        rfxs.emit(out)
    out.append("\n/* Extended-register switchback for standard VGA modes"
               " (from the real\n * VBIOS's mode-03/12/13 state — identical"
               " across the three). */")
    out.append("static u16 %scrtc_switchback[] VAR16 = {\n    %s\n};"
               % (pfx, wrap(", ".join(pair_fmt(v) for v in sb_pairs))))
    if sbs_pairs:
        out.append("\n/* ...and the EXTENDED SEQUENCER half of it.  Without this a"
                   " legacy mode\n * inherits the previous SVGA mode's DCLK PLL"
                   " (SR12/SR13) — stdvga_set_mode\n * only touches SR00-04. */")
        out.append("static u16 %sseq_switchback[] VAR16 = {\n    %s\n};"
                   % (pfx, wrap(", ".join(pair_fmt(v) for v in sbs_pairs))))
    out.append("\nstatic struct %s %s[] VAR16 = {"
               % (card["struct"], card["table"]))
    out.extend(rows)
    out.append("};")

    Path(out_path).write_text("\n".join(out) + "\n")
    n_arrays = sum(len(d.decls) for d in (seqs, crtcs, grs, ars))
    print("wrote %s: %d modes, %d arrays (deduped)"
          % (out_path, len(rows), n_arrays))
    # Report what happened to every native number.  The old wording here said
    # "(not emitted)" for anything the signature matcher did not claim, which
    # stopped being true the moment s3vdump started dumping a full register file
    # per native mode — those DO get a row.  A message that says a mode was
    # dropped when it was not sends the next reader hunting for a hole that is
    # not there; it sent this one.
    emitted = [a for a in sorted(nregs) if a not in native.values()]
    no_regs = [a for a in unmatched if a not in nregs]
    print("note: %d native INT10 numbers — %d ride on a VESA row as aliases"
          % (len(native) + len(unmatched), len(native)))
    for a in emitted:
        why = ("duplicate alias of VESA 0x%03x" % alias_of[a]) if a in alias_of \
              else "no VESA counterpart"
        print("      0x%02x: own row emitted (%s)" % (a, why))
    if no_regs:
        print("      NOT EMITTED (dump has only a signature, no register file "
              "— re-run s3vdump): %s"
              % ", ".join("0x%02x" % a for a in no_regs))


if __name__ == "__main__":
    sys.exit(main())
