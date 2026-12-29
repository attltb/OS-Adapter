#!/usr/bin/env python3
"""
Synthesize a small mixed-mode multi-file CUE fixture.

Differs from synth-multi-cue.py: this one varies the raw sector size
per FILE — track 1 stored as MODE1/2048 (2048 B/sector, no sync header
in the file) and track 2 as AUDIO (2352 B/sector raw).  Tests cd_backend's
per-file raw_sector_size dispatch path.

Output:
  <out>/MIXED01.iso     — 2048 B/sector data, 145 sectors (~290 KB)
  <out>/MIXED02.bin     — 2352 B/sector audio, 1700 sectors (~4 MB)
  <out>/MIXED.cue       — TRACK 01 MODE1/2048 + TRACK 02 AUDIO

Usage:
  tools/synth-mixed-cue.py <output-dir>
"""

import os
import sys
import pathlib

T1_SECS = 145         # data sectors (2048 B each)
T2_SECS = 1700        # audio sectors (2352 B each)


def synth_data_sector_2048(lba_in_image):
    """2048-byte user-data sector — no sync/header (MODE1/2048 layout
    strips them at file-storage time).  Deterministic per-LBA pattern. """
    return bytes([(lba_in_image + i) & 0xFF for i in range(2048)])


def synth_audio_sector(track_rel_lba):
    """2352-byte audio frame — same pattern as synth-multi-cue.py."""
    buf = bytearray(2352)
    for i in range(588):
        v = ((track_rel_lba * 588 + i) * 0x101) & 0xFFFF
        if v & 0x8000:
            v = v - 0x10000
        v_u = v & 0xFFFF
        off = i * 4
        buf[off]     = v_u & 0xFF
        buf[off + 1] = (v_u >> 8) & 0xFF
        buf[off + 2] = v_u & 0xFF
        buf[off + 3] = (v_u >> 8) & 0xFF
    return bytes(buf)


def main(out_dir):
    d = pathlib.Path(out_dir)
    d.mkdir(parents=True, exist_ok=True)

    t1 = d / "MIXED01.iso"
    t2 = d / "MIXED02.bin"
    cue = d / "MIXED.cue"

    with open(t1, "wb") as f:
        for lba in range(T1_SECS):
            f.write(synth_data_sector_2048(lba))
    with open(t2, "wb") as f:
        for lba in range(T2_SECS):
            f.write(synth_audio_sector(lba))

    cue.write_text(
        'FILE "MIXED01.iso" BINARY\n'
        '  TRACK 01 MODE1/2048\n'
        '    INDEX 01 00:00:00\n'
        'FILE "MIXED02.bin" BINARY\n'
        '  TRACK 02 AUDIO\n'
        '    INDEX 01 00:00:00\n'
    )
    print(f"Generated: {t1} ({T1_SECS} sec × 2048),"
          f" {t2} ({T2_SECS} sec × 2352), {cue}")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    main(sys.argv[1])
