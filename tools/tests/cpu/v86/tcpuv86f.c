/*
 * tools/tests/cpu/v86/tcpuv86f.c
 *
 * Virtual-8086 far-indirect CALL/JMP paging oracle — axis 3 (gated/far transfer,
 * DESIGN-TESTCPU-MODES §4) crossed with axis 1 paging, for the *operand fetch* of
 * CALLF/JMPF m16:16.  A V86 (CPL3) `CALLF ES:[disp16]` / `JMPF ES:[disp16]` reads
 * a 4-byte far pointer (offset:selector) from memory before transferring; when that
 * far-pointer OPERAND sits on a not-present page (Win386/EMM386 demand paging), the
 * CPU raises #PF(P=0,U=1) on the fetch and the V86 monitor pages it in.
 *
 * This is the jit coverage gap the far_target_lop #PF-delivery fix just closed:
 * the real/V86 far-CALL/JMP path used the present-only bare `xlate` (via lmem_ea)
 * and, when it refused a not-present operand page, bailed to the VM instead of
 * delivering the #PF itself (unlike the PM far-CALL path and do_lxs, which already
 * re-read #PF-aware via lin_read_split).  Under Win3.1's 386-enhanced-mode VMM a
 * hot KRNL386 callback dispatched through `2e ff 1e`/`36 ff 1e` hammered this,
 * producing an [jit-gap] storm at 73c:1448 / 73c:163c.  The fix makes
 * far_target_lop re-read the straddling/not-present far pointer with lin_read_split
 * (→ xlate_data → g_pgflt), and ih_callf/ih_jmpf deliver the pending #PF in-jit.
 * This oracle verifies that delivery is byte-identical to the HV/KVM golden.
 *
 * Technique: tcpuv86m's scaffold verbatim (CPL0 prologue → 9-dword IRETD frame with
 * EFLAGS.VM=1|IOPL=3 → V86 body; identity low-4MB USER paging + a swept test PTE;
 * per-vector ring-0 fault stub recording vec+err+CR2).  The ONLY change is the V86
 * body's access: instead of a MOV it emits `CALLF/JMPF ES:[0]`, the far pointer
 * living on the swept test page.  The test PTE's PRESENT bit is swept (US=1, RW=1,
 * so only the not-present leg faults — a *present* supervisor page would need the
 * US-enforcing xlate_data, which far_target_lop's fast path deliberately does NOT
 * use, and is a separate unfixed surface out of this gap's scope):
 *   - P=0 → the operand fetch #PFs (vec 14, err = U(4)|read, CR2 = test-page linear),
 *           captured by the ring-0 stub;
 *   - P=1 → the far pointer resolves to `cont` (an `int 0x45` in the same scenario)
 *           and the transfer completes → resolve exit (vec 0xFFFF).
 *
 * Fold = fault vector (0xFFFF=resolve / 14=#PF) + #PF error code + CR2.  A #PF here
 * is a SYNCHRONOUS fault the guest raises itself, so — like tcpuv86m and tcpuretv —
 * VMX/SVM vectors it through the guest IDT natively and the HV golden is valid
 * (unlike the async-IRQ V86 case, §6.1).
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
static unsigned char  g_testblock[8192];  /* over-alloc → 4 KB-aligned test page (far ptr) */
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_idx;
static unsigned char *g_pt;               /* aligned PT host pointer (per-case PTE) */
static unsigned char *g_testpg;           /* aligned test-page host pointer (far ptr) */
static unsigned char  g_pgon[48], g_pgoff[24];  /* enable(PG+WP+AM)/disable paging SMC */

/* ---- per-case inputs (seeded in C before each scenario) ----------------- */
static unsigned long  g_espA;             /* CPL0 scratch stack top (LINEAR) w/ jitter */
static unsigned long  g_espV;             /* V86 (E)SP: low16 = near SP in g_comseg     */
static unsigned long  g_seed_fld;         /* CPL0 prologue EFLAGS image                 */
static unsigned long  g_v86flags;         /* V86 EFLAGS (VM=1|IOPL=3)                    */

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
     * captures the error-code low word (P/RW/US) off the 32-bit stack top and CR2. */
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

/* ---- V86 far-indirect CALL/JMP scenarios -------------------------------- *
 * Two forms; each sweeps the test-page PRESENT bit (set_case).  op picks the far
 * transfer opcode; the far pointer lives at ES:[0] on the swept test page. */
