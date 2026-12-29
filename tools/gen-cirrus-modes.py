#!/usr/bin/env python3
"""Generate the Cirrus GD5446 mode tables for vgasrc/clext.c.

Input: docs/ref/vbios/cirrus-vbios-regdump.log — the register-file dump produced by
tools/tests/device/clvdump.c running under the REAL 5446bv.vbi VBIOS (recipe:
experiments/ini/video/clvdump.ini).  The dump records, per video mode, every
register value that VBIOS programmed; those VALUES are facts about the hardware
programming model and feed the tables below.  No VBIOS code is copied.

Output: third_party/seabios/vgasrc/cirrusmodes.inc — mode table arrays in the
clext.c format (u16 (val<<8)|idx pairs, 0xffff-terminated) plus a byte array per
attribute file, deduplicated by content, the cirrus_modes[] descriptor table and
the legacy switchback list.

WHY this replaces hand-maintained tables.  clext's tables came from QEMU, were
written against QEMU's Cirrus model, and diverge from the card's own ROM in ways
that stayed invisible for as long as our device ignored the field in question —
the SR07 aperture nibble, the SR01 screen-off bit, the 24bpp row offset, and
finally the attribute file, which clext barely touches at all (AR10 keeps the
previous mode's blink bit, AR13 is never written).  Every one of those surfaced
as a user-visible broken screen rather than as a failing verification row.
Generating from the ROM's own register file replaces a table nobody can audit
with one that is derived, reproducible, and re-derivable when the dump is retaken.

Usage: tools/gen-cirrus-modes.py   (paths are repo-relative defaults)
"""

import argparse
import re
import sys
from pathlib import Path

# ---------------------------------------------------------------------------
# Which registers a mode set programs.
#
# The rule for inclusion is "the ROM's value for this register is a property of
# the MODE".  Excluded on purpose:
#
#   SR06        the extension lock — the backend unlocks explicitly
#   SR08-SR0A   POST scratch / DRAM control (constant across all 24 dumps)
#   SR0F        DRAM control.  The only mode-dependent bit is bit5, and it
#               tracks SR07 bit0 exactly (verified below); its other bits are
#               the memory-size strap, which a mode set must not overwrite.
#               The backend therefore programs bit5 with a masked write.
#   SR10-SR15   hardware cursor position/attributes and the memory-size strap
#   SR17        bus configuration strap
#   SR18-SR1A, SR1F   constant across all dumps
#   CR1E, CR1F  constant 0 / DRAM timing
#   CR20+       constant 0 except CR27, which is the read-only chip ID
#   GR0C-GR1F   BLT engine state, not mode state
#
# SR0B-SR0E / SR1B-SR1E are the four VCLK numerator/denominator pairs.  Only
# VCLK3 (SR0E/SR1E) varies per mode — the ROM leaves VCLK0-2 at their POST
# values and selects between VCLK0 and VCLK3 with MISC bits[3:2].  They are
# included as written rather than collapsed, because clext used to program all
# four numerators to a single value (0x58), which silently reassigns the clocks
# a driver may later select by index.
SEQ_REGS = [0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x07,
            0x0B, 0x0C, 0x0D, 0x0E, 0x16,
            0x1B, 0x1C, 0x1D, 0x1E]
CRTC_REGS = list(range(0x00, 0x19)) + [0x19, 0x1A, 0x1B, 0x1C, 0x1D]
GRAPH_REGS = list(range(0x00, 0x0C))
ATTR_REGS = list(range(0x00, 0x15))

MM = {0x00: "MM_TEXT", 0x03: "MM_PLANAR", 0x04: "MM_PACKED", 0x06: "MM_DIRECT"}

