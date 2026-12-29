/*
 * tools/tests/cpu/pm/tcpusegs.c
 *
 * SS-register load FAULTS — axis 2 of the mode-dependency catalog (DESIGN-
 * TESTCPU-MODES §4), the stack-segment arm.  Loading SS in PM is stricter than a
 * plain data segment and classifies its fault in Bochs load_seg_reg(SS) order
 * (segment_ctrl_pro.cc):
 *   1. null selector                                   → #GP(0)
 *   2. selector.RPL != CPL                             → #GP(sel)
 *   3. descriptor fetch (LDTR unusable / beyond limit) → #GP(sel)
 *   4. not a WRITABLE DATA segment (S=0 / code / RO)   → #GP(sel)
 *   5. descriptor.DPL != CPL                           → #GP(sel)
 *   6. not present (P=0, after the above)              → #SS(sel)   ← #SS, not #NP!
 * The #SS-on-absent rule and the DPL==CPL (exact) privilege distinguish SS from
 * the DS/ES/FS/GS walk (tcpupmf / tcpusegu), so this is a separate oracle.
 *
 * Built on tcpupmf's real->PM16->real CPL0 scaffold (256 access-byte descriptors
 * x RPL, PM IDT SMC fault-capture handlers).  The test template loads SS from the
 * swept selector and IMMEDIATELY restores a known-good SS (SEL_DATA0) — a faulting
 * load never commits (SS stays good, the #GP/#SS is delivered on the still-valid
 * stack), and a legal load is undone before any stack access, so the excursion is
 * never corrupted.  fold = fault vec + err.  golden (HV/KVM) and jit must agree
 * byte-for-byte; a wrong SS fault decision (esp. #SS vs #NP on an absent stack
 * segment) shows up as a diverging cksum / sweep mismatch.
 *
 * This oracle drives the jit fix: load_seg_protected_ex's SS arm previously
 * deferred EVERY faulting SS load to the VM (PMSEG_FALLBACK) — an uncovered-op
 * freeze under the oracle campaign.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables (as tcpupmf) ------------------------------------ */
#define NTEST_DESC  256
#define TBASE       8
#define GDT_ENTS    (TBASE + NTEST_DESC)
#define LDT_GDT_IDX 3
#define LDT_SEL     (LDT_GDT_IDX << 3)
#define SEL_DATA0   0x10
static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_ldt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

static unsigned short g_sel;               /* selector loaded into SS this case  */
static unsigned short g_pmfvec;            /* fault vector (0xFFFF = none)        */
static unsigned short g_pmferr;            /* fault error code                    */
static unsigned short g_pmresume;          /* epilogue offset (fault resume IP)   */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;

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

/* ---- PM IDT fault-capture handlers (SMC, as tcpupmf) ------------------- */
static unsigned char  g_pmhandler[1280];
static unsigned short g_gate_off[32];

static int has_errcode(int v)
{
    return (v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17);
}

