#!/usr/bin/env python3
"""decode-irqev.py — decode /IRQEV.BIN (the comprehensive IRQ/PIC/ISR event ring).

Usage: decode-irqev.py IRQEV.BIN [TAIL_N] [HEAD_N]
  Prints header, per-IRQ lifecycle summary, then TWO timelines: the FIRST HEAD_N
  events (default 40 — resume / first-delivery order) and the LAST TAIL_N events
  (default 120 — wedge onset).  Each line is a PIC transition (IRR/ISR/IMR) or a
  delivery / IRET with from->to CS:IP + the guest IF.  The ring freezes at busy-
  loop onset, so the TAIL is the wedge and the HEAD is the resume state — read
  the HEAD to see how the first IRQs were ACTUALLY delivered (don't infer the
  first-delivery order from the collapsed lifecycle counts).
"""
import sys, struct

KIND = ["RAISE","DROP","LOWER","INJECT","EOI","MASK",
        "DLV_RM","DLV_PM","DLV_V86","IRET_SAME","IRET_OUTER","IRET_V86","IRET_RM"]
HDR = "<4sIII Q Q"            # magic, version, rec_size, ring_size, total, tsc_per_us
REC = "<Q BB BBBBBB H HH I II"   # ...flags, from_cs,to_cs, count, from_ip,to_ip

def main():
    if len(sys.argv) < 2:
        print(__doc__); return
    path = sys.argv[1]
    tailn = int(sys.argv[2]) if len(sys.argv) > 2 else 120
    headn = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    b = open(path, "rb").read()
    magic, ver, rsz, ring, total, tpu = struct.unpack_from(HDR, b, 0)
    if magic != b"IRQE":
        print("bad magic", magic); return
    hsz = struct.calcsize(HDR)
    if rsz != struct.calcsize(REC):
        print(f"rec_size mismatch file={rsz} decoder={struct.calcsize(REC)}"); return
    print(f"=== IRQEV v{ver}  total={total}  ring={ring}  rec={rsz}B  tsc/us={tpu} ===")
    recs = []
    off = hsz
    while off + rsz <= len(b):
        tsc,kind,vec,mirr,misr,mimr,sirr,sisr,simr,fl,fcs,tcs,cnt,fip,tip = struct.unpack_from(REC, b, off)
        off += rsz
        if tsc: recs.append((tsc,kind,vec,mirr,misr,mimr,sirr,sisr,simr,fl,fcs,tcs,fip,tip,cnt))
    recs.sort(key=lambda r: r[0])
    if not recs:
        print("(empty)"); return
    end = recs[-1][0]
    tpu = tpu or 1

    # ---- per-IRQ lifecycle (master 0..7, slave 8..15 via vec) ----
    from collections import Counter
    raise_c, inj_c, eoi_c = Counter(), Counter(), Counter()
    for r in recs:
        k,vec,c = r[1], r[2], r[14]
        if k==0: raise_c[vec]+=c
        elif k==3: inj_c[vec]+=c
        elif k==4: eoi_c[vec]+=c
    print("\n-- per-IRQ lifecycle (RAISE / INJECT / EOI-of-bit) --")
    for v in sorted(set(list(raise_c)+list(inj_c)+list(eoi_c))):
        r,i,e = raise_c[v],inj_c[v],eoi_c[v]
        flag = ""
        if i>e: flag = f"  >> {i-e} INJECT not EOI'd = STRANDED ISR bit{v}"
        print(f"   irq{v}: raise={r} inject={i} eoi(bit{v})={e}{flag}")

    # ---- final PIC state (last event) ----
    L = recs[-1]
    print(f"\n-- final PIC state -- mIRR={L[3]:#04x} mISR={L[4]:#04x} mIMR={L[5]:#04x} "
          f"sIRR={L[6]:#04x} sISR={L[7]:#04x} sIMR={L[8]:#04x}")

    # ---- tail timeline ----
    # ---- most-collapsed entries (the loop alphabet) ----
    top = sorted(recs, key=lambda r: r[14], reverse=True)[:8]
    if top and top[0][14] > 1:
        print("\n-- most-repeated entries (collapsed loop alphabet) --")
        for r in top:
            if r[14] <= 1: break
            kn = KIND[r[1]] if r[1] < len(KIND) else f"?{r[1]}"
            if r[1] <= 5:
                print(f"   x{r[14]:<9} {kn:10} vec={r[2]}")
            else:
                print(f"   x{r[14]:<9} {kn:10} vec={r[2]:<2} {r[10]:04x}:{r[12]:04x}->{r[11]:04x}:{r[13]:04x} "
                      f"{'IF=1' if r[9]&0x200 else 'IF=0'}")

    # Shared event-line printer.  ref/sign select the time axis:
    #   HEAD: ref=t0, sign=+1  → "+Xms" elapsed since the first event (resume).
    #   TAIL: ref=end, sign=-1 → "-Xms" before the last event (wedge onset).
    t0 = recs[0][0]
    def show(title, subset, ref, sign):
        print(f"\n-- {title} --")
        for r in subset:
            tsc,kind,vec,mirr,misr,mimr,sirr,sisr,simr,fl,fcs,tcs,fip,tip,cnt = r
            ms = ((tsc - ref) if sign > 0 else (ref - tsc)) / tpu / 1000.0
            kn = KIND[kind] if kind < len(KIND) else f"?{kind}"
            rep = f" x{cnt}" if cnt > 1 else ""
            pic = f"mIRR={mirr:#04x} mISR={misr:#04x}"
            if sisr or sirr: pic += f" sIRR={sirr:#04x} sISR={sisr:#04x}"
            sg = "+" if sign > 0 else "-"
            if kind <= 5:    # PIC transition
                print(f" {sg}{ms:8.2f}ms {kn:6} vec={vec:<2} {pic}{rep}")
            else:            # delivery / IRET
                iff = "IF=1" if (fl & 0x200) else "IF=0"
                print(f" {sg}{ms:8.2f}ms {kn:10} vec={vec:<2} {fcs:04x}:{fip:04x}->{tcs:04x}:{tip:04x} "
                      f"{iff} fl={fl:04x} {pic}{rep}")

    # HEAD first — the resume / first-delivery order (what actually happened right
    # after the snapshot resumed), so a "why didn't the first IRQ fire as expected"
    # question is read off the top, not reconstructed from the collapsed summary.
    show(f"first {headn} ring entries (resume / first-delivery order; +ms from first event; xN = collapsed repeats)",
         recs[:headn], t0, +1)
    show(f"last {tailn} ring entries (wedge onset; -ms before last event; xN = collapsed repeats)",
         recs[-tailn:], end, -1)

if __name__ == "__main__":
    main()
