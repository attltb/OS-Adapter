#!/usr/bin/env python3
"""
MDS/MDF -> CCD/IMG converter (CloneCD sidecar format).

Companion reference for the in-tree parser at src/guest/disk/cd_backend.c
parse_ccd().  OS Adapter mounts .ccd natively; use this only when an
external tool needs CCD form (some emulators, archival mirroring).

CCD output is INI-style with one [Entry N] per TOC point:
  - Three lead-in markers (A0 / A1 / A2) — first track number, last
    track number, lead-out MSF.
  - One entry per real track (Point = track number, 0x01..0x63).
  - Lead-out marker (point 0xAA) — included for completeness.

Output (same directory as the source .mds, sibling of the .mdf):
  - <stem>.img  (symlink to the .mdf to avoid duplicating ~700 MB)
  - <stem>.ccd  (text sidecar)
  - <stem>.sub  NOT generated — we don't synthesize subchannel data.

Usage:
  tools/mds2ccd.py <dir-containing-mdf-mds> <stem>
"""

import os
import struct
import sys
import pathlib


def lba_to_msf(lba_abs):
    """LBA -> (M, S, F).  Caller passes absolute LBA (= image LBA + 150)."""
    m, rem = divmod(lba_abs, 60 * 75)
    s, f = divmod(rem, 75)
    return m, s, f


def parse_mds(path):
    with open(path, "rb") as f:
        data = f.read()
    assert data[:16] == b"MEDIA DESCRIPTOR", f"{path}: bad signature"
    num_blocks  = data[0x62]
    tracks_off  = struct.unpack_from("<I", data, 0x6C)[0]

    tracks = []
    for i in range(num_blocks):
        base = tracks_off + i * 0x50
        mode      = data[base]
        adr_ctrl  = data[base + 2]
        tno       = data[base + 4]
        start_lba = struct.unpack_from("<I", data, base + 0x24)[0]
        if tno in (0xA0, 0xA1, 0xA2):
            continue
        tracks.append({
            "num":      tno,
            "mode":     mode,
            "adr_ctrl": adr_ctrl,
            "lba":      start_lba,    # image LBA (READ_TOC LBA-mode convention)
        })
    return tracks


def write_ccd(ccd_path, tracks, lead_out_lba):
    """Emit a CCD text sidecar listing 3 lead-in TOC entries + N track
    entries + lead-out, sufficient for our parser (Point/ADR/Control/PLBA).
    Other fields are filled with format-mandated placeholders so external
    consumers that expect the full layout don't reject."""
    first_track = tracks[0]["num"]
    last_track  = tracks[-1]["num"]

    lines = []
    lines.append("[CloneCD]")
    lines.append("Version=3")
    lines.append("")
    lines.append("[Disc]")
    lines.append(f"TocEntries={3 + len(tracks) + 1}")
    lines.append("Sessions=1")
    lines.append("DataTracksScrambled=0")
    lines.append("CDTextLength=0")
    lines.append("")
    lines.append("[Session 1]")
    lines.append("PreGapMode=2")
    lines.append("PreGapSubC=0")
    lines.append("")

    def emit_entry(idx, point, adr, ctrl, trackno, plba,
                    pmin, psec, pframe):
        lines.append(f"[Entry {idx}]")
        lines.append("Session=1")
        lines.append(f"Point=0x{point:02x}")
        lines.append(f"ADR=0x{adr:02x}")
        lines.append(f"Control=0x{ctrl:02x}")
        lines.append(f"TrackNo={trackno}")
        lines.append("AMin=0")
        lines.append("ASec=0")
        lines.append("AFrame=0")
        lines.append("ALBA=-150")
        lines.append("Zero=0")
        lines.append(f"PMin={pmin}")
        lines.append(f"PSec={psec}")
        lines.append(f"PFrame={pframe}")
        lines.append(f"PLBA={plba}")
        lines.append("")

    # A0: PMin = first track number, PSec = disc type (0x20 = CD-ROM XA).
    emit_entry(0, 0xA0, 1, 4, 0, 4350, first_track, 0x20, 0)
    # ★PLBA = the P-MSF minus 150, i.e. the LBA (CloneCD: track 1 at 00:02:00 has
    # PLBA=0).  This wrote MSF+150 frames, which only our old parse_ccd accepted.
    # A1: PMin = last track number (CloneCD derives PLBA from that «MSF» too).
    emit_entry(1, 0xA1, 1, 4, 0, last_track * 60 * 75 - 150, last_track, 0, 0)
    # A2: lead-out MSF + LBA.
    om, os_, of = lba_to_msf(lead_out_lba + 150)
    emit_entry(2, 0xA2, 1, 4, 0, lead_out_lba, om, os_, of)

    # Per-track entries (Entry 3..3+N-1).
    for i, t in enumerate(tracks):
        # ADR = upper nibble of adr_ctrl (1 for Q-channel position).
        # Control = lower nibble.  Data tracks: control bit 2 set (0x4).
        # Audio tracks: control bit 2 clear (0x0).
        adr  = (t["adr_ctrl"] >> 4) & 0x0F
        ctrl = t["adr_ctrl"] & 0x0F
        m, s, f = lba_to_msf(t["lba"] + 150)
        emit_entry(3 + i, t["num"], adr, ctrl, t["num"], t["lba"], m, s, f)

    # Lead-out entry (point 0xAA).
    emit_entry(3 + len(tracks), 0xAA, 1, 4, 0, lead_out_lba, om, os_, of)

    text = "\n".join(lines) + "\n"
    pathlib.Path(ccd_path).write_text(text)
    return text


def main(stem_dir, stem):
    d = pathlib.Path(stem_dir)
    mds = d / f"{stem}.mds"
    mdf = d / f"{stem}.mdf"
    img = d / f"{stem}.img"
    ccd = d / f"{stem}.ccd"

    tracks = parse_mds(mds)
    if not tracks:
        print(f"{mds}: no tracks parsed", file=sys.stderr)
        return 1

    mdf_size = os.path.getsize(mdf)
    if mdf_size % 2352 != 0:
        print(f"{mdf}: size not aligned to 2352", file=sys.stderr)
        return 1
    lead_out_lba = mdf_size // 2352

    if img.exists() or img.is_symlink():
        img.unlink()
    img.symlink_to(mdf.name)
    print(f"IMG: symlinked {img.name} -> {mdf.name}")

    write_ccd(ccd, tracks, lead_out_lba)
    print(f"CCD: {ccd} ({len(tracks)} tracks, lead-out at LBA {lead_out_lba})")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    sys.exit(main(sys.argv[1], sys.argv[2]) or 0)
