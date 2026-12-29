#!/usr/bin/env python3
"""s3snap-verify.py — did a snapshot carry the S3 2D engine register file?

Reads the 'VCRD' card appendix out of a snapshot's 'VGA ' payload (either axis
— the block is byte-identical on both) and checks the S3 legacy "Enhanced
Commands" register file inside it.

★The verdict is ARITHMETIC, not a comparison with an oracle.

S3SNAP.COM (tools/tests/device/s3snap.c) programs the whole file from a step
number and then holds still for eight seconds before stepping again.  So the
contents of the register file are a closed-form function of one integer — and
the block says which integer, in COLOR_CMP.  Everything else is recomputed and
must match.  Nothing here depends on two runs agreeing, on host thread
scheduling, or on what the other emulator thinks.  That matters: with the
probe's evolve phase running continuously the replay gate came back 94 bytes
mismatched on one run and 229 on the next, because the oracle runs its blitter
on a host thread.  A still machine has no such argument to make.

    tools/s3snap-verify.py FILE [FILE2 ...]

With more than one file it also compares the blocks against each other, which is
the "save -> run on -> load -> save" check: the second save must reproduce the
first block exactly — SAME step number included — or the load did not restore
the engine.  ★The stepping is what gives that check teeth.  Measured
2026-08-09: with the probe frozen for good instead of stepping, the check passed
even under OSA_SNAP_VGA_NOCARD=1, the knob that turns the restore off, because
the live values still happened to equal the saved ones.

Exit status 0 = every check passed.
"""

import struct
import sys

CARD_MAGIC = b"VCRD"
OSA_MAGIC = b"VOSA"

# osa_s3_accel_t / s3_accel_snap_t — 175 packed bytes, same on both axes.
FIELDS = [
    ("subsys_cntl", "H"), ("subsys_stat", "B"), ("advfunc_cntl", "B"),
    ("setup_md", "H"),
    ("cur_x", "H"), ("cur_y", "H"), ("cur_x2", "H"), ("cur_y2", "H"),
    ("cur_x_overflow", "H"), ("destx_overflow", "H"),
    ("desty_axstp", "h"), ("desty_axstp2", "h"),
    ("destx_distp", "h"), ("x2", "H"),
    ("err_term", "h"), ("err_term2", "h"),
    ("maj_axis_pcnt", "h"), ("maj_axis_pcnt2", "h"),
    ("cmd", "H"), ("cmd2", "H"), ("short_stroke", "H"),
    ("bkgd_color", "I"), ("frgd_color", "I"),
    ("wrt_mask", "I"), ("rd_mask", "I"), ("color_cmp", "I"),
    ("bkgd_mix", "B"), ("frgd_mix", "B"),
    ("multifunc_cntl", "H"),
] + [(f"multifunc[{i:x}]", "H") for i in range(16)] + [
    ("height", "H"), ("read_sel_reg", "H"),
    ("multifunc_phase", "B"), ("data_available", "B"),
] + [(f"pix_trans[{i}]", "B") for i in range(4)] + [
    ("sx", "h"), ("sy", "h"), ("cx", "h"), ("cy", "h"), ("dx", "h"), ("dy", "h"),
    ("src", "I"), ("dest", "I"), ("pattern", "I"),
    ("ssv_state", "B"), ("ssv_dir", "B"), ("ssv_draw", "B"),
    ("point_1_updated", "B"), ("point_2_updated", "B"),
    ("ssv_len", "i"),
    ("poly_cx", "i"), ("poly_cx2", "i"), ("poly_cy", "i"), ("poly_cy2", "i"),
    ("poly_dx1", "i"), ("poly_dx2", "i"), ("poly_x", "i"),
    ("dat_buf", "I"), ("dat_count", "i"),
]
FMT = "<" + "".join(f for _, f in FIELDS)
ACCEL_BYTES = 175
CARD_BYTES = 24 + 1 + ACCEL_BYTES

assert struct.calcsize(FMT) == ACCEL_BYTES, struct.calcsize(FMT)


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
        raise SystemExit(f"{path}: no 'VCRD' card appendix — payload predates it "
                         f"(v2), or the S3 accel block never landed")

    size = struct.unpack_from("<H", body, pos + 4)[0]
    blk = body[pos:pos + size]
    if size < CARD_BYTES:
        raise SystemExit(f"{path}: card block is {size} B, the S3 accel block "
                         f"needs {CARD_BYTES} — written before the block existed")
    present = blk[24]
    vals = struct.unpack_from(FMT, blk, 25)
    return present, dict(zip([n for n, _ in FIELDS], vals))


