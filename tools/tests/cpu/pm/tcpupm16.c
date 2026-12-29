/*
 * tools/tests/tcpupm16.c
 *
 * Protected-mode (16-bit) correctness exerciser — the CLS_PM16 arm of the
 * TESTCPU oracle (Stage 6).  Segment/descriptor/privilege instructions walk the
 * descriptor tables and apply DPL/RPL/limit/type checks, which only happen in
 * protected mode, so they can only be exercised from a PM guest.  A DOS .COM
 * runs real-mode CPL 0, so it builds a GDT/IDT and switches the CPU into PM16
 * itself, runs the suite, and switches back.
 *
 * "PM16 mirrors real mode": the code16/data16/stack16 descriptors are based at
 * CS<<4 == DS<<4 == COMseg<<4, so the same Watcom-compiled 16-bit code (and the
 * SMC executor) runs correctly in PM16 — offsets and segment math are preserved.
 * The only hand-asm is the one-time real->PM->real transition (g_stub); the test
 * loop stays in C, executed in PM16 via a near call from the stub.
 *
 * This batch (6a) covers the descriptor-QUERY instructions that do NOT fault on
 * a bad selector — they clear ZF instead — so no PM fault capture is needed yet:
 *   LAR, LSL, VERR, VERW, ARPL, SLDT, STR, SMSW.
 * The GDT is seeded with all 256 access-byte values so every type/DPL/present
 * combination is queried, x 4 RPL values + a random selector sweep.
 *
 * NB(Stage 6): the JIT does not implement the real->PM mode transition
 * yet (it #GP-storms on the far-jump-into-PM), so the jit leg cannot run; the
 * HV golden built here is the spec that jit's PM support must later match.
 * Capture HV golden only.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold */
#include "pm_entry.h"         /* read_cs, set_desc/gate, put_pseudo, w16, PM stub */

/* ---- descriptor tables ------------------------------------------------- */
#define NTEST_DESC 256
#define TBASE      8                       /* first test-descriptor GDT index   */
#define GDT_ENTS   (TBASE + NTEST_DESC)
#define LDT_GDT_IDX 3                      /* GDT slot holding the LDT descriptor */
#define LDT_SEL    (LDT_GDT_IDX << 3)      /* selector LLDT'd into LDTR (=0x18)   */
static unsigned char  g_gdt[GDT_ENTS * 8];
/* A real LDT, loaded via LLDT before the suite runs.  Without it the LDTR keeps
 * its real-mode reset state (base=0, limit=0xFFFF), so a random TI=1 selector
 * reads VOLATILE low memory (IVT / BDA timer tick @0x46C / live stack) as a
 * descriptor — making the LSL/LAR checksum non-deterministic across the separate
 * golden and jit runs.  Mirroring the GDT into a bounded LDT makes every TI=1
 * query deterministic (defined descriptor within limit, ZF=0 beyond) and adds
 * genuine LDT-path coverage. */
static unsigned char  g_ldt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;          /* COMseg << 4 (linear base)          */

/* ---- SMC test inputs / outputs ----------------------------------------- */
static unsigned short g_sel;              /* selector operand (BX)              */
static unsigned short g_sel2;             /* second selector  (AX, for ARPL)    */
static unsigned short g_out_ax;
static unsigned short g_out_bx;
static unsigned short g_out_fl;
static unsigned long  g_results[16];      /* per-form checksum (emitted in RM)  */

/* ---- PM-entry SMC stub (template + builders come from pm_entry.h) ------ */
static unsigned char g_stub[96];

/* ---- SMC test executor (runs in PM16) ---------------------------------- */
static unsigned char g_codebuf[64];
static unsigned char g_pro[24];   static int g_pro_len;
static unsigned char g_epi[24];   static int g_epi_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

static void build_engine(void)
{
    int n = 0;
    /* prologue: load the selector operands */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x1E);              /* mov bx,[g_sel]  */
    w16(&g_pro[n], (unsigned)(void *)&g_sel); n += 2;
    emit(g_pro, &n, 0xA1);                                     /* mov ax,[g_sel2] */
    w16(&g_pro[n], (unsigned)(void *)&g_sel2); n += 2;
    g_pro_len = n;

    n = 0;                                                     /* epilogue */
    emit(g_epi, &n, 0x9C); emit(g_epi, &n, 0x59);             /* pushf; pop cx */
    emit(g_epi, &n, 0x89); emit(g_epi, &n, 0x0E);            /* mov [g_out_fl],cx */
    w16(&g_epi[n], (unsigned)(void *)&g_out_fl); n += 2;
    emit(g_epi, &n, 0xA3);                                    /* mov [g_out_ax],ax */
    w16(&g_epi[n], (unsigned)(void *)&g_out_ax); n += 2;
    emit(g_epi, &n, 0x89); emit(g_epi, &n, 0x1E);            /* mov [g_out_bx],bx */
    w16(&g_epi[n], (unsigned)(void *)&g_out_bx); n += 2;
    emit(g_epi, &n, 0xC3);                                    /* ret */
    g_epi_len = n;
}

static void run_one(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- per-instruction test (executed in PM16) --------------------------- */
#define NPRNG 2000


static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_out_ax);
    h = fold(h, (unsigned long)g_out_bx);
    h = fold(h, (unsigned long)(g_out_fl & 0x0040u));   /* ZF only */
    return h;
}

