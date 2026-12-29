#!/bin/bash
#
# run-audio-test.sh — wrap a tone-test scenario end-to-end:
#
#   1. make new CONFIG=<ini>     (boot, runs .COM, dumps /AUDIO.WAV via
#                                  iodebug 0x8AE2, halts at BREAK)
#   2. pkill the QEMU process    (BREAK halts the guest, not QEMU)
#   3. copy /AUDIO.WAV out of the run's machine folder
#   4. invoke tools/audio-analyze.py with the expected-Hz assertion
#
# Usage:
#   tools/run-audio-test.sh <ini> --expected-hz N [--min-rms M]
#                                 [extra audio-analyze args]
#
# Exits non-zero if make / copy / analyze fails.  Leaves the wav in
# build/<basename>-audio.wav for follow-up inspection.

set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "usage: $0 <config.ini> [audio-analyze args]" >&2
    exit 2
fi

CONFIG="$1"; shift
NAME="$(basename "$CONFIG" .ini)"
LOG="build/${NAME}.log"
WAV="build/${NAME}-audio.wav"

# Run the test.  `make new` runs QEMU in the foreground and the guest
# halts on iodebug BREAK — but QEMU stays up (it's a halt, not a
# shutdown).  Tail the log for the audio-dump completion line, then
# pkill.  Fall back to a 60 s timeout if the dump never arrives.
echo "[run-audio] booting $CONFIG..."
: > "$LOG"
timeout 60 make new CONFIG="$CONFIG" > "$LOG" 2>&1 &
MAKE_PID=$!
DEADLINE=$(( SECONDS + 60 ))
while [[ $SECONDS -lt $DEADLINE ]]; do
    if grep -q "AUDIO-CAP\] dump /AUDIO.WAV.*status=0x0x0" "$LOG" 2>/dev/null; then
        sleep 0.2     # let mtools see the FAT write finalize
        break
    fi
    sleep 0.5
done
pkill -f "qemu-system-x86_64" 2>/dev/null || true
wait "$MAKE_PID" 2>/dev/null || true
sleep 0.3

# Sanity: did audio_capture dump fire?
if ! grep -q "audio capture dump" "$LOG"; then
    echo "[run-audio] FAIL: iodebug 0x8AE2 (audio_capture_dump) never invoked" >&2
    tail -20 "$LOG" >&2
    exit 1
fi
if ! grep -q "dump /AUDIO.WAV.*status=0x0" "$LOG"; then
    echo "[run-audio] FAIL: meta_write_file failed" >&2
    grep "AUDIO-CAP" "$LOG" >&2 || true
    exit 1
fi

# /AUDIO.WAV lands in the run's machine folder (META = that folder —
# docs/platform/DESIGN-INSTALL-LAYOUT.md).
MACH="$(make --no-print-directory print-machine-dir CONFIG="$CONFIG" 2>/dev/null)"
if [[ ! -f "$MACH/AUDIO.WAV" ]]; then
    echo "[run-audio] FAIL: $MACH/AUDIO.WAV not found" >&2
    exit 1
fi
echo "[run-audio] copying /AUDIO.WAV from $MACH..."
cp "$MACH/AUDIO.WAV" "$WAV"

# Analyze.
echo "[run-audio] analyzing $WAV..."
tools/audio-analyze.py "$WAV" "$@"
