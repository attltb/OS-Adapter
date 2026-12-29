#!/usr/bin/env python3
"""Decode the Ctrl+Alt+A audio-diag dump.

  /AUDIODBG.BIN  — "ADBG" + u32 ver + TLV sections {tag[4], u32 size, payload}:
        AUD  audio.c pacing + host_audio_diag_t (packed 72B)
        PIC  6B {mIRR,mISR,mIMR, sIRR,sISR,sIMR}
        PRNG u32 count + 4B records {ev,irq,mIRR,mISR}
        DMA8 dma_snap_v1_t (164B, 8237)
        SB16 raw sb16 struct
        GBUF u32 phys, u32 len, guest DMA buffer bytes
        FLAG suppress_irq_inj, pic_has_pending, irq_dirty
  /AUDIORING.BIN — "ARNG" + u32 count + u64 tsc_per_us + 16B records
        {u64 tsc, u8 src, u8 type, u16 a, u32 b}
"""
import struct, sys, os

def u(b,o,f): return struct.unpack_from("<"+f,b,o)[0]
PCM_STATE={0:"OPEN",1:"SETUP",2:"PREPARED",3:"RUNNING",4:"XRUN",5:"DRAINING",6:"PAUSED",7:"SUSPENDED",8:"DISCONNECTED"}
def bits(x): return ",".join(str(i) for i in range(8) if x&(1<<i)) or "-"

def sections(b):
    assert b[:4]==b"ADBG", "bad magic"
    ver=u(b,4,"I"); o=8; out={}
    while o+8<=len(b):
        tag=b[o:o+4]; sz=u(b,o+4,"I"); o+=8
        out.setdefault(tag,b[o:o+sz]); o+=sz
    return ver,out

def dec_AUD(p):
    wp=u(p,0,"I"); run=u(p,4,"I"); sc=u(p,8,"I")
    last=u(p,12,"Q"); now=u(p,20,"Q"); tpu=u(p,28,"Q")
    print("-- audio.c / host ALSA --")
    print(f"  write_pos={wp} running={run} source_count={sc}")
    if tpu: print(f"  audio_tick last fired {(now-last)/tpu:,.0f}us ago (tick=4000us)")
    for s in range(4):
        a=u(p,36+s*8,"I"); g=u(p,40+s*8,"I")
        if a or g: print(f"  source[{s}] active={a} gain={g}")
    o=36+32
    wf=u(p,o,"Q");st=u(p,o+8,"I");tg=u(p,o+12,"I");bf=u(p,o+16,"I")
    xr=u(p,o+20,"Q");ea=u(p,o+28,"Q");fl=u(p,o+36,"Q");wr=u(p,o+44,"Q")
    ps=u(p,o+52,"i");av=u(p,o+56,"q");dl=u(p,o+64,"q")
    print(f"  ALSA: written={wf} started={st} target={tg} buf={bf} pcm_state={ps}({PCM_STATE.get(ps,'?')})")
    print(f"        xruns={xr} eagains={ea} flushes={fl} avail={av} delay={dl}")
    return tpu

def dec_PIC(p):
    mi,ms,mm,si,ss,sm=p[:6]
    print("-- PIC --")
    print(f"  master IRR=0x{mi:02x}[{bits(mi)}] ISR=0x{ms:02x}[{bits(ms)}] IMR=0x{mm:02x}")
    print(f"  slave  IRR=0x{si:02x}[{bits(si)}] ISR=0x{ss:02x}[{bits(ss)}] IMR=0x{sm:02x}")
    i5i=bool(mi&0x20); i5s=bool(ms&0x20); i5m=bool(mm&0x20); higher=ms&0x1f
    v=("BLOCKED by stranded higher ISR" if (higher and i5i and not i5s) else
       "pending+grantable but NOT delivered (our path)" if (i5i and not i5s and not i5m) else
       "in-service (guest should be in ISR)" if i5s else
       "masked by guest" if i5m else "idle (not pending)")
    print(f"  >> IRQ5(SB16): IRR={i5i} ISR={i5s} masked={i5m} higher-ISR=0x{higher:02x} -> {v}")

def dec_SB16(sb):
    print("-- SB16 --")
    print(f"  irq_pending={sb[82]} mix[0x82]=0x{sb[107+0x82]:02x}")
    modes={0:"inactive",1:"single",2:"auto-init"}
    print(f"  dma mode={sb[84]}({modes.get(sb[84],'?')}) bits={sb[85]} ch={sb[86]} rate={u(sb,92,'I')} "
          f"blocklen={u(sb,96,'H')} count={u(sb,98,'H')} active={sb[100]}")
    print(f"  pcm_buf_len={u(sb,880,'I')} dma_frac={u(sb,896,'I')} resamp.step={u(sb,884,'I')}")

def dec_GBUF(p):
    phys=u(p,0,"I"); ln=u(p,4,"I"); buf=p[8:]
    print(f"-- GBUF (guest DMA buffer) phys=0x{phys:x} len={ln} got={len(buf)} --")
    if buf:
        import statistics
        vals=list(buf)
        print(f"  bytes: min={min(vals)} max={max(vals)} mean={sum(vals)/len(vals):.0f} uniq={len(set(vals))}")
        # crude repeat: compare halves
        h=len(buf)//2
        d=sum(1 for i in range(h) if buf[i]==buf[i+h])/max(h,1)
        print(f"  first-half==second-half: {d*100:.0f}%  head={buf[:16].hex()}")

