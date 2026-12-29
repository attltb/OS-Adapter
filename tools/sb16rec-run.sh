#!/usr/bin/env bash
#
# tools/sb16rec-run.sh — SB16 recording (§audio-in) end to end, no microphone needed.
#
#   tools/sb16rec-run.sh [ini] [secs]       (default experiments/ini/sound/sb16-rec.ini, 90)
#
# 1. A PipeWire null sink `osa_rec_test` (no speaker, the desktop's default devices
#    untouched) gets a 1 kHz sine at −6 dBFS as ONE gapless stream (sox → pacat).
#    ★Not a looped file: each `paplay` restart left ~43 ms of silence and a phase
#    jump in the feed, which a recording then showed as a gap (2026-11-21, one
#    rec16 = 960 Hz and a 941-sample hole in a Win98 Sound Recorder take).
# 2. The VMM captures that sink's monitor through the real ALSA capture path on
#    both jacks: AUDIO_IN_DEVICE=pulse (Mic In) + AUDIO_LINE_IN_DEVICE=pulse
#    (Line In — one device, opened once) + PULSE_SOURCE=osa_rec_test.monitor.
# 3. The guest (tools/tests/device/sb16rec.c) records through the DSP and logs
#    what it measured; the [SB16REC] lines are printed here.
# The sink and the player are removed on exit, whatever happens.
set -u
cd "$(dirname "$0")/.."

INI=${1:-experiments/ini/sound/sb16-rec.ini}
SECS=${2:-90}
SINK=osa_rec_test
TMP=$(mktemp -d)
MOD=""; PLAYER=""

cleanup() {
    [ -n "$PLAYER" ] && kill "$PLAYER" 2>/dev/null
    [ -n "$MOD" ] && pactl unload-module "$MOD" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT

MOD=$(pactl load-module module-null-sink sink_name=$SINK sink_properties=device.description=$SINK) || {
    echo "[sb16rec] could not create the PipeWire null sink"; exit 1; }
sox -n -r 48000 -c 2 -b 16 -e signed -t raw - synth 3600 sine 1000 vol 0.5 |
    pacat -d $SINK --raw --rate=48000 --channels=2 --format=s16le &
PLAYER=$!   # pacat; sox ends with it (SIGPIPE)

# Mic In and Line In on the same source (AUDIO_LINE_IN_DEVICE): the shared-device path.
out=$(tools/prun.sh once "$INI" "$SECS" AUDIO_IN_DEVICE=pulse AUDIO_LINE_IN_DEVICE=pulse \
      PULSE_SOURCE=$SINK.monitor 2>&1)
echo "$out" | grep -E "^\[prun\] (exit|once)"
log=$(echo "$out" | sed -n 's/.*log=\([^ ]*\).*/\1/p' | head -1)
[ -f "$log" ] || { echo "[sb16rec] no log"; exit 1; }
/bin/grep -a -E "\[SB16REC\]|\[alsa-in\]" "$log"
