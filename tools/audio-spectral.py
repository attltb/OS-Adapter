#!/usr/bin/env python3
"""
audio-spectral.py — FFT-based spectral analysis of audio_capture WAVs.

Reports the fundamental tone, top sideband peaks (LFO modulation
detection), broadband noise floor, and the silence-drop cycle if any.
Used to diagnose the SB16 50 Hz silence-buzz signature.

Requires numpy + scipy.

Usage:
  tools/audio-spectral.py <wav> [--fundamental-hz N] [--lfo-hz N]
"""

import argparse
import sys
import wave
import struct
import numpy as np
from scipy.signal import find_peaks


def read_wav(path):
    with wave.open(path, "rb") as w:
        nch = w.getnchannels()
        rate = w.getframerate()
        nframes = w.getnframes()
        sw = w.getsampwidth()
        if sw != 2:
            raise SystemExit(f"need 16-bit PCM, got {sw*8}-bit")
        raw = w.readframes(nframes)
    samples = np.frombuffer(raw, dtype=np.int16).reshape(-1, nch)
    return samples, rate


def analyze_channel(x, rate, fund_hz, lfo_hz):
    n = len(x)
    # detrend (remove DC)
    x = x.astype(np.float64) - np.mean(x)

    # Hann window + rfft
    win = np.hanning(n)
    xw = x * win
    spec = np.fft.rfft(xw)
    mag = np.abs(spec)
    freqs = np.fft.rfftfreq(n, d=1.0 / rate)

    # window coherent-gain compensation (Hann: 0.5)
    mag = mag * (2.0 / np.sum(win))

    # Convert to dBFS relative to INT16 full scale
    eps = 1e-12
    db = 20.0 * np.log10(mag / 32768.0 + eps)

    # Find top peaks in dB
    peaks, _ = find_peaks(db, height=-80, distance=int(n * 20.0 / rate))
    # Sort peaks by descending dB
    peaks_sorted = sorted(peaks, key=lambda i: -db[i])

    print(f"  n_samples={n}  rate={rate}  duration={n/rate:.3f}s")
    print(f"  noise_floor_median_db={np.median(db):.1f} dBFS  "
          f"max_db={db.max():.1f} dBFS @ {freqs[np.argmax(db)]:.1f} Hz")

    print(f"  --- top 12 spectral peaks ---")
    print(f"    {'rank':>4} {'freq_hz':>10} {'level_db':>10}  "
          f"{'note':>30}")
    for rk, idx in enumerate(peaks_sorted[:12], 1):
        f = freqs[idx]
        dbv = db[idx]
        note = ""
        if fund_hz is not None:
            d = f - fund_hz
            if abs(d) < 5.0:
                note = "fundamental"
            elif lfo_hz is not None:
                k = round(d / lfo_hz)
                if k != 0 and abs(d - k * lfo_hz) < 5.0:
                    note = f"fund {'+' if k>0 else ''}{k}*lfo"
                else:
                    h = round(f / fund_hz)
                    if h >= 2 and abs(f - h * fund_hz) < 5.0:
                        note = f"{h}x harmonic"
        print(f"    {rk:>4} {f:>10.2f} {dbv:>10.2f}  {note:>30}")

    if fund_hz is not None and lfo_hz is not None:
        # Targeted SNR around fundamental: signal vs ±lfo sideband
        def band_db(center, halfwidth=2.0):
            lo = np.searchsorted(freqs, center - halfwidth)
            hi = np.searchsorted(freqs, center + halfwidth)
            if hi <= lo:
                return -120.0
            return 20.0 * np.log10(np.max(mag[lo:hi]) / 32768.0 + eps)

        print(f"  --- targeted sideband scan (LFO={lfo_hz} Hz) ---")
        fund_db = band_db(fund_hz)
        print(f"    fund({fund_hz:.0f}Hz) = {fund_db:.2f} dBFS")
        for k in [-4, -3, -2, -1, 1, 2, 3, 4]:
            f = fund_hz + k * lfo_hz
            if f <= 0:
                continue
            sb_db = band_db(f)
            rel = sb_db - fund_db
            print(f"    fund{'+' if k>0 else ''}{k}*lfo ({f:7.1f}Hz) = "
                  f"{sb_db:7.2f} dBFS  ({rel:+6.2f} dB rel fund)")

        # Pure LFO subharmonics: lfo, 2*lfo, 3*lfo at low end
        print(f"  --- low-freq LFO harmonics ---")
        for k in [1, 2, 3, 4, 5, 6]:
            f = k * lfo_hz
            sb_db = band_db(f)
            print(f"    {k}*lfo ({f:7.1f}Hz) = {sb_db:7.2f} dBFS")

    return db, freqs


def detect_silence_cycle(x, rate, threshold=100):
    """Find silent-sample positions and report the modal spacing."""
    silent = np.where(np.abs(x) < threshold)[0]
    if len(silent) < 4:
        return None
    deltas = np.diff(silent)
    # Cluster — keep deltas where they're "isolated" silence (large gaps)
    big = deltas[deltas > 100]
    if len(big) < 2:
        return None
    median = int(np.median(big))
    cycle_hz = rate / median if median > 0 else 0
    return {
        "n_silent_samples": int(len(silent)),
        "median_spacing": median,
        "cycle_hz": cycle_hz,
        "first_5_positions": silent[:5].tolist(),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--fundamental-hz", type=float, default=None)
    ap.add_argument("--lfo-hz", type=float, default=None)
    ap.add_argument("--silence-threshold", type=int, default=100)
    args = ap.parse_args()

    samples, rate = read_wav(args.path)
    nch = samples.shape[1]
    print(f"=== {args.path} ===  ch={nch}  rate={rate}  "
          f"n={samples.shape[0]}")
    for c in range(nch):
        print(f"\n[channel {c}]")
        analyze_channel(samples[:, c], rate, args.fundamental_hz,
                        args.lfo_hz)
        cyc = detect_silence_cycle(samples[:, c], rate,
                                   args.silence_threshold)
        if cyc:
            print(f"  silence cycle: n={cyc['n_silent_samples']}  "
                  f"median_spacing={cyc['median_spacing']}samp  "
                  f"= {cyc['cycle_hz']:.2f} Hz")
            print(f"    first positions: {cyc['first_5_positions']}")
        else:
            print(f"  silence cycle: not detected (threshold={args.silence_threshold})")


if __name__ == "__main__":
    main()
