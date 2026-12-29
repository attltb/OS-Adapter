/*
 * tools/tests/cpu/v86/tcpuirqv.c   (COM: TCPUIRQV.COM — 8.3-constrained name)
 *
 * IRQ-DELIVERY scenario oracle — VIRTUAL-8086 arm (per-mode split of the
 * CLS_IRQ family, DESIGN-TESTCPU-MODES §6.1/§7.3).  The real-mode sibling
 * (boundary/tcpuirq.c) verifies IVT vectoring; the PM sibling (pm/tcpuirqp.c)
 * verifies IDT-gate delivery to a ring-0 handler.  This one verifies the SAME
 * asynchronous hardware IRQ delivered while the CPU is in V86 mode — routed to
 * the ring-0 *monitor* through a 386 interrupt gate: the 9-dword V86 frame
 * (GS/FS/DS/ES, old SS/ESP, EFLAGS, old CS/EIP), VM/IF/TF cleared, and the four
 * V86 data segments (ES/DS/FS/GS) nulled — i.e. the jit's
 * `jit_deliver_intr_v86` path (run.c:1270), distinct from both siblings.
 *
 * WHY THIS IS A KNOWN-ANSWER SELF-CHECK (not the jit-vs-HV differential):
 * KVM raises #GP when an async interrupt is injected while the guest is in V86
 * mode (empirically, §6.1) — so there is NO faithful HV golden to diff against,
 * and neither the checksum nor the marker-bounded sweep can be used here.  The
 * COM therefore delivers the IRQ under the JIT and CHECKS THE DELIVERED
 * FRAME AGAINST THE SDM known answer itself, emitting per-form pass/FAIL.  The
 * campaign runs only the jit leg and asserts every form passed.
 *
 * SCAFFOLD: reuses tcpuv86p's real->PM16 entry stub, its 32-bit TSS (SS0:ESP0),
 * the 9-dword IRETD-into-V86 prologue, and its recover/fault stubs.  The spark is
 * armed FROM THE CPL0 PROLOGUE (I/O is legal at CPL0 — an OUT in V86 would #GP via
 * the TSS I/O-permission bitmap, which V86 checks regardless of IOPL) with a
 * host-time delay, so the line matures after the IRETD into V86; the V86 body just
 * arms IF (STI at IOPL=3) and polls.  The IDT points the IRQ lines at a ring-0 ISR
 * that captures the frame; a bounded spin guards against a non-delivering jit
 * (the delivery gap this oracle exists to catch) turning into a hang.
 *
 * The ISR is 16-bit code (SEL_CODE0) reading a 32-bit frame off the ring-0 stack
 * via 0x66/0x67 prefixes (the 386 interrupt gate pushes dwords regardless of the
 * handler's D-bit).  It PUSHAD/POPADs: the async IRQ lands mid-poll while the
 * guest GPRs still hold run_suite's live values (IRETD-into-V86 does not reload
 * GPRs), so a non-transparent handler would corrupt the suite's loop state.  At
 * entry DS/ES/FS/GS are null (SDM) — the ISR captures them, THEN loads SEL_DATA0
 * for its near globals; frame dwords are read [esp+0x20+N] (after PUSHAD's 32B).
 *
 * PIC master base is remapped to 0x50 for the suite (restored after) so the IRQ
 * lines 3/4/5 (vectors 0x53-0x55) sit clear of the 0-31 exception range: with the
 * default 0x08 base they would alias #NP/#SS/#GP, and any #GP in the ring-0 path
 * would recurse into the IRQ ISR and loop forever.  Lines are idle under
 * DBG_TSC_PAUSE, unmasked for the suite and restored after.
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold, out/in, irq_off/on */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

#define PIC1_CMD  0x20
#define PIC1_IMR  0x21
#define PIC2_IMR  0xA1
/* Remap the master PIC base to 0x50 for the suite (restored after): lines 3/4/5
 * would otherwise vector to 0x0B-0x0D, which COLLIDE with #NP/#SS/#GP — so a #GP
 * anywhere in the ISR/IRETD path would recurse into the IRQ ISR and loop forever
 * instead of hitting the diagnosable fault stub.  0x50 sits clear of vectors
 * 0-31.  (The real/PM siblings keep base 0x08 because their handler paths never
 * fault; the V86 ring-0 IRETD path can.) */
#define IRQ_BASE_VEC 0x50