static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL;
    int k, rpl, i;
    /* boundary: every access byte (test descriptor k) x 4 RPL values */
    for (k = 0; k < NTEST_DESC; k++) {
        for (rpl = 0; rpl < 4; rpl++) {
            g_sel  = (unsigned short)(((TBASE + k) << 3) | rpl);
            g_sel2 = (unsigned short)(((TBASE + k) << 3) | (k & 3));
            run_one(t->tmpl, t->tlen);
            h = fold_out(h);
        }
    }
    /* specials: null, code16, data16, out-of-bounds */
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0003 };
        for (i = 0; i < (int)(sizeof(sp) / sizeof(sp[0])); i++) {
            g_sel = sp[i]; g_sel2 = sp[(i + 1) % 6];
            run_one(t->tmpl, t->tlen);
            h = fold_out(h);
        }
    }
    /* random selectors (many out of GDT bounds -> ZF=0) */
    for (i = 0; i < NPRNG; i++) {
        g_sel = (unsigned short)rand_operand();
        g_sel2 = (unsigned short)rand_operand();
        run_one(t->tmpl, t->tlen);
        h = fold_out(h);
    }
    return h;
}

/* SWEEP: the codebuf itself carries the START/END markers (E6 E9 = OUT 0xE9,AL)
 * around JUST the template — the body-bounding scheme (see testcpu_engine.h /
 * project_codepatch_bp_diff_methodology).  The immediate-port OUT preserves every
 * register/flag (no AX/DX setup, unlike the old outw 0x8A00 markers), so it sits
 * between the input-load prologue and the template; the host's marker-bounded
 * differential then snapshots the full architectural state right before and right
 * after the instruction-under-test ALONE, not the prologue/epilogue.  Reduced case
 * set — the mv replay makes each case ~3 orders slower than a checksum case.  These
 * forms set ZF deterministically (LAR/LSL/VERR/VERW/ARPL) or leave flags untouched
 * (SLDT/STR/SMSW), and the new zero-tolerance full-snapshot compare needs no undef
 * mask, so no DBG_VERIFY_UNDEF_PORT write. */
static unsigned g_count;                  /* host-set per-form random count */

static void run_one_diff(const test_t *t)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* START marker (OUT 0xE9,AL) */
    for (i = 0; i < t->tlen;  i++) g_codebuf[n++] = t->tmpl[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* END marker */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    ((void (*)(void))(void *)g_codebuf)();
}

static void compute_sweep(const test_t *t)
{
    int k, rpl, i;
    unsigned n = g_count ? g_count : 8;
    /* every 16th access byte x 4 RPLs (the full 256 set is the checksum's) */
    for (k = 0; k < NTEST_DESC; k += 16) {
        for (rpl = 0; rpl < 4; rpl++) {
            g_sel  = (unsigned short)(((TBASE + k) << 3) | rpl);
            g_sel2 = (unsigned short)(((TBASE + k) << 3) | (k & 3));
            run_one_diff(t);
        }
    }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0003 };
        for (i = 0; i < (int)(sizeof(sp) / sizeof(sp[0])); i++) {
            g_sel = sp[i]; g_sel2 = sp[(i + 1) % 6];
            run_one_diff(t);
        }
    }
    for (i = 0; i < (int)n; i++) {
        g_sel = (unsigned short)rand_operand();
        g_sel2 = (unsigned short)rand_operand();
        run_one_diff(t);
    }
}

#include "testcpu_table_pm16.inc"

static unsigned g_sweep;                  /* run mode (host-set at the BREAK) */

/* LLDT LDT_SEL — load the LDTR from a self-modifying blob (PM16, CPL0). */
static const unsigned char g_lldt_tmpl[] = {
    0xB8, (unsigned char)(LDT_SEL & 0xFF), (unsigned char)(LDT_SEL >> 8), /* mov ax,LDT_SEL */
    0x0F, 0x00, 0xD0,                                                     /* lldt ax        */
    0xC3,                                                                 /* ret            */
};
static unsigned char g_lldt_buf[16];
static void load_ldt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_lldt_tmpl); i++) g_lldt_buf[i] = g_lldt_tmpl[i];
    ((void (*)(void))(void *)g_lldt_buf)();
}

/* run_suite — executed in PM16 (near-called from the stub).  No e9/INT here. */
void run_suite(void)
{
    int i;
    load_ldt();                    /* LDTR <- bounded LDT (deterministic TI=1 queries) */
    g_rng = 0x12345678UL;
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) compute_sweep(&g_tests[i]);
        else         g_results[i] = compute_cksum(&g_tests[i]);
    }
}

/* ---- table / stub builders (real mode) --------------------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* [1] code16 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* [2] data16 */
    for (i = 0; i < NTEST_DESC; i++)                          /* test descriptors */
        set_desc(&g_gdt[(TBASE + i) * 8], 0ul,
                 (unsigned long)(0x1000u + i * 0x111u),
                 (unsigned char)i,                            /* access = every value */
                 (unsigned char)((i << 4) & 0xF0));           /* vary G/D/L/AVL */
    /* GDT[LDT_GDT_IDX] = LDT descriptor (P=1, S=0, type=2), bounded to g_ldt;
     * mirror the GDT contents into the LDT so TI=1 queries are deterministic. */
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
    unsigned base = pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite);
    unsigned short hlt_off;
    g_stub[PM_STUB_LEN] = 0xF4;                               /* HLT catch-all (IDT target) */
    hlt_off = (unsigned short)(base + PM_STUB_LEN);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], hlt_off, 0x08, 0x8E);
}

void main(void)
{
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);   /* snapshot point (real mode) */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);

    /* Run mode + count, set by the host (`chk-cmd testcpu-cfg`) while halted at
     * the BREAK: bit15 sweep/checksum, bits14..0 per-form random count. */
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_engine();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep" : " prng="); if (!g_sweep) e9hex(NPRNG, 4); e9c('\n');

    ((void (*)(void))(void *)g_stub)();      /* real -> PM16 -> run_suite -> real */

    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {       /* emit results (back in real mode) */
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
}