typedef struct { const char *tag; unsigned char is_jmp; } form_t;
static const form_t g_forms[] = {
    { "callf_pf", 0 },   /* CALLF ES:[0] — far ptr on a swept (present/absent) page */
    { "jmpf_pf",  1 },   /* JMPF  ES:[0]                                            */
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

/* Per-scenario code buffer (see tcpuv86m: prologue + 9-dword frame + body ≈ 103 B). */
static unsigned char  g_scn[NFORMS][128];
static unsigned char  g_v86exit[4];        /* shared V86 resolve stub: int 0x45; hlt   */
static unsigned short g_exit_off;          /* V86 offset of g_v86exit (far-ptr target)  */
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v & 0xFF)); se((unsigned char)(v >> 8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v >> 8)); se((unsigned char)(v >> 16)); se((unsigned char)(v >> 24)); }

/* one V86 (16-bit address size, CPL3) far transfer through ES:[off16].  ES-override
 * (0x26) + FF /3 (CALLF) or /5 (JMPF), r/m 110 = disp16 — the exact `26 ff 1e/2e`
 * far-indirect shape (the CS-override `2e ff 1e` twin the gap fired on). */
static void emit_far_v86(unsigned char is_jmp, unsigned off16)
{
    se(0x26);                                 /* ES override                       */
    se(0xFF);
    se(is_jmp ? 0x2E : 0x1E);                 /* /5 JMPF m16:16 : /3 CALLF m16:16   */
    sw(off16);
}

static void build_scenarios(void)
{
    int f;
    /* shared V86 resolve stub — the far pointer's target on the present (resolve)
     * leg.  A CALLF/JMPF that resolves lands here (both forms use one target, so
     * the far pointer is written to the test page ONCE, paging off).  int 0x45
     * (gate DPL3) exits V86 → recover; hlt guards a stray fall-through. */
    g_v86exit[0] = 0xCD; g_v86exit[1] = 0x45; g_v86exit[2] = 0xF4;
    g_exit_off = (unsigned short)(unsigned)(void *)g_v86exit;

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
         * ESP,SS,ES,DS,FS,GS — push GS first (bottom), EIP last (top). */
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

        /* V86 body (CPL3): ES = test page; far CALL/JMP through ES:[0] (the far
         * pointer on the swept test page).  A not-present page #PFs on the operand
         * fetch (→ ring 0, stub records vec+err+CR2); a present page resolves the
         * pointer to `cont` and transfers there → INT 0x45 → recover. */
        se(0xB8); sw(g_seg_test);                     /* mov ax,seg_test           */
        se(0x8E); se(0xC0);                           /* mov es,ax                 */
        emit_far_v86(t->is_jmp, 0);                   /* CALLF/JMPF es:[0]         */
        se(0xF4);                                     /* hlt (resolve → g_v86exit; */
                                                      /*  #PF → ring0; never here) */
        (void)base;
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
 * pgon: load CR3 = PD phys, set CR0.PG|WP|AM.  pgoff: clear the three bits. */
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
    (void)t;
    g_seed_fld = 0x00000002UL;                                /* CPL0 prologue flags (bit 1)  */
    g_v86flags = 0x00023002UL;                                /* V86: VM=1|IOPL3|bit1         */
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_espV = (unsigned long)((unsigned)(void *)g_v86stk
             + sizeof(g_v86stk) - ((prng16() & 7u) << 2));     /* near SP in g_comseg, high=0 */
    w32(&g_tss[4], g_linbase + (unsigned long)(unsigned)(void *)g_stk0
                   + sizeof(g_stk0) - ((prng16() & 7u) << 2));  /* TSS.ESP0 */

    /* test-page PTE (its own identity frame): user + writable, A+D pre-set (0x60)
     * so a resolve leg owes no A/D writeback; only the PRESENT bit is swept —
     * P=0 → the far-pointer fetch #PFs (the gap fix path), P=1 → resolve. */
    {
        unsigned long f = (g_test_lin & ~0xFFFul) | 0x60ul | 0x06ul;  /* frame + A + D + RW + US */
        if (prng16() & 1u) f |= 0x01ul;                              /* PRESENT swept */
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

    /* build the page tables (PG still off): identity-map the low 4 MB as USER so
     * V86 code/stack/data pages are all reachable at CPL3; PD[0] = PT | US. */
    pt = (unsigned long *)(g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock));
    g_pt = (unsigned char *)pt;
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x67);
    {
        unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
        for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
        w32(&pd[0], g_pt_lin | 0x27);
    }
    /* aligned test-page host pointer (identity ⇒ guest linear g_test_lin); write the
     * far pointer at ES:[0] → the shared resolve stub ONCE while paging is still off
     * (the page is guaranteed present), so no per-form rewrite of a possibly
     * not-present page is needed.  Only read on the resolve (present) leg. */
    g_testpg = g_testblock + ((unsigned)(g_test_lin - g_linbase) - (unsigned)(void *)g_testblock);
    w16(&g_testpg[0], g_exit_off);
    w16(&g_testpg[2], g_comseg);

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
