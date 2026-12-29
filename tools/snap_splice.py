#!/usr/bin/env python3
"""snap_splice.py — copy device-module payloads from one SNP2 snapshot into another.

Cross-load bisect tool (project_xload_boot_lineage): our-boot-lineage snapshots do
not resume on 86Box while 86Box-lineage ones do, and a whole-module byte diff is
useless (the two files are different machine moments, so everything differs).  This
splices named modules from a DONOR into a BASE so the difference can be bisected.

    tools/snap_splice.py BASE DONOR OUT MOD [MOD ...]     # module tags, or 'hw'
    tools/snap_splice.py --list BASE DONOR                # tags + size match
    tools/snap_splice.py --ram OFF LEN BASE DONOR OUT     # MAIN 버퍼 구간 이식
    tools/snap_splice.py --ram-zero OFF LEN BASE OUT      # MAIN 버퍼 구간 0 으로

Only same-size payloads are spliced (the TLV stream is not re-laid-out); a size
mismatch is a hard error rather than a silent skip.  'hw' splices the 1024-byte
hw_state block (CPU registers/segments) instead of a device module.
"""
import struct, sys
sys.path.insert(0, __file__.rsplit('/', 1)[0])
from snap_inspect import Snapshot, walk_device_tlv, parse_header

def tag(m):  # magic u32 -> 4-char tag
    return struct.pack('<I', m).decode('latin1')

def tlvmap(path):
    buf = open(path, 'rb').read()
    h = parse_header(buf)
    return buf, h, {tag(t['magic']): t for t in walk_device_tlv(buf, h['device_section_offset'])}

PG = 4096
ZPG = b'\0' * PG


def main_buffer(path):
    """Decode a snapshot's linear MAIN buffer (guest RAM) in full."""
    from snap_inspect import _build_rle_index
    buf = open(path, 'rb').read()
    h = parse_header(buf)
    total = h['guest_ram_mb'] * 1024 * 1024
    out = bytearray(total)
    for boff, length, poff in _build_rle_index(buf, h['memory_offset'], total, 'MAIN'):
        if poff >= 0:
            out[boff:boff + length] = buf[poff:poff + length]
    return buf, h, out


def encode_rle(main):
    """Re-emit the zero-RLE memory section: { u32 zero_pages, u32 data_pages, data[] }*."""
    out = bytearray()
    n = len(main) // PG
    i = 0
    while i < n:
        z = 0
        while i < n and main[i * PG:(i + 1) * PG] == ZPG:
            z += 1; i += 1
        d0 = i
        while i < n and main[i * PG:(i + 1) * PG] != ZPG:
            i += 1
        out += struct.pack('<II', z, i - d0)
        out += main[d0 * PG:i * PG]
    return bytes(out)


def write_with_main(path_out, buf, h, main):
    """Rebuild a snapshot with a replaced MAIN buffer.  The memory section is the
    last section (no thumbnail in the files this is used on), so only file_size
    moves."""
    if h['thumb_offset']:
        sys.exit("snap_splice: --ram: file has a thumbnail after the memory "
                 "section — not handled (would need thumb_offset fixup)")
    body = encode_rle(main)
    newbuf = bytearray(buf[:h['memory_offset']]) + body
    struct.pack_into('<Q', newbuf, 76, len(newbuf))     # header.file_size
    open(path_out, 'wb').write(bytes(newbuf))
    return len(newbuf)


def ram_mode(a):
    """--ram / --ram-zero: patch a range of the linear MAIN buffer.

    ★이 좌표는 **MAIN 버퍼 오프셋**이지 EPT 번역 GPA 가 아니다.  둘은 MAIN 이
    섬기는 구간에서만 같다 — 우리 컨테이너는 0xA0000-0xBFFFF(VGAR)·
    0xE0000-0xFFFFF(SBIO) 를 다른 kind 로 섬기고, 그 구간의 MAIN 은 0 이다.
    교차 축은 선형 이미지만 보므로 바로 그 «0 인 구멍» 이 조사 대상이다."""
    zero = (a[0] == '--ram-zero')
    off = int(a[1], 0); ln = int(a[2], 0)
    if off % PG or ln % PG:
        sys.exit("snap_splice: --ram: offset/length must be page-aligned")
    if zero:
        base, out = a[3], a[4]
        buf, h, main = main_buffer(base)
        main[off:off + ln] = b'\0' * ln
        src = 'zeroed'
    else:
        base, donor, out = a[3], a[4], a[5]
        buf, h, main = main_buffer(base)
        _, _, dmain = main_buffer(donor)
        main[off:off + ln] = dmain[off:off + ln]
        src = f'<- {donor.split("/")[-1]}'
    n = write_with_main(out, buf, h, main)
    nz = sum(1 for p in range(off // PG, (off + ln) // PG)
             if main[p * PG:(p + 1) * PG] != ZPG)
    print(f"  MAIN[{off:#x}..{off + ln:#x}]  {src}  ({nz}/{ln // PG} pages nonzero)")
    print(f"  wrote {out}  ({n:,} B)")


def main():
    a = sys.argv[1:]
    if a and a[0] in ('--ram', '--ram-zero'):
        ram_mode(a)
        return
    if a and a[0] == '--list':
        _, _, tb = tlvmap(a[1]); _, _, td = tlvmap(a[2])
        for k in sorted(set(tb) | set(td)):
            sb = tb.get(k, {}).get('payload_size'); sd = td.get(k, {}).get('payload_size')
            note = 'ok' if sb == sd else ('BASE only' if sd is None else
                   'DONOR only' if sb is None else f'SIZE {sb} vs {sd} — not spliceable')
            print(f"  {k}  base={sb} donor={sd}  {note}")
        return
    if len(a) < 4:
        print(__doc__); sys.exit(2)
    base, donor, out, mods = a[0], a[1], a[2], a[3:]
    bbuf, bh, bt = tlvmap(base)
    dbuf, dh, dt = tlvmap(donor)
    buf = bytearray(bbuf)
    for m in mods:
        if m == 'hw':
            n = 1024
            bo, do = bh['hw_state_offset'], dh['hw_state_offset']
            buf[bo:bo+n] = dbuf[do:do+n]
            print(f"  hw_state  {n} B  <- donor")
            continue
        key = (m + '    ')[:4]
        if key not in bt or key not in dt:
            sys.exit(f"snap_splice: module '{m}' missing in {'BASE' if key not in bt else 'DONOR'}")
        tb, td = bt[key], dt[key]
        if tb['payload_size'] != td['payload_size']:
            sys.exit(f"snap_splice: '{m}' size {tb['payload_size']} vs {td['payload_size']} — not spliceable")
        n = tb['payload_size']
        buf[tb['payload_offset']:tb['payload_offset']+n] = \
            dbuf[td['payload_offset']:td['payload_offset']+n]
        print(f"  {key}  {n} B  <- donor")
    open(out, 'wb').write(bytes(buf))
    print(f"wrote {out} ({len(buf):,} B)")

main()
