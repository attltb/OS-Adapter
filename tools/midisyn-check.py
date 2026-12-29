#!/usr/bin/env python3
"""
midisyn-check.py — verdict for the MPU-401 GM synth scenario.

The guest cannot hear, so tools/tests/device/midisyn.c cannot judge itself
(see its header).  It plays a fixed score instead, and this reads the
host's mixer output back and asks whether the right pitches came out at
the right times.

Input is the raw PCM tee the VMM writes when AUDIO_WAV is set:
48 kHz, signed 16-bit little-endian, stereo interleaved.  Not a WAV — no
header — which is why this exists rather than a call to audio-spectral.py.

  AUDIO_WAV=/tmp/midisyn.raw tools/prun.sh once \\
      experiments/ini/sound/midisyn.ini 90
  tools/midisyn-check.py /tmp/midisyn.raw

★THE WINDOWS ARE FOUND, NOT ASSUMED.  Boot time varies by tens of seconds
between runs and axes, so a fixed offset into the capture would measure
whatever happened to be playing.  Instead the score's own shape locates
it: find the loud stretches, expect exactly three, and check each one's
pitch.  A hardcoded timeline is the classic way to measure the wrong
second and believe it (feedback_key_the_coordinate_on_the_event_not_its_index).

★EACH EXPECTED PITCH IS TESTED FOR, rather than ranking whatever is
loudest and comparing.  See the comment in main() — ranking failed a
correct chord, because a detuned pad's harmonics outrank a fundamental.

★DURATIONS DO NOT CROSS AXES, PITCHES DO.  See MIN_NOTE_S — the oracle's MIDI
stream is paced by its emulated machine, so the same note yields ~0.9 s of
samples there against our 2.5 s.  Compare what note sounded, not how long.

★SILENCE IS HALF THE VERDICT.  The gaps between notes are checked too: a
synth whose note-off did nothing would hold the same pitch straight
through and still pass a "is 440 Hz present" test.
"""

import argparse
import sys

import numpy as np

# Default is our axis's tee (src/host/alsa.c AUDIO_WAV).  ★The 86Box axis
# needs --rate 44100: its MIDI is a SEPARATE stream from the 48 kHz mix, rendered
# by midi_fluidsynth.c at synth.sample-rate = 44100 and pushed through
# givealbuffer_midi().  Captured at its native rate on purpose — resampling it to
# match us would fold our own conversion into the comparison.
RATE = 48000
CH = 2

# The score midisyn.c plays, in order.  Frequencies are equal temperament
# at A4 = 440.
EXPECTED = [
    ("A4",          [440.0]),
    ("A5",          [880.0]),
    ("C-E-G chord", [261.6, 329.6, 392.0]),
]

# A note is "loud" if its RMS clears this fraction of the loudest window.
# Deliberately generous: what separates a note from a gap here is orders of
# magnitude, and a tight threshold would only make the test brittle.
LOUD_FRAC = 0.12
# ★NOT 1.0 s, even though the score holds each note ~2.5 s.  The 86Box axis
# renders its MIDI on an event-driven thread paced by the emulated machine, so
# when the emulator falls behind wall clock it produces FEWER samples for the
# same guest-time note: measured 0.90-0.95 s of audio for notes we render as
# 2.5 s.  The pitch is unaffected (the synth counts in its own 44.1 kHz), but
# the DURATION is not comparable across axes and a 1.0 s floor silently
# rejected every one of the oracle's notes.  0.5 s still clears any click.
MIN_NOTE_S = 0.5
TOL_CENTS = 60.0          # ~3.5% — well inside a semitone (100 cents)


def load(path):
    raw = np.fromfile(path, dtype="<i2")
    if raw.size == 0:
        sys.exit(f"midisyn-check: {path} is empty — was AUDIO_WAV set?")
    if raw.size % CH:
        raw = raw[: raw.size - (raw.size % CH)]
    st = raw.reshape(-1, CH).astype(np.float32)
    return st.mean(axis=1) / 32768.0        # mono, normalised


def envelope(x, hop=0.02):
    """Per-20 ms RMS — the coarse shape the note finder works on."""
    n = int(RATE * hop)
    m = len(x) // n
    if m == 0:
        sys.exit("midisyn-check: capture shorter than one analysis hop")
    return np.sqrt((x[: m * n].reshape(m, n) ** 2).mean(axis=1) + 1e-20), hop


def find_notes(env, hop):
    peak = env.max()
    if peak < 1e-4:
        return [], peak
    loud = env > (peak * LOUD_FRAC)
    runs, start = [], None
    for i, v in enumerate(loud):
        if v and start is None:
            start = i
        elif not v and start is not None:
            runs.append((start, i))
            start = None
    if start is not None:
        runs.append((start, len(loud)))
    return [(a * hop, b * hop) for a, b in runs
            if (b - a) * hop >= MIN_NOTE_S], peak


