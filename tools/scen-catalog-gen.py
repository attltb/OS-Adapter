#!/usr/bin/env python3
"""Build one deduplicated verification catalogue out of every app recording.

The recordings exist to DISCOVER what real apps do to the card.  They were never
meant to be the unit of verification, and using them as one costs us three
things: 18 verifiers that mostly re-test each other (modes 78% duplicated,
access classes 66%), results that name an app instead of naming the mode that
broke, and coverage that is whatever each app happened to do that day.

So the recordings stay as the source and this generates the catalogue:

  * MODE  — what scan-out does.  Geometry and path.  107 occurrences -> 24.
  * CLASS — what a write does.  Write mode, chain-4, odd/even, map mask,
            set/reset, ROP, bit mask.  246 occurrences -> 83.

Class identity is the REGISTER STATE alone.  Including each occurrence's exact
[lo,hi] made the same operation over slightly different bounds count as separate
classes (129 instead of 83) — that difference is where an app's buffer happened
to end, not what the write does.  The span is recorded as a property instead,
and it is load-bearing: a class that covered 8 KB of a 64 KB aperture is a
localized path — a HUD, a status bar, a sprite — and the past Hocus bug had
exactly that shape, the HUD coming out right while everything around it was
wrong because the HUD is drawn a different way.  Painting a full-screen field
for such a class would misrepresent it, so the pattern kind is derived from the
span and the format rather than being one size for everything.

MODE LINKAGE.  Each class carries the modes it was actually exercised in, so a
class case runs where it lived rather than in a guessed canonical mode for its
format — which is what closes the gap where a bug needs one specific mode AND
one specific write path together.  The recorder supplies this: a mode change is
announced AFTER the fact, so writes issued just before one get attributed to the
mode being left, and membership therefore requires a real share (5%) of the
class's bytes.  Without that threshold a_pop's chain-4 256-colour class came out
as living in a TEXT mode.

A class can legitimately have no linkage — it happened before any mode was
announced — and that is reported rather than left to read as "runs nowhere".

    tools/scen-catalog-gen.py                 # -> tools/tests/device/scen_catalog.h
    tools/scen-catalog-gen.py --dry-run
"""

import argparse
import glob
import os
import re
import sys
from collections import defaultdict

HDR_GLOB = "tools/tests/device/scen_*.h"

# This catalogue is the CIRRUS one, and nothing else may enter it.
#
# Every recording states the card it was taken on, and the generated headers
# carry the reason in their own words: a mode-set stream is replayed VERBATIM,
# and the app's BIOS wrote that card's EXTENSION registers inside it (SR>=07 /
# GR>=09 / CR>=19).  Merging an S3 table here would poke S3 values at Cirrus
# extensions in the shared cases — and would silently re-cut scen_catalog.h,
# invalidating the vgacase / vgamset / vplanes goldens all at once.
#
# ★THE HAZARD IS NOT HYPOTHETICAL.  vgatrace-rerecord.sh --card writes its
# output as scen_a_<name>.<card>.h "beside the old ones", and that name matches
# both this glob AND the Makefile prerequisite $(wildcard scen_a_*.h) — so the
# next build after any re-record would have rebuilt the catalogue with the
# foreign card folded in, with no diagnostic.  Card-specific tables belong under
# tools/tests/device/cards/<card>/, which neither pattern reaches; this guard is
# the backstop for anything that lands here anyway.
CATALOG_CARD = "cirrus"


def _keeps_card(path, card=CATALOG_CARD):
    """True if this recording belongs in the catalogue being cut for `card`.

    A header with no SCEN_CARD at all is kept ONLY for Cirrus: the
    pre-2026-07-30 recordings predate the field and are all Cirrus.  Rejecting
    them would quietly shrink that catalogue, which is the failure this guard
    exists to prevent — but treating them as belonging to whatever card is
    being cut would be the same bug pointed the other way.
    """
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError:
        return True
    m = re.search(r'#define\s+SCEN_CARD\s+"([^"]*)"', text)
    if m is None:
        return card == CATALOG_CARD
    if m.group(1) == card:
        return True
    print("catalog: skipping %s (recorded on %s, not %s)"
          % (path, m.group(1), card), file=sys.stderr)
    return False
