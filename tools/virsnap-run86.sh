#!/usr/bin/env bash
# tools/virsnap-run86.sh — drive the virsnap probe on the oracle axis and decide
# whether a LOAD restores the ViRGE streams processor and S3D 2D register file.
#
#     save A  ->  let the machine run on  ->  load A  ->  save B
#
# ★This is not the replay gate, and it cannot be.  The replay gate needs two
# runs to execute identically, which this machine does not do: 86Box runs the
# ViRGE blitter on a FIFO thread and its triangles on a second render thread, so
# how far a fixed cycle budget carries the guest is a host-scheduling question
# (measured on the Trio64 sibling: 94 bytes of residue on one run, 229 on the
# next).  Instead the probe holds the card STILL between steps and the verdict
# is arithmetic — see tools/virsnap-verify.py.
#
#     tools/virsnap-run86.sh [name]
#
# OSA_SNAP_VGA_NOCARD=1 in the environment is the NEGATIVE CONTROL: it makes the
# oracle's load skip the card appendix, i.e. behave exactly as it did before the
# block existed.  The run must FAIL then — a gate that cannot fail is not a gate.
# ★That knob has to reach EVERY apply site; the Trio64 work found one that had
# been missed, which made the gate unable to fail while looking like it passed.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NAME="${1:-vrs}"
INI="experiments/ini/video/virsnap.ini"
OUT="$ROOT/build/virsnap"
LOG="$ROOT/build/86session/$NAME/86box.stdout"

mkdir -p "$OUT"
rm -f "$OUT"/snap_?.bin

# ★`grep -c` prints 0 AND exits non-zero when nothing matches, so the obvious
# `$(grep -c ... || echo 0)` emits "0\n0" and `[` then complains it wants an
# integer — while the loop body runs anyway.  Count with a pipeline that always
# succeeds instead.
count_log() { grep -c -F -- "$1" "$LOG" 2>/dev/null || true; }

wait_log() {   # wait_log <count-of-marker> <marker> <timeout-s>
    local want="$1" marker="$2" limit="$3" t=0 n
    while :; do
        n="$(count_log "$marker")"
        [ "${n:-0}" -ge "$want" ] && return 0
        sleep 2; t=$((t + 2))
        if [ "$t" -ge "$limit" ]; then
            echo "virsnap: timed out after ${limit}s waiting for '$marker'" >&2
            return 1
        fi
    done
}

echo "== start $INI (session '$NAME')"
"$ROOT/tools/86run.sh" stop --name "$NAME" >/dev/null 2>&1 || true
sleep 2
"$ROOT/tools/86run.sh" --config "$INI" --headless --name "$NAME" >/dev/null

# The probe evolves for 2000 iterations before it starts stepping.  Waiting for
# the STATE and not for a clock would be better, but the oracle has no port-0xE9
# console and its screen is not readable from here — so wait generously and let
# the VERIFIER be the gate: it recomputes from the step number in the block, so
# a snapshot taken during the evolve phase fails loudly rather than passing on a
# stale expectation.
echo "== wait for boot + the probe's evolve phase"
sleep 180

echo "== save A"
"$ROOT/tools/86run.sh" snapsave "$OUT/snap_a.bin" --name "$NAME" >/dev/null
wait_log 1 "saved $OUT/snap_a.bin" 120

# ★Must cross at least one step boundary, or the live register file still equals
# the saved one and a load that does nothing would look correct — measured on
# the Trio64 sibling, that is exactly how a frozen probe passed the negative
# control.  VIRSNAP_STEP_SECS is 30.
echo "== let the machine run on (past a step boundary)"
sleep 40

echo "== load A"
"$ROOT/tools/86run.sh" snapload "$OUT/snap_a.bin" --name "$NAME" >/dev/null
wait_log 1 "loaded $OUT/snap_a.bin" 120

echo "== save B"
"$ROOT/tools/86run.sh" snapsave "$OUT/snap_b.bin" --name "$NAME" >/dev/null
wait_log 1 "saved $OUT/snap_b.bin" 120

"$ROOT/tools/86run.sh" stop --name "$NAME" >/dev/null 2>&1 || true

echo
python3 "$ROOT/tools/virsnap-verify.py" "$OUT/snap_a.bin" "$OUT/snap_b.bin"
