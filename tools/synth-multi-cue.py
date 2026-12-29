#!/usr/bin/env python3
"""
Synthesize a small multi-file CUE fixture for testing the cd_backend
multi-file dispatch path.  Produces two .bin files (track 1 data, track
2 audio) + a .cue that references them.  Used by experiments/multi-cue-
test.ini.  Single-purpose tool — not a general CUE manipulation library.

Usage:
  tools/synth-multi-cue.py <output-dir>

Output:
  <out>/SYNTH.cue
  <out>/SYNTH01.bin       (Mode 2/2352 data, 145 sectors = ~340 KB)
  <out>/SYNTH02.bin       (Audio 2352, 1700 sectors = ~4 MB,
                           enough for cddatest's 1500-sector PLAY window)
"""

import os
import sys
import pathlib

SECTOR = 2352
T1_SECS = 145        # ~340 KB — short data track
T2_SECS = 1700       # ~4 MB — fits cddatest PLAY length 1500


def synth_data_sector(lba_in_image):
    """Mode-2 raw 2352 sector with CD sync + MSF header.  User data
    bytes are deterministic per-LBA for spot-check verification."""
    # Sync: 00 FF×10 00
    sync = bytes([0x00] + [0xFF] * 10 + [0x00])
    # MSF header (BCD).  abs LBA = image LBA + 150.
    abs_lba = lba_in_image + 150
    m, rem = divmod(abs_lba, 60 * 75)
    s, f = divmod(rem, 75)
    def bcd(v):
        return ((v // 10) << 4) | (v % 10)
    hdr = bytes([bcd(m), bcd(s), bcd(f), 0x02])    # Mode 2
    # 8-byte subheader (Mode 2 Form 1: file/channel/submode/coding)
    subhdr = bytes([0, 0, 0x08, 0]) * 2
    # 2048 bytes user data — repeat lba modulo 256
    user = bytes([(lba_in_image + i) & 0xFF for i in range(2048)])
    # 4 EDC + 276 ECC zero-filled (test doesn't check ECC)
    edc_ecc = bytes(4 + 276)
    return sync + hdr + subhdr + user + edc_ecc


def synth_audio_sector(track_rel_lba):
    """2352 raw audio frame — deterministic sine-like pattern so the
    cddatest READ CD verification sees a non-zero non-sync prefix."""
    # 588 stereo s16le samples per sector.  Linear sweep so amplitudes
    # vary across the file.  Static seed = sector index keeps it
    # reproducible across runs.
    buf = bytearray(SECTOR)
    for i in range(588):
        # Cycle through a few values, ensures non-zero peak
        v = ((track_rel_lba * 588 + i) * 0x101) & 0xFFFF
        if v & 0x8000:
            v |= ~0xFFFF
        v &= 0xFFFF
        l = r = v & 0xFFFF
        off = i * 4
        buf[off]     = l & 0xFF
        buf[off + 1] = (l >> 8) & 0xFF
        buf[off + 2] = r & 0xFF
        buf[off + 3] = (r >> 8) & 0xFF
    return bytes(buf)


def main(out_dir):
    d = pathlib.Path(out_dir)
    d.mkdir(parents=True, exist_ok=True)

    t1 = d / "SYNTH01.bin"
    t2 = d / "SYNTH02.bin"
    cue = d / "SYNTH.cue"

    with open(t1, "wb") as f:
        for lba in range(T1_SECS):
            f.write(synth_data_sector(lba))
    with open(t2, "wb") as f:
        for lba in range(T2_SECS):
            f.write(synth_audio_sector(lba))

    cue_text = (
        'FILE "SYNTH01.bin" BINARY\n'
        '  TRACK 01 MODE2/2352\n'
        '    INDEX 01 00:00:00\n'
        'FILE "SYNTH02.bin" BINARY\n'
        '  TRACK 02 AUDIO\n'
        '    INDEX 01 00:00:00\n'
    )
    cue.write_text(cue_text)
    print(f"Generated: {t1} ({T1_SECS} sectors), {t2} ({T2_SECS} sectors), {cue}")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    main(sys.argv[1])
