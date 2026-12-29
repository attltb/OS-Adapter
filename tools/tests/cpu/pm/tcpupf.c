/*
 * tools/tests/tcpupf.c
 *
 * Page-fault correctness exerciser — the CLS_PF arm of the TESTCPU oracle
 * (Stage 6e).  #PF and its error code (P/W/U/RSVD bits) + CR2 only exist with
 * paging on, so the COM enables its own paging (a page directory + one page
 * table identity-mapping the low 4 MB), touches a test page whose PTE flags are
 * varied, and captures whether a #PF occurred + the error code + CR2.
 *
 * This is PM16 + the guest's own paging; a #PF in PM16 is CPL0->CPL0 (no ring
 * switch, no TSS), so it reuses the 6b fault-capture handler plus a CR2 read.
 * The test page sits in its own 4 KB-aligned page so un-mapping / write-
 * protecting it never disturbs code/stack/tables.
 *
 * This file is the PROBE (one case: not-present page, read -> #PF) to validate
 * paging enable/disable + #PF capture before the PTE-flag sweep is built on top.
 *
 * Two run modes, host-selected at the BREAK (`chk-cmd testcpu-cfg`, same
 * protocol as tcpupm16): checksum (full 256-PTE-flag sweep, FNV fold per form)
 * and sweep (reduced flag set, each access bracketed by the verify markers for
 * the marker-bounded jit-vs-HV differential).
 */
#include "testcpu_common.h"
#include "pm_entry.h"   /* read_cs, set_desc/gate, put_pseudo, w16/w32, has_errcode,
                         * PM stub + fault-handler + paging builders */

/* ---- descriptor tables ------------------------------------------------- */
#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
static unsigned char  g_gdt[8 * 4];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

/* ---- page tables (4 KB-aligned views into over-allocated blocks) ------- */
static unsigned char  g_pdblock[8192];
static unsigned char  g_ptblock[8192];
static unsigned char  g_testblock[8192];
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_off, g_test_idx;

/* ---- #PF capture ------------------------------------------------------- */
static unsigned short g_pfvec;             /* 14 = #PF, 0xFFFF = no fault          */
static unsigned short g_pferr;             /* #PF error code (P/W/U/...)           */
static unsigned long  g_cr2;               /* faulting linear address              */
static unsigned short g_pfresume;          /* SMC offset to resume at on fault     */
static unsigned g_sweep, g_count;          /* run mode (set in main before build_handlers,
                                            * which sweep-gates a fault-entry marker) */

/* ---- PM fault-capture handler (#PF: record vec+err+CR2, redirect) ------ */
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];

static void build_handlers(void)
{
    /* pm_entry.h skeleton: pcr2=&g_cr2 captures CR2 on the errcode (#PF) path. */
    pm_build_handlers(g_pmhandler, g_hoff, &g_pfvec, &g_pferr, &g_cr2, &g_pfresume, (int)g_sweep);
}

/* ---- enable-paging (PG+WP) / disable-paging SMC ------------------------ */
static unsigned char g_pgon[40], g_pgoff[16];

static void build_pg(unsigned long pd_phys) { pm_build_pg(g_pgon, g_pgoff, pd_phys); }

/* ---- SMC access executor (invlpg test page; run the access insn) ------- */
static unsigned char g_codebuf[32];
static unsigned char g_pro[8]; static int g_pro_len;
static unsigned char g_epi[4]; static int g_epi_len;

static void build_engine(void)
{
    int n = 0;
    g_pro[n++]=0xBB; w16(&g_pro[n], g_test_off); n+=2;     /* mov bx,test_off */
    g_pro[n++]=0x0F; g_pro[n++]=0x01; g_pro[n++]=0x3F;     /* invlpg [bx] */
    g_pro_len = n;
    n = 0; g_epi[n++]=0xC3; g_epi_len = n;                 /* ret */
}

static void run_one(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    g_pfresume = (unsigned short)((unsigned)(void*)g_codebuf + n);   /* resume = epilogue (ret) */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    g_pfvec = 0xFFFF; g_pferr = 0; g_cr2 = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- PM16 entry stub (template + builders come from pm_entry.h) -------- */
static unsigned char g_stub[96];

extern void run_suite(void);


static unsigned char *g_pt;        /* pointer to the aligned PT in g_ptblock */
static unsigned long  g_results[16];

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_pfvec);
    h = fold(h, (unsigned long)g_pferr);
    h = fold(h, (unsigned long)g_cr2);
    return h;
}

static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL;
    int f;
    for (f = 0; f < 256; f++) {                         /* sweep the PTE flag byte */
        w32(&g_pt[(unsigned)g_test_idx * 4], (g_test_lin & ~0xFFFul) | (unsigned long)f);
        run_one(t->tmpl, t->tlen);
        h = fold_out(h);
    }
    return h;
}

