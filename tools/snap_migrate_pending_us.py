#!/usr/bin/env python3
"""snap_migrate_pending_us.py — carry the in-flight completion across a snapshot.

Why this exists
---------------
A device that models "the media access takes this long" arms a ONE-SHOT
completion timer.  That deadline is the one piece of machine state that lives
only in the host timer wheel: the guest side says "busy" (FDC MSR, ATA BSY) but
no guest register says WHEN the access ends.  The payload did not carry it and
the load dropped it, so a snapshot taken while a command was in flight resumed
with a drive that is busy forever — measured 2026-08-13 as a DOS critical error
`준비되지 않았습니다 reading 드라이브 A` on resume, which reads exactly like a
product defect and is not one.  See
[[project_snapshot_drops_inflight_device_ops]].

The fix appends `pending_us` (remaining microseconds, 0 = nothing armed) to the
affected modules and re-arms on load.  That is a layout change, so the module
version goes up — and same-axis loads reject a version mismatch outright
(snapshot.c load_device_stream), which is why existing files need this script
rather than a tolerant reader.

What it does
------------
For each module listed in MODULES: rewrite its TLV from (old_ver, old_size) to
(new_ver, old_size + 4) with four zero bytes appended.  Zero is not a guess —
it is the correct reading of a pre-migration payload: those saves had no way to
represent an in-flight completion, so "none" is what they mean.

Everything after the grown TLV shifts, so the header offsets that point past it
are bumped by the same delta.  There is no file checksum to fix.

Usage:
    tools/snap_migrate_pending_us.py IN.bin OUT.bin
    tools/snap_migrate_pending_us.py --in-place FILE.bin [FILE.bin ...]
"""
import struct
import sys

# magic -> (name, old_version, old_payload_size, new_version)
MODULES = {
    0x20434446: ("FDC ", 2, 94, 3),
    # 0x20415441: ("ATA ", 3, ....,  4),   # ← ATA 완료 타이머가 들어오면 여기에
}

# header field offsets that hold an absolute file position (see snapshot.c
# snapshot_header_t / tools/snap_inspect.py parse_header)
OFF_FIELDS_Q = {
    36: "hw_state_offset",
    52: "memory_offset",
    68: "device_section_offset",
    76: "file_size",
    84: "ept_shadow_offset",
    296: "thumb_offset",
}
SNAPSHOT_FILE_MAGIC = 0x32504E53   # 'SNP2'


def migrate(buf: bytes) -> tuple[bytes, list[str]]:
    if struct.unpack_from("<I", buf, 0)[0] != SNAPSHOT_FILE_MAGIC:
        raise SystemExit("not a snapshot file (bad magic)")

    dev_off = struct.unpack_from("<Q", buf, 68)[0]
    out = bytearray(buf)
    notes: list[str] = []
    shift = 0

    pos = dev_off
    while True:
        magic, ver, fp, size = struct.unpack_from("<IIII", out, pos)
        if magic == 0 and size == 0:
            break                                   # sentinel
        entry = MODULES.get(magic)
        if entry and ver == entry[1] and size == entry[2]:
            name, _, old_size, new_ver = entry
            # version + size in place, then four zero bytes after the payload
            struct.pack_into("<I", out, pos + 4, new_ver)
            struct.pack_into("<I", out, pos + 12, old_size + 4)
            ins = pos + 16 + old_size
            out[ins:ins] = b"\0\0\0\0"
            notes.append(f"{name.strip()}: v{ver}/{old_size}B -> v{new_ver}/{old_size + 4}B")
            shift += 4
            pos = ins + 4
            continue
        if entry and ver == entry[3]:
            notes.append(f"{entry[0].strip()}: already v{ver} — left alone")
        pos += 16 + size

    if shift:
        for off, name in OFF_FIELDS_Q.items():
            v = struct.unpack_from("<Q", out, off)[0]
            # bump only positions that sit AFTER the growth point; the device
            # section itself starts before it and must not move.
            if v > dev_off:
                struct.pack_into("<Q", out, off, v + shift)
                notes.append(f"  {name} += {shift}")
    return bytes(out), notes


def main() -> None:
    args = sys.argv[1:]
    if not args:
        raise SystemExit(__doc__)
    if args[0] == "--in-place":
        for path in args[1:]:
            new, notes = migrate(open(path, "rb").read())
            if not any("->" in n for n in notes):
                print(f"{path}: nothing to do")
                continue
            open(path, "wb").write(new)
            print(f"{path}:")
            for n in notes:
                print(f"   {n}")
        return
    if len(args) != 2:
        raise SystemExit(__doc__)
    new, notes = migrate(open(args[0], "rb").read())
    open(args[1], "wb").write(new)
    print(f"{args[0]} -> {args[1]}")
    for n in notes:
        print(f"   {n}")


if __name__ == "__main__":
    main()
