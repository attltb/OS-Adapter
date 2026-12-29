#!/usr/bin/env python3
"""tools/avsync-analyze.py — A/V offset of a recording of AVSYNC.COM (tools/tests/device/avsync.c).

    tools/avsync-analyze.py VID001.MKV

Video: each run of white frames starts an event; its time = the first white frame's pts.
Audio: the onset after that time = the first sample whose magnitude reaches a quarter of the
event's peak.  Offset = onset − flash (ms; positive = sound late).  Events rotate
speaker · OPL3 · SB16, so the offsets are reported per source.  Needs ffmpeg/ffprobe + numpy.
"""
import json
import subprocess
import sys

import numpy as np

SOURCES = ("speaker", "opl3", "sb16")


def run(cmd):
    return subprocess.run(cmd, check=True, capture_output=True).stdout


def video_flashes(path):
    meta = json.loads(run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                           "frame=best_effort_timestamp_time", "-of", "json", path]))
    pts = [float(f["best_effort_timestamp_time"]) for f in meta["frames"]]
    raw = run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:v:0", "-fps_mode", "passthrough",
               "-vf", "scale=16:12,format=gray", "-f", "rawvideo", "-"])
    luma = np.frombuffer(raw, np.uint8).reshape(-1, 16 * 12).mean(axis=1)
    n = min(len(pts), len(luma))
    flashes, white = [], False
    for t, y in zip(pts[:n], luma[:n]):
        if y > 128 and not white:
            flashes.append(t)
        white = y > 128
    return flashes


def audio(path):
    meta = json.loads(run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                           "stream=start_time,sample_rate", "-of", "json", path]))
    st = meta["streams"][0]
    rate = int(st["sample_rate"])
    start = float(st.get("start_time", 0) or 0)
    raw = run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:a:0", "-ac", "1", "-f", "s16le", "-"])
    return start, rate, np.abs(np.frombuffer(raw, np.int16).astype(np.int32))


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    flashes = video_flashes(path)
    a0, rate, x = audio(path)
    print(f"{len(flashes)} flashes · audio starts at {a0 * 1000:.1f} ms · {len(x) / rate:.1f} s")
    per = {s: [] for s in SOURCES}
    for i, t in enumerate(flashes):
        lo = int((t - 0.2 - a0) * rate)
        hi = int((t + 0.4 - a0) * rate)
        if lo < 0 or hi > len(x):
            print(f"  event {i}: {t * 1000:8.1f} ms — outside the audio")
            continue
        w = x[lo:hi]
        peak = w.max()
        if peak < 500:
            print(f"  event {i} ({SOURCES[i % 3]}): {t * 1000:8.1f} ms — no sound (peak {peak})")
            continue
        on = lo + int(np.argmax(w >= peak // 4))
        off_ms = ((a0 + on / rate) - t) * 1000
        per[SOURCES[i % 3]].append(off_ms)
        print(f"  event {i:2d} ({SOURCES[i % 3]:7s}): flash {t * 1000:9.1f} ms · sound {off_ms:+7.1f} ms")
    print("offset (sound − picture), ms:")
    for s in SOURCES:
        v = per[s]
        if v:
            print(f"  {s:7s} n={len(v):2d}  mean {np.mean(v):+6.1f}  min {min(v):+6.1f}  max {max(v):+6.1f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
