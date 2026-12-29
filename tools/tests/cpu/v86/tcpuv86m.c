/*
 * tools/tests/cpu/v86/tcpuv86m.c
 *
 * Virtual-8086 memory-access paging oracle — the V86 arm of axis 1 (memory
 * operand access, DESIGN-TESTCPU-MODES §4).  V86 segmentation is real-mode style
 * (base = sel<<4, fixed 64K limit, NO descriptor limit/type/permission checks), so
 * the segment-limit #GP/#SS legs (tcpumemp ①-④) do NOT exist in V86.  The ONE
 * mode-dependent surface a V86 memory operand still crosses is PAGING — and, since
 * V86 runs at CPL 3, the *privilege-sensitive* paging faults: a user access to a
 * SUPERVISOR page (U/S=0) → #PF(US), a user WRITE to a read-only USER page →
 * #PF(RW,US) regardless of CR0.WP, and #AC (alignment check), which fires only at
 * CPL3 with CR0.AM=1 & EFLAGS.AC=1.
 *
 * These are EXACTLY the jit legs the axis-6 V86 CPL=3 fix (commit e734025) just
 * flipped: jit_load_cpu now derives c->cpl=3 in V86 (it was stale 0), so
 * xlate_data's `uacc=(cpl==3)` (mmu.c:414) and ac_check's `cpl==3` gate
 * (handlers.c:110) now engage on the V86 memory path.  Before the fix a V86 access
 * to a supervisor page WRONGLY resolved (uacc=0 → supervisor, all-access) and #AC
 * never fired.  This oracle both fills the axis-1 V86 coverage gap AND verifies
 * that fix end-to-end — it is the "V86 실기 재검증" that project note flagged.
 *
 * Technique: tcpuv86p's V86 entry (CPL0 prologue → 9-dword IRETD frame with
 * EFLAGS.VM=1|IOPL=3 → V86 body) grafted onto tcpumemu's paging (identity low-4MB
 * USER + a swept test PTE, PG|WP|AM) and fault capture (per-vector ring-0 stub;
 * vec 14 records err+CR2).  The V86 body loads a fresh V86 segment (ES = test
 * page >> 4) and touches the test page via an ES-override 16-bit access; a fault
 * switches to ring 0 through TSS SS0:ESP0 (V86 always vectors to the CPL0 monitor,
 * pushing the 9-dword frame + error code), the stub records vec+err+CR2 and jmps
 * recover; a resolve exits V86 via INT 0x45 (gate DPL3) → recover.
 *
 * Fold = fault vector (0xFFFF=resolve / 14=#PF / 17=#AC) + #PF error code + CR2 —
 * golden(HV/KVM) and pure-jit must agree byte-for-byte on the V86 CPL3 fault
 * DECISION, its error code (US bit!) and CR2.  Unlike the async-IRQ V86 case
 * (§6.1: KVM #GPs on V86 async injection, no golden), a #PF/#AC here is a
 * SYNCHRONOUS fault the guest raises itself — VMX/SVM vectors it through the guest
 * IDT natively, so the HV golden is valid (as tcpuv86p's non-VME V86 golden is).
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* LTR ax — load the task register (PM, CPL0).  0F 00 /3. */
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

/* ---- descriptor tables / TSS -------------------------------------------- */
#define SEL_CODE0  0x08    /* code16 CPL0                                        */
#define SEL_DATA0  0x10    /* data16 CPL0 — C stack / DS / record space          */
#define SEL_STK32  0x18    /* data32 FLAT base-0 4GB B=1 DPL0 — CPL0/ring0 stack  */
#define SEL_TSS    0x30    /* GDT[6] — 32-bit TSS (type 9)                        */
#define NIDT       0x48    /* vectors 0..0x47 */

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];     /* lidt back to the real-mode IVT */
static unsigned char  g_tss[104];         /* 32-bit TSS: ESP0 @ +4, SS0 @ +8 */
static unsigned long  g_linbase;          /* COMseg<<4 */
static unsigned short g_comseg;           /* real-mode segment (= V86 CS/DS/SS/…) */
static unsigned short g_seg_test;         /* V86 segment for the test page (= test_lin>>4) */

/* ---- scenario stacks (static => sweep-compared dirt) -------------------- */
static unsigned char  g_stkA[256];        /* CPL0 scenario scratch stack (flat SS:ESP) */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0             */
static unsigned char  g_v86stk[256];      /* V86 stack (SS=g_comseg, near SP)          */