#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_STK32  0x18    /* data32 FLAT DPL0 B=1 — CPL0/ring0 stack  */
#define SEL_TSS    0x30    /* 32-bit TSS (type 9)                       */
#define NIDT       0x60    /* must cover IRQ_BASE_VEC+5 (0x55) and INT 0x45 */

/* frame EFLAGS bits we assert on */
#define FL_IF   0x00000200UL
#define FL_VM   0x00020000UL

/* ---- descriptor tables / TSS -------------------------------------------- */
static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[104];
static unsigned long  g_linbase;
static unsigned short g_comseg;           /* real-mode segment (= V86 CS/DS/SS/ES) */

static unsigned char  g_stkA[256];        /* CPL0 scratch stack (flat SS:ESP) */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0    */
static unsigned char  g_v86stk[256];      /* V86 stack (SS=g_comseg, near SP)  */

static unsigned long  g_espA, g_seed_fld, g_v86flags;
static unsigned long  g_espV;             /* V86 (E)SP: low 16 = near SP, high = 0 */
static unsigned short g_saved_sp;
static unsigned short g_pmfvec;           /* unexpected fault vec (0xFFFF = none) */
static unsigned short g_pmferr;
static unsigned g_sweep, g_count;

/* ---- captured delivery frame (written by the ISR) ----------------------- */
static volatile unsigned long g_fr_eip, g_fr_cs, g_fr_flags, g_fr_esp;
static volatile unsigned long g_fr_ss, g_fr_es, g_fr_ds, g_fr_fs, g_fr_gs;
static volatile unsigned long g_cur_flags;                 /* EFLAGS inside the ISR */
static volatile unsigned long g_cur_ds, g_cur_es, g_cur_fs, g_cur_gs; /* nulled segs */
static volatile unsigned      g_isr_line;                  /* which line fired      */
static volatile unsigned      g_delivered;                 /* delivery count        */
static volatile unsigned long g_spin;                      /* bounded poll counter  */

/* per-form self-check result + a snapshot of the failing rep */
#define NFORMS 4
#define REP    4
static unsigned      g_mask[NFORMS];      /* OR of failed-check bits over reps */
static unsigned      g_ok[NFORMS];        /* passing rep count                 */
static unsigned long g_win_lo[NFORMS], g_win_hi[NFORMS];
static unsigned long g_dbg_frfl[NFORMS], g_dbg_curfl[NFORMS], g_dbg_freip[NFORMS];
static unsigned      g_dbg_frcs[NFORMS], g_dbg_line[NFORMS], g_dbg_dlv[NFORMS], g_dbg_vec[NFORMS];

static void w16(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }
static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0]=(unsigned char)(limit&0xFF);        d[1]=(unsigned char)((limit>>8)&0xFF);
    d[2]=(unsigned char)(base&0xFF);         d[3]=(unsigned char)((base>>8)&0xFF);
    d[4]=(unsigned char)((base>>16)&0xFF);   d[5]=access;
    d[6]=(unsigned char)((flags&0xF0)|((limit>>16)&0x0F));
    d[7]=(unsigned char)((base>>24)&0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{
    g[0]=(unsigned char)(off&0xFF);  g[1]=(unsigned char)(off>>8);
    g[2]=(unsigned char)(sel&0xFF);  g[3]=(unsigned char)(sel>>8);
    g[4]=0; g[5]=type; g[6]=0; g[7]=0;
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{
    p[0]=(unsigned char)(limit&0xFF);           p[1]=(unsigned char)(limit>>8);
    p[2]=(unsigned char)(linbase&0xFF);         p[3]=(unsigned char)((linbase>>8)&0xFF);
    p[4]=(unsigned char)((linbase>>16)&0xFF);   p[5]=(unsigned char)((linbase>>24)&0xFF);
}

/* ---- handlers: recover + fault stubs (from tcpuv86p) + ring-0 IRQ ISR ---- */
static unsigned char  g_hbuf[1024];
static int            g_hn;
static unsigned short g_recover;
static unsigned short g_fault_off[32];
static unsigned short g_isr_off[3];       /* line 3/4/5 entry stubs */

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v&0xFF)); hb((unsigned char)(v>>8)); }