# The native INT10 AH=00 probe reads these; a native number is bound to a VESA
# mode when all of them agree with that mode's 4F02 register file.
NATIVE_SIG = [("CR", 0x01), ("CR", 0x07), ("CR", 0x12), ("CR", 0x13),
              ("CR", 0x1B), ("SR", 0x01), ("SR", 0x07), ("HDR", None),
              ("MISC", None)]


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
    regs = {}       # mode -> {'MISC','HDR','SR','CR','GR','AR'}
    legacy = set()
    cur = None
    for line in text.splitlines():
        ms = re.search(r"set mode=([0-9a-f]{4})(?: rc=004f| \(legacy\))", line)
        if ms:
            cur = int(ms.group(1), 16)
            if "(legacy)" in line:
                legacy.add(cur)
            regs[cur] = {"SR": {}, "CR": {}, "GR": {}, "AR": {}}
            continue
        if re.search(r"set mode=[0-9a-f]{4} rc=", line):
            cur = None                    # 4F02 refused it — no register file
            continue
        if cur is None:
            continue
        mh = re.search(r"MISC=([0-9a-f]{2}) HDR=([0-9a-f]{2})", line)
        if mh:
            regs[cur]["MISC"] = int(mh.group(1), 16)
            regs[cur]["HDR"] = int(mh.group(2), 16)
            continue
        mr = re.search(r"\[CLVD\] (SR|CR|GR|AR) ([0-9a-f]{2}): (.*)", line)
        if mr:
            base = int(mr.group(2), 16)
            for i, v in enumerate(mr.group(3).split()):
                regs[cur][mr.group(1)][base + i] = int(v, 16)

    # --- native INT10 mode numbers ---
    native = {}
    for m in re.finditer(
            r"native al=([0-9a-f]{2}) CR01=([0-9a-f]{2}) CR07=([0-9a-f]{2}) "
            r"CR12=([0-9a-f]{2}) CR13=([0-9a-f]{2}) CR1B=([0-9a-f]{2}) "
            r"SR01=([0-9a-f]{2}) SR07=([0-9a-f]{2}) HDR=([0-9a-f]{2}) "
            r"MISC=([0-9a-f]{2})", text):
        g = [int(x, 16) for x in m.groups()]
        native[g[0]] = g[1:]

    regs = {k: v for k, v in regs.items() if v.get("SR")}
    return mib, regs, legacy, native


def check_invariants(regs, legacy):
    """Facts the backend relies on, re-checked against every dump."""
    problems = []
    for mode, r in regs.items():
        # SR0F bit5 tracks SR07 bit0 — the backend programs it with a masked
        # write instead of carrying the whole DRAM-control byte in a table.
        want = 0x20 if (r["SR"][0x07] & 0x01) else 0x00
        if (r["SR"][0x0F] & 0x20) != want:
            problems.append("mode %03x: SR0F bit5=%d but SR07 bit0=%d"
                            % (mode, (r["SR"][0x0F] >> 5) & 1, r["SR"][0x07] & 1))
        # CR11 bit7 (CR00-07 write protect) must be re-asserted by the table,
        # so the generator has to emit an unprotecting write first.
        if 0x11 not in r["CR"]:
            problems.append("mode %03x: no CR11 in dump" % mode)
    if problems:
        sys.exit("gen-cirrus-modes: dump violates an assumed invariant:\n  "
                 + "\n  ".join(problems))


def pairs(reg_map, idxs):
    """clext table encoding: (value << 8) | index, 0xffff-terminated."""
    return [(reg_map[i] << 8) | i for i in idxs if i in reg_map]


class Pool:
    """Content-addressed array pool — identical tables emit once."""

    def __init__(self, prefix, fmt):
        self.prefix = prefix
        self.fmt = fmt
        self.by_key = {}
        self.order = []

    def add(self, values, name_hint):
        key = tuple(values)
        if key not in self.by_key:
            name = "%s_%s" % (self.prefix, name_hint)
            n = 2
            while name in {v for v in self.by_key.values()}:
                name = "%s_%s_%d" % (self.prefix, name_hint, n)
                n += 1
            self.by_key[key] = name
            self.order.append((name, values))
        return self.by_key[key]

    def emit(self, out, terminator=None, per_line=9):
        for name, values in self.order:
            vals = list(values) + ([terminator] if terminator is not None else [])
            out.append("static %s %s[] VAR16 = {" % (self.fmt[0], name))
            for i in range(0, len(vals), per_line):
                out.append("    " + ",".join(self.fmt[1] % v
                                             for v in vals[i:i + per_line])
                           + ("," if i + per_line < len(vals) else ""))
            out.append("};")


