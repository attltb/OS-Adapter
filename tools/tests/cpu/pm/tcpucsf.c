/*
 * tools/tests/cpu/pm/tcpucsf.c
 *
 * CODE-segment load via a direct far JMP — the pm_check_cs primitive of axis 3
 * (DESIGN-TESTCPU-MODES §5), laid down BEFORE the axis-3b IRET/RETF return work
 * as its shared linchpin.  Every far CALL/JMP/RET in PM classifies its target CS
 * through the SAME jit routine, run.c pm_check_cs (= Bochs check_cs):
 *   1. null selector                                → #GP(0)
 *   2. TI=1 & LDTR unusable / index beyond table    → #GP(sel)
 *   3. S=0 gate/TSS type (1/4/5/9/C)                → transfer mechanics → VM (FALLBACK)
 *      S=0 dead type                                → #GP(sel)
 *   4. data segment (exec bit 0x08 = 0) as CS       → #GP(sel)
 *   5. conforming (0x04):     DPL >  check_cpl      → #GP(sel)
 *      non-conforming:        DPL != check_cpl      → #GP(sel)
 *                             RPL >  check_cpl      → #GP(sel)
 *   6. not present (P=0, after the above)           → #NP(sel)
 *      else                                         → load CS (A-bit touch)
 * ih_jmpf / ih_callf both call pm_check_cs(sel, check_rpl=RPL, check_cpl=CPL);
 * ih_retf calls it (check_rpl=0, check_cpl=return-RPL) for the return CS.  The
 * data/stack-segment walk (tcpupmf / tcpusegu / tcpusegs) never exercises this
 * routine — the conforming/non-conforming/RPL branches are code-segment only.
 * No existing oracle drove pm_check_cs, so 3b's return CS load rode an unverified
 * primitive; this closes that.
 *
 * JMP far is the pure isolation: it loads CS with NO stack frame, NO CPL change
 * (non-conforming needs DPL==CPL, conforming keeps CPL) — the same pm_check_cs
 * decision as CALL/RET without the push/pop noise.  Built on tcpusegs's real->
 * PM16->real CPL0 scaffold.
 *
 * SCOPE: GDT selectors only (TI=0).  The PM-entry stub does not LLDT, and the
 * jit inherits a NON-deterministic usable LDTR from the mode switch, so a TI=1
 * selector reads arbitrary memory as a descriptor — its result (and any gate/TSS
 * FALLBACK freeze) depends on live memory, not on pm_check_cs's logic.  The
 * table-base selection (GDT vs LDT) is a one-line branch; the CS *classification*
 * (conforming/non-conforming/DPL/RPL/present/S/type) is table-independent and
 * fully covered via the GDT, so random + special selectors are masked to TI=0.
 *
 * At CPL0 (check_cpl=0) the swept DPL/RPL exercise
 * both directions of every comparison (DPL=0 passes / DPL>0 faults; RPL=0 passes
 * / RPL>0 faults), so the branch logic is fully covered; the CPL3 instantiation
 * is the same code with the operand = 3.
 *
 * Per case: rewrite nothing (256 pre-built code descriptors, one per access byte)
 * and run one `JMP FAR sel:land`.  A LEGAL load transfers to the landing pad
 * (CS = the test selector), records read_cs() into g_landed_cs, and far-jumps
 * back to SEL_CODE0; a FAULT is captured by the PM IDT vec-13/11 handler.  Gate/
 * TSS access types (which pm_check_cs FALLBACKs to the VM — out of the in-jit
 * oracle scope, §3) are SKIPPED, identically on both legs (data-driven), so they
 * never freeze the pure-jit leg.  fold = fault vec + err + landed CS selector
 * (the last anchors a wrong-SUCCESS bug: a mis-loaded CS shows a diverging
 * selector even when no fault differs).  golden (HV/KVM) and jit must agree
 * byte-for-byte.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables (as tcpusegs) ----------------------------------- */
#define NTEST_DESC  256
#define TBASE       8
#define GDT_ENTS    (TBASE + NTEST_DESC)
#define SEL_CODE0   0x08
#define SEL_DATA0   0x10
static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

static unsigned short g_sel;               /* selector jumped to this case       */
static unsigned short g_pmfvec;            /* fault vector (0xFFFF = none)        */
static unsigned short g_pmferr;            /* fault error code                    */
static unsigned short g_pmresume;          /* fault resume IP (past the END marker) */
static unsigned short g_landed_cs;         /* CS observed on a legal load (0 = faulted) */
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

/* pm_check_cs FALLBACKs (defers to the VM) a far JMP whose target is a call
 * gate / task gate / TSS (S=0, type 1/4/5/9/C) — the transfer-mechanics path,
 * out of the in-jit oracle scope (§3).  A pure-jit leg would FREEZE on it,
 * so such access bytes / selectors are skipped, identically on both legs. */
static int is_fb_access(unsigned char a)
{
    unsigned char t;
    if (a & 0x10u) return 0;                 /* S=1 → data/code, never a transfer target */
    t = a & 0x0Fu;
    return (t==0x1u || t==0x4u || t==0x5u || t==0x9u || t==0xCu);
}
/* True if loading `sel` (always TI=0 here — callers mask the TI bit) would
 * FALLBACK: only when it resolves to a test-slot descriptor whose access is a
 * gate/TSS type.  Indices < TBASE (null/code/data/zero → #GP or legal) and
 * indices beyond the GDT limit (→ #GP) are all in-jit, never fallback. */
