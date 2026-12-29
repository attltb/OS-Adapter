#!/usr/bin/env python3
"""tools/v3vdump-diff.py — Voodoo3 VBIOS register-file comparison: our VBIOS ↔ the real card ROM.

Input = two V3VDUMP.COM logs (tools/tests/device/v3vdump.c) of the same machine, VGA BIOS only different:
    tools/v3vdump-diff.py <ours.log> <rom.log>
      ours: experiments/ini/video/v3vdump-open.ini · ROM: experiments/ini/video/v3vdump.ini
            (or the committed docs/ref/vbios/voodoo3-vbios-regdump.log)

Every dump block (POST state · each mode set · native · legacy · DPMS · int10 services) is lined up in
order and compared register by register, plus every probe / service line byte for byte.
Not counted: the 1C01 save buffer's bytes and the 4F0A table's layout (the implementation's own);
pllCtrl0 while MISC does not select clock 3 — the register then keeps whatever the previous
mode left (the ROM's own dumps show it), the clock comes from MISC.
Exit 0 when nothing differs.  DESIGN-P4-CLASS V8.3.
"""
import re
import sys

IO_OFFS = [o for o in range(0x04, 0x100, 4) if o not in (0x50, 0x54) and not (0xB0 <= o < 0xE0)]
REG = re.compile(r"\[V3VD\] (MISC|SR |CR |GR |AR |IO )(.*)")


def parse(path):
    """→ list of (header, {reg: value}) blocks and list of other lines, in order."""
    blocks, other, cur = [], [], None
    for l in open(path, encoding="latin1"):
        l = l.rstrip("\n")
        if not l.startswith("[V3VD]"):
            continue
        m = REG.match(l)
        if m:
            if cur is None:
                cur = (other[-1] if other else "?", {})
                blocks.append(cur)
            t = cur[1]
            if m.group(1) == "MISC":
                t["MISC"] = int(m.group(2)[1:], 16)
                continue
            base, vals = m.group(2).split(":")
            g, b = m.group(1).strip(), int(base, 16)
            vals = [int(x, 16) for x in vals.split()]
            if g == "IO":
                start = IO_OFFS.index(b)
                for i, v in enumerate(vals):
                    t["IO%02x" % IO_OFFS[start + i]] = v
            else:
                for i, v in enumerate(vals):
                    t["%s%02x" % (g, b + i)] = v
        else:
            cur = None
            other.append(l)
    return blocks, other


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    A, Ao = parse(sys.argv[1])
    R, Ro = parse(sys.argv[2])
    n = 0
    if len(A) != len(R):
        print(f"blocks: ours {len(A)} · ROM {len(R)}")
        n += 1
    for (ha, a), (hr, r) in zip(A, R):
        d = []
        for k in sorted(set(a) | set(r)):
            if k == "IO40" and (a.get("MISC", 0) & 0x0c) != 0x0c and (r.get("MISC", 0) & 0x0c) != 0x0c:
                continue
            if a.get(k) != r.get(k):
                va, vr = a.get(k), r.get(k)
                fmt = "%08x" if k.startswith("IO") else "%02x"
                d.append("%s %s/%s" % (k, fmt % va if va is not None else "-", fmt % vr if vr is not None else "-"))
        if d:
            n += len(d)
            print("%-48s %s" % (hr[7:55], " · ".join(d)))
    # The implementation's own layout — the 1C01 save buffer's bytes (opaque to the caller, who only
    # hands it back to 1C02) and the 4F0A table's size and offsets — is not compared.
    own = lambda l: " save " in l or "4F0A layout" in l
    Ao = [l for l in Ao if not own(l)]
    Ro = [l for l in Ro if not own(l)]
    for la, lr in zip(Ao, Ro):
        if la != lr:
            n += 1
            print("ours: %s\n ROM: %s" % (la, lr))
    if len(Ao) != len(Ro):
        n += 1
        print(f"lines: ours {len(Ao)} · ROM {len(Ro)}")
    print(f"\n== {n} differences (ours/ROM) ==")
    sys.exit(1 if n else 0)


main()
