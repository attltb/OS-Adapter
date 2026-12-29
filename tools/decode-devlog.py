#!/usr/bin/env python3
"""decode-devlog.py — decode /DEVLOG.BIN (the unified device-event ring).

Usage: decode-devlog.py DEVLOG.BIN [TAIL_N] [HEAD_N]
  Prints the header, a per-source summary, then TWO timelines: the FIRST HEAD_N
  events (default 40) and the LAST TAIL_N events (default 120), each decoded per
  the source/type encoding in guest/debug/devlog.h.

  Sources / encodings (devlog.h):
    PIC  type 0 RAISE / 1 INJECT / 2 EOI   a=irq   b=mIRR|(mISR<<8)
    DMA  type 0 TC                         a=chan  b=base_count
    SB16 type 0 CMD / 1 START / 2 IRQ / 3 ACK
    KBD  type 0 SPARK / 1 READ60
"""
import sys, struct

SRC  = ["PIC", "DMA", "SB16", "KBD"]
HDR  = "<4sIII I Q"            # magic, version, rec_size, ring_size, total, tsc_per_us
REC  = "<Q BB H I"            # tsc, src, type, a, b   (16 bytes)

PIC_T  = ["RAISE", "INJECT", "EOI"]
SB16_T = ["CMD", "START", "IRQ", "ACK"]
KBD_T  = ["SPARK", "READ60"]


def describe(src, typ, a, b):
    """Human-readable field decode for one record."""
    if src == 0:    # PIC
        t = PIC_T[typ] if typ < len(PIC_T) else f"?{typ}"
        return f"{t:6} irq={a:<2} mIRR={b & 0xff:#04x} mISR={(b >> 8) & 0xff:#04x}"
    if src == 1:    # DMA
        return f"TC     chan={a:<2} base_count={b:#x}"
    if src == 2:    # SB16
        t = SB16_T[typ] if typ < len(SB16_T) else f"?{typ}"
        if   typ == 0: return f"{t:6} cmd={a:#04x}"
        elif typ == 1: return f"{t:6} mode={a}({'single' if a == 1 else 'auto' if a == 2 else '?'}) len={b}"
        elif typ == 2: return f"{t:6} irq={a:<2} dma.count={b}"
        elif typ == 3: return f"{t:6} irq={a:<2} mix82={b:#04x}"
        return f"{t:6} a={a:#x} b={b:#x}"
    if src == 3:    # KBD (i8042)
        t = KBD_T[typ] if typ < len(KBD_T) else f"?{typ}"
        if   typ == 0: return f"{t:6} byte={a:#04x} cmd_byte={b:#04x}"
        elif typ == 1: return f"{t:6} byte={a:#04x} obf|aux={b:#x}"
        return f"{t:6} a={a:#x} b={b:#x}"
    return f"?src{src} type={typ} a={a:#x} b={b:#x}"


def main():
    if len(sys.argv) < 2:
        print(__doc__); return
    path  = sys.argv[1]
    tailn = int(sys.argv[2]) if len(sys.argv) > 2 else 120
    headn = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    b = open(path, "rb").read()
    magic, ver, rsz, ring, total, tpu = struct.unpack_from(HDR, b, 0)
    if magic != b"DVLG":
        print("bad magic", magic); return
    hsz = struct.calcsize(HDR)
    if rsz != struct.calcsize(REC):
        print(f"rec_size mismatch file={rsz} decoder={struct.calcsize(REC)}"); return
    tpu = tpu or 1
    print(f"=== DEVLOG v{ver}  total={total}  ring={ring}  rec={rsz}B  tsc/us={tpu} ===")

    recs = []
    off = hsz
    while off + rsz <= len(b):
        tsc, src, typ, a, bb = struct.unpack_from(REC, b, off)
        off += rsz
        if tsc:
            recs.append((tsc, src, typ, a, bb))
    recs.sort(key=lambda r: r[0])
    if not recs:
        print("(empty)"); return
    t0, end = recs[0][0], recs[-1][0]

    # ---- per-source summary ----
    from collections import Counter
    c = Counter((r[1], r[2]) for r in recs)
    print("\n-- per-source event counts --")
    for (src, typ), n in sorted(c.items()):
        sn = SRC[src] if src < len(SRC) else f"?{src}"
        print(f"   {sn:5} {describe(src, typ, 0, 0).split()[0]:7} x{n}")

    def show(title, subset, ref, sign):
        print(f"\n-- {title} --")
        sg = "+" if sign > 0 else "-"
        for tsc, src, typ, a, bb in subset:
            ms = ((tsc - ref) if sign > 0 else (ref - tsc)) / tpu / 1000.0
            sn = SRC[src] if src < len(SRC) else f"?{src}"
            print(f" {sg}{ms:8.2f}ms {sn:5} {describe(src, typ, a, bb)}")

    show(f"first {headn} ring entries (oldest→newest; +ms from first event)", recs[:headn], t0, +1)
    show(f"last {tailn} ring entries (oldest→newest; -ms before last event)", recs[-tailn:], end, -1)


if __name__ == "__main__":
    main()