/* one esp-relative dword load [esp+d8] -> eax, then store eax -> [near dword]. */
static void isr_grab(unsigned char d8, void *dst)
{
    hb(0x67); hb(0x66); hb(0x8B); hb(0x44); hb(0x24); hb(d8);   /* mov eax,[esp+d8] */
    hb(0x66); hb(0xA3); hw((unsigned)dst);                      /* mov [dst],eax    */
}

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;
    unsigned common;

    /* recover: reload data segs, restore the PM16 C stack, ret to run_suite.
     * (Reached by the V86 body's `int 0x45` exit — same as tcpuv86p.) */
    g_recover = (unsigned short)(base + g_hn);
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0 */
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);          /* mov ds,ax; mov es,ax */
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);          /* mov fs,ax; mov gs,ax */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax (data16) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                    /* pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                              /* cld; ret */

    /* per-vector fault stub (unexpected exception in V86 body): record vec+err
     * off the ring-0 stack, jmp recover.  A correct run never triggers these. */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);           /* mov ax,SEL_DATA0; mov ds,ax */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v); /* mov [g_pmfvec],v */
        hb(0x67); hb(0x8B); hb(0x04); hb(0x24);               /* mov ax,[esp] (errcode) */
        hb(0xA3); hw((unsigned)(void *)&g_pmferr);            /* mov [g_pmferr],ax */
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                          /* jmp near recover */
    }

    /* ring-0 IRQ ISR common body (entered from a 386 interrupt gate while in
     * V86 -> CPL0, SS=SEL_STK32 32-bit, DS/ES/FS/GS null, ESP -> 9-dword frame).
     * bp holds the line number (set by the per-line stub below).
     *
     * PUSHAD/POPAD is MANDATORY, not decorative: the async IRQ lands mid-poll
     * while the guest's GPRs still HOLD run_suite's live values (the IRETD into
     * V86 does not reload GPRs), so a handler that clobbers e.g. ESI/EBX would
     * corrupt run_suite's loop counter / okc after IRETD -> the suite loops
     * forever or mis-counts.  Saving/restoring every GPR makes delivery fully
     * transparent to the interrupted context.  With PUSHAD's 32 bytes on top,
     * the CPU-pushed frame is at [esp+0x20 .. esp+0x40]. */
    common = base + g_hn;
    hb(0x66); hb(0x60);                              /* pushad (transparent ISR) */
    hb(0x8C); hb(0xD8);                              /* mov ax,ds  (null seg capture) */
    hb(0x8C); hb(0xC3);                              /* mov bx,es */
    hb(0x8C); hb(0xE1);                              /* mov cx,fs */
    hb(0x8C); hb(0xEA);                              /* mov dx,gs */
    hb(0xBE); hw(SEL_DATA0); hb(0x8E); hb(0xDE);     /* mov si,SEL_DATA0; mov ds,si */
    hb(0xA3); hw((unsigned)(void *)&g_cur_ds);       /* mov [g_cur_ds],ax */
    hb(0x89); hb(0x1E); hw((unsigned)(void *)&g_cur_es); /* mov [g_cur_es],bx */
    hb(0x89); hb(0x0E); hw((unsigned)(void *)&g_cur_fs); /* mov [g_cur_fs],cx */
    hb(0x89); hb(0x16); hw((unsigned)(void *)&g_cur_gs); /* mov [g_cur_gs],dx */
    hb(0x89); hb(0x2E); hw((unsigned)(void *)&g_isr_line); /* mov [g_isr_line],bp */
    hb(0x66); hb(0x9C); hb(0x66); hb(0x58);          /* pushfd; pop eax */
    hb(0x66); hb(0xA3); hw((unsigned)(void *)&g_cur_flags); /* mov [g_cur_flags],eax */
    isr_grab(0x20, (void *)&g_fr_eip);               /* frame @ [esp+0x20] after pushad */
    isr_grab(0x24, (void *)&g_fr_cs);
    isr_grab(0x28, (void *)&g_fr_flags);
    isr_grab(0x2C, (void *)&g_fr_esp);
    isr_grab(0x30, (void *)&g_fr_ss);
    isr_grab(0x34, (void *)&g_fr_es);
    isr_grab(0x38, (void *)&g_fr_ds);
    isr_grab(0x3C, (void *)&g_fr_fs);
    isr_grab(0x40, (void *)&g_fr_gs);
    hb(0xFF); hb(0x06); hw((unsigned)(void *)&g_delivered);  /* inc word [g_delivered] */
    hb(0xB0); hb(0x20); hb(0xE6); hb(PIC1_CMD);      /* mov al,0x20; out 0x20,al (EOI) */
    hb(0x66); hb(0x61);                              /* popad (restore GPRs) */
    hb(0x66); hb(0xCF);                              /* iretd -> back to V86 poll */

    /* per-line entry stubs: load line# into bp, jmp common. */
    for (v = 0; v < 3; v++) {
        int rel;
        g_isr_off[v] = (unsigned short)(base + g_hn);
        hb(0xBD); hw((unsigned)(3 + v));             /* mov bp,(3+v) */
        rel = (int)common - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                 /* jmp near common */
    }
}

