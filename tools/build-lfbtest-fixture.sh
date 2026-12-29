#!/usr/bin/env bash
#
# tools/build-lfbtest-fixture.sh
#
# Build the VBE LFB linear-framebuffer test fixture used by
# experiments/ini/video/lfbtest.ini.  Produces build/fixtures/lfbtest.img: a copy of the
# FreeDOS Floppy-edition installed image with
#   - LFBTEST.COM injected at C:\LFBTEST.COM,
#   - FDAUTO.BAT patched to run C:\LFBTEST.COM first thing, and
#   - FDCONFIG.SYS MENUDEFAULT set to menu 4 (HIMEMX only = real mode, NO
#     JEMMEX/EMM386) — unreal-mode LFB access needs real mode, not V86.
#
# LFBTEST sets a VBE LFB mode, takes the BIOS PhysBasePtr (= SeaBIOS-assigned
# PCI BAR0), and writes/reads a signature across the 8MB VRAM via unreal mode,
# reporting PASS/FAIL to 0xE9 (host log).  Verifies the R7 VBE LFB linear axis
# — see tools/tests/lfbtest.c and docs/device/DESIGN-VBE-LFB.md.
set -euo pipefail
cd "$(dirname "$0")/.."

BASE=experiments/masters/installed/FD14FLP-installed.img
OUT=build/fixtures/lfbtest.img
COM=build/tests/lfbtest.com
# C: partition start — derived from the master's own partition table (a
# hardcoded sector went stale when the master was rebuilt and mcopy then
# addressed zeroes; same fix as the Makefile INSTALLED_FIXTURE_OFFSET).
OFF=$(( $(sfdisk -d experiments/masters/installed/FD14FLP-installed.img 2>/dev/null \
          | awk '/start=/{s=$4} END{gsub(",","",s); print s+0}') * 512 ))

[ -f "$BASE" ] || { echo "missing $BASE — install FreeDOS via freedos/<card>/install-floppy.ini first"; exit 1; }

make "$COM"
mkdir -p build/fixtures
cp --reflink=auto "$BASE" "$OUT"

export MTOOLS_SKIP_CHECK=1
mcopy -o -i "$OUT@@$OFF" "$COM" ::/LFBTEST.COM

# FDCONFIG.SYS: default to menu 4 (real mode), 1 s timeout.
tmpc=$(mktemp)
mtype -i "$OUT@@$OFF" ::/FDCONFIG.SYS > "$tmpc"
python3 - "$tmpc" <<'PY'
import sys
p = sys.argv[1]
d = open(p, 'rb').read().replace(b'MENUDEFAULT=2,5', b'MENUDEFAULT=4,1')
open(p, 'wb').write(d)
PY
mcopy -o -i "$OUT@@$OFF" "$tmpc" ::/FDCONFIG.SYS

# FDAUTO.BAT: run LFBTEST.COM immediately after @ECHO OFF (CRLF preserved).
tmpa=$(mktemp)
mtype -i "$OUT@@$OFF" ::/FDAUTO.BAT > "$tmpa"
python3 - "$tmpa" <<'PY'
import sys
p = sys.argv[1]
d = open(p, 'rb').read()
nl = b'\r\n' if b'\r\n' in d else b'\n'
lines = d.split(nl)
out = []
for i, l in enumerate(lines):
    out.append(l)
    if i == 0:                      # after @ECHO OFF
        out.append(b'C:\\LFBTEST.COM')
open(p, 'wb').write(nl.join(out))
PY
mcopy -o -i "$OUT@@$OFF" "$tmpa" ::/FDAUTO.BAT

rm -f "$tmpc" "$tmpa"
echo "built $OUT (VBE LFB linear-framebuffer test fixture)"