/* ---- paging (identity low-4MB USER + a swept test page) ----------------- */
static unsigned char  g_pdblock[8192];    /* over-alloc → 4 KB-aligned PD window */
static unsigned char  g_ptblock[8192];    /* over-alloc → 4 KB-aligned PT window */
static unsigned char  g_testblock[8192];  /* over-alloc → 4 KB-aligned test page */
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_idx;
static unsigned char *g_pt;               /* aligned PT host pointer (per-case PTE) */
static unsigned char  g_pgon[48], g_pgoff[24];  /* enable(PG+WP+AM)/disable paging SMC */

/* ---- per-case inputs (seeded in C before each scenario) ----------------- */
static unsigned long  g_espA;             /* CPL0 scratch stack top (LINEAR) w/ jitter */
static unsigned long  g_espV;             /* V86 (E)SP: low16 = near SP in g_comseg     */
static unsigned long  g_seed_fld;         /* CPL0 prologue EFLAGS image                 */
static unsigned long  g_v86flags;         /* V86 EFLAGS (VM=1|IOPL=3|maybe AC)          */

/* ---- recordings ---------------------------------------------------------- */
static unsigned short g_saved_sp;         /* C-stack SP (restored in recover)  */
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = resolve)    */
static unsigned short g_pmferr;           /* #PF error code (P/RW/US low word)  */
static unsigned long  g_pmfcr2;           /* faulting linear address (CR2)      */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;         /* run mode + per-form count */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }
static void w32(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);        d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);         d[3] = (unsigned char)((base >> 8) & 0xFF);
    d[4] = (unsigned char)((base >> 16) & 0xFF); d[5] = access;
    d[6] = (unsigned char)((flags & 0xF0) | ((limit >> 16) & 0x0F));
    d[7] = (unsigned char)((base >> 24) & 0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{
    g[0] = (unsigned char)(off & 0xFF);  g[1] = (unsigned char)(off >> 8);
    g[2] = (unsigned char)(sel & 0xFF);  g[3] = (unsigned char)(sel >> 8);
    g[4] = 0; g[5] = type; g[6] = 0; g[7] = 0;
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{
    p[0] = (unsigned char)(limit & 0xFF);           p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);         p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}

/* ---- handlers + recover stub (SMC, runs in PM16 on a 32-bit ring-0 stack) - */
static unsigned char  g_hbuf[1024];
static int            g_hn;
static unsigned short g_recover;                 /* near offset (tiny model)  */
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v & 0xFF)); hb((unsigned char)(v >> 8)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* recover: universal re-convergence point.  Reached by the V86 resolve exit
     * (INT 0x45 → SS0:ESP0) and by every fault stub (jmp).  Reload the data segs
     * (a V86/ring-0 delivery leaves DS = the V86 seg or NULL), restore the C data16
     * stack (SS:SP), pop callee-saved, ret to C.  sweep END marker at entry closes
     * the marker-bounded region for whichever path the scenario took. */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }             /* out 0xE9,al  END marker   */
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0          */
    hb(0x8E); hb(0xD8);                              /* mov ds,ax                 */
    hb(0x8E); hb(0xC0);                              /* mov es,ax                 */
    hb(0x8E); hb(0xE0);                              /* mov fs,ax                 */
    hb(0x8E); hb(0xE8);                              /* mov gs,ax  (no PM sel leaks) */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax (data16; shadow) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                    /* pop di; pop si; pop bp    */
    hb(0xFC); hb(0xC3);                              /* cld; ret                  */

    /* per-vector fault stubs: reload DS, record the vector (+ err/CR2 for #PF),
     * jmp recover (frame abandoned — the CPU already switched to SS0:ESP0 on the
     * V86→ring0 gate).  A generic "record vec + jmp recover" is errcode-agnostic
     * (it never pops the frame), safe for every vector; vec 14 (#PF) alone also
     * captures the error-code low word (P/RW/US) off the 32-bit stack top and CR2.
     * #AC (vec 17) pushes error code 0, which g_pmferr already holds from set_case. */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0);                     /* mov ax,SEL_DATA0          */
        hb(0x8E); hb(0xD8);                          /* mov ds,ax                 */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);  /* mov word[g_pmfvec],v */
        if (v == 14) {                               /* #PF: capture err (low word) + CR2 */
            hb(0x67); hb(0x8B); hb(0x04); hb(0x24);  /* mov ax,[esp] (addr32 → 32-bit stack top = errcode) */
            hb(0xA3); hw((unsigned)(void *)&g_pmferr); /* mov [g_pmferr],ax        */
            hb(0x0F); hb(0x20); hb(0xD0);            /* mov eax,cr2               */
            hb(0x66); hb(0xA3); hw((unsigned)(void *)&g_pmfcr2);  /* mov [g_pmfcr2],eax */
        }
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                 /* jmp near recover          */
    }
}

