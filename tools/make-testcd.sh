#!/usr/bin/env bash
# tools/make-testcd.sh — make the discs of the asset «testcd» (experiments/lib/testcd/): what the inis disk/multi-cue ·
# mixed-cue · iso-fs · dvd-5g · dvd-in-cd-drive have in their CD drive.  Takes a second; safe to run again.
set -euo pipefail
cd "$(dirname "$0")/.."
D=$(tools/assets.py dir testcd); mkdir -p "$D"
python3 tools/synth-multi-cue.py "$D"
python3 tools/synth-mixed-cue.py "$D"
python3 tools/tests/device/dvdimg.py "$D/TEST.ISO" 0.01
python3 tools/tests/device/dvdimg.py "$D/dvd-5g.iso" 5