static int sel_is_fb(unsigned short sel)
{
    unsigned idx;
    if (sel & 4u) return 1;                  /* TI=1 must never appear (masked) — skip defensively */
    idx = (sel & 0xFFF8u) >> 3;
    if (idx < TBASE || idx >= TBASE + NTEST_DESC) return 0;
    return is_fb_access((unsigned char)(idx - TBASE));
}

/* ---- PM IDT fault-capture handlers (SMC, as tcpusegs) ------------------ */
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

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real (tcpusegs) -- */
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

/* ---- far-JMP test executor (PM16, CPL0) -------------------------------- *
 * codebuf: [START] jmp far <cbbase+land>:g_sel; [END] resume: ret;
 *          land: mov ax,cs; mov [g_landed_cs],ax; jmp far <cbbase+end>:SEL_CODE0
 * All test / code segments share base = linbase, so the landing offset
 * (cbbase+land) resolves to `land` regardless of which selector loaded.  A LEGAL
 * jump lands, records CS, and returns through the codebuf END marker; a FAULT is
 * delivered on the still-valid stack (no CPL change) and the handler's END marker
 * fires instead, resuming at g_pmresume (past the codebuf END, at `ret`). */
static unsigned char g_codebuf[64];

static void run_one(void)
{
    unsigned cbbase = (unsigned)(void *)g_codebuf;
    int n = 0, jmp_off_pos, off_end, off_ret, off_land;

    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }       /* START marker */
    g_codebuf[n++] = 0xEA;                                              /* jmp far ptr16:16 */
    jmp_off_pos = n; n += 2;                                            /* offset (patched below) */
    w16(&g_codebuf[n], g_sel); n += 2;                                  /* selector (this case) */
    off_end = n;
    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }       /* END marker (legal path) */
    off_ret = n;
    g_pmresume = (unsigned short)(cbbase + off_ret);                    /* fault resume = ret (past END) */
    g_codebuf[n++] = 0xC3;                                              /* ret */
    off_land = n;
    g_codebuf[n++] = 0x8C; g_codebuf[n++] = 0xC8;                       /* mov ax,cs */
    g_codebuf[n++] = 0xA3; w16(&g_codebuf[n], (unsigned)(void *)&g_landed_cs); n += 2;  /* mov [landed],ax */
    g_codebuf[n++] = 0xEA; w16(&g_codebuf[n], (unsigned)(cbbase + off_end)); n += 2;    /* jmp far back */
    w16(&g_codebuf[n], SEL_CODE0); n += 2;
    w16(&g_codebuf[jmp_off_pos], (unsigned)(cbbase + off_land));        /* bake the landing offset */

    g_pmfvec = 0xFFFF; g_pmferr = 0; g_landed_cs = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

#define NPRNG 2000

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, (unsigned long)g_landed_cs);
    return h;
}

static void set_sel(unsigned short s) { g_sel = s; }

/* Special selectors (all TI=0): null #GP(0), beyond-GDT-limit #GP(sel),
 * data-as-CS #GP(sel), and SEL_CODE0 = a known-good code segment (legal SUCCESS
 * anchor: lands, g_landed_cs = 0x08). */
static const unsigned short g_special[] = { 0x0000, 0xFFF8, SEL_DATA0, SEL_CODE0 };
#define NSPECIAL (int)(sizeof(g_special) / sizeof(g_special[0]))

static unsigned long compute_cksum(void)
{
    unsigned long h = 0x811c9dc5UL;
    int k, rpl, i;
    for (k = 0; k < NTEST_DESC; k++) {
        if (is_fb_access((unsigned char)k)) continue;      /* gate/TSS type → VM, skip */
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one(); h = fold_out(h);
        }
    }
    for (i = 0; i < NSPECIAL; i++) {
        if (sel_is_fb(g_special[i])) continue;
        set_sel(g_special[i]); run_one(); h = fold_out(h);
    }
    for (i = 0; i < NPRNG; i++) {
        unsigned short s = (unsigned short)(rand_operand() & ~0x0004u);   /* TI=0 (GDT only) */
        if (sel_is_fb(s)) continue;
        set_sel(s); run_one(); h = fold_out(h);
    }
    return h;
}

static void compute_sweep(void)
{
    int k, rpl, i;
    unsigned n = g_count ? g_count : 8;
    for (k = 0; k < NTEST_DESC; k += 16) {
        if (is_fb_access((unsigned char)k)) continue;
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one();
        }
    }
    for (i = 0; i < NSPECIAL; i++) {
        if (sel_is_fb(g_special[i])) continue;
        set_sel(g_special[i]); run_one();
    }
    for (i = 0; i < (int)n; i++) {
        unsigned short s = (unsigned short)(rand_operand() & ~0x0004u);   /* TI=0 (GDT only) */
        if (sel_is_fb(s)) continue;
        set_sel(s); run_one();
    }
}

void run_suite(void)
{
    g_rng = 0x12345678UL;
    if (g_sweep) compute_sweep();
    else         g_results[0] = compute_cksum();
}

/* ---- table / stub builders (real mode, as tcpusegs) -------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 (SEL_CODE0) */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 (SEL_DATA0) */
    /* 256 code descriptors: base = linbase (so a legal jump lands in our code),
     * limit 0xFFFF, byte-granular 16-bit (D=0), access byte = the index. */
    for (i = 0; i < NTEST_DESC; i++)
        set_desc(&g_gdt[(TBASE + i) * 8], g_linbase, 0xFFFFul, (unsigned char)i, 0x00);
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
        e9s("[testcpu] csf cksum="); e9hex(g_results[0], 8); e9c('\n');
    }
    e9s("[testcpu] end\n");
}
