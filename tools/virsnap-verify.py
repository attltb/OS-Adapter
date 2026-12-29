#!/usr/bin/env python3
"""virsnap-verify.py — did a snapshot carry the ViRGE's two MMIO units?

Reads the 'VCRD' card appendix out of a snapshot's 'VGA ' payload (either axis
— the block is byte-identical on both) and checks the ViRGE streams processor
and the S3D 2D register file inside it.

★The verdict is ARITHMETIC, not a comparison with an oracle.

VIRSNAP.COM (tools/tests/device/virsnap.c) programs both units from a step
number and then holds still for thirty seconds before stepping again.  So their
contents are a closed-form function of one integer — and the block says which
integer, in SRC_BG_CLR.  Everything else is recomputed and must match.  Nothing
here depends on two runs agreeing, on host thread scheduling, or on what the
other emulator thinks.  That matters especially for this card: the reference
runs its blitter on a FIFO thread and its triangles on a second render thread,
so how far a fixed cycle budget carries the guest is a host-scheduling
question.  A still machine has no such argument to make.

    tools/virsnap-verify.py FILE [FILE2 ...]

With more than one file it also compares the blocks against each other, which
is the "save -> run on -> load -> save" check: the second save must reproduce
the first block exactly — SAME step number included — or the load did not put
the units back.  ★The stepping is what gives that check teeth.  Measured on the
Trio64 probe 2026-08-09: frozen instead of stepping, the check passed even
under OSA_SNAP_VGA_NOCARD=1, the knob that turns the restore off, because the
live values still happened to equal the saved ones.

Exit status 0 = every check passed.
"""

import struct
import sys

CARD_MAGIC = b"VCRD"
OSA_MAGIC = b"VOSA"

ACCEL_BYTES = 175
STREAMS_OFF = 24 + 1 + ACCEL_BYTES + 2      # after the two present flags
STREAMS_BYTES = 88
S3D_OFF = STREAMS_OFF + STREAMS_BYTES
S3D_BYTES = 868
EXT_OFF = S3D_OFF + S3D_BYTES
EXT_BYTES = 60
CARD_BYTES = EXT_OFF + EXT_BYTES            # 1218

# osa_s3_virge_streams_t / s3_virge_streams_snap_t
STREAMS_FIELDS = [
    ("pri_ctrl", "I"), ("chroma_ctrl", "I"), ("sec_ctrl", "I"),
    ("chroma_upper_bound", "I"), ("sec_filter", "I"), ("blend_ctrl", "I"),
    ("pri_fb0", "I"), ("pri_fb1", "I"), ("pri_stride", "I"),
    ("buffer_ctrl", "I"), ("sec_fb0", "I"), ("sec_fb1", "I"),
    ("sec_stride", "I"), ("overlay_ctrl", "I"), ("fifo_ctrl", "I"),
    ("pri_start", "I"), ("pri_size", "I"), ("sec_start", "I"), ("sec_size", "I"),
    ("k1_vert_scale", "i"), ("k2_vert_scale", "i"), ("dda_vert_accum", "i"),
]
STREAMS_FMT = "<" + "".join(f for _, f in STREAMS_FIELDS)
assert struct.calcsize(STREAMS_FMT) == STREAMS_BYTES, struct.calcsize(STREAMS_FMT)

# osa_s3_virge_s3d_t / s3_virge_s3d_snap_t
S3D_FIELDS = [
    ("src_base", "I"), ("dest_base", "I"), ("src_str", "I"), ("dest_str", "I"),
    ("clip_l", "H"), ("clip_r", "H"), ("clip_t", "H"), ("clip_b", "H"),
    ("mono_pat_0", "I"), ("mono_pat_1", "I"),
    ("pat_bg_clr", "I"), ("pat_fg_clr", "I"),
    ("src_bg_clr", "I"), ("src_fg_clr", "I"),
    ("cmd_set", "I"),
    ("r_width", "H"), ("r_height", "H"),
    ("rsrc_x", "H"), ("rsrc_y", "H"), ("rdest_x", "H"), ("rdest_y", "H"),
    ("src_x", "i"), ("src_y", "i"), ("dest_x", "i"), ("dest_y", "i"),
    ("w", "i"), ("h", "i"),
    ("data_left", "I"), ("data_left_count", "i"),
    ("rop", "B"), ("reserved", "3s"),
] + [(f"pattern_8[{i}]", "I") for i in range(64)] \
  + [(f"pattern_16[{i}]", "I") for i in range(64)] \
  + [(f"pattern_24[{i}]", "I") for i in range(64)]