# The pre-2026-07-30 recordings, kept beside the live ones instead of being
# replaced by them.  Re-recording every app on the current tree produced tables
# that are CLEANER — each one holds only what its own app did — but the old
# corpus had reached device states the new runs did not (write mode 3, several
# read-compare classes), and those are properties of the datapath, not of who
# found them.  So both are read, and a legacy file merges into the SAME app bit
# as its live counterpart: one app, everything it has ever been seen to do.
#
# What is NOT merged away is where a case came from.  A case that only the old
# corpus reaches is marked LEGACY-ONLY in the emitted comment and counted in the
# summary, because that corpus was recorded on a different firmware (the real
# GD5446 ROM, via the build-time CIRRUS_VBIOS_REAL path) and a case only it
# reaches may not be reachable on what we ship.
LEGACY_GLOB = "tools/tests/device/legacy/scen_*.h"
OUT = "tools/tests/device/scen_catalog.h"

# A class that never covered more than this is a localized path.  64 KB is the
# aperture, so a quarter of it is already "part of the screen, not the screen".
LOCAL_MAX = 16384

# The generated comment now carries the row index ("[3] cirrus.text").  That is
# per-app numbering, so leaving it in the label makes the SAME mode from two
# apps look like two modes — dedup went 24 -> 36 the moment it appeared.
IDX_RE = re.compile(r"^\[\d+\]\s*")

RASTER_RE = re.compile(r"\{\s*(\d+),\s*0x([0-9a-f]+),\s*(\d+)u?\s*\}")
RFILE = ["SR", "GR", "CR", "AR"]

# The RASTER axis — registers rewritten WHILE the beam is in the visible area.
# A write at vblank is a page flip; the same write mid-frame is a raster effect,
# and the scanline is the whole point.
#
# This axis has TWO sources and needs both.  The recordings know WHICH registers
# matter and how much (CR0C: 21236 mid-frame writes across 9 apps), but the
# trace folds a storm into (file, index, count) — the values and scanlines are
# gone, so a recording can say "CR18 was rewritten mid-frame" and still not
# reproduce a split screen.  Reading the app's source gives the procedure but
# no idea which effects carry weight.  So: recordings set the priority, source
# reading supplies the reproduction, and the two are joined here.
#
# The map below is the join.  A register with no effect is a COVERAGE GAP and is
# reported as one rather than left to be noticed.
RASTER_EFFECT = {
    (2, 0x0C): "start addr + pel pan",     # CR0C  \
    (2, 0x0D): "start addr + pel pan",     # CR0D   } srfeat s_scroll
    (3, 0x13): "start addr + pel pan",     # AR13  /
    (2, 0x18): "line compare split",       # CR18  — srfeat s_split (source-derived:
                                           #        Second Reality PLZPART, never
                                           #        seen in our recordings)
    (2, 0x13): "CR13 offset (logical line width)",   # srfeat s_offset.  Added
                                           #        BECAUSE the raster axis flagged it:
                                           #        5 apps rewrite it mid-frame and
                                           #        reading SR's source never would
                                           #        have produced it (SR does not use
                                           #        it).  That is the join earning its
                                           #        keep in the recording->source
                                           #        direction.
    (0, 0x00): None,                       # SR00 reset — 0 hits in every recording,
                                           #        i.e. the detector fires on it and
                                           #        the apps never actually do it
}

MSET_RE  = re.compile(r"\{ 0x([0-9a-f]{2}), 0x([0-9a-f]{2}), 0x([0-9a-f]{2}) \}")
MSET_AT_RE = re.compile(r"\{ (\d+)u, (\d+)u \}")

# A "stream" of a couple of writes is not a mode set — it is what the generator
# emits when a recording never captured one (a_tb35 has a single-write row).
# Replaying it would program nothing and report a mode nobody set.
MSET_MIN = 8

MODE_RE = re.compile(
    r"\{\s*(\d+)u,\s*(\d+)u,\s*(\d+)u,\s*(0x[0-9A-Fa-f]+)u\s*\},\s*/\*\s*(.*?)\s*\*/")
CLASS_RE = re.compile(
    r"\{\s*([\d,\s]+?),\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+),"
    r"\s*([\d,\s]+?),\s*(0x[0-9A-Fa-f]+),\s*(\d+),"
    r"\s*(0x[0-9A-Fa-f]+)UL,\s*(0x[0-9A-Fa-f]+)UL"
    r"(?:,\s*(0x[0-9A-Fa-f]+)u)?\s*\}"
    r"\s*,?\s*/\*\s*(.*?)\s*\(([\d]+) bytes written\)")

FMT_PACKED8, FMT_MODEX, FMT_PLANAR4, FMT_TEXT = 0, 1, 2, 3
FMT_NAME = ["packed8", "modeX", "planar4", "text"]
PAT_FIELD, PAT_ITEM, PAT_TEXT = 0, 1, 2
PAT_NAME = ["field", "item", "text"]

