#!/usr/bin/env python3
"""tools/recint-cd.py — the tone CD for tools/tests/device/recint.c (§rec-tap).

Writes build/fixtures/RECINT.CUE + RECINT.BIN: one AUDIO track, 30 s of a 630 Hz sine
at −6 dBFS (16384), L = R.  630 Hz so a recording of it cannot be mistaken for the
mic test's 1 kHz or the FM voice's 440 Hz.  experiments/ini/sound/recint.ini seeds
both files into META (`meta_seed`) and inserts the cue as `meta:/RECINT.CUE`.
"""
import math, os, struct, sys

out = sys.argv[1] if len(sys.argv) > 1 else "build/fixtures"
os.makedirs(out, exist_ok=True)
rate, secs, hz, amp = 44100, 30, 630, 16384
frames = secs * 75 * 588                      # whole CD sectors (588 stereo frames each)
period = [int(round(amp * math.sin(2 * math.pi * hz * i / rate))) for i in range(rate)]
with open(os.path.join(out, "RECINT.BIN"), "wb") as f:
    sec = bytearray()
    for i in range(frames):
        v = period[i % rate]                  # 630 Hz divides 44100: 70 samples a cycle, seamless
        sec += struct.pack("<hh", v, v)
        if len(sec) >= 1 << 20:
            f.write(sec); sec = bytearray()
    f.write(sec)
with open(os.path.join(out, "RECINT.CUE"), "w", newline="\r\n") as f:
    f.write('FILE "RECINT.BIN" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n')
print(f"wrote {out}/RECINT.CUE + RECINT.BIN ({frames * 4} bytes, {secs} s of {hz} Hz)")