S3D_FMT = "<" + "".join(f for _, f in S3D_FIELDS)
assert struct.calcsize(S3D_FMT) == S3D_BYTES, struct.calcsize(S3D_FMT)

EXT_FIELDS = [
    ("lxend0", "i"), ("lxend1", "i"), ("ldx", "i"),
    ("lxstart", "I"), ("lystart", "I"), ("lycnt", "i"), ("line_dir", "i"),
    ("prdx", "I"), ("prxstart", "I"), ("pldx", "I"), ("plxstart", "I"),
    ("pystart", "I"), ("pycnt", "I"), ("dest_l", "I"), ("dest_r", "I"),
]
EXT_FMT = "<" + "".join(f for _, f in EXT_FIELDS)
assert struct.calcsize(EXT_FMT) == EXT_BYTES, struct.calcsize(EXT_FMT)


def load_card_block(path: str):
    sys.path.insert(0, str(__import__("pathlib").Path(__file__).resolve().parent))
    from snap_inspect import Snapshot

    snap = Snapshot.from_file(path)
    tlv = None
    for t in snap.tlvs():
        if struct.pack("<I", t["magic"]) == b"VGA ":
            tlv = t
            break
    if tlv is None:
        raise SystemExit(f"{path}: no 'VGA ' module in this snapshot")

    lo = tlv["payload_offset"]
    hi = lo + tlv["payload_size"]
    body = snap.buf[lo:hi]

    # The block sits after the VRAM stream, so its offset is not fixed (the
    # stream is run-length encoded).  Find it by magic and CONFIRM with the
    # structure around it: either it ends the payload (the oracle writes
    # nothing after it) or our 'VOSA' appendix header follows immediately.
    # VRAM can contain the four letters by chance; it cannot also satisfy that.
    pos = -1
    start = 0
    while True:
        i = body.find(CARD_MAGIC, start)
        if i < 0:
            break
        start = i + 1
        if i + 6 > len(body):
            continue
        size = struct.unpack_from("<H", body, i + 4)[0]
        if size < 8 or i + size > len(body):
            continue
        tail = len(body) - (i + size)
        if tail == 0 or body[i + size:i + size + 4] == OSA_MAGIC:
            pos = i
            break
    if pos < 0:
        raise SystemExit(f"{path}: no 'VCRD' card appendix — payload predates it")

    size = struct.unpack_from("<H", body, pos + 4)[0]
    blk = body[pos:pos + size]
    if size < CARD_BYTES:
        raise SystemExit(f"{path}: card block is {size} B, the ViRGE blocks need "
                         f"{CARD_BYTES} — written before they existed")

    present = blk[STREAMS_OFF - 2]
    ext_valid = blk[STREAMS_OFF - 1]
    st = dict(zip([n for n, _ in STREAMS_FIELDS],
                  struct.unpack_from(STREAMS_FMT, blk, STREAMS_OFF)))
    d = dict(zip([n for n, _ in S3D_FIELDS],
                 struct.unpack_from(S3D_FMT, blk, S3D_OFF)))
    ext = dict(zip([n for n, _ in EXT_FIELDS],
                   struct.unpack_from(EXT_FMT, blk, EXT_OFF)))
    return present, ext_valid, st, d, ext


def spread(x: int) -> int:
    """The probe's SPREAD() — fills both halves of the dword so a 32-bit
    register carried as 16 bits cannot hide."""
    x &= 0xFFFFFFFF
    return (x & 0xFFFF) | (((x ^ 0xA5A5) & 0xFFFF) << 16)


def sext(raw: int, mask: int) -> int:
    """Both axes' scale-factor decode: keep `mask` bits, and take the bit one
    ABOVE the mask as the sign.  So mask 0x7FF is a 12-bit two's-complement
    field, mask 0x3FF an 11-bit one — the asymmetry between K1 and K2 is the
    register layout, not a convention."""
    v = raw & mask
    return v - (mask + 1) if (raw & (mask + 1)) else v