/* ---- V86 memory-access scenarios ---------------------------------------- *
 * kind 'P' supervisor-page #PF : test PTE RW=1, US swept (0→#PF US=1, 1→resolve)
 * kind 'W' user-RO-write   #PF : test PTE US=1, RW swept (0→write #PF, 1→resolve)
 * kind 'A' alignment check #AC : test PTE present user RW; EFLAGS.AC swept, the
 *                                access is MISALIGNED (offset+1) → #AC(17) iff AC=1
 * op: 0 read8 / 1 write8 / 2 read16 / 3 write16 / 4 read32 / 5 write32          */
typedef struct { const char *tag; unsigned char kind, op, misalign; } form_t;
static const form_t g_forms[] = {
    { "us_rb",  'P', 0, 0 },   /* read8  through a (swept-supervisor) page */
    { "us_wb",  'P', 1, 0 },   /* write8                                   */
    { "us_rw",  'P', 2, 0 },   /* read16                                   */
    { "us_wd",  'P', 5, 0 },   /* write32                                  */
    { "uro_wb", 'W', 1, 0 },   /* write8  to a (swept-RO) user page         */
    { "uro_ww", 'W', 3, 0 },   /* write16                                  */
    { "ac_rw",  'A', 2, 1 },   /* misaligned read16  → #AC iff AC=1        */
    { "ac_rd",  'A', 4, 1 },   /* misaligned read32                        */
    { "ac_wd",  'A', 5, 1 },   /* misaligned write32                       */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

/* Per-scenario code buffer.  A V86-entry scenario = prologue (~34 B) + 9-dword
 * V86 IRETD frame (~54 B) + V86 body (~15 B) ≈ 103 B, OVER the 96 B tcpupriv/
 * tcpumemu used for their shorter scenarios — 128 gives headroom (the sweep
 * START marker adds 2 B, which is what pushed the overflow past 96 and clobbered
 * the next scenario's prologue into this one's tail, wandering only in sweep). */
static unsigned char g_scn[NFORMS][128];
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v >> 8)); se((unsigned char)(v >> 16)); se((unsigned char)(v >> 24)); }

/* one V86 (16-bit address size, CPL3) memory access at ES:off16 — ES is loaded
 * to g_seg_test (= test_lin>>4), off16 = misalign, so the linear address is
 * g_test_lin + misalign.  ES-override (0x26) + accumulator moffs keeps it tiny. */