/* ---- V86 scenario builder ----------------------------------------------- */
/* form: which PIC line to spark and the HOST-time delay code.  The spark is
 * issued from the CPL0 PM16 prologue (I/O is allowed at CPL0), NOT from V86 —
 * in V86 mode I/O is gated by the TSS I/O-permission bitmap REGARDLESS of IOPL,
 * so an OUT there would #GP.  A host-time delay lets the line mature after we've
 * IRETD'd into V86, giving a genuine asynchronous landing during the poll. */
/* Mix of IMMEDIATE (delay 0 — line raised at the CPL0 arm, already pending when
 * the V86 STI opens IF) and DELAYED (host-time — matures async during the poll)
 * sparks, across master lines 3/4/5.  Both route through jit_deliver_intr_v86
 * at a block boundary and exercise the identical 9-dword frame construction. */
typedef struct { const char *tag; unsigned char line; unsigned char delay; } irqform_t;
static const irqform_t g_forms[NFORMS] = {
    { "im3", 3, 0 },   /* immediate, line 3 */
    { "im4", 4, 0 },   /* immediate, line 4 */
    { "dl5", 5, 2 },   /* delayed async, line 5 */
    { "dl4", 4, 4 },   /* delayed async, line 4 */
};

static unsigned char g_scn[NFORMS][128];
static unsigned char *g_sb;
static int            g_sn;
static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        const irqform_t *t = &g_forms[f];
        unsigned base = (unsigned)(void *)g_scn[f];
        unsigned spark = ((unsigned)t->delay << 8) | (unsigned)t->line;
        int patch;
        g_sb = g_scn[f]; g_sn = 0;

        /* prologue (PM16 CPL0) — verbatim from tcpuv86p: save C stack, switch to
         * the flat 32-bit CPL0 stack, seed CPL0 EFLAGS, then IRETD into V86. */
        se(0x55); se(0x56); se(0x57);                 /* push bp; push si; push di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);  /* mov ax,SEL_STK32; mov ss,ax */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);    /* mov esp,[g_espA] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);/* push dword [flags] */
        se(0x66); se(0x9D);                           /* popfd */

        /* 9-dword V86 IRETD frame (VM=1|IOPL3).  Pop order EIP,CS,EFLAGS,ESP,SS,
         * ES,DS,FS,GS -> push GS first (bottom), EIP last (top). */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword GS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword FS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword DS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword ES */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword SS */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_espV);    /* push dword [V86 ESP] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86flags);/* push dword [V86 EFLAGS] */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword CS */
        se(0x66); se(0x68); patch = g_sn; sd(0);           /* push dword EIP (backpatch) */
        /* Arm the spark HERE, at CPL0 (I/O is allowed at CPL0 — in V86 an OUT
         * would #GP via the TSS I/O-permission bitmap regardless of IOPL), just
         * before IRETD.  A host-time delay lets the line mature AFTER we are in
         * V86, giving a genuine asynchronous landing during the poll below. */
        se(0xBA); sw(DBG_SPARK_PORT);                   /* mov dx,0x8A03 */
        se(0xB8); sw(spark);                            /* mov ax,(delay<<8)|line */
        se(0xEF);                                       /* out dx,ax (arm delayed spark) */
        se(0x66); se(0xCF);                                /* iretd -> V86 */
        { unsigned long *pp = (unsigned long *)&g_scn[f][patch]; *pp = (unsigned long)(base + g_sn); }

        /* V86 body (CPL3, IOPL=3): arm IF, poll for the spark's delivery.  NO I/O
         * here (would #GP via the V86 IOPB).  The near data offsets resolve
         * identically in V86 (DS=g_comseg, base = g_comseg<<4 = linbase) as in real
         * mode.  A bounded spin keeps a non-delivering jit from hanging — it
         * falls through with g_delivered still 0, which the self-check flags. */
        g_win_lo[f] = (unsigned long)(base + g_sn);     /* landing window start (incl. sti) */
        se(0xFB);                                       /* sti (IOPL=3 -> sets IF) */
        /* poll: */
        se(0xA1); sw((unsigned)(void *)&g_delivered);   /* mov ax,[g_delivered] */
        se(0x3D); sw(1);                                /* cmp ax,1 */
        se(0x73); se(0x07);                             /* jae +7 -> done */
        se(0x66); se(0xFF); se(0x0E); sw((unsigned)(void *)&g_spin); /* dec dword [g_spin] */
        se(0x75); se(0xF1);                             /* jnz poll (rel -15) */
        /* done: */
        g_win_hi[f] = (unsigned long)(base + g_sn);     /* landing window end */
        se(0xFA);                                       /* cli */
        se(0xCD); se(0x45);                             /* int 0x45 -> recover -> run_suite */
        se(0xF4);                                       /* hlt (unreached) */
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real (tcpuv86p) --- */
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli                          */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]    patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]    patch @9    */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0, /* 11: cr0 |= PE       */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20   */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10                  */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax              */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34 */
    0xFF, 0xD0,                         /* 36: call ax                      */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0, /* 38: cr0 &= ~PE      */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49  */
    0x8C, 0xC8,                         /* 51: mov ax,cs                    */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 53: mov ds/es/ss,ax              */
    0x0F, 0x01, 0x1E, 0x88, 0x88,       /* 59: lidt [g_idtr_real] patch @62 */
    0xC3,                               /* 64: ret (IF still 0; main sti's) */
};
static unsigned char g_stub[96];

