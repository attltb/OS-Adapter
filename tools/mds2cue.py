#!/usr/bin/env python3
"""
MDS/MDF -> CUE+BIN converter (Alcohol 120% sidecar format).

Companion reference for the in-tree parser at
src/guest/disk/cd_backend.c parse_mds().  OS Adapter itself mounts .mds
natively; use this script only when an external tool needs CUE/BIN form
(emulators without MDS support, archival, etc.).

Verified against MDS v1.2 (single session, mixed-mode data + audio).
Assumptions (asserted at runtime):
  - Signature "MEDIA DESCRIPTOR" at offset 0
  - Session block at file offset 0x50 (88-byte header)
  - Track blocks 0x50 (80) bytes each, located at the offset stored in
    the session block
  - MDF stored uniformly as 2352 raw bytes per sector

Output (in the same directory as the .mds, sibling of the .mdf):
  - <stem>.bin  (symlink to the .mdf to avoid duplicating ~700 MB)
  - <stem>.cue  (single FILE, multi-track, MODE2/2352 + AUDIO)

Usage:
  tools/mds2cue.py <dir-containing-mdf-mds> <stem>
"""

import os
import struct
import sys
import pathlib


def lba_to_msf(lba_abs):
    """LBA -> MSF string. Caller passes absolute LBA (= image LBA + 150)."""
    m, rem = divmod(lba_abs, 60 * 75)
    s, f = divmod(rem, 75)
    return f"{m:02d}:{s:02d}:{f:02d}"


def parse_mds(path):
    with open(path, "rb") as f:
        data = f.read()

    assert data[:16] == b"MEDIA DESCRIPTOR", f"{path}: bad signature"
    version = (data[0x10], data[0x11])
    medium_type, num_sessions = struct.unpack_from("<HH", data, 0x12)

    sess_start, sess_end = struct.unpack_from("<ii", data, 0x58)
    num_blocks = data[0x62]
    first_track = struct.unpack_from("<H", data, 0x64)[0]
    last_track = struct.unpack_from("<H", data, 0x66)[0]
    tracks_off = struct.unpack_from("<I", data, 0x6C)[0]

    tracks = []
    for i in range(num_blocks):
        base = tracks_off + i * 0x50
        mode = data[base]
        adr_ctrl = data[base + 2]
        tno = data[base + 4]
        start_lba = struct.unpack_from("<I", data, base + 0x24)[0]
        start_off = struct.unpack_from("<Q", data, base + 0x28)[0]
        if tno in (0xA0, 0xA1, 0xA2):
            continue
        tracks.append({
            "num": tno,
            "mode": mode,
            "adr_ctrl": adr_ctrl,
            "lba": start_lba,
            "mdf_off": start_off,
        })

    return {
        "version": version,
        "medium_type": medium_type,
        "num_sessions": num_sessions,
        "session": {"start": sess_start, "end": sess_end,
                    "first_track": first_track, "last_track": last_track},
        "tracks": tracks,
    }


def write_cue(cue_path, bin_name, tracks):
    lines = [f'FILE "{bin_name}" BINARY']
    for i, t in enumerate(tracks):
        if t["mode"] == 0xEC:
            ttype = "MODE2/2352"
        elif t["mode"] == 0xA9:
            ttype = "AUDIO"
        else:
            ttype = f"UNKNOWN_0x{t['mode']:02x}"
        lines.append(f'  TRACK {t["num"]:02d} {ttype}')
        # MDS field semantics (verified against KMW95):
        #   mdf_off / 2352  = pregap start LBA  (= image LBA - 150 for audio tracks)
        #   lba             = audio/data INDEX 01 start LBA
        # Track 1 has no pregap (mdf_off == lba * 2352). Audio tracks all carry
        # a 150-sector pregap stored in the MDF, so emit INDEX 00 + INDEX 01.
        pregap_lba = t["mdf_off"] // 2352
        if pregap_lba < t["lba"]:
            lines.append(f"    INDEX 00 {lba_to_msf(pregap_lba + 150)}")
        lines.append(f"    INDEX 01 {lba_to_msf(t['lba'] + 150)}")
    text = "\n".join(lines) + "\n"
    pathlib.Path(cue_path).write_text(text)
    return text


def main(stem_dir, stem):
    d = pathlib.Path(stem_dir)
    mds = d / f"{stem}.mds"
    mdf = d / f"{stem}.mdf"
    bin_ = d / f"{stem}.bin"
    cue = d / f"{stem}.cue"

    info = parse_mds(mds)
    print(f"MDS v{info['version'][0]}.{info['version'][1]}, "
          f"medium=0x{info['medium_type']:x}, sessions={info['num_sessions']}")
    s = info["session"]
    print(f"Session: lba {s['start']}..{s['end']}, "
          f"tracks {s['first_track']}..{s['last_track']}")
    for t in info["tracks"]:
        kind = {0xEC: "MODE2", 0xA9: "AUDIO"}.get(t["mode"], f"?0x{t['mode']:x}")
        print(f"  T{t['num']:02d} {kind:5s} lba={t['lba']:>7} mdf_off={t['mdf_off']:>12}")

    mdf_size = os.path.getsize(mdf)
    assert mdf_size % 2352 == 0, f"MDF size {mdf_size} not aligned to 2352"
    print(f"MDF: {mdf_size} bytes ({mdf_size // 2352} sectors)")

    if bin_.exists() or bin_.is_symlink():
        bin_.unlink()
    bin_.symlink_to(mdf.name)
    print(f"BIN: symlinked {bin_.name} -> {mdf.name}")

    text = write_cue(cue, bin_.name, info["tracks"])
    print(f"CUE: {cue}")
    print("---")
    print(text)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    main(sys.argv[1], sys.argv[2])
