#!/bin/bash
#
# Build the Duke Nukem 3D "VBE 800x600 = 37 Hz" repro fixture from the master
# FD14FLP-installed.img.  Produces:
#   build/fixtures/duke800.img — boots FreeDOS and launches Duke3D straight into
#                                its VESA 2.0 800x600 mode, no keystrokes.
#
# The guest software state is identical to the master's.
#
# Two things are injected on top of the master:
#   1. C:\GAMES\DUKE3D\DUKE3D.CFG  <- experiments/lib/doskit/SETUP-CF/DUKE3D-vbe800x600.CFG
#      Duke3D's own SETUP.EXE writes this; the master does not carry one, so a
#      fresh run would sit in SETUP asking for a video mode.  The stashed copy
#      is a completed SETUP: ScreenMode=1 (VESA 2.0), 800x600, SB16 at A220 I5.
#   2. C:\FDAUTO.BAT — replaced with a minimal one that ends in DUKE3D.
#
# FDCONFIG.SYS is left alone on purpose: the default menu entry (2 = JEMMEX,
# XMS+VCPI for DOS/4GW) is the configuration Duke3D was measured under, and the
# 5-second menu wait costs nothing in a headless run.  Nothing here selects a
# video card — that is the ini's job, and it is the variable under test
# (experiments/ini/video/duke800.ini = Cirrus, duke800-trio64.ini = S3).
#
# Usage:  tools/build-duke800-fixture.sh
set -euo pipefail
PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$PROJECT_DIR/experiments/masters/installed/FD14FLP-installed.img"
CFG="$PROJECT_DIR/experiments/lib/doskit/SETUP-CF/DUKE3D-vbe800x600.CFG"
OUT="$PROJECT_DIR/build/fixtures/duke800.img"

[ -f "$SRC" ] || { echo "missing $SRC — install FreeDOS via freedos/install-floppy.ini first"; exit 1; }
[ -f "$CFG" ] || { echo "missing $CFG"; exit 1; }

# ★Ask the image for the guest partition offset.  The rung fixture scripts
# hardcoded 657471, which the master outgrew — every mcopy there addressed a run
# of zeroes.  Never
# hardcode it.  Same derivation as INSTALLED_FIXTURE_OFFSET in the Makefile:
# the LAST `start=` in the partition dump is the guest FAT partition.
P0_OFF=$(( $(sfdisk -d "$SRC" 2>/dev/null | awk '/start=/{s=$4} END{gsub(",","",s); print s+0}') * 512 ))
[ "$P0_OFF" -gt 0 ] || { echo "could not derive the guest partition offset from $SRC"; exit 1; }

mkdir -p "$(dirname "$OUT")"
echo "=> $OUT  (guest partition @ $P0_OFF)"
cp --reflink=auto "$SRC" "$OUT"

FDAUTO=$(mktemp)
cat > "$FDAUTO" << 'INNER'
@ECHO OFF
REM - duke800 fixture (tools/build-duke800-fixture.sh) — boot straight into
REM - Duke3D so the VESA 800x600 modeset happens with no keystrokes.
set DOSDRV=C:
set DOSDIR=C:\FREEDOS
path %DOSDIR%\BIN
set TEMP=%DOSDIR%\TEMP
set TMP=%TEMP%
set LANG=EN
set TZ=EST
set BLASTER=A220 I5 D1 H5 P330 T6
CTMOUSE
C:
CD \GAMES\DUKE3D
DUKE3D
INNER

MTOOLS_SKIP_CHECK=1 mcopy -o -i "$OUT@@$P0_OFF" "$FDAUTO" ::/FDAUTO.BAT
MTOOLS_SKIP_CHECK=1 mcopy -o -i "$OUT@@$P0_OFF" "$CFG" ::/GAMES/DUKE3D/DUKE3D.CFG
rm -f "$FDAUTO"

# Read back what actually landed — an mcopy that addressed the wrong offset
# fails quietly enough to leave a fixture that boots the stock AUTOEXEC.
echo "--- C:\\ (readback)"
MTOOLS_SKIP_CHECK=1 mdir -i "$OUT@@$P0_OFF" ::/ | sed -n '3,20p'
echo "--- C:\\GAMES\\DUKE3D\\DUKE3D.CFG (readback)"
MTOOLS_SKIP_CHECK=1 mcopy -n -i "$OUT@@$P0_OFF" ::/GAMES/DUKE3D/DUKE3D.CFG - | grep -a '^Screen\(Mode\|Width\|Height\)'
echo "done."