# Where the derivation below is known to be wrong, say so here rather than
# bending the rule — a rule with an exception written into it stops being
# readable, and the exceptions are the interesting part.
PAT_OVERRIDE = {
    # "label substring": PAT_*,
}

# HOW TO ENTER A MODE.  The catalogue describes what scan-out DID; it does not
# say how to get there, and a class case has to be run somewhere.  So: an
# explicit table, keyed by the mode's own register signature.
#
# `flags` is that signature — chain4 | odd_even<<1 | chain_oe<<2 | shift<<3, and
# CR17 & 0x63 in the high byte — so the mapping is read off the hardware state,
# not guessed from geometry.  0x2313 is chain-4 with the 256-colour shift = mode
# 13h; 0x6312 is the same shift WITHOUT chain-4 = Mode X; 0x6313 is the packed
# SVGA path.
#
# 640x400 planar16 IS A CONFLATION, and the entry says which of the merged modes
# it runs.  The trace records the mode the DEVICE scanned out, and 0Dh (320x200,
# both axes doubled), 0Eh (640x200, line-doubled) and a native 640x400 planar all
# report 640x400 planar16 — so one catalogue row stands for up to three guest
# geometries.  The recordings decide which one this runs: simulating every
# captured mode-set stream (26 of them) finds exactly one 640-wide planar
# graphics set — CR01=0x4F, CR13=0x28, CR09 bit7 double-scan, SR04 planar,
# GR06=0x05 — and it is present in ALL 17 recordings, while the 320-wide 0Dh
# signature (CR01=0x27, CR13=0x14/0x18) appears in two.  So 0Eh it is.
#
# What that costs, said out loud: the classes contributed by the 0Dh apps
# (a_cosmo, a_keen1) run at 640x200 rather than 320x200.  Both axes still do the
# identical thing, so the comparison is sound; what is lost is that this row no
# longer speaks for their geometry.  The runner checks the mode it landed in
# against this row's w/h, so a wrong recipe here reports itself instead of
# quietly verifying somewhere else.
#
# Entry kinds: 1 = INT 10h mode, 2 = VBE mode, 3 = INT 10h 13h then unchain.
ENTRY_NONE, ENTRY_BIOS, ENTRY_VBE, ENTRY_MODEX = 0, 1, 2, 3
MODE_ENTRY = {
    (720, 400, 0x2304, "cirrus.text"):        (ENTRY_BIOS,  0x03),
    (720, 400, 0x2304, "vga.text"):           (ENTRY_BIOS,  0x03),
    (640, 400, 0x6302, "cirrus.planar16/IL"):    (ENTRY_BIOS, 0x0E),
    (640, 400, 0x2313, "cirrus.packed8/LEGACY"): (ENTRY_BIOS, 0x13),
    (640, 400, 0x6312, "cirrus.packed8/LEGACY"): (ENTRY_MODEX, 0x13),
    (640, 400, 0x6312, "cirrus.packed8/IL"):     (ENTRY_MODEX, 0x13),
    (640, 480, 0x6302, "cirrus.planar16/IL"):    (ENTRY_BIOS, 0x12),
    (640, 480, 0x6313, "cirrus.packedSVGA"):     (ENTRY_VBE,  0x101),
    (800, 600, 0x6313, "cirrus.packedSVGA"):     (ENTRY_VBE,  0x103),
    (1024, 768, 0x6313, "cirrus.packedSVGA"):    (ENTRY_VBE,  0x105),
    # Same VBE mode, GR05 shift left at 0 instead of 2.  In Cirrus extended mode
    # SR07 owns the pixel path and GR05's shift register does not reach it, so
    # this is 105h with a register the class itself programs — the recipe is the
    # same mode set and apply_class supplies the rest.  Measured: the state held
    # 29 frames in the recording, so it is somewhere a driver rests, not a
    # mode-set transient.  It was the only mode 2A / 2D were ever seen in, and
    # they were skipping for want of this line.
    (1024, 768, 0x6303, "cirrus.packedSVGA"):    (ENTRY_VBE,  0x105),
    # 24bpp.  CR17 bit 5 (address wrap) is clear in these and set in every
    # 8bpp SVGA row, which is the only thing in the catalogue key that tells
    # the depths apart — `bpp` is vs.vbe.bpp and stays 0 on the Cirrus native
    # path, so the key cannot carry it.  Recorded from Win3.1 16M at the two
    # resolutions its master was never frozen at, both of which render as
    # shredded scanlines while 1024x768 is clean.
    (640, 480, 0x4313, "cirrus.packedSVGA"):     (ENTRY_VBE,  0x112),
    (800, 600, 0x4313, "cirrus.packedSVGA"):     (ENTRY_VBE,  0x115),
}