def dec_PRNG(p, tpu):
    n=u(p,0,"I"); recs=p[4:]; cnt=len(recs)//4
    print(f"-- PIC ring (lifetime {n} events, {cnt} slots) --  (tail, newest last)")
    EV={0:"RAISE",1:"INJECT",2:"EOI"}
    order=[(n-1-k)%cnt for k in range(min(cnt,n))][::-1] if n>=cnt else list(range(n))
    for i in order[-30:]:
        ev,irq,mi,ms=recs[i*4:i*4+4]
        print(f"    {EV.get(ev,ev):6} irq{irq:<2} mIRR=0x{mi:02x} mISR=0x{ms:02x}")

def dec_ring(path, tpu_hint=0):
    b=open(path,"rb").read()
    if b[:4]!=b"ARNG": print("ring: bad magic"); return
    total=u(b,4,"I"); tpu=u(b,8,"Q") or tpu_hint or 1
    recs=b[16:]; cap=len(recs)//16
    valid=min(total,cap)
    order=[(total-valid+k)%cap for k in range(valid)]
    print(f"\n=== /AUDIORING.BIN — {total} lifetime events, showing last {min(valid,80)} (tsc_per_us={tpu}) ===")
    SRC={0:"PIC",1:"DMA",2:"SB16",3:"KBD"}
    PEV={0:"RAISE",1:"INJECT",2:"EOI"}; SEV={0:"CMD",1:"START",2:"IRQ",3:"ACK"}; KEV={0:"SPARK",1:"READ60"}
    t0=None
    rows=order[-80:]
    for idx in rows:
        tsc,src,typ,a,bb=struct.unpack_from("<QBBHI",recs,idx*16)
        if t0 is None: t0=tsc
        ms=(tsc-t0)/tpu/1000
        if src==0:
            print(f"  +{ms:8.2f}ms PIC  {PEV.get(typ,typ):6} irq{a:<2} mIRR=0x{bb&0xff:02x} mISR=0x{(bb>>8)&0xff:02x}")
        elif src==1:
            print(f"  +{ms:8.2f}ms DMA  TC ch{a} base_count={bb}")
        elif src==2:
            print(f"  +{ms:8.2f}ms SB16 {SEV.get(typ,typ):6} a={a} b={bb}")
        elif src==3:
            print(f"  +{ms:8.2f}ms KBD  {KEV.get(typ,typ):6} byte=0x{a:02x} {'src='+str(bb) if typ==1 else 'cmdbyte=0x%02x'%bb}")
    # IRQ5 lifecycle summary over the whole ring
    raised=inj=eoi=ack=0
    for idx in order:
        tsc,src,typ,a,bb=struct.unpack_from("<QBBHI",recs,idx*16)
        if src==2 and typ==2: raised+=1
        if src==2 and typ==3: ack+=1
        if src==0 and a==5 and typ==0: pass
        if src==0 and a==5 and typ==1: inj+=1
        if src==0 and a==5 and typ==2: eoi+=1
    print(f"\n  IRQ5 lifecycle over ring: SB16 raised={raised}  PIC injected(irq5)={inj}  PIC eoi(irq5)={eoi}  SB16 ack={ack}")
    if raised and inj==0:
        print("  >> SB16 raised IRQ5 but PIC never INJECTED it -> not delivered to guest (our path / blocked)")
    elif inj and ack==0:
        print("  >> IRQ5 injected but guest never ACKed (no 0x22E read) -> guest ISR not completing")

    # IRQ1 (keyboard) lifecycle — the PoP-freeze wedge
    kr=ki=ke=spark=rd=0
    for idx in order:
        tsc,src,typ,a,bb=struct.unpack_from("<QBBHI",recs,idx*16)
        if src==0 and a==1 and typ==0: kr+=1
        if src==0 and a==1 and typ==1: ki+=1
        if src==0 and a==1 and typ==2: ke+=1
        if src==3 and typ==0: spark+=1
        if src==3 and typ==1: rd+=1
    print(f"\n  IRQ1(kbd) lifecycle: i8042 spark={spark}  PIC raise={kr} inject={ki} eoi={ke}  guest read0x60={rd}")
    if ki>ke:
        print(f"  >> {ki-ke} IRQ1 injected but never EOI'd -> stranded keyboard ISR (the PoP wedge)")
    if spark>kr:
        print(f"  >> {spark-kr} i8042 sparks didn't reach PIC IRR (lost edge?)")
    if ki>rd:
        print(f"  >> {ki-rd} IRQ1 injected but guest didn't read 0x60 (ISR not running / KEYUP lost?)")

def main():
    path=sys.argv[1] if len(sys.argv)>1 else "AUDIODBG.BIN"
    b=open(path,"rb").read()
    ver,sec=sections(b)
    print(f"=== {path} (ADBG v{ver}, {len(b)}B) sections={[t.decode().strip() for t in sec]} ===")
    tpu=0
    if b"AUD " in sec: tpu=dec_AUD(sec[b"AUD "])
    if b"PIC " in sec: dec_PIC(sec[b"PIC "])
    if b"SB16" in sec: dec_SB16(sec[b"SB16"])
    if b"GBUF" in sec: dec_GBUF(sec[b"GBUF"])
    if b"FLAG" in sec:
        f=sec[b"FLAG"]; print(f"-- FLAG -- suppress_irq_inj={f[0]} pic_has_pending={f[1]} irq_dirty={f[2]}")
    if b"PRNG" in sec: dec_PRNG(sec[b"PRNG"], tpu)
    ring=os.path.join(os.path.dirname(path),"AUDIORING.BIN")
    if os.path.exists(ring): dec_ring(ring, tpu)
    else: print("\n(no AUDIORING.BIN alongside)")

if __name__=="__main__": main()