static void emit_access_v86(unsigned char op, unsigned off16)
{
    switch (op) {
        case 0: se(0x26); se(0xA0); sw(off16); break;              /* mov al,es:[off16]  */
        case 1: se(0x26); se(0xA2); sw(off16); break;              /* mov es:[off16],al  */
        case 2: se(0x26); se(0xA1); sw(off16); break;              /* mov ax,es:[off16]  */
        case 3: se(0x26); se(0xA3); sw(off16); break;              /* mov es:[off16],ax  */
        case 4: se(0x26); se(0x66); se(0xA1); sw(off16); break;    /* mov eax,es:[off16] */
        case 5: se(0x26); se(0x66); se(0xA3); sw(off16); break;    /* mov es:[off16],eax */
    }
}

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        const form_t *t = &g_forms[f];
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch;
        g_sb = g_scn[f]; g_sn = 0;

        /* prologue (CPL0): save C stack, switch to the flat 32-bit CPL0 stack, seed
         * CPL0 EFLAGS, flush the TLB (the V86 body cannot invlpg — the per-case PTE
         * rewrite must take effect), then IRETD into V86 (VM=1 needs source CPL=0). */
        se(0x55); se(0x56); se(0x57);                 /* push bp; push si; push di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
        se(0xB8); sw(SEL_STK32);                      /* mov ax,SEL_STK32          */
        se(0x8E); se(0xD0);                           /* mov ss,ax (flat B=1)      */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);    /* mov esp,[g_espA] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);/* push dword [eflags] */
        se(0x66); se(0x9D);                           /* popfd                     */
        se(0x0F); se(0x20); se(0xD8);                 /* mov eax,cr3               */
        se(0x0F); se(0x22); se(0xD8);                 /* mov cr3,eax  (TLB flush)  */
        if (g_sweep) { se(0xE6); se(0xE9); }          /* START marker              */

        /* 9-dword V86 IRETD frame → V86 (VM=1|IOPL3).  Pop order: EIP,CS,EFLAGS,
         * ESP,SS,ES,DS,FS,GS — push GS first (bottom), EIP last (top).  All V86
         * segs = g_comseg (real-mode base = seg<<4). */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword GS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword FS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword DS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword ES */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword SS */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_espV);    /* push dword [V86 ESP] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86flags);/* push dword [V86 EFLAGS] */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword CS */
        se(0x66); se(0x68); patch = g_sn; sd(0);           /* push dword EIP (backpatch) */
        se(0x66); se(0xCF);                                /* iretd → V86 */
        w32(&g_scn[f][patch], (unsigned long)(base + g_sn)); /* EIP → V86 body */

        /* V86 body (CPL3): load a fresh V86 segment for the test page (ES base =
         * seg_test<<4 = test page), do the access; a fault vectors to ring 0 and
         * never returns here, a resolve exits via INT 0x45 → recover. */
        se(0xB8); sw(g_seg_test);                     /* mov ax,seg_test           */
        se(0x8E); se(0xC0);                           /* mov es,ax                 */
        emit_access_v86(t->op, t->misalign);
        se(0xCD); se(0x45);                           /* int 0x45 → recover (exit) */
        se(0xF4);                                     /* hlt (never reached)       */
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real -------------- */
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli                            */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]      patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]      patch @9    */
    0x0F, 0x20, 0xC0,                   /* 11: mov eax,cr0                    */
    0x0C, 0x01,                         /* 14: or al,1                        */
    0x0F, 0x22, 0xC0,                   /* 16: mov cr0,eax                    */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20     */
    /* pm_entry @24: */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10  (data16 sel)      */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax                */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34   */
    0xFF, 0xD0,                         /* 36: call ax                        */
    0x0F, 0x20, 0xC0,                   /* 38: mov eax,cr0                    */
    0x24, 0xFE,                         /* 41: and al,0xFE                    */
    0x0F, 0x22, 0xC0,                   /* 43: mov cr0,eax                    */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49    */
    /* real_entry @51: */
    0x8C, 0xC8,                         /* 51: mov ax,cs                      */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 53: mov ds/es/ss,ax                */
    0x0F, 0x01, 0x1E, 0x88, 0x88,       /* 59: lidt [g_idtr_real] patch @62   */
    0xFB,                               /* 64: sti                            */
    0xC3,                               /* 65: ret                            */
};
static unsigned char g_stub[96];

/* ---- paging enable/disable SMC (CPL0, in PM16) --------------------------- *
 * pgon: load CR3 = PD phys, set CR0.PG|WP|AM (AM = 0x40000: alignment-check
 * enable, required for #AC to fire at CPL3).  pgoff: clear the three bits. */
static void build_pg(void)
{
    int n = 0;
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], g_pd_lin); n+=4;   /* mov eax,pd_phys */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;                  /* mov cr3,eax     */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;                  /* mov eax,cr0     */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80050000UL); n+=4; /* or eax,PG|WP|AM */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;                  /* mov cr0,eax     */
    g_pgon[n++]=0xC3;                                                      /* ret             */
    n = 0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;               /* mov eax,cr0     */
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFAFFFFUL); n+=4; /* and eax,~(PG|WP|AM) */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0;               /* mov cr0,eax     */
    g_pgoff[n++]=0xC3;                                                     /* ret             */
}

/* ---- per-case seeding / checksum fold (run in PM16) ---------------------- */
#define NPRNG 600

