#!/usr/bin/env bash
# virge-win31-record.sh — record the S3 ViRGE Windows driver's mode-set streams,
# one trace per display mode, and generate the scenario tables from them.
#
#   tools/virge-win31-record.sh                 # every mode in the matrix
#   tools/virge-win31-record.sh 640x480:24      # just these
#
# ── WHY THIS EXISTS ──────────────────────────────────────────────────────────
# Every Windows 3.1 recording in tools/tests/device/ was taken on CIRRUS:
#
#     scen_a_w31std.h  w31cir  w31256  w3164k  w3116m  w3116m640  w3116m800
#                                   ... all of them #define SCEN_CARD "cirrus"
#
# and those headers state the invariant themselves: a mode-set stream is replayed
# VERBATIM, and the app's BIOS wrote that card's EXTENSION registers inside it
# (SR>=07 / GR>=09 / CR>=19).  Replaying a Cirrus stream on an S3 pokes S3
# extensions with Cirrus values — meaningless by construction.  "Re-record on the
# target card instead", says the generated header, and that is all this does.
#
# The consequence was measured, not assumed: 640x480 16.7M came out broken on the
# ViRGE master while the 500-case differential fuzz stayed green, because NO axis
# in the tree had ever driven this card through a Windows mode-set.  The fuzz
# perturbs outward from legal modes; it does not synthesize a driver's stream.
#
# ── WHY A SEPARATE DRIVER, not a row in vgatrace-recipes.tsv ─────────────────
# A recipe row names ONE ini.  This axis is one master x 20 modes, and the mode
# lives in the guest's SYSTEM.INI — so the ini is generated per mode by
# virge-win31-mode.sh rather than existing as 20 committed files.  Recording is
# otherwise unchanged: vgatrace-record.sh does the capture (it owns the
# stale-stage guard and the before/after content hash), vgatrace-gen.py does the
# generation.  Nothing here reimplements either.
#
# ★Output lands under tools/tests/device/cards/s3_virge/ and never over the
# committed Cirrus tables, which stay the oracle for the Cirrus axis.  See the
# DEVDIR comment for why a subdirectory rather than the flat naming that
# vgatrace-rerecord.sh --card documents.
#
# ★RECORDING IS NOT VERIFICATION.  Producing a table for a new card yields no
# verdict: there is no previous value to diff a card-coupled stream against.
# What gets judged afterwards is the SCENARIO run against that card's own golden
# (vgamset-virge / vgarender-virge).
set -u
cd "$(dirname "$0")/.."

# ★NOT tools/tests/device/ itself.  scen-catalog-gen.py globs scen_*.h there and
# the Makefile depends on $(wildcard tools/tests/device/scen_a_*.h), so a card
# table dropped beside the Cirrus ones gets folded into the shared catalogue on
# the next build — silently re-cutting scen_catalog.h and invalidating the
# vgacase / vgamset / vplanes goldens together.  A subdirectory matches neither
# pattern.  (The generator also carries a SCEN_CARD guard now, as a backstop for
# anything that lands in the flat directory anyway — including
# vgatrace-rerecord.sh --card, whose documented output name walks right into it.)
DEVDIR=tools/tests/device/cards/s3_virge
SETTLE=${VIRGE_SETTLE:-130}
SHOTDIR=${VIRGE_SHOTDIR:-build/virge-modesweep}

# The 17 modes the driver ACCEPTS, out of the 20 virge-win31-mode.sh stages.
#
# OEM0.INF lists combinations the card cannot actually run: measured 2026-08-02,
# s3virge.drv puts up "The selected display mode is not supported by your
# hardware configuration" and leaves the card in text mode for
#
#     1280x1024x24 = 3.75 MB      1600x1200x15/16 = 3.66 MB
#
# while everything at or below 1280x1024x16 = 2.50 MB comes up.  On a 4 MB
# ViRGE/DX that is the driver reserving off-screen memory for the accelerator,
# not a device gap — the arm dump reads arm=vga.text(10) with CR3A[4] clear, so
# no enhanced mode was ever programmed.  Recording them would capture a trace
# with no mode-set stream in it.
#
# ★They are still a verification datum, just not this axis's: which modes the
# driver accepts is a function of what the card reports as installed memory, so
# the accept/decline split belongs in the mode-set axis's expectations.
MODES=${*:-"640x480:8 640x480:15 640x480:16 640x480:24
            800x600:8 800x600:15 800x600:16 800x600:24
            1024x768:8 1024x768:15 1024x768:16 1024x768:24
            1152x864:8
            1280x1024:8 1280x1024:15 1280x1024:16
            1600x1200:8"}

mkdir -p traces "$SHOTDIR"
export SDL_AUDIODRIVER=dummy
export AUDIO_DEVICE=null      # both emulators drive the PC speaker for real

fail=0; ok=0
for m in $MODES; do
    res=${m%%:*}; depth=${m##*:}
    tag="virge-$res-$depth"

    ini=$(tools/virge-win31-mode.sh "$res" "$depth") || {
        echo "[rec] $tag: staging failed"; fail=$((fail + 1)); continue; }

    # The master auto-runs WIN from AUTOEXEC.BAT, so there is no cmd: step —
    # booting IS reaching the mode.  settle: rather than a flat wait, because a
    # screen that has stopped changing is the only honest "Windows is up" marker
    # and boot time varies with the depth (24bpp paints 3x the bytes).
    if ! tools/vgatrace-record.sh "$tag" "$ini" "$SETTLE" \
             "shot:$SHOTDIR/$res-$depth.rec.png"; then
        echo "[rec] $tag: recording failed"; fail=$((fail + 1)); continue
    fi

    # A trace that exists but holds no mode-set stream is the failure mode this
    # tree has already paid for once (a green sweep from a run that recorded
    # nothing).  Check the artefact, not the exit status.
    [ -s "traces/$tag.vgtr" ] || {
        echo "[rec] $tag: EMPTY TRACE — not generating"; fail=$((fail + 1)); continue; }

    name="a_${res//x/_}_$depth"
    if tools/vgatrace-gen.py "traces/$tag.vgtr" --name "$name" --card s3_virge \
           > "$DEVDIR/scen_$name.h.tmp"; then
        mv -f "$DEVDIR/scen_$name.h.tmp" "$DEVDIR/scen_$name.h"
        printf '[rec] %-14s -> scen_%s.h  (%s streams)\n' "$tag" "$name" \
               "$(grep -oP '#define SCEN_MODESET_N \K[0-9]+' "$DEVDIR/scen_$name.h" 2>/dev/null || echo '?')"
        ok=$((ok + 1))
    else
        rm -f "$DEVDIR/scen_$name.h.tmp"
        echo "[rec] $tag: generation failed"; fail=$((fail + 1))
    fi
done

tools/prun.sh stop >/dev/null 2>&1
echo "[rec] done: $ok recorded, $fail failed"
[ "$fail" = 0 ]