static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)g_pmhandler;
    for (v = 0; v < 32; v++) {
        g_gate_off[v] = (unsigned short)(base + n);
        if (g_sweep) { g_pmhandler[n++] = 0xE6; g_pmhandler[n++] = 0xE9; }   /* END marker at delivery */
        g_pmhandler[n++] = 0x55; g_pmhandler[n++] = 0x50;             /* push bp; push ax  */
        g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0xE5;             /* mov bp,sp         */
        g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;             /* mov word [pmfvec],v */
        w16(&g_pmhandler[n], (unsigned)(void *)&g_pmfvec); n += 2;
        w16(&g_pmhandler[n], (unsigned)v); n += 2;
        if (has_errcode(v)) {
            g_pmhandler[n++] = 0x8B; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;  /* mov ax,[bp+4] (err) */
            g_pmhandler[n++] = 0xA3; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x06;  /* mov [bp+6],ax (IP) */
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D;                          /* pop ax; pop bp */
            g_pmhandler[n++] = 0x83; g_pmhandler[n++] = 0xC4; g_pmhandler[n++] = 0x02;  /* add sp,2 (errcode) */
            g_pmhandler[n++] = 0xCF;                                                  /* iret */
        } else {
            g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;                          /* mov word [pmferr],0 */
            w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2; w16(&g_pmhandler[n], 0u); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;  /* mov [bp+4],ax (IP) */
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D; g_pmhandler[n++] = 0xCF;  /* pop ax; pop bp; iret */
        }
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real (tcpupmf) --- */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,
    0x0F, 0x01, 0x16, 0x11, 0x11,
    0x0F, 0x01, 0x1E, 0x22, 0x22,
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,
    0xEA, 0x33, 0x33, 0x08, 0x00,
    0xB8, 0x10, 0x00,
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,
    0xB8, 0x55, 0x55,
    0xFF, 0xD0,
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,
    0xEA, 0x66, 0x66, 0x77, 0x77,
    0x8C, 0xC8,
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

/* ---- SS-load test executor (PM16, CPL0) -------------------------------- */
/* codebuf: mov ax,[g_sel]; mov cx,SEL_DATA0; [START]; mov ss,ax; mov ss,cx; [END]; ret
 * A faulting `mov ss,ax` delivers on the still-good stack and resumes at the ret
 * (g_pmresume); a legal load is undone by the following `mov ss,cx` before the
 * ret's stack access.  No push/pop between the two loads (int_shadow blocks IRQs). */
static unsigned char g_codebuf[64];

static void run_one(void)
{
    int n = 0;
    g_codebuf[n++] = 0xA1; w16(&g_codebuf[n], (unsigned)(void *)&g_sel); n += 2;  /* mov ax,[g_sel] */
    g_codebuf[n++] = 0xB9; w16(&g_codebuf[n], SEL_DATA0); n += 2;                 /* mov cx,SEL_DATA0 */
    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }                /* START marker */
    g_codebuf[n++] = 0x8E; g_codebuf[n++] = 0xD0;                                 /* mov ss,ax (TEST) */
    g_codebuf[n++] = 0x8E; g_codebuf[n++] = 0xD1;                                 /* mov ss,cx (restore) */
    g_codebuf[n++] = 0x90; g_codebuf[n++] = 0x90;                                 /* drain the MOV-SS interrupt
                                                                                   * shadow before the marker: a
                                                                                   * legal SS load arms a 1-insn
                                                                                   * shadow whose jit-vs-HV
                                                                                   * representation diverges only
                                                                                   * mid-shadow (int_shadow at an
                                                                                   * I/O VMEXIT), so snapshot the
                                                                                   * stable post-shadow state. */
    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }                /* END marker (legal path) */
    g_pmresume = (unsigned short)((unsigned)(void *)g_codebuf + n);               /* fault resume = ret */
    g_codebuf[n++] = 0xC3;                                                        /* ret */
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

#define NPRNG 2000

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    return h;
}

static void set_sel(unsigned short s) { g_sel = s; }

static unsigned long compute_cksum(void)
{
    unsigned long h = 0x811c9dc5UL;
    int k, rpl, i;
    for (k = 0; k < NTEST_DESC; k++)
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one(); h = fold_out(h);
        }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0004 };
        for (i = 0; i < 6; i++) { set_sel(sp[i]); run_one(); h = fold_out(h); }
    }
    for (i = 0; i < NPRNG; i++) {
        set_sel((unsigned short)rand_operand());
        run_one(); h = fold_out(h);
    }
    return h;
}

static void compute_sweep(void)
{
    int k, rpl, i;
    unsigned n = g_count ? g_count : 8;
    for (k = 0; k < NTEST_DESC; k += 16)
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one();
        }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0004 };
        for (i = 0; i < 6; i++) { set_sel(sp[i]); run_one(); }
    }
    for (i = 0; i < (int)n; i++) { set_sel((unsigned short)rand_operand()); run_one(); }
}

/* LLDT LDT_SEL (as tcpupmf) — deterministic TI=1 queries. */
static const unsigned char g_lldt_tmpl[] = {
    0xB8, (unsigned char)(LDT_SEL & 0xFF), (unsigned char)(LDT_SEL >> 8),
    0x0F, 0x00, 0xD0,
    0xC3,
};
static unsigned char g_lldt_buf[16];
static void load_ldt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_lldt_tmpl); i++) g_lldt_buf[i] = g_lldt_tmpl[i];
    ((void (*)(void))(void *)g_lldt_buf)();
}

void run_suite(void)
{
    load_ldt();
    g_rng = 0x12345678UL;
    if (g_sweep) compute_sweep();
    else         g_results[0] = compute_cksum();
}

/* ---- table / stub builders (real mode, as tcpupmf) --------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 (good SS) */
    for (i = 0; i < NTEST_DESC; i++)
        set_desc(&g_gdt[(TBASE + i) * 8], 0ul,
                 (unsigned long)(0x1000u + i * 0x111u),
                 (unsigned char)i, (unsigned char)((i << 4) & 0xF0));
    set_desc(&g_gdt[LDT_GDT_IDX * 8], g_linbase + (unsigned)(void *)g_ldt,
             (unsigned long)(sizeof(g_ldt) - 1), 0x82, 0x00);
    for (i = 0; i < (int)sizeof(g_ldt); i++) g_ldt[i] = g_gdt[i];
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

extern void run_suite(void);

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
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_gate_off[i], 0x08, 0x86);
}

void main(void)
{
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_stub();

    e9s("[testcpu] begin n=01");
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        e9s("[testcpu] ss cksum="); e9hex(g_results[0], 8); e9c('\n');
    }
    e9s("[testcpu] end\n");
}
