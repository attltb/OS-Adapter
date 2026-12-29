#!/bin/bash
#
# Build the VESA VBE conformance fixture: SciTech Display Doctor 6.53's
# VBETEST.EXE auto-launched under FreeDOS.  Produces:
#   experiments/masters/fixtures/FD14FLP-vbetest.img — auto-launch C:\VESA\VBETEST.EXE
#
# VBETEST is the industry-standard VESA VBE Compliance Test (SciTech, the
# "does this VBE BIOS actually conform" tool that UniVBE shipped).  It is a
# CauseWay-bound 32-bit DOS-extender program, so it exercises the SAME R7
# axis as the games — DPMI/DOS-extender + protected mode + VBE 4F0x mode set
# + LINEAR framebuffer (LFB) linear writes — but as a formal third-party
# conformance suite rather than one game's happy path.  It enumerates the VBE
# modes, sets each, and renders test patterns (including LFB modes), letting
# the operator confirm our VBE (SeaVGABIOS + DISPI + the dedicated LFB slot,
# docs/device/DESIGN-VBE-LFB.md) matches the spec.
#
# LICENSING: VBETEST.EXE is from SciTech Display Doctor 6.53, which SciTech
# released as freeware ("6.x Free Edition", reg code 00000-173D626E-02002).
# It is a third-party binary — like the game fixtures it is kept UNTRACKED
# (experiments/lib/doskit/VESA/, never committed).  This script only assembles it into a
# boot image; obtain VBETEST.EXE separately (SciTech Display Doctor 6.53 DOS,
# e.g. archive.org "scitechdoctor") and drop it at the path below.
#
# IMPORTANT: run VBETEST STANDALONE — do NOT load the UniVBE TSR, or you would
# be testing SciTech's VBE implementation instead of ours.  This fixture never
# loads UniVBE; VBETEST alone probes whatever VBE is currently resident (ours).
#
# Boot menu: FreeDOS default (MENUDEFAULT=2 = JEMMEX) gives XMS+VCPI for the
# CauseWay extender.  If the extender fails to init a PM host, pick CONFIG
# menu 3 (JEMM386) at the boot prompt.
set -euo pipefail
PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
. "$PROJECT_DIR"/tools/osa-paths.sh && osa_env_check   # 마스터·스냅샷을 쓴다 — experiments/ 링크 확인 (osa-paths.conf)
SRC="$PROJECT_DIR/experiments/masters/installed/FD14FLP-installed.img"
OUT="$PROJECT_DIR/experiments/masters/fixtures/FD14FLP-vbetest.img"
VBE="$PROJECT_DIR/experiments/lib/doskit/VESA/VBETEST.EXE"

[ -f "$SRC" ] || { echo "missing $SRC — install FreeDOS via freedos/<card>/install-floppy.ini first"; exit 1; }
[ -f "$VBE" ] || { echo "missing $VBE — extract VBETEST.EXE from SciTech Display Doctor 6.53 (freeware) into experiments/lib/doskit/VESA/"; exit 1; }

P0_OFF=$((657471 * 512))   # INSTALLED_FIXTURE_OFFSET — C: partition start

echo "=> $OUT"
cp --reflink=auto "$SRC" "$OUT"

export MTOOLS_SKIP_CHECK=1
mmd   -i "$OUT@@$P0_OFF" ::/VESA 2>/dev/null || true
mcopy -o -i "$OUT@@$P0_OFF" "$VBE" ::/VESA/VBETEST.EXE

FDAUTO=$(mktemp)
cat > "$FDAUTO" << 'INNER'
@ECHO OFF
set DOSDRV=C:
set DOSDIR=C:\FREEDOS
path %DOSDIR%\BIN
set TEMP=%DOSDIR%\TEMP
set TMP=%TEMP%
set LANG=EN
set TZ=EST
C:
cd \VESA
VBETEST
INNER
mcopy -o -i "$OUT@@$P0_OFF" "$FDAUTO" ::/FDAUTO.BAT
rm -f "$FDAUTO"
echo "done — boot experiments/ini/video/vbetest.ini and drive VBETEST interactively."