def expected(i: int):
    """What ctx_w(i) leaves in each unit.  Straight from the probe's source —
    every line here has a matching reg_w() there, with the mask the write path
    applies on BOTH axes (they agree inside the probe's deliberate ranges; see
    the range-limit note in virsnap.c)."""
    st = {
        "pri_ctrl":           spread(i * 3),
        "chroma_ctrl":        spread(i * 5),
        "sec_ctrl":           spread(i * 7),
        "chroma_upper_bound": spread(i * 11),
        "sec_filter":         spread(i * 13),
        "blend_ctrl":         spread(i * 17),
        "pri_fb0":            spread(i * 19) & 0x001FFFF8,
        "pri_fb1":            spread(i * 23) & 0x001FFFF8,
        "pri_stride":         spread(i * 29) & 0xFFF,       # write path masks
        "buffer_ctrl":        spread(i * 31),
        "sec_fb0":            spread(i * 37) & 0x001FFFF8,
        "sec_fb1":            spread(i * 41) & 0x001FFFF8,
        "sec_stride":         spread(i * 43),
        "overlay_ctrl":       spread(i * 47),
        "fifo_ctrl":          spread(i * 67),
        "pri_start":          spread(i * 71),
        "pri_size":           spread(i * 73),
        "sec_start":          spread(i * 79),
        "sec_size":           spread(i * 83),
        # Sign extended from the bit ABOVE the mask — 12-bit K1/DDA, 11-bit K2.
        # The probe drives the full signed range, so half these are negative.
        "k1_vert_scale":      sext(spread(i * 53), 0x7FF),
        "k2_vert_scale":      sext(spread(i * 59), 0x3FF),
        "dda_vert_accum":     sext(spread(i * 61), 0x7FF),
    }

    clip_lr = spread(i * 101)
    clip_tb = spread(i * 103)
    stride = spread(i * 107)
    rect = spread(i * 149)
    rsrc = spread(i * 151)
    d = {
        "src_base":   spread(i * 89) & 0x003FFFF8,
        "dest_base":  spread(i * 97) & 0x003FFFF8,
        "clip_l":     (clip_lr >> 16) & 0x7FF,
        "clip_r":     clip_lr & 0x7FF,
        "clip_t":     (clip_tb >> 16) & 0x7FF,
        "clip_b":     clip_tb & 0x7FF,
        "dest_str":   (stride >> 16) & 0xFF8,
        "src_str":    stride & 0xFF8,
        "mono_pat_0": spread(i * 109),
        "mono_pat_1": spread(i * 113),
        "pat_bg_clr": spread(i * 127),
        "pat_fg_clr": spread(i * 131),
        "src_bg_clr": i,                       # the step number, verbatim
        "src_fg_clr": spread(i * 139),
        # CMD_SET is the one register the probe does not SPREAD — the NOP
        # command field already occupies the top nibble, so both halves of the
        # dword are exercised without it.
        "cmd_set":    0x78000001 | ((i * 157) & 0x07FFFFFE),
        "r_width":    (rect >> 16) & 0x7FF,
        "r_height":   rect & 0x7FF,
        "rsrc_x":     (rsrc >> 16) & 0x7FF,
        "rsrc_y":     rsrc & 0x7FF,
    }

    # The colour pattern RAM.  One dword write fills THREE per-format views at
    # once, each at its own indexing — this replays the loop both axes run
    # (86Box s3_virge_mmio_write_fifo_l case 0xa000..0xa1fc, ours the same).
    p8 = [0] * 64
    p16 = [0] * 64
    p24 = [0] * 64
    for k in range(128):
        addr = k * 4
        val = spread((i + k) * 167)
        x = addr & 4
        y = (addr >> 3) & 7
        # ★Masked to a byte, and the mask is the interesting part.  86Box
        # stores the middle two cells UNMASKED — `pattern_8[i+1] = val >> 8`
        # into a uint32 field — while our port masks each cell to 0xFF.  The
        # blit truncates on use (the 8bpp path stores one byte), so the two
        # behave identically and only the STORED state differs; the exchange
        # sees it because the exchange carries stored state.  Predicting the
        # common low byte keeps this verifier honest on both axes instead of
        # encoding one axis's quirk.  Written up as a finding, not fixed here:
        # neither side is wrong about what the card draws.
        p8[y * 8 + x] = val & 0xFF
        p8[y * 8 + x + 1] = (val >> 8) & 0xFF
        p8[y * 8 + x + 2] = (val >> 16) & 0xFF
        p8[y * 8 + x + 3] = (val >> 24) & 0xFF
        x = (addr >> 1) & 6
        y = (addr >> 4) & 7
        p16[y * 8 + x] = val & 0xFFFF
        p16[y * 8 + x + 1] = val >> 16
        a = addr & 0xFF
        for xx in range(4):
            x = ((a + xx) // 3) % 8
            y = ((a + xx) // 24) % 8
            chan = ((a + xx) % 3) << 3
            p24[y * 8 + x] &= ~(0xFF << chan) & 0xFFFFFFFF
            p24[y * 8 + x] |= ((val >> (xx << 3)) & 0xFF) << chan
        x = (addr >> 2) & 7
        y = (addr >> 5) & 7
        # pattern_32 is NOT carried — 86Box fills a fourth view here that no
        # blit ever reads (one reference in the whole file).  Left out of the
        # exchange block, so left out of the prediction.
    for k in range(64):
        d[f"pattern_8[{k}]"] = p8[k]
        d[f"pattern_16[{k}]"] = p16[k]
        d[f"pattern_24[{k}]"] = p24[k]
    return st, d


# The registers a probe that triggers no command cannot program: the running
# cursor is produced BY a command.  They must be zero, and checking that they
# ARE zero is worth something — a load that leaves the previous machine's
# half-finished blit behind would show up right here.
IDLE_ZERO = ["src_x", "src_y", "dest_x", "dest_y", "w", "h",
             "data_left", "data_left_count", "rdest_x", "rdest_y", "rop"]


def check(path: str):
    present, ext_valid, st, d, ext = load_card_block(path)
    print(f"\n=== {path}")
    print(f"    s3_virge_present = {present}   ext_valid = {ext_valid}")
    if not present:
        print("    ★ FAIL: the writer did not carry the ViRGE units (flag clear)")
        return False, st, d, None

    # ★The block says which step it is.  Everything else is then a prediction,
    # not a lookup — if the block were garbage, no i would make the other
    # hundred-odd registers agree, so a wrong-but-consistent answer is not
    # available.
    i = d["src_bg_clr"]
    print(f"    step i = {i} (from SRC_BG_CLR)")

    exp_st, exp_d = expected(i)
    bad = 0
    total = 0
    for name in sorted(exp_st):
        total += 1
        if st[name] != exp_st[name]:
            bad += 1
            print(f"    ★ streams {name:20s} got 0x{st[name] & 0xFFFFFFFF:08X}  "
                  f"want 0x{exp_st[name] & 0xFFFFFFFF:08X}")
    for name in sorted(exp_d):
        total += 1
        # See the pattern_8 note in expected(): the two axes store a different
        # WIDTH in the middle two cells of each dword, so compare the byte the
        # blit actually consumes.
        if name.startswith("pattern_8["):
            if (d[name] & 0xFF) != exp_d[name]:
                bad += 1
                print(f"    ★ s3d     {name:20s} got 0x{d[name] & 0xFF:02X}  "
                      f"want 0x{exp_d[name]:02X}")
            continue
        if d[name] != exp_d[name]:
            bad += 1
            print(f"    ★ s3d     {name:20s} got 0x{d[name] & 0xFFFFFFFF:08X}  "
                  f"want 0x{exp_d[name] & 0xFFFFFFFF:08X}")
    for name in IDLE_ZERO:
        total += 1
        if d[name] != 0:
            bad += 1
            print(f"    ★ s3d     {name:20s} got 0x{d[name] & 0xFFFFFFFF:08X}  "
                  f"want 0 (no command was ever triggered)")

    if bad:
        print(f"    ★ FAIL: {bad}/{total} values do not hold ctx_w({i})")
    else:
        print(f"    PASS: all {total} values hold ctx_w({i})")
    return bad == 0, st, d, i


def main(argv):
    if len(argv) < 2:
        raise SystemExit(__doc__)
    ok = True
    blocks = []
    for p in argv[1:]:
        good, st, d, i = check(p)
        ok = ok and good
        blocks.append((p, st, d, i))

    if len(blocks) > 1:
        print("\n=== block-to-block (save -> run on -> load -> save)")
        p0, st0, d0, i0 = blocks[0]
        for p, st, d, i in blocks[1:]:
            if i is not None and i0 is not None and i != i0:
                print(f"    ★ the second save is at step {i}, the first at {i0} "
                      f"— the load did not put the units back")
            diff = [n for n, _ in STREAMS_FIELDS if st0[n] != st[n]]
            diff += [n for n, _ in S3D_FIELDS if d0[n] != d[n]]
            if diff:
                ok = False
                print(f"    ★ FAIL: {p} differs from {p0} in {len(diff)} fields:")
                for n in diff[:40]:
                    a = st0[n] if n in st0 else d0[n]
                    b = st[n] if n in st else d[n]
                    print(f"        {n:22s} {a!s:>12s} -> {b!s:>12s}")
                if len(diff) > 40:
                    print(f"        ... and {len(diff) - 40} more")
            else:
                print(f"    PASS: {p} reproduces {p0} field for field")

    print("\n" + ("ALL PASS" if ok else "★ FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