static void set_case(const form_t *t)
{
    unsigned long vf = 0x00023002UL;                          /* V86: VM=1|IOPL3|bit1 */
    if (t->kind == 'A' && (prng16() & 1u)) vf |= (1UL << 18); /* EFLAGS.AC (swept) in V86 image */
    g_seed_fld = 0x00000002UL;                                /* CPL0 prologue flags (bit 1)  */
    g_v86flags = vf;
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_espV = (unsigned long)((unsigned)(void *)g_v86stk
             + sizeof(g_v86stk) - ((prng16() & 7u) << 2));     /* near SP in g_comseg, high=0 */
    w32(&g_tss[4], g_linbase + (unsigned long)(unsigned)(void *)g_stk0
                   + sizeof(g_stk0) - ((prng16() & 7u) << 2));  /* TSS.ESP0 */

    /* test-page PTE (its own identity frame; only U/S·R/W vary).  A+D pre-set
     * (0x60) so a resolve leg owes no A/D writeback (no sweep dirt). */
    {
        unsigned long f = (g_test_lin & ~0xFFFul) | 0x60ul;   /* frame + A + D    */
        if (t->kind == 'P')      f |= 0x03ul | ((prng16() & 1u) ? 0x04ul : 0ul);  /* RW; US swept */
        else if (t->kind == 'W') f |= 0x05ul | ((prng16() & 1u) ? 0x02ul : 0ul);  /* US; RW swept */
        else                     f |= 0x07ul;                                     /* present user RW */
        w32(&g_pt[(unsigned)g_test_idx * 4], f);
    }
    g_pmfvec = 0xFFFF; g_pmferr = 0; g_pmfcr2 = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, g_pmfcr2);
    return h;
}

static void run_one(int f) { ((void (*)(void))(void *)g_scn[f])(); }

void run_suite(void)
{
    int f, i;
    unsigned long *pt;
    g_rng = 0x12345678UL;

    /* build the page tables (PG still off): identity-map the low 4 MB as USER
     * (0x67 = present, RW, U/S=1, A, D) so V86 code/stack/data pages are all
     * reachable at CPL3; PD[0] = PT | present,RW,US,A (0x27) — the PDE U/S must be
     * 1 or the effective U/S ANDs to supervisor and every CPL3 access would #PF. */
    pt = (unsigned long *)(g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock));
    g_pt = (unsigned char *)pt;
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x67);
    {
        unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
        for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
        w32(&pd[0], g_pt_lin | 0x27);
    }

    load_tr(SEL_TSS);                           /* ring-change deliveries need TR */
    ((void (*)(void))(void *)g_pgon)();          /* enable paging + WP + AM       */
    for (f = 0; f < NFORMS; f++) {
        if (g_sweep) {
            unsigned n = g_count ? g_count : 8, k;
            for (k = 0; k < n; k++) { set_case(&g_forms[f]); run_one(f); }
        } else {
            unsigned long h = 0x811c9dc5UL;
            unsigned n = g_count ? g_count : NPRNG, k;
            for (k = 0; k < n; k++) { set_case(&g_forms[f]); run_one(f); h = fold_case(h); }
            g_results[f] = h;
        }
    }
    ((void (*)(void))(void *)g_pgoff)();          /* disable paging (back to flat PM16) */
}

/* ---- table / stub builders (real mode) ----------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_comseg  = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1 * 8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0          */
    set_desc(&g_gdt[2 * 8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0          */
    set_desc(&g_gdt[3 * 8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[6 * 8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS (type 9)  */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                  /* SS0 (32-bit TSS @ +8) */
    /* ESP0 (+4) per-case seeded in set_case() */

    /* 4 KB-aligned linear addrs for PD / PT / test page (identity => phys) */
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test_idx = (unsigned short)(g_test_lin >> 12);
    g_seg_test = (unsigned short)(g_test_lin >> 4);            /* V86 seg for the test page */
    build_pg();

    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)                                    /* fault capture (386 gates, DPL0) */
        set_gate(&g_idt[i * 8], g_fault_off[i], SEL_CODE0, 0x8E);
    /* INT 0x45 no-fault exit: gate DPL3 (0xEE) so a V86 (CPL3) INT n passes the
     * gate DPL>=CPL check and reaches recover (the resolve path). */
    set_gate(&g_idt[0x45 * 8], g_recover, SEL_CODE0, 0xEE);
}

static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);                    /* far jmp -> pm_entry     */
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);                    /* far jmp -> real_entry   */
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(void *)g_idtr_real);
}

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

void main(void)
{
    int i;
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);   /* hold any latched IRQ */
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);       /* entry BREAK                 */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze guest time           */

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_scenarios();
    build_idt();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? 8u : (unsigned)NPRNG), 4);
    e9s(" segtest="); e9hex(g_seg_test, 4); e9c('\n');

    ((void (*)(void))(void *)g_stub)();         /* real -> PM16 -> suite -> real */

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);   /* restore PIC for DOS */
    irq_on();
}