def expected(i: int) -> dict:
    """What ctx_w(i) leaves behind.  Straight from the probe's source — every
    line here has a matching out_word/out_byte there."""
    e = {
        "color_cmp (low16)": i & 0xFFFF,
        "cur_y":         (i * 3) & 0x0FFF,
        "cur_x":         (i * 5) & 0x0FFF,
        "desty_axstp":   (i * 7) & 0x0FFF,
        "destx_distp":   (i * 11) & 0x0FFF,
        "err_term":      (i * 13) & 0x0FFF,
        "maj_axis_pcnt": (i * 17) & 0x0FFF,
        "bkgd_mix":      (i * 43) & 0xFF,
        "frgd_mix":      (i * 47) & 0xFF,
        "read_sel_reg":  0,          # the closing index-F write pins it here
        "multifunc_cntl": 0xF000,
    }
    for k in range(15):
        e[f"multifunc[{k:x}]"] = ((i + k) * 53) & 0x0FFF
    # `height` is the ALT_PCNT shadow.  The probe's closing index-F write is the
    # "next multifunc write" that latches it, so it ends up equal to
    # multifunc[0] — see the interlock note in ctx_w().
    e["height"] = e["multifunc[0]"]
    return e


# The 32-bit registers get a WORD write, so only the low half is the probe's;
# the high half keeps whatever the card powered up / the VBIOS left (WRT_MASK
# and RD_MASK are initialised to all-ones, so theirs is 0xFFFF).  Checking the
# low half is checking what the guest actually said.
EXPECTED_LOW16 = {
    "bkgd_color": 23, "frgd_color": 29, "wrt_mask": 31, "rd_mask": 37,
}


def check(path: str):
    present, f = load_card_block(path)
    print(f"\n=== {path}")
    print(f"    s3_accel_present = {present}")
    if not present:
        print("    ★ FAIL: the writer did not carry the engine (flag clear)")
        return False, f, None

    # ★The block says which step it is.  Everything else is then a prediction,
    # not a lookup — if the file were garbage, no i would make the other thirty
    # registers agree, so a wrong-but-consistent answer is not available.
    i = f["color_cmp"] & 0xFFFF
    print(f"    step i = {i} (from COLOR_CMP)")

    exp = expected(i)
    for name, mul in EXPECTED_LOW16.items():
        exp[name + " (low16)"] = (i * mul) & 0xFFFF
        f[name + " (low16)"] = f[name] & 0xFFFF
    f["color_cmp (low16)"] = f["color_cmp"] & 0xFFFF

    bad = 0
    for name in sorted(exp):
        got, want = f[name], exp[name]
        if got != want:
            bad += 1
            print(f"    ★ {name:22s} got 0x{got:04X}  want 0x{want:04X}")
    if bad:
        print(f"    ★ FAIL: {bad}/{len(exp)} registers do not hold ctx_w({i})")
    else:
        print(f"    PASS: all {len(exp)} programmed registers hold ctx_w({i})")
    return bad == 0, f, i


def main(argv):
    if len(argv) < 2:
        raise SystemExit(__doc__)
    ok = True
    blocks = []
    for p in argv[1:]:
        good, f, i = check(p)
        ok = ok and good
        blocks.append((p, f, i))

    if len(blocks) > 1:
        print("\n=== block-to-block (save -> run on -> load -> save)")
        p0, f0, i0 = blocks[0]
        for p, f, i in blocks[1:]:
            if i is not None and i0 is not None and i != i0:
                print(f"    ★ the second save is at step {i}, the first at {i0} "
                      f"— the load did not put the engine back")
            diff = [n for n, _ in FIELDS if f0[n] != f[n]]
            if diff:
                ok = False
                print(f"    ★ FAIL: {p} differs from {p0} in {len(diff)} fields:")
                for n in diff:
                    print(f"        {n:22s} {f0[n]!s:>12s} -> {f[n]!s:>12s}")
            else:
                print(f"    PASS: {p} reproduces {p0} field for field")

    print("\n" + ("ALL PASS" if ok else "★ FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