/* ---- per-case seeding / self-check -------------------------------------- */
static void set_case(void)
{
    g_seed_fld  = 0x00000002UL;                /* CPL0 prologue flags (bit 1)   */
    g_v86flags  = 0x00023002UL;                /* VM=1 | IOPL=3 | bit 1 (IF=0)  */
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);      /* flat CPL0 SS:ESP */
    g_espV = (unsigned long)((unsigned)(void *)g_v86stk
             + sizeof(g_v86stk) - ((prng16() & 7u) << 2));   /* near SP, high=0 */
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }     /* TSS.ESP0 */
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_delivered = 0; g_isr_line = 0; g_spin = 500000UL;
    g_fr_eip = g_fr_cs = g_fr_flags = g_fr_esp = 0;
    g_fr_ss = g_fr_es = g_fr_ds = g_fr_fs = g_fr_gs = 0;
    g_cur_flags = g_cur_ds = g_cur_es = g_cur_fs = g_cur_gs = 0;
}

/* Verify the delivered frame against the SDM known answer.  Returns 0 on pass,
 * else a bitmask of which checks failed. */
static unsigned selfcheck(int f)
{
    unsigned m = 0;
    unsigned cs = (unsigned)g_comseg;
    unsigned long eip = g_fr_eip & 0xFFFFul;
    if (g_delivered != 1)                                   m |= 0x0001;
    if (g_isr_line != (unsigned)g_forms[f].line)            m |= 0x0002;
    if ((g_fr_cs & 0xFFFFul) != cs)                         m |= 0x0004;
    if ((g_fr_ss & 0xFFFFul) != cs)                         m |= 0x0008;
    if ((g_fr_es & 0xFFFFul) != cs || (g_fr_ds & 0xFFFFul) != cs ||
        (g_fr_fs & 0xFFFFul) != cs || (g_fr_gs & 0xFFFFul) != cs) m |= 0x0010;
    if (!(g_fr_flags & FL_VM))                              m |= 0x0020;
    if (!(g_fr_flags & FL_IF))                              m |= 0x0040;
    if (!(eip >= g_win_lo[f] && eip < g_win_hi[f]))         m |= 0x0080;
    if (g_cur_flags & FL_VM)                                m |= 0x0100;
    if (g_cur_flags & FL_IF)                                m |= 0x0200;
    if ((g_cur_ds & 0xFFFFul) || (g_cur_es & 0xFFFFul) ||
        (g_cur_fs & 0xFFFFul) || (g_cur_gs & 0xFFFFul))     m |= 0x0400;
    if ((g_fr_esp >> 16) != 0)                              m |= 0x0800;
    if (g_pmfvec != 0xFFFF)                                 m |= 0x1000;
    return m;
}

static void run_one(int f) { ((void (*)(void))(void *)g_scn[f])(); }

/* ---- run_suite: PM16 CPL0 — runs each form REP times, self-checks ---------
 * All loop/accumulator state lives in MEMORY (static f/r + the g_mask/g_ok
 * globals), never in a register that would have to survive the V86 excursion:
 * an async IRQ can land arbitrarily deep inside run_one with run_suite's GPRs
 * still live, and while the ISR is now register-transparent (PUSHAD), belt-and-
 * suspenders memory state keeps the loop robust regardless of allocation. */
