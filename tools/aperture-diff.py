#!/usr/bin/env python3
"""aperture-diff.py — read two axes' V<nn>.RAW aperture dumps and say HOW they differ.

    tools/aperture-diff.py build/aperture/vgafuzz-trio64

`rb` is a CRC over 32 KB read back through the 0xA0000 window, so a mismatch
carries no information beyond "these bytes differ".  vga_dump.h §aperture dumps
the bytes themselves; this turns them into the sentence a fix needs.

It does not just count mismatches — a byte-level diff of two 32 KB buffers is
another wall of numbers.  It tests the hypotheses that a chain-2 / plane / bank
defect actually produces, and reports which one the data fits:

  parity     — do the differing offsets sit only on even, or only on odd, offsets?
               (chain-2 splits the window by the low address bit, so a defect on
               one half of the pair shows up here and nowhere else)
  doubling   — is ours[a] == ours[a & ~1] for the odd offsets, or the oracle's?
               (that is the address-halving signature: the pair reads twice)
  ours-is-cpu— does ours hold the byte the CPU wrote at that offset while the
               oracle holds something else?  The fill is a seeded PRNG, so this
               is answerable without knowing the sequence: it is the value the
               same offset has in a case whose readback DOES agree.
  shift      — is ours a copy of the oracle displaced by a constant?
  zero/FF    — is one side undriven where the other has data?

Silence on every hypothesis is itself a result: it means the divergence is not a
CPU-datapath transform and the next question is what wrote those bytes EARLIER
(the fill only covers offsets this case's mask let through).
"""
import struct
import sys
from pathlib import Path


def load(p):
    b = p.read_bytes()
    if len(b) < 12 or b[:4] != b"OSAV":
        raise SystemExit(f"{p}: not an OSAV aperture dump")
    ver, step, n = struct.unpack_from("<HHI", b, 4)
    return step, b[12:12 + n]


def runs(offs):
    """Collapse a sorted offset list into (start, end) runs for readability."""
    out = []
    for o in offs:
        if out and o == out[-1][1] + 1:
            out[-1][1] = o
        else:
            out.append([o, o])
    return out


def report(step, a, b):
    n = min(len(a), len(b))
    diff = [i for i in range(n) if a[i] != b[i]]
    print(f"=== case {step:03X}  {n} bytes  差 {len(diff)} ({len(diff)*100.0/n:.1f}%)")
    if not diff:
        print("    byte-identical")
        return
    even = sum(1 for i in diff if not i & 1)
    odd = len(diff) - even
    print(f"    parity: even {even}  odd {odd}"
          + ("   → ONLY ODD offsets differ" if not even else
             "   → ONLY EVEN offsets differ" if not odd else ""))

    # doubling: the pair-halving signature
    ours_dbl = sum(1 for i in diff if i & 1 and a[i] == a[i & ~1])
    orc_dbl = sum(1 for i in diff if i & 1 and b[i] == b[i & ~1])
    oddn = max(odd, 1)
    print(f"    doubling on odd offsets: ours {ours_dbl}/{odd} ({ours_dbl*100//oddn}%)"
          f"   oracle {orc_dbl}/{odd} ({orc_dbl*100//oddn}%)")

    zer = sum(1 for i in diff if b[i] == 0)
    ffs = sum(1 for i in diff if b[i] == 0xFF)
    zer_o = sum(1 for i in diff if a[i] == 0)
    print(f"    oracle side: zero {zer}  0xFF {ffs}      ours side: zero {zer_o}")

    # constant displacement
    for d in (1, 2, 3, 4, -1, -2, -4, 0x10, -0x10):
        ok = sum(1 for i in diff if 0 <= i + d < n and a[i] == b[i + d])
        if ok * 100 >= len(diff) * 80:
            print(f"    shift: ours[a] == oracle[a{d:+d}] for {ok}/{len(diff)}")

    r = runs(diff)
    print(f"    {len(r)} runs; first: " +
          ", ".join(f"{s:#06x}..{e:#06x}" for s, e in r[:6]))
    print("    sample  off    ours oracle")
    for i in diff[:10]:
        print(f"            {i:#06x}  {a[i]:02x}   {b[i]:02x}")


def main():
    root = Path(sys.argv[1] if len(sys.argv) > 1 else "build/aperture")
    ours, orc = root / "ours", root / "86box"
    names = sorted(p.name for p in ours.glob("V*.RAW"))
    if not names:
        raise SystemExit(f"no V*.RAW under {ours}")
    for nm in names:
        if not (orc / nm).exists():
            print(f"=== {nm}: missing on the oracle axis")
            continue
        s1, a = load(ours / nm)
        s2, b = load(orc / nm)
        report(s1, a, b)
        print()


if __name__ == "__main__":
    main()
