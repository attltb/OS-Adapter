#!/usr/bin/env bash
#
# tools/build-kbpoll-fixture.sh
#
# Build the real-mode KBPOLL test fixture used by experiments/ini/input/kbpoll-rm.ini
# (and, after a snapshot capture, experiments/snap-kbpoll-rm.ini).
#
# Produces build/fixtures/kbpoll-rm.img: a copy of the FreeDOS Floppy-edition
# installed image with
#   - KBPOLL.COM injected at C:\KBPOLL.COM,
#   - FDAUTO.BAT patched to run C:\KBPOLL.COM first thing, and
#   - FDCONFIG.SYS MENUDEFAULT set to menu 4 (HIMEMX only = real mode, NO
#     JEMMEX/EMM386), 1 s timeout — so the guest auto-boots into real mode and
#     drops straight into KBPOLL's BIOS-keyboard-buffer poll loop.
#
# KBPOLL echoes each consumed key's ASCII to debug port 0xE9 (host.log), so the
# fixture is a self-contained probe for real-mode IRQ vectoring: a key only
# reaches the buffer if IRQ1 -> INT 9 runs.  See tools/tests/kbpoll.c.
set -euo pipefail
cd "$(dirname "$0")/.."

BASE=experiments/masters/installed/FD14FLP-installed.img
OUT=build/fixtures/kbpoll-rm.img
COM=build/tests/kbpoll.com
OFF=$((657471 * 512))   # INSTALLED_FIXTURE_OFFSET — C: partition start

make "$COM"
mkdir -p build/fixtures
cp --reflink=auto "$BASE" "$OUT"

export MTOOLS_SKIP_CHECK=1
mcopy -o -i "$OUT@@$OFF" "$COM" ::/KBPOLL.COM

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

# FDAUTO.BAT: run KBPOLL.COM immediately after @ECHO OFF (CRLF preserved).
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
        out.append(b'C:\\KBPOLL.COM')
open(p, 'wb').write(nl.join(out))
PY
mcopy -o -i "$OUT@@$OFF" "$tmpa" ::/FDAUTO.BAT

rm -f "$tmpc" "$tmpa"
echo "built $OUT (real-mode KBPOLL fixture)"
