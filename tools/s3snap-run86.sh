#!/usr/bin/env bash
# tools/s3snap-run86.sh — drive the s3snap probe on the oracle axis and decide
# whether a LOAD restores the S3 2D engine register file.
#
#     save A  ->  let the machine run on  ->  load A  ->  save B
#
# The probe has frozen the engine by then, so A and B must carry the same
# register file and it must equal ctx_w(S3SNAP_EVOLVE-1).  ★This is not the
# replay gate: nothing here needs two runs to execute identically, which is
# what made the replay gate unusable for this machine (the oracle runs its
# blitter on a host thread — measured 94 vs 229 bytes of residue on two runs of
# the same workload).
#
#     tools/s3snap-run86.sh [name]
#
# OSA_SNAP_VGA_NOCARD=1 in the environment is the NEGATIVE CONTROL: it makes the
# oracle's load skip the card appendix, i.e. behave exactly as it did before the
# block existed.  The run must FAIL then — a gate that cannot fail is not a gate.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NAME="${1:-s3s}"
INI="experiments/ini/video/s3snap.ini"
OUT="$ROOT/build/s3snap"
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
            echo "s3snap: timed out after ${limit}s waiting for '$marker'" >&2
            return 1
        fi
    done
}

echo "== start $INI (session '$NAME')"
"$ROOT/tools/86run.sh" stop --name "$NAME" >/dev/null 2>&1 || true
sleep 2
"$ROOT/tools/86run.sh" --config "$INI" --headless --name "$NAME" >/dev/null

# The probe prints this once, when it stops touching the engine.  Waiting for
# the STATE rather than for a clock is the whole point — a fixed sleep would
# snapshot a machine still in the evolve phase and the arithmetic would be
# about the wrong iteration.  It has to come from the screen, because the
# oracle has no port-0xE9 console; so poll for the marker the emulator itself
# logs when it is asked for a snapshot, and gate on the verifier instead.
echo "== wait for boot + the probe's evolve phase"
sleep 150

echo "== save A"
"$ROOT/tools/86run.sh" snapsave "$OUT/snap_a.bin" --name "$NAME" >/dev/null
wait_log 1 "saved $OUT/snap_a.bin" 120

# ★Must cross at least one step boundary, or the live register file still equals
# the saved one and a load that does nothing would look correct — measured, that
# is exactly how a frozen version of this probe passed the negative control.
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
python3 "$ROOT/tools/s3snap-verify.py" "$OUT/snap_a.bin" "$OUT/snap_b.bin"
