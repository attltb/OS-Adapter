#!/usr/bin/env python3
"""decode-i8042.py — decode /I8042.BIN (the i8042 PS/2 controller event ring).

Usage: decode-i8042.py I8042.BIN [TAIL_N] [--aux]
  Reproduces the exact serial "[i8r] #N t=.. +delta TYPE val=.. a=.. b=.."
  timeline (oldest first) plus the trailing controller/mouse state line, so a
  file dump reads identically to the old serial dump.  The ring is circular;
  we reorder by the lifetime `total` in the header.

  TAIL_N   print only the last N events (default: all — 32k is a lot).
  --aux    show only the mouse path (AUXENQ / IRQINJ / READ60 / MOUSECMD /
           AUXFLUSH) — the events that matter for the packet-phase-shift bug.

Event a/b field meanings (from the C enum comments):
  CMD64/DATA60  a=expecting_data       b=pending_cmd (pre)
  MOUSECMD      a=expecting_param      b=mode (pre)
  IRQINJ        val=vec  a=obf|auxb<<1 b=auxq.count (pre)   <- watch a & 1 (OBF)
  READ60        (val=byte read)        a=obf-after b=?
"""
import sys, struct

NAMES = ["?", "CMD64", "DATA60", "MOUSECMD", "KBDENQ", "AUXENQ",
         "CTRLRESP", "PUMP", "READ60", "KBDFLUSH", "AUXFLUSH", "SNAPLOAD", "IRQINJ"]
AUX_TYPES = {3, 5, 8, 10, 12}   # MOUSECMD, AUXENQ, READ60, AUXFLUSH, IRQINJ

HDR = "<4s I I I Q 16B"     # magic, version, rec_size, ring_size, total, 14 state + 2 pad
REC = "<I 4B"              # t_us, type, val, a, b

def main():
    if len(sys.argv) < 2:
        print(__doc__); return
    path = sys.argv[1]
    tailn = None
    aux_only = False
    for arg in sys.argv[2:]:
        if arg == "--aux":
            aux_only = True
        else:
            tailn = int(arg)

    b = open(path, "rb").read()
    hsz = struct.calcsize(HDR)
    fields = struct.unpack_from(HDR, b, 0)
    magic, ver, rsz, ring, total = fields[0], fields[1], fields[2], fields[3], fields[4]
    st = fields[5:19]   # outb,auxb,kbuf,abuf,oq,aq,crp,crv,exp,pend,cmdb,men,mmode,mexp
    if magic != b"I842":
        print("bad magic", magic); return
    if rsz != struct.calcsize(REC):
        print(f"rec_size mismatch file={rsz} decoder={struct.calcsize(REC)}"); return

    # Read the raw ring, then reorder oldest-first by lifetime total.
    ringbuf = []
    off = hsz
    while off + rsz <= len(b) and len(ringbuf) < ring:
        ringbuf.append(struct.unpack_from(REC, b, off))
        off += rsz

    n = min(total, ring)
    start = total - n
    ordered = [(i, ringbuf[i % ring]) for i in range(start, total)]

    if aux_only:
        ordered = [(i, r) for (i, r) in ordered if r[1] in AUX_TYPES]
    shown = ordered[-tailn:] if tailn else ordered

    print(f"[i8042-ring] total={total} showing={len(shown)}"
          f"{' (aux-only)' if aux_only else ''}"
          f"{f' (tail {tailn})' if tailn else ''} (oldest first)")
    prev_t = shown[0][1][0] if shown else 0
    for i, r in shown:
        t_us, typ, val, a, bb = r
        delta = (t_us - prev_t) & 0xFFFFFFFF
        name = NAMES[typ] if typ < len(NAMES) else "?"
        print(f"[i8r] #{i} t={t_us} +{delta} {name} val={val:x} a={a:x} b={bb:x}")
        prev_t = t_us

    (outb, auxb, kbuf, abuf, oq, aq, crp, crv, exp, pend, cmdb, men, mmode, mexp) = st
    print(f"[i8042-ring] state: outb={outb} auxb={auxb} kbuf={kbuf:x} abuf={abuf:x} "
          f"outq={oq} auxq={aq} ctrlresp={crp}/{crv:x} exp_data={exp} pend={pend:x} "
          f"cmdbyte={cmdb:x} | mouse en={men} mode={mmode} exp_param={mexp:x}")

if __name__ == "__main__":
    main()