extern void run_suite(void);
static volatile int      g_f;
static volatile unsigned g_r;
void run_suite(void)
{
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);
    for (g_f = 0; g_f < NFORMS; g_f++) {
        g_mask[g_f] = 0; g_ok[g_f] = 0;
        for (g_r = 0; g_r < REP; g_r++) {
            unsigned m;
            set_case();
            run_one(g_f);                       /* g_f in memory — survives the V86 excursion */
            m = selfcheck(g_f);
            if (m == 0) g_ok[g_f]++;
            else {
                g_mask[g_f] |= m;
                g_dbg_frfl[g_f] = g_fr_flags; g_dbg_curfl[g_f] = g_cur_flags;
                g_dbg_freip[g_f] = g_fr_eip;
                g_dbg_frcs[g_f] = (unsigned)(g_fr_cs & 0xFFFFul);
                g_dbg_line[g_f] = g_isr_line; g_dbg_dlv[g_f] = g_delivered;
                g_dbg_vec[g_f]  = g_pmfvec;
            }
        }
    }
}

/* ---- table / stub builders (real mode) ---------------------------------- */
static void build_tables(void)
{
    int i;
    g_comseg  = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0          */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0          */
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00); /* 32-bit TSS           */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                /* SS0 (@ +8) */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)                                  /* fault capture (386 gates, DPL0) */
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
    for (i = 0; i < 3; i++)                                   /* lines 3/4/5 -> vec 0x53..0x55 */
        set_gate(&g_idt[(IRQ_BASE_VEC + 3 + i)*8], g_isr_off[i], SEL_CODE0, 0x8E);
    /* INT 0x45 V86 exit: gate DPL3 (0xEE) so a V86 (CPL3) INT n passes the DPL
     * check and reaches recover. */
    set_gate(&g_idt[0x45*8], g_recover, SEL_CODE0, 0xEE);
}

static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(void *)g_idtr_real);
}

/* Reprogram the master PIC's vector base via ICW1-4 (edge, cascade slave@IR2,
 * 8086 mode).  ICW1 clears the IMR, so the caller re-establishes it after. */
static void pic_master_base(unsigned char base)
{
    out_byte(PIC1_CMD, 0x11);   /* ICW1: edge, cascade, ICW4 needed */
    out_byte(PIC1_IMR, base);   /* ICW2: vector base                */
    out_byte(PIC1_IMR, 0x04);   /* ICW3: slave on IR2               */
    out_byte(PIC1_IMR, 0x01);   /* ICW4: 8086 mode                  */
}

void main(void)
{
    int i;
    unsigned cfg, P = 0, F = 0;
    unsigned char imr1_save, imr2_save;

    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    pic_master_base(IRQ_BASE_VEC);                            /* base 0x50 (off exceptions) */
    out_byte(PIC1_IMR, (unsigned char)~0x38u);               /* unmask master 3/4/5 only   */
    out_byte(PIC2_IMR, 0xFF);                                /* slave fully masked         */

    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count;

    build_tables();
    build_handlers();
    build_scenarios();
    build_idt();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(" v86-irq known-answer\n");

    ((void (*)(void))(void *)g_stub)();          /* enter PM, run the suite, return */

    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, 0xFF);                                /* mask before reprogramming  */
    pic_master_base(0x08);                                   /* restore BIOS base 0x08     */
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();

    for (i = 0; i < NFORMS; i++) {
        if (g_mask[i] == 0 && g_ok[i] == REP) {
            P++;
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" pass\n");
        } else {
            F++;
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" FAIL m=");
            e9hex(g_mask[i], 4); e9s(" ok="); e9hex(g_ok[i], 1);
            e9s(" line="); e9hex(g_dbg_line[i], 2);
            e9s(" dlv="); e9hex(g_dbg_dlv[i], 2);
            e9s(" frcs="); e9hex(g_dbg_frcs[i], 4);
            e9s(" freip="); e9hex(g_dbg_freip[i], 8);
            e9s(" win=["); e9hex(g_win_lo[i], 4); e9c('-'); e9hex(g_win_hi[i], 4); e9c(']');
            e9s(" frfl="); e9hex(g_dbg_frfl[i], 8);
            e9s(" curfl="); e9hex(g_dbg_curfl[i], 8);
            e9s(" fvec="); e9hex(g_dbg_vec[i], 4);
            e9c('\n');
        }
    }
    e9s("[testcpu] selfcheck P="); e9hex(P, 2); e9s(" F="); e9hex(F, 2); e9c('\n');
    e9s("[testcpu] end\n");
}