def band_peak(spec, freqs, f, tol_hz):
    """Strongest bin within +/-tol_hz of f, as (hz, magnitude)."""
    sel = np.abs(freqs - f) <= tol_hz
    if not sel.any():
        return 0.0, 0.0
    idx = np.where(sel)[0]
    k = idx[np.argmax(spec[idx])]
    return float(freqs[k]), float(spec[k])


def spectrum(x, t0, t1):
    seg = x[int(t0 * RATE): int(t1 * RATE)]
    # Trim the attack: bowed strings take a moment to reach steady state,
    # and the transient is broadband.
    seg = seg[int(0.4 * RATE):] if len(seg) > int(0.8 * RATE) else seg
    if len(seg) < 4096:
        return None, None
    seg = seg * np.hanning(len(seg))
    spec = np.abs(np.fft.rfft(seg))
    freqs = np.fft.rfftfreq(len(seg), 1.0 / RATE)
    lim = freqs < 2000.0
    return spec[lim], freqs[lim]


def cents(a, b):
    return abs(1200.0 * np.log2(a / b))


def main():
    global RATE
    ap = argparse.ArgumentParser()
    ap.add_argument("raw")
    ap.add_argument("--rate", type=int, default=48000,
                    help="sample rate of the capture (86Box MIDI tee: 44100)")
    ap.add_argument("--quiet-ok", action="store_true",
                    help="negative control: PASS when nothing played")
    args = ap.parse_args()

    RATE = args.rate
    x = load(args.raw)
    dur = len(x) / RATE
    env, hop = envelope(x)
    notes, peak = find_notes(env, hop)

    print(f"capture {dur:.1f}s  peak-rms {peak:.5f}  notes-found {len(notes)}")

    if args.quiet_ok:
        # The negative control's whole claim is that the port still worked
        # and nothing came out.  Judge on absolute level, not on the
        # relative threshold above — with no signal, `peak` is just noise
        # and every window looks "loud" compared to it.
        ok = peak < 1e-3
        print(f"NEGATIVE CONTROL: peak-rms {peak:.6f} < 1e-3 ? "
              f"{'PASS (silent)' if ok else 'FAIL (audio present)'}")
        return 0 if ok else 1

    fails = 0
    if len(notes) != len(EXPECTED):
        print(f"FAIL: expected {len(EXPECTED)} sounding windows, found {len(notes)}")
        for t0, t1 in notes:
            print(f"   window {t0:6.2f}..{t1:6.2f}s")
        fails += 1

    for i, (t0, t1) in enumerate(notes[: len(EXPECTED)]):
        name, want = EXPECTED[i]
        spec, freqs = spectrum(x, t0, t1)
        if spec is None:
            print(f"  {name:12s} window too short to analyse — FAIL")
            fails += 1
            continue
        mx = spec.max()

        # ★ASK THE QUESTION DIRECTLY.  An earlier version ranked the N
        # loudest peaks and compared them to the score, and it FAILED a
        # chord that was perfectly correct: String Ensemble's chorus
        # detune spreads each note over several Hz, so "the three loudest
        # peaks" were two lobes of one note plus a harmonic of another.
        # We know what pitches were asked for — so test for those, and let
        # the harmonics be harmonics.
        parts, ok_all = [], True
        for w in want:
            hz, mag = band_peak(spec, freqs, w, w * 0.035)   # +/-~60 cents
            rel = (mag / mx) if mx > 0 else 0.0
            ok = hz > 0 and rel >= 0.15 and cents(hz, w) <= TOL_CENTS
            ok_all &= ok
            parts.append(f"{w:.0f}->{hz:.1f}Hz({cents(hz, w):.0f}c,{rel*100:.0f}%)"
                         if hz > 0 else f"{w:.0f}->absent")
        print(f"  {name:12s} {t0:6.2f}..{t1:6.2f}s  " + "  ".join(parts) +
              f"  {'PASS' if ok_all else 'FAIL'}")
        if not ok_all:
            fails += 1

    # The gaps: between consecutive notes the level must actually fall.
    for i in range(len(notes) - 1):
        g0, g1 = notes[i][1], notes[i + 1][0]
        if g1 - g0 < 0.2:
            continue
        seg = x[int((g0 + 0.15) * RATE): int((g1 - 0.05) * RATE)]
        if len(seg) == 0:
            continue
        rms = float(np.sqrt((seg ** 2).mean()))
        ok = rms < peak * LOUD_FRAC
        print(f"  gap {g0:6.2f}..{g1:6.2f}s  rms {rms:.5f}  "
              f"{'PASS (note-off works)' if ok else 'FAIL (note kept ringing)'}")
        if not ok:
            fails += 1

    print("RESULT:", "PASS" if fails == 0 else f"FAIL ({fails})")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
