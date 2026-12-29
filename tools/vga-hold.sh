#!/usr/bin/env bash
# vga-hold.sh — tell a scenario to stop at step K and hold the frame.
#
#   tools/vga-hold.sh vgatrans 7     # both axes hold at step 7
#   tools/vga-hold.sh vgatrans off   # back to a normal full run
#
# Writes HOLD.TXT into the guest images with mcopy.  No compile, no image
# rebuild: the scenario reads it at start (vga_hold.h) and spins when it gets
# there, and verify-vga.sh's settle detection photographs the held frame.
#
# This replaces the habit of writing a new probe binary per question — four of
# those existed (svgaimg / textimg / gr06img / svgasol) and each cost a build
# and two boots to show one state a runner already visits.
set -u
cd "$(dirname "$0")/.."

name=${1:?usage: vga-hold.sh <scenario> <step|off>}
step=${2:?usage: vga-hold.sh <scenario> <step|off>}
ini=experiments/ini/video/$name.ini
[ -f "$ini" ] || { echo "vga-hold: no ini for $name" >&2; exit 1; }

tmp=$(mktemp); trap 'rm -f "$tmp"' EXIT
[ "$step" = "off" ] && printf -- '-1\n' > "$tmp" || printf '%s\n' "$step" > "$tmp"

# ── SAY WHICH ROW THAT IS ────────────────────────────────────────────────────
# vga_hold.h parses the file in DECIMAL (`v = v*10 + (c-'0')`) while the reports
# print row numbers in HEX (`[VGARENDV] 14`) and the frames/aperture gates take
# hex.  So `vga-hold.sh <axis> 14` stops at row 0x0E, not 0x14 — and 0x00-0x09
# read the same under both, which is why it stayed hidden.  The behaviour is left
# alone deliberately (it is the reference every past note was written against);
# what is removed here is the SILENCE about it.  Measured 2026-08-11: a state
# dump was read as 1600x1200 when the machine was sitting in mode 03.
if [ "$step" != "off" ]; then
    case "$step" in
        *[!0-9]*) echo "vga-hold: step must be decimal digits or 'off' (got '$step')" >&2
                  exit 1 ;;
    esac
    printf 'vga-hold: step=%s is DECIMAL — the scenario will stop at row 0x%02X\n' \
           "$step" "$step"
fi

fixture_written=0
why="does not exist"
put() {   # $1 = image
    [ -f "$1" ] || return 0
    local off
    off=$(sfdisk -d "$1" 2>/dev/null |
          awk '/start=/{ s=$4; gsub(",","",s); if (s+0 > m) m = s+0 } END{ print m+0 }')
    [ "${off:-0}" -gt 0 ] || return 0
    MTOOLS_SKIP_CHECK=1 mcopy -o -i "$1"@@$((off * 512)) "$tmp" ::/HOLD.TXT 2>/dev/null &&
        echo "  $1 <- HOLD.TXT=$step"
}

# Build the fixture BEFORE injecting: prun/86run run make on the way up, and a
# make that rebuilds the fixture re-clones it from the master, taking HOLD.TXT
# with it — the run would then sail past the step you asked it to stop at, which
# reads exactly like "the hold is broken".  Same ordering rule as vga-frames.sh.
if [ -f "tools/tests/device/$name.c" ]; then
    make --no-print-directory "build/fixtures/installed-$name.img" ||
        { echo "vga-hold: fixture build failed" >&2; exit 1; }
fi

# The FIXTURE is the source both axes copy from — prun rebuilds its GPT wrapper
# and 86run rebuilds its converted image on every launch, so anything written
# only into those is wiped before the guest sees it.  (Measured: the first
# version injected there and the run went straight through to the end.)
fixture=build/fixtures/installed-$name.img
if put "$fixture" && [ -f "$fixture" ]; then fixture_written=1; else why="does not exist"; fi
[ -f "$fixture" ] && [ "$fixture_written" = 0 ] && why="exists, but mcopy failed"
# Best effort for the derived images too, in case a launcher reuses them.
put "$(make --no-print-directory print-c-img CONFIG="$ini" 2>/dev/null)"
put "build/86box-installed-$name.img"

# ── AND REFUSE TO NO-OP ──────────────────────────────────────────────────────
# The fixture is GUESSED from the scenario name above, and the guess is wrong for
# every axis whose ini names a different binary — `vgarender-virge.ini` boots
# `installed-vgarendv.img`, `vgafuzz-trio64.ini` boots `installed-vgafuzz.img`.  The
# old code's `[ -f ] || return 0` then wrote nothing at all and said nothing, and
# the run sailed to the end looking exactly like a broken hold.  The guessing is
# left as it is; not saying so is not.
if [ "$fixture_written" = 0 ]; then
    want=$(tools/config.py c-image-source "$ini")
    {
        echo "vga-hold: THE FIXTURE WAS NOT WRITTEN — the hold will NOT hold."
        echo "  guessed fixture : $fixture ($why)"
        echo "  (anything written into the derived images above is re-cloned away"
        echo "   from the fixture when prun/86run launch, so those do not count.)"
        echo "  the ini names   : ${want:-<no C: image>}"
        echo "  This script guesses the fixture from the SCENARIO name; when the two"
        echo "  differ, inject by hand or use the ini's fixture:"
        echo "      MTOOLS_SKIP_CHECK=1 mcopy -o -i ${want:-<fixture>}@@<part-offset> hold.txt ::/HOLD.TXT"
        echo "  (vga-frames.sh / vga-aperture.sh read image= from the ini and do not"
        echo "   have this hole.)"
    } >&2
    exit 1
fi