/* SWEEP: a representative PTE-flag set (P / RW / US / A / D combos).  E6 E9
 * (OUT 0xE9,AL) START/END markers in the codebuf bracket JUST the access (body-
 * bounding); a faulting access (#PF) never reaches the post-access END, so
 * build_handlers placed an END marker at the fault-handler entry, closing the
 * region at the delivery point with the exception frame + CR2 live.  undef mask = 0
 * (the access leaves no undefined flags), so no DBG_VERIFY_UNDEF_PORT write.
 * Compares CR2/error-code via the captured globals AND the accessed/dirty bits a
 * successful walk writes back to the PTE (dirtied-RAM comparison). */
static const unsigned char g_sweep_flags[] = {
    0x00,  /* not present                  -> #PF P=0           */
    0x01,  /* present, RO, supervisor      -> read ok / write #PF(P=1,W) */
    0x03,  /* present, RW, supervisor      -> ok                */
    0x05,  /* present, RO, user            -> ok (CPL0)         */
    0x07,  /* present, RW, user            -> ok                */
    0x21,  /* present, RO, accessed        -> A already set     */
    0x63,  /* present, RW, accessed+dirty                       */
    0xFF,  /* every flag bit set                               */
};
#define NSWEEP (int)(sizeof(g_sweep_flags) / sizeof(g_sweep_flags[0]))

static void run_one_diff(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* START marker */
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* END marker (non-fault path) */
    g_pfresume = (unsigned short)((unsigned)(void*)g_codebuf + n);   /* fault resume = epilogue */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    g_pfvec = 0xFFFF; g_pferr = 0; g_cr2 = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

static void compute_sweep(const test_t *t)
{
    int k;
    for (k = 0; k < NSWEEP; k++) {
        w32(&g_pt[(unsigned)g_test_idx * 4],
            (g_test_lin & ~0xFFFul) | (unsigned long)g_sweep_flags[k]);
        run_one_diff(t->tmpl, t->tlen);
    }
}

#include "testcpu_table_pf.inc"

void run_suite(void)
{
    int i;
    /* the aligned PD/PT live somewhere inside the over-allocated blocks; the
     * padding = aligned segment-offset minus the block's own segment-offset. */
    unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void*)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void*)g_ptblock);
    /* Identity-map the low 4 MB with A+D PRE-SET (0x63 = P|RW|A|D).  A real
     * access sets A (and D on write) in the entries it walks; the hypervisor
     * does this in hardware (nested paging) while the JIT's cheap fetch
     * / stack xlate does not — so without pre-setting, the code/stack page PTEs
     * would transition 0->1 under HV-replay only, a spurious dirtied-RAM diff
     * in the sweep.  Pre-setting removes the asymmetry for every page EXCEPT
     * the test page (overwritten per case).  Checksum mode is unaffected: it
     * folds CR2/err/vec, not PTE contents, and A/D never change a fault
     * outcome — so the stored golden stays valid. */
    for (i = 0; i < 1024; i++) w32(&g_pt[i*4], ((unsigned long)i << 12) | 0x63);   /* identity, A+D */
    for (i = 0; i < 1024; i++) w32(&pd[i*4], 0);
    w32(&pd[0], g_pt_lin | 0x23);                        /* PD[0] = PT | present,RW,A */
    build_pg(g_pd_lin);
    build_engine();

    ((void (*)(void))(void *)g_pgon)();                  /* enable paging + WP */
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) compute_sweep(&g_tests[i]);
        else         g_results[i] = compute_cksum(&g_tests[i]);
    }
    ((void (*)(void))(void *)g_pgoff)();                 /* disable paging */
}

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i*8], g_hoff[i], SEL_CODE16, 0x86);
    /* 4 KB-aligned linear addrs for PD / PT / test page (identity => phys) */
    g_pd_lin   = (g_linbase + (unsigned)(void*)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void*)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void*)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test_off = (unsigned short)(g_test_lin - g_linbase);
    g_test_idx = (unsigned short)(g_test_lin >> 12);
    put_pseudo(g_gdtr, sizeof(g_gdt)-1, g_linbase + (unsigned)(void*)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt)-1, g_linbase + (unsigned)(void*)g_idt);
}

static void build_stub(void) { pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite); }

void main(void)
{
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);

    /* Run mode, host-set at the BREAK (`chk-cmd testcpu-cfg`): bit15
     * sweep/checksum (count bits unused — the PTE-flag set is fixed). */
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    (void)g_count;

    build_handlers();
    build_tables();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    if (g_sweep) e9s(" sweep");
    e9c('\n');
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        int i;
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
}
