#!/usr/bin/env python3
"""
audio-analyze.py — RMS / fundamental-frequency / silence / clipping
analysis of WAV files dumped by audio_capture.c.

No numpy dependency — uses stdlib wave + struct + math.  Frequency
estimate is per-channel zero-crossing rate (sine / square wave only;
± a few percent depending on noise).  Suitable for tone tests.

Usage:
  tools/audio-analyze.py <wav-file> [--expected-hz N] [--min-rms N] [--quiet]
"""

import sys
import argparse
import wave
import struct


def read_wav(path):
    with wave.open(path, "rb") as w:
        nch = w.getnchannels()
        rate = w.getframerate()
        nframes = w.getnframes()
        sampwidth = w.getsampwidth()
        if sampwidth != 2:
            raise ValueError(f"expected 16-bit PCM, got {sampwidth*8}-bit")
        raw = w.readframes(nframes)
    fmt = "<" + "h" * (nframes * nch)
    samples = list(struct.unpack(fmt, raw))
    # de-interleave: channels[c] = list of samples
    channels = [samples[c::nch] for c in range(nch)]
    return channels, rate


def channel_stats(samples, rate, silence_threshold):
    """Returns (rms, fundamental_hz, silence_ratio, clip_ratio).
    fundamental_hz via zero-crossing — counts sign transitions over the
    signal's mean and divides by 2*duration."""
    n = len(samples)
    if n == 0:
        return (0.0, 0.0, 1.0, 0.0)

    # RMS
    sq = sum(s * s for s in samples)
    rms = (sq / n) ** 0.5

    # silence / clip
    silence = sum(1 for s in samples if abs(s) < silence_threshold) / n
    clip = sum(1 for s in samples if s >= 32767 or s <= -32768) / n

    # zero-crossing frequency.  Use mean-centered signal so a DC-biased
    # tone (e.g. PC speaker square swung between 0 and PCSPK_AMPLITUDE)
    # still produces real zero crossings.
    mean = sum(samples) / n
    crossings = 0
    prev = samples[0] - mean
    for s in samples[1:]:
        cur = s - mean
        if (prev >= 0) != (cur >= 0):
            crossings += 1
        prev = cur
    duration = n / rate
    freq = (crossings / 2.0) / duration if duration > 0 else 0.0

    return (rms, freq, silence, clip)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--expected-hz", type=float, default=None,
                    help="assert fundamental freq within 5%% of this Hz on every channel")
    ap.add_argument("--min-rms", type=float, default=None,
                    help="assert per-channel RMS >= this INT16 value (catches silent capture)")
    ap.add_argument("--silence-threshold", type=int, default=100,
                    help="|sample| < this counts as silent (INT16 default 100 ≈ -50 dBFS)")
    ap.add_argument("--window-start", type=float, default=None,
                    help="restrict analysis to a window starting at this offset (seconds)")
    ap.add_argument("--window-duration", type=float, default=None,
                    help="window length in seconds (used with --window-start)")
    ap.add_argument("--quiet", action="store_true",
                    help="suppress per-channel summary (still exits non-zero on assert fail)")
    args = ap.parse_args()

    channels, rate = read_wav(args.path)

    # Apply optional window before per-channel analysis.
    if args.window_start is not None or args.window_duration is not None:
        start = int(round((args.window_start or 0.0) * rate))
        if args.window_duration is not None:
            stop = start + int(round(args.window_duration * rate))
        else:
            stop = len(channels[0])
        channels = [ch[start:stop] for ch in channels]

    nframes = len(channels[0])
    nch = len(channels)
    if not args.quiet:
        duration_s = nframes / rate
        print(f"file={args.path} rate={rate} channels={nch} "
              f"frames={nframes} duration={duration_s:.3f}s")

    fail = False
    labels = ["L", "R", "C", "LFE", "RL", "RR"][:nch]
    for ch in range(nch):
        rms, peak, silence, clip = channel_stats(channels[ch], rate,
                                                 args.silence_threshold)
        line = (f"channel={labels[ch]}  rms={rms:7.1f}  "
                f"peak_hz={peak:7.1f}  silence={silence:.3f}  clip={clip:.4f}")

        if args.expected_hz is not None:
            tol = args.expected_hz * 0.05
            ok = abs(peak - args.expected_hz) <= tol
            line += f"  expect_hz={args.expected_hz:.1f} {'PASS' if ok else 'FAIL'}"
            if not ok:
                fail = True

        if args.min_rms is not None:
            ok = rms >= args.min_rms
            line += f"  min_rms={args.min_rms:.0f} {'PASS' if ok else 'FAIL'}"
            if not ok:
                fail = True

        if not args.quiet:
            print(line)

    sys.exit(1 if fail else 0)


if __name__ == "__main__":
    main()
