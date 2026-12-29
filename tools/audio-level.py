#!/usr/bin/env python3
"""audio-level.py — per-segment RMS of a raw 48 kHz s16le stereo tap.

Reads ours (AUDIO_WAV) or 86Box's (OSA86_AUDIO_WAV) — same format on purpose.
Finds the sounding segments (50 ms windows, DC removed per window, above
--floor dBFS, runs of at least --min-s seconds) and prints, for each, the RMS of its middle part in
dBFS per channel.  Meant for tools/tests/device/sb16lvl.c, whose segments are
pcm31 · pcm24 · fm31 · fm24 · spk in that order.

  tools/audio-level.py ours.pcm [86box.pcm] [--names pcm31,pcm24,fm31,fm24,spk]
  86Box's FM is a separate stream (OSA86_MUSIC_WAV, 49716 Hz): pass it as
  music.pcm@49716 and name its segments with --names fm31,fm24.
"""
import argparse
import sys

import numpy as np

RATE = 48000


def segments(path, floor, min_s):
    global RATE
    RATE = 48000
    if '@' in path:                       # 86Box music stream: file@49716
        path, r = path.rsplit('@', 1)
        RATE = int(r)
    x = np.fromfile(path, dtype='<i2').astype(np.float64)
    x = x[: len(x) // 2 * 2].reshape(-1, 2)
    win = RATE // 20
    n = len(x) // win
    w = x[: n * win].reshape(n, win, 2)
    # DC removed per window: 86Box keeps the DSP's last sample as an offset after
    # a transfer stops (no AC coupling); it is inaudible and would mask the gaps.
    w = w - w.mean(axis=1, keepdims=True)
    env = 20 * np.log10(np.sqrt((w ** 2).mean(axis=(1, 2))) / 32768.0 + 1e-12)
    on = env > floor
    out, i = [], 0
    while i < n:
        if on[i]:
            j = i
            while j < n and on[j]:
                j += 1
            if (j - i) * win >= min_s * RATE:
                a, b = i * win, j * win
                m = (b - a) // 4                      # middle half: skip attack / release
                seg = w[(a + m) // win: (b - m) // win]     # de-meaned windows
                rms = np.sqrt((seg ** 2).mean(axis=(0, 1))) / 32768.0
                out.append(((b - a) / RATE, 20 * np.log10(rms + 1e-12)))
            i = j
        else:
            i += 1
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('files', nargs='+')
    ap.add_argument('--names', default='pcm31,pcm24,fm31,fm24,spk')
    ap.add_argument('--floor', type=float, default=-60.0)
    ap.add_argument('--min-s', type=float, default=0.8)
    a = ap.parse_args()
    names = a.names.split(',')
    res = [segments(f, a.floor, a.min_s) for f in a.files]
    for f, r in zip(a.files, res):
        print(f'{f}: {len(r)} segments')
    hdr = '%-7s' % 'seg' + ''.join('  %-22s' % f'file{k + 1} L/R dBFS' for k in range(len(res)))
    if len(res) == 2:
        hdr += '  diff(1-2) L/R'
    print(hdr)
    for i in range(max(len(r) for r in res)):
        nm = names[i] if i < len(names) else f'#{i + 1}'
        line = '%-7s' % nm
        vals = []
        for r in res:
            if i < len(r):
                _, db = r[i]
                vals.append(db)
                line += '  %8.2f %8.2f      ' % (db[0], db[1])
            else:
                vals.append(None)
                line += '  %-22s' % '-'
        if len(res) == 2 and all(v is not None for v in vals):
            line += '  %6.2f %6.2f' % tuple(vals[0] - vals[1])
        print(line)


if __name__ == '__main__':
    sys.exit(main())