def derive_fmt(c):
    """Which pixel format the write path implies, from the register state alone.

    The class fields are exactly the register fields, so this is a reading of
    the hardware's own rules, not a heuristic:
      chain-4 with the 256-colour shift  -> byte per pixel
      the 256-colour shift without it    -> Mode X, same pixels across 4 planes
      the B8000 window with odd/even     -> text / CGA cell addressing
      anything else                      -> 4-plane planar
    """
    wm, shift, chain4, oe, mapmode, mask, sr, esr, rop, rot, rdmode = c["head"]
    if chain4 and shift == 2:
        return FMT_PACKED8
    if shift == 2:
        return FMT_MODEX
    if mapmode == 3:
        return FMT_TEXT
    return FMT_PLANAR4


def derive_pat(c, fmt):
    for frag, pat in PAT_OVERRIDE.items():
        if frag in c["label"]:
            return pat
    if fmt == FMT_TEXT:
        return PAT_TEXT
    if c["span_min"] <= LOCAL_MAX:
        return PAT_ITEM
    return PAT_FIELD


def load(path):
    src = open(path).read()
    m = re.search(r'#define SCEN_NAME "([^"]+)"', src)
    name = m.group(1) if m else os.path.splitext(os.path.basename(path))[0]

    # Keep the rows IN HEADER ORDER, nulls included: SCEN_CLASS[].modes indexes
    # into this array, and dropping a row here would silently shift every bit
    # past it onto the wrong mode.  Nulls are skipped where they are consumed.
    modes = []
    mblk = src[src.find("SCEN_MODE[]"):src.find("SCEN_MODESET[]")]
    for w, h, bpp, flags, label in MODE_RE.findall(mblk):
        label = IDX_RE.sub("", label)
        # "none" is the decoder saying it could not resolve a render path for
        # that record, and it then reports the HOST surface size — a_hocus
        # contributed seven "1600x1200 none" rows that way and they are not
        # modes.  Treat them like a null row: they must keep their slot so the
        # class mode bits stay aligned, but they are not catalogue cases.
        if int(w) == 0 or int(h) == 0 or label == "none":
            modes.append(None)           # "none observed" — the record missed it
        else:
            modes.append((int(w), int(h), int(flags, 16), label))

    # Mode-set streams, kept verbatim: a mode set is a few writes per target so
    # it survives the trace's folding intact, and replaying the APP's own stream
    # is the point — issuing INT 10h would test the BIOS's sequence instead.
    msets = []
    ms = src[src.find("SCEN_MODESET[] = {"):src.find("SCEN_MODESET_AT[]")]
    at = src[src.find("SCEN_MODESET_AT[] = {"):src.find("#define SCEN_MODESET_N")]
    writes = [tuple(int(x, 16) for x in m) for m in MSET_RE.findall(ms)]
    for first, n in ((int(a), int(b)) for a, b in MSET_AT_RE.findall(at)):
        if n >= MSET_MIN:
            msets.append(tuple(writes[first:first + n]))

    rasters = []
    ri = src.find("SCEN_RASTER[] = {")
    if ri >= 0:
        for fi, idx, hits in RASTER_RE.findall(src[ri:src.find("#define SCEN_RASTER_N", ri)]):
            rasters.append((int(fi), int(idx, 16), int(hits)))

    classes = []
    cs = src.find("SCEN_CLASS[]")
    cblk = src[cs:src.find("#define SCEN_CLASS_N", cs)] if cs >= 0 else ""
    for m in CLASS_RE.finditer(cblk):
        head = tuple(int(v) for v in m.group(1).split(",")) \
             + (int(m.group(2), 16), int(m.group(3), 16), int(m.group(4), 16)) \
             + tuple(int(v) for v in m.group(5).split(","))
        bm = int(m.group(6), 16)
        alpha = int(m.group(7))
        lo, hi = int(m.group(8), 16), int(m.group(9), 16)
        # alpha is part of the KEY, not a decoration: the same register tuple
        # written in alphanumeric mode and in graphics mode are two different
        # device paths, and folding them lost the text one every time (the
        # graphics rows are far heavier, so they won the merge).
        classes.append({
            "key": head + (bm, alpha), "head": head, "bm": bm, "alpha": alpha,
            "modebits": int(m.group(10), 16) if m.group(10) else 0,
            "label": m.group(11), "span": hi - lo + 1, "bytes": int(m.group(12)),
        })
    return name, modes, classes, msets, rasters


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("-o", "--out", default=None)
    # ★WHY A CARD IS A PARAMETER AND NOT A SECOND SCRIPT.
    #
    # Folding many recordings into one catalogue is not a Cirrus convenience —
    # it is what makes the axis BUILD.  A generated table runs ~23 KB of C, a
    # verification .COM holds all its data in a single 64 KB DGROUP, and this
    # card has 17 recorded modes: 390 KB of tables against a 64 KB ceiling.
    # vgacase already died of exactly this once (silently, for three days) after
    # the 07-30 catalogue merge pushed it 192 bytes over.
    #
    # Deduplication is what closes that gap, and the dedup logic is the whole
    # body of this script.  Copying it per card would fork the thing every
    # verifier depends on; parameterising the SOURCE and the CARD leaves one
    # implementation and one place for a bug to live.
    ap.add_argument("--card", default=CATALOG_CARD,
                    help="only fold recordings taken on this card (default: %s)"
                         % CATALOG_CARD)
    ap.add_argument("--dir", default=None,
                    help="directory holding scen_*.h (default: the Cirrus one)")
    args = ap.parse_args()

    card = args.card
    src = args.dir or os.path.dirname(HDR_GLOB)
    out = args.out or (OUT if card == CATALOG_CARD
                       else os.path.join(src, "scen_catalog.h"))
    args.out = out

    files = sorted(glob.glob(os.path.join(src, "scen_*.h")))
    files = [f for f in files if not f.endswith("scen_catalog.h")]
    files = [f for f in files if _keeps_card(f, card)]
    # Legacy recordings are Cirrus-only by construction — they predate the
    # SCEN_CARD field entirely — so they join a Cirrus run and no other.
    legacy = sorted(glob.glob(LEGACY_GLOB)) if card == CATALOG_CARD else []
    if not files:
        print("no recordings found", file=sys.stderr)
        return 1

    apps = []
    mode_src, class_src, class_info = defaultdict(int), defaultdict(int), {}
    mset_src = defaultdict(int)
    raster_src, raster_hits = defaultdict(int), {}
    class_modes = defaultdict(set)
    # One bit per APP, not per file: a legacy file shares its live counterpart's
    # bit so the provenance column keeps meaning "which apps exercise this".
    app_bit = {}
    live_modes, live_classes, live_msets = set(), set(), set()
    for f in files + legacy:
        is_live = f in files
        name, modes, classes, msets, rasters = load(f)
        if name not in app_bit:
            app_bit[name] = 1 << len(apps)
            apps.append(name)
        bit = app_bit[name]
        if is_live:
            live_modes.update(m for m in modes if m is not None)
            live_msets.update(msets)
            live_classes.update(c["key"] for c in classes)
        for m in modes:
            if m is not None:
                mode_src[m] |= bit
        # ★Legacy contributes MODES and CLASSES only — not mode-set streams.
        # The union of everything overflows the .COM's single 64 KB DGROUP by
        # 19,530 bytes (measured), and the streams are what carry the weight: 28
        # -> 75 of them.  They are also the part that legitimately belongs to the
        # new corpus, because a mode-set stream is a verbatim replay of how THIS
        # tree's firmware reaches a mode.  What was actually lost in the re-record
        # was access classes (22 of them: write mode 3, several read-compare
        # paths), and a class is a datapath configuration — it does not go stale
        # with the firmware that happened to be loaded when it was found.
        if is_live:
            for ms in msets:
                mset_src[ms] |= bit
        for fi, idx, hits in rasters:
            raster_src[(fi, idx)] |= bit
            raster_hits[(fi, idx)] = raster_hits.get((fi, idx), 0) + hits
        for c in classes:
            class_src[c["key"]] |= bit
            # Translate this app's local mode bits into global mode keys.  The
            # recorder now records which mode each class actually ran in, so a
            # class case no longer has to guess a mode from its format.
            for i in range(min(16, len(modes))):   # SCEN_CLASS[].modes is 16-bit at the source
                if (c["modebits"] >> i) & 1 and i < len(modes) and modes[i]:
                    class_modes[c["key"]].add(modes[i])
            prev = class_info.get(c["key"])
            if prev is None:
                class_info[c["key"]] = dict(c, span_min=c["span"], span_max=c["span"])
            else:
                prev["span_min"] = min(prev["span_min"], c["span"])
                prev["span_max"] = max(prev["span_max"], c["span"])
                prev["bytes"] += c["bytes"]

    # Most-used first: a case that 16 apps reach is more load-bearing than one
    # only Windows 3.1 in 16 colours ever did, and if the catalogue ever has to
    # be truncated it should be truncated from the tail.
    modes = sorted(mode_src, key=lambda m: (-bin(mode_src[m]).count("1"), m))
    classes = sorted(class_src,
                     key=lambda k: (-bin(class_src[k]).count("1"), -class_info[k]["bytes"]))

    L = []
    L.append("/*")
    L.append(" * GENERATED by tools/scen-catalog-gen.py — do not edit.")
    L.append(" *")
    L.append(" * The verification catalogue: every distinct thing the app recordings")
    L.append(" * found, deduplicated, with provenance.  The recordings discover; this is")
    L.append(" * what gets verified.  See the generator's docstring for why the unit is")
    L.append(" * the mode and the access path rather than the app.")
    L.append(" */")
    L.append("")
    L.append("#ifndef SCEN_CATALOG_H")
    L.append("#define SCEN_CATALOG_H")
    L.append("")
    L.append("/* Which recordings a case came from, as a bit per app.  A case that only")
    L.append(" * one app reaches is not less important, but it is a different risk, and")
    L.append(" * a failing case should be able to say whom it affects. */")
    L.append(f"#define CAT_APP_N {len(apps)}")
    L.append("static const char * const CAT_APP[CAT_APP_N] = {")
    for i in range(0, len(apps), 4):
        L.append("    " + " ".join(f'"{a}",' for a in apps[i:i + 4]))
    L.append("};")
    L.append("")
    L.append("/* Pixel format the write path implies — read off the register state. */")
    for i, n in enumerate(FMT_NAME):
        L.append(f"#define CAT_FMT_{n.upper():8s} {i}u")
    L.append("")
    L.append("/* How to draw for this case.  Not one pattern for everything: a localized")
    L.append(" * path wants a known item on a known background, and text has no pixels of")
    L.append(" * its own for a grid to land on. */")
    for i, n in enumerate(PAT_NAME):
        L.append(f"#define CAT_PAT_{n.upper():6s} {i}u")
    L.append("")
    L.append("/* How a mode is entered.  Unknown is a first-class value: a case that")
    L.append(" * cannot be reached is reported as skipped, never run in a mode we")
    L.append(" * merely hope is close enough. */")
    L.append("#define CAT_ENTRY_NONE  0u")
    L.append("#define CAT_ENTRY_BIOS  1u    /* INT 10h, AL = entry_val */")
    L.append("#define CAT_ENTRY_VBE   2u    /* VBE set mode, BX = entry_val */")
    L.append("#define CAT_ENTRY_MODEX 3u    /* INT 10h 13h, then unchain */")
    L.append("")
    L.append(f"#define CAT_MODE_N {len(modes)}")
    L.append("static const struct {")
    L.append("    unsigned int  w, h;")
    L.append("    unsigned int  flags;")
    L.append("    unsigned long apps;")
    L.append("    unsigned char entry_kind;    /* CAT_ENTRY_* — 0 means we do not")
    L.append("                                  * know how to reach this mode, and")
    L.append("                                  * a guess would be worse than a gap */")
    L.append("    unsigned int  entry_val;")
    L.append("    const char   *path;")
    L.append("} CAT_MODE[CAT_MODE_N] = {")
    n_entry = 0
    for w, h, flags, label in modes:
        n = bin(mode_src[(w, h, flags, label)]).count("1")
        ek, ev = MODE_ENTRY.get((w, h, flags, label), (ENTRY_NONE, 0))
        if ek:
            n_entry += 1
        L.append(f'    {{ {w:5d}u, {h:4d}u, {flags:#07x}u, '
                 f'0x{mode_src[(w, h, flags, label)]:08X}UL, {ek}u, {ev:#06x}u,'
                 f' "{label}" }},   /* {n} app(s) */')
    L.append("};")
    L.append("")
    # Reading the split mask.  Every consumer must go through this — a bare
    # `.modes_lo >> mi` is correct only while the catalogue has under 32 modes,
    # and that was true right up until it wasn't.
    L.append("/* Did class c run in CAT_MODE[] row mi?  The mask is split across two")
    L.append(" * 32-bit halves because unsigned long is 32 bits in the 16-bit build. */")
    L.append("#define CAT_MODES_HAS(c, mi) \\")
    L.append("    ((mi) < 32 ? (((c).modes_lo >> (mi)) & 1UL)  \\")
    L.append("               : (((c).modes_hi >> ((mi) - 32)) & 1UL))")
    L.append("#define CAT_MODES_ANY(c)  ((c).modes_lo || (c).modes_hi)")
    L.append("")
    L.append(f"#define CAT_CLASS_N {len(classes)}")
    L.append("static const struct {")
    L.append("    unsigned char wm, shift, chain4, oe, mapmode;")
    L.append("    unsigned char mask, sr, esr, rop, rot, rdmode, bm;")
    L.append("    unsigned char alpha;         /* GR06 bit 0: 1 = graphics, 0 = alphanumeric */")
    L.append("    unsigned long span_min;      /* smallest span any app used it over */")
    # ★TWO HALVES, not one unsigned long.  The mask is a bit per CAT_MODE[] row
    # and `unsigned long` is 32 bits under the 16-bit Watcom the tests build
    # with, so it silently truncated once the catalogue passed 32 modes — and it
    # does the moment the pre-2026-07-30 recordings are merged back in (27 old
    # modes union 22 new = 40).  A truncated mask does not fail: the class simply
    # stops being linked to its high-numbered modes and vgacase skips those cases
    # while still printing a row, which is the quiet-coverage-loss shape this
    # suite keeps paying for.  CAT_MODES_HAS() below is the only way to read it.
    L.append("    unsigned long modes_lo;      /* bit per CAT_MODE[] row it ran in, 0..31  */")
    L.append("    unsigned long modes_hi;      /* ...and 32..63.  Use CAT_MODES_HAS(). */")
    L.append("    unsigned long apps;")
    L.append("    unsigned char fmt, pat;")
    L.append("    const char   *label;")
    L.append("} CAT_CLASS[CAT_CLASS_N] = {")
    mode_pos = {m: i for i, m in enumerate(modes)}
    unlinked = []
    counts = defaultdict(int)
    for k in classes:
        c = class_info[k]
        fmt = derive_fmt(c)
        pat = derive_pat(c, fmt)
        counts[(FMT_NAME[fmt], PAT_NAME[pat])] += 1
        mmask = 0
        for mk in class_modes.get(k, ()):
            if mk in mode_pos:
                mmask |= 1 << mode_pos[mk]
        if not mmask:
            unlinked.append(k)
        wm, shift, chain4, oe, mapmode, mask, sr, esr, rop, rot, rdmode = c["head"]
        n = bin(class_src[k]).count("1")
        L.append(
            f'    {{ {wm}, {shift}, {chain4}, {oe}, {mapmode}, '
            f'{mask:#04x}, {sr:#04x}, {esr:#04x}, {rop}, {rot}, {rdmode}, {c["bm"]:#04x},'
            f' {c["alpha"]},'
            f' {c["span_min"]}UL, 0x{mmask & 0xFFFFFFFF:08X}UL,'
            f' 0x{(mmask >> 32) & 0xFFFFFFFF:08X}UL, 0x{class_src[k]:08X}UL,'
            f' CAT_FMT_{FMT_NAME[fmt].upper()}, CAT_PAT_{PAT_NAME[pat].upper()},'
            f' "{c["label"]}" }},   /* {n} app(s){"" if k in live_classes else "  LEGACY-ONLY"} */')
    L.append("};")
    L.append("")
    msets = sorted(mset_src, key=lambda k: (-bin(mset_src[k]).count("1"), -len(k)))
    L.append("/* Mode-set streams, exactly as the apps issued them.  These do NOT merge")
    L.append(" * into the class/mode lists: a stream is HOW a mode is reached, it pokes")
    L.append(" * the card's extension registers, and it is the one thing that has to stay")
    L.append(" * verbatim.  Deduplicated across recordings all the same — 112")
    L.append(" * occurrences were 50 distinct streams. */")
    L.append(f"#define CAT_MSET_N {len(msets)}")
    # ★DGROUP BUDGET — every consumer of this header is a .COM with ONE 64 KB
    # group for all of its data, and CAT_MSET is by far the heaviest table here
    # (the register writes themselves, thousands of them).  A scenario that only
    # walks classes and modes must be able to leave it out.
    #
    # MEASURED 2026-08-02: vgacase.com stopped linking on 07-30 when the catalog
    # merge (`4830a7b`) took classes 85->95 / modes 27->40 — "size of group
    # DGROUP exceeds 64k by 192 bytes".  That axis then sat dead for three days
    # while the golden check kept printing its last successful run as a verdict,
    # because a skipped run left the old report in place.  The harness half of
    # that is fixed in verify-vga.sh / vga-golden.sh; this is the other half.
    L.append("#ifndef SCEN_CAT_NO_MSET")
    L.append("static const struct { unsigned char port, idx, val; } CAT_MSET[] = {")
    flat = []
    at = []
    for ms in msets:
        at.append((len(flat), len(ms), mset_src[ms]))
        flat.extend(ms)
    for i in range(0, len(flat), 6):
        L.append("    " + " ".join(
            "{ 0x%02x, 0x%02x, 0x%02x }," % w for w in flat[i:i + 6]))
    L.append("};")
    L.append("static const struct { unsigned int first, n; unsigned long apps; }")
    L.append("CAT_MSET_AT[CAT_MSET_N] = {")
    for first, n, ap in at:
        L.append(f"    {{ {first}u, {n}u, 0x{ap:08X}UL }},"
                 f"   /* {bin(ap).count('1')} app(s) */")
    L.append("};")
    L.append("#endif /* SCEN_CAT_NO_MSET */")
    L.append("")
    rasters = sorted(raster_src, key=lambda k: -raster_hits.get(k, 0))
    L.append("/* Raster axis: registers the apps rewrote WHILE the beam was in the")
    L.append(" * visible area.  Same write at vblank is a page flip; mid-frame it is an")
    L.append(" * effect, and the scanline is the point.")
    L.append(" *")
    L.append(" * `effect` is the source-derived scenario that reproduces it, or 0 when")
    L.append(" * there is none — the trace folds a storm to (file, index, count), so the")
    L.append(" * recording knows a register MATTERS but not how to replay it.  A 0 is a")
    L.append(" * coverage gap and the runner reports it as one. */")
    L.append(f"#define CAT_RASTER_N {len(rasters)}")
    L.append("static const struct {")
    L.append("    unsigned char file, idx;     /* 0=SR 1=GR 2=CR 3=AR */")
    L.append("    unsigned long hits, apps;")
    L.append("    const char   *name;")
    L.append("    const char   *effect;        /* 0 = no scenario reproduces it.  Not NULL:")
    L.append("                                  * these .COMs do not pull in <stddef.h>. */")
    L.append("} CAT_RASTER[CAT_RASTER_N] = {")
    n_gap = 0
    for fi, idx in rasters:
        eff = RASTER_EFFECT.get((fi, idx))
        if eff is None:
            n_gap += 1
        L.append(f'    {{ {fi}u, {idx:#04x}u, {raster_hits.get((fi, idx), 0)}UL,'
                 f' 0x{raster_src[(fi, idx)]:08X}UL, "{RFILE[fi]}{idx:02X}",'
                 f' {("0" if eff is None else chr(34) + eff + chr(34))} }},'
                 f'   /* {bin(raster_src[(fi, idx)]).count("1")} app(s) */')
    L.append("};")
    L.append("")
    L.append("#endif /* SCEN_CATALOG_H */")

    text = "\n".join(L) + "\n"
    if args.dry_run:
        print(text)
    else:
        with open(args.out, "w") as f:
            f.write(text)
        lo_cls = sum(1 for k in classes if k not in live_classes)
    lo_mod = sum(1 for m in modes if m not in live_modes)
    print(f"{args.out}: 모드 {len(modes)}개, 클래스 {len(classes)}개, 앱 {len(apps)}개")
    for (fmt, pat), n in sorted(counts.items()):
        print(f"    {fmt:8s} / {pat:6s}  {n:3d}")
    print(f"    legacy 전용: 모드 {lo_mod}개 / 클래스 {lo_cls}개  (구 코퍼스에서만 관측 — 실 ROM 환경)")
    print(f"    진입 가능 모드: {n_entry} / {len(modes)}")
    print(f"    모드셋 스트림: {len(msets)}개, 쓰기 {len(flat)}개")
    print(f"    라스터 레지스터: {len(rasters)}개, 그중 재현 시나리오 없음 {n_gap}개")
    if unlinked:
        # Say it rather than let a zero mask read as "runs in no mode".  These
        # are classes the recorder saw before any mode was announced, or whose
        # every mode fell under the attribution threshold.
        print(f"    모드 연결 없음: {len(unlinked)} / {len(classes)}"
              f"  (모드 통보 전에 발생했거나 귀속 비중 미달)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
