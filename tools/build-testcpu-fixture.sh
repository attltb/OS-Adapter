#!/usr/bin/env bash
#
# tools/build-testcpu-fixture.sh
#
# Build the real-mode TESTCPU instruction-exerciser fixture used by
# experiments/ini/cpu/testcpu-rm.ini (and the per-class tcpu*-rm.ini siblings).
#
# Produces build/fixtures/testcpu-rm.img: a copy of the FreeDOS Floppy-edition
# installed image with
#   - TESTCPU.COM injected at C:\TESTCPU.COM,
#   - FDAUTO.BAT patched to run C:\TESTCPU.COM first thing,
#   - FDCONFIG.SYS MENUDEFAULT set to menu 4 (HIMEMX only = real mode, NO
#     JEMMEX/EMM386), 1 s timeout — so the guest auto-boots into real mode and
#     runs TESTCPU.COM straight away.
#
# TESTCPU issues outw(0x8A00,0x8AE0) = checkpoint BREAK at entry, then reads its run
# mode from the iodebug port and runs ONE of two oracles (a single binary does both):
#   - checksum: per-form FNV checksum to debug port 0xE9 (host.log), compared HV-golden
#     vs pure-JIT.
#   - sweep: marker-bounded per-case full-state jit-vs-HV differential.
# The host selects via `chk-cmd testcpu-cfg <checksum|sweep> [count]` at the BREAK,
# then resumes.  See tools/tests/cpu/common/testcpu_engine.h.
set -euo pipefail
cd "$(dirname "$0")/.."

# $1 = test COM basename under tools/tests/ (default "testcpu").  Builds a
# real-mode auto-run fixture build/fixtures/<name>-rm.img injecting <NAME>.COM.
NAME=${1:-testcpu}
UPPER=$(echo "$NAME" | tr 'a-z' 'A-Z')

# ★8.3 OR IT DOES NOT RUN, AND THE FAILURE LOOKS LIKE A CLASS FAILURE.
#
# The Makefile's installed-%.img path already refuses a stem longer than eight
# characters (see "★8.3 OR IT DOES NOT RUN" there).  This script is the OTHER
# path to the same fixture and had no such check, so the refusal was reachable
# from one door and not the other.  mtools stores a longer stem under a mangled
# short name (TCPUSSLIM.COM -> TCPUSS~1.COM) with the long one only in an LFN
# entry, and FreeDOS COMMAND.COM cannot resolve that without an LFN driver — so
# FDAUTO's `C:\<NAME>.COM` line does nothing and the guest sits at the prompt.
#
# The mcopy readback gate below does NOT catch it: mtools resolves the LFN, so
# the .COM reads back fine.  What the campaign then reports is
# `CKSUM-FAIL(g=0 i=0)` — which reads as "this oracle class failed", not as
# "this fixture cannot run".  Measured 2026-08-27 on a 9-character class name.
# Refuse here too; keep the long descriptive name on the .ini.
if [ "$(printf '%s' "$NAME" | wc -c)" -gt 8 ]; then
    echo "build-testcpu-fixture: '$NAME' is $(printf '%s' "$NAME" | wc -c) chars — DOS 8.3 allows 8." >&2
    echo "  FDAUTO would call C:\\$UPPER.COM, which mtools stores as a ~1 short name that" >&2
    echo "  COMMAND.COM cannot resolve; the guest boots to a prompt and the campaign" >&2
    echo "  reports CKSUM-FAIL(g=0 i=0) as though the oracle had failed." >&2
    echo "  Rename the .c to <=8 chars; keep the long name on the .ini." >&2
    exit 1
fi

# No mtools / sfdisk (Windows · 박스 러너 0b): the same verbs through tools/fat-edit.py (pyfatfs).
if ! command -v mcopy >/dev/null 2>&1; then
    mcopy() {   # mcopy [-o|-n] -i IMG@@OFF SRC DST  (DST «-» = stdout)
        local x=() s; while [ $# -gt 0 ]; do case "$1" in -o|-n) shift;; -i) x+=("$2"); shift 2;; *) x+=("$1"); shift;; esac; done
        if [ "${x[2]}" = - ]; then python3 tools/fat-edit.py get "${x[0]}" "${x[1]#::/}"
        else python3 tools/fat-edit.py put "${x[0]}" "${x[1]}" "${x[2]#::/}"; fi; }   # no «::/» to MSYS2: it would rewrite it as a path list
    mtype() { python3 tools/fat-edit.py get "$2" "${3#::/}"; }   # mtype -i IMG@@OFF PATH
fi
command -v sfdisk >/dev/null 2>&1 || sfdisk() { [ "$1" = -d ] && echo "x : start= $(( $(python3 tools/fat-edit.py offset "$2") / 512 )),"; }
BASE=experiments/masters/installed/FD14FLP-installed.img
OUT=build/fixtures/$NAME-rm.img
COM=build/tests/$NAME.com
# C: partition start.  DERIVED, never hardcoded: a stale literal lands the mcopy
# outside every partition, mtools warns "non DOS media" and the fixture boots to a
# FreeDOS prompt with no .COM — a silent failure that costs a whole session.
# Same derivation as the Makefile's INSTALLED_FIXTURE_OFFSET (last partition start).
OFF=$(( $(sfdisk -d "$BASE" 2>/dev/null | awk '/start=/{s=$4} END{gsub(",","",s); print s+0}') * 512 ))
[ "$OFF" -gt 0 ] || { echo "build-testcpu-fixture: cannot derive C: offset from $BASE" >&2; exit 1; }

make "$COM"
mkdir -p build/fixtures
cp --reflink=auto "$BASE" "$OUT"

export MTOOLS_SKIP_CHECK=1
mcopy -o -i "$OUT@@$OFF" "$COM" ::/$UPPER.COM
# Refuse, don't warn: prove the .COM is readable back out of the image.
mcopy -n -i "$OUT@@$OFF" ::/$UPPER.COM - > /dev/null 2>&1 \
  || { echo "build-testcpu-fixture: $UPPER.COM not readable back from $OUT@@$OFF" >&2; exit 1; }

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

# FDAUTO.BAT: run <NAME>.COM immediately after @ECHO OFF (CRLF preserved).
tmpa=$(mktemp)
mtype -i "$OUT@@$OFF" ::/FDAUTO.BAT > "$tmpa"
python3 - "$tmpa" "$UPPER" <<'PY'
import sys
p, upper = sys.argv[1], sys.argv[2]
d = open(p, 'rb').read()
nl = b'\r\n' if b'\r\n' in d else b'\n'
lines = d.split(nl)
out = []
for i, l in enumerate(lines):
    out.append(l)
    if i == 0:                      # after @ECHO OFF
        out.append(b'C:\\' + upper.encode() + b'.COM')
open(p, 'wb').write(nl.join(out))
PY
mcopy -o -i "$OUT@@$OFF" "$tmpa" ::/FDAUTO.BAT

rm -f "$tmpc" "$tmpa"
echo "built $OUT (real-mode $UPPER fixture)"