def mode_name(mib_e, mode):
    if mib_e is None:
        return "%03x" % mode
    return "%dx%dx%d" % (mib_e["w"], mib_e["h"], mib_e["bpp"])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", default="docs/ref/vbios/cirrus-vbios-regdump.log")
    ap.add_argument("--out", default="third_party/seabios/vgasrc/cirrusmodes.inc")
    ap.add_argument("--chip", default="GD5446",
                    help="part named in the header (GD5446 · GD5428)")
    ap.add_argument("--rom", default="5446bv.vbi",
                    help="the ROM the dump was taken under, for the header")
    ap.add_argument("--recipe", default="experiments/ini/video/clvdump.ini")
    args = ap.parse_args()

    mib, regs, legacy, native = parse_log(args.log)
    check_invariants(regs, legacy)

    # VESA numbers first, then the OEM ones (0x7b/0x7c).  The order decides
    # which mode names a shared table in the pools below, so put the ordinary
    # VESA modes first and let a 1600x1200-only table be named after 1600x1200.
    vesa = sorted((m for m in regs if m not in legacy),
                  key=lambda m: (0 if m >= 0x100 else 1, m))

    # --- native INT10 number for each VESA mode -------------------------
    def sig_of(r):
        out = []
        for kind, idx in NATIVE_SIG:
            out.append(r[kind] if idx is None else r[kind][idx])
        return out

    native_for = {}
    native_extra = []
    for al in sorted(native):
        hit = [m for m in vesa if sig_of(regs[m]) == native[al]]
        if len(hit) == 1 and hit[0] not in native_for:
            native_for[hit[0]] = al
        elif hit:
            native_extra.append((al, hit))
        else:
            native_extra.append((al, []))

    # --- pools ----------------------------------------------------------
    seq = Pool("cseq", ("u16", "0x%04x"))
    crtc = Pool("ccrtc", ("u16", "0x%04x"))
    graph = Pool("cgraph", ("u16", "0x%04x"))
    attr = Pool("cattr", ("u8", "0x%02x"))

    rows = []
    for m in vesa:
        r = regs[m]
        e = mib.get(m)
        nm = mode_name(e, m)
        # CR11 bit7 write-protects CR00-CR07.  The dumped value has it SET, so
        # the table opens with the same register minus bit7 and lets the real
        # value land again at its own index.
        crtc_vals = [((r["CR"][0x11] & 0x7f) << 8) | 0x11] + pairs(r["CR"], CRTC_REGS)
        # Text modes (the GD5428 ROM's 132-column 109h/10Ah/14h): the 4F01 res is
        # in character cells, the font height is the dumped CR09[4:0] + 1 and the
        # character clock SR01[0] (1 = 8 dots), the buffer is B800.
        text = e is not None and e["mm"] == 0x00
        rows.append(dict(
            text=text,
            # graphics YCharSize: the GD5428 ROM's one 200-line mode (10Fh)
            # reports 8, every 400+ line mode 16 (vbeinfo-cl5428-real); the 5446
            # table has no 200-line mode.
            cheight=((r["CR"][0x09] & 0x1f) + 1) if text
                    else (8 if e is not None and e["h"] <= 200 else 16),
            cwidth=(8 if (r["SR"][0x01] & 0x01) else 9) if text else 8,
            mode=m,
            native=native_for.get(m, 0xff),
            info=e,
            misc=r["MISC"],
            hdr=r["HDR"],
            seq=seq.add(pairs(r["SR"], SEQ_REGS), nm),
            crtc=crtc.add(crtc_vals, nm),
            graph=graph.add(pairs(r["GR"], GRAPH_REGS), nm),
            attr=attr.add([r["AR"][i] for i in ATTR_REGS], nm),
        ))

    # --- legacy switchback ----------------------------------------------
    # Delegating a standard VGA mode to stdvga_set_mode only works if the
    # extended file is first put back the way the ROM leaves it for legacy
    # modes; otherwise a prior SVGA mode's depth/geometry bits leak into mode
    # 03h/13h.  Every legacy dump agrees on these, so a single list serves.
    def legacy_common(kind, idxs):
        vals = {}
        for m in legacy:
            for i in idxs:
                vals.setdefault(i, set()).add(regs[m][kind][i])
        return {i: next(iter(v)) for i, v in vals.items() if len(v) == 1}

    sb_seq = legacy_common("SR", [0x07])
    sb_graph = legacy_common("GR", [0x09, 0x0A, 0x0B])
    sb_crtc = legacy_common("CR", [0x19, 0x1A, 0x1B, 0x1C, 0x1D])

    # --- emit ------------------------------------------------------------
    out = []
    out.append("// Cirrus %s mode tables — GENERATED FILE, do not edit." % args.chip)
    out.append("//")
    out.append("// Source of facts: %s (register values" % args.log)
    out.append("// observed from the real %s VBIOS; recipe =" % args.rom)
    out.append("// %s), regenerated by" % args.recipe)
    out.append("// tools/gen-cirrus-modes.py.")
    out.append("")
    # SR1F (MCLK) is board configuration the ROM sets once at POST — the same
    # byte in every mode dump; clext_setup programs it from here (5446 2Dh ·
    # 5428 1Ch).
    sr1f = {r["SR"].get(0x1F) for r in regs.values()}
    if len(sr1f) != 1 or None in sr1f:
        sys.exit("gen-cirrus-modes: SR1F not constant across the dumps: %r" % sr1f)
    out.append("#define CIRRUS_POST_SR1F 0x%02x" % next(iter(sr1f)))
    out.append("")
    seq.emit(out, terminator=0xffff)
    crtc.emit(out, terminator=0xffff)
    graph.emit(out, terminator=0xffff)
    attr.emit(out, per_line=11)
    out.append("")
    out.append("static struct cirrus_mode_s cirrus_modes[] VAR16 = {")
    for row in rows:
        e = row["info"]
        info = "{%s,%d,%d,%d,%d,%d,%s}" % (
            MM[e["mm"]], e["w"], e["h"], e["bpp"], row["cwidth"], row["cheight"],
            "SEG_CTEXT" if row["text"] else "SEG_GRAPH")
        out.append("    {0x%02x,0x%03x,%s,0x%02x,0x%02x," % (
            row["native"], row["mode"], info, row["misc"], row["hdr"]))
        out.append("     %s,%s,%s,%s}," % (
            row["seq"], row["graph"], row["crtc"], row["attr"]))
    out.append("};")
    out.append("")
    out.append("/* Extended-register state the ROM leaves behind for a legacy VGA mode. */")
    out.append("static u16 cseq_switchback[] VAR16 = {"
               + ",".join("0x%04x" % ((v << 8) | i) for i, v in sorted(sb_seq.items()))
               + ",0xffff};")
    out.append("static u16 cgraph_switchback[] VAR16 = {"
               + ",".join("0x%04x" % ((v << 8) | i) for i, v in sorted(sb_graph.items()))
               + ",0xffff};")
    out.append("static u16 ccrtc_switchback[] VAR16 = {"
               + ",".join("0x%04x" % ((v << 8) | i) for i, v in sorted(sb_crtc.items()))
               + ",0xffff};")
    out.append("")

    Path(args.out).write_text("\n".join(out) + "\n")

    print("gen-cirrus-modes: %d modes -> %s" % (len(rows), args.out))
    print("  seq %d, crtc %d, graph %d, attr %d unique tables"
          % (len(seq.order), len(crtc.order), len(graph.order), len(attr.order)))
    unbound = [r["mode"] for r in rows if r["native"] == 0xff]
    if unbound:
        print("  no native number: " + " ".join("%03x" % m for m in unbound))
    for al, hit in native_extra:
        print("  native %02x -> %s (alias/unmatched, dropped)"
              % (al, " ".join("%03x" % h for h in hit) or "none"))


if __name__ == "__main__":
    main()
