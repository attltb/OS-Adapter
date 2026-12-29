/*
 * tools/tests/cpu/pm/tcpusegp.c
 *
 * Segment checks with PAGING ON over a NON-FLAT segment — the corner the whole
 * axis-1 catalog structurally misses.
 *
 * ★Why this exists.  The JIT's inlined data path performs NO segment check at
 * all: jit_emit_fast_ea_head_to computes lin = seg.base + EA and the load/store
 * stencils then gate on PAGING only (CR0.PG, page-span, TLB valid/tag/fast/
 * accessed, and the CPL3 U/S bit).  The segment limit / type / usable checks
 * live exclusively in the SLOW block's lmem_get / lmem_put (seg_limit_vec).
 * What has been hiding that gap is the stencil's FIRST gate: `CR0.PG off →
 * slow`.  Every existing segment oracle runs with paging OFF —
 *   - tcpumemp's limit/type increments ①-④ run PG off (only its ⑤-⑦ paging
 *     phase turns PG on, and that phase uses a FLAT data segment),
 *   - tcpupmf / tcpusegs / tcpusegu / tcpussu / tcpusegc: PG off throughout,
 * so every access falls to the slow block and the C check governs.  Turn paging
 * ON and keep the segment NON-FLAT and the inline path takes the access with no
 * segment check whatsoever.
 *
 * ★So the oracle must FORCE the fast path, not merely allow it.  The stencil
 * additionally needs the TLB entry to be present, `fast` and `accessed`, so each
 * case first WARMS the test page through the flat DS (same linear page, same
 * access direction as the probe), and only then issues the probe through the
 * non-flat ES.  Without that warm-up the first touch misses the TLB, goes slow,
 * and the oracle would silently measure the very path it is trying to bypass —
 * [[feedback_the_oracles_single_step_mode_excludes_batch_paths]].
 *
 * Cases (CPL0; the CPL3 privilege arm is tcpumemu's job):
 *   - access byte  : RW data / RO data / readable code / expand-down RW
 *   - limit        : 0x00 / 0x07 / 0x0F / 0xFF   (swept per case)
 *   - probe offset : 0,1,7,8,0x0F,0x10,0xFF,0x100 — straddling every limit above
 *   - form         : read (mov al,es:[bx]) and write (mov es:[bx],al)
 *   - plus a NULL-selector probe: the load is legal (unusable), the reference
 *     must #GP(0) — the paging-ON twin of the case tcpusegc found, which the
 *     C-side fix alone does NOT cover because the inline path never asks.
 *
 * The test page is a dedicated 4 KB block seeded 0xA5.. so a check-free read
 * returns a KNOWN byte rather than zero — a miss is unmistakable in the fold.
 * fold = stage + fault vec + err + warm byte + probe byte.  golden (HV/KVM) and
 * jit must agree byte-for-byte; a JIT that skips the segment check reads or
 * writes where the golden faults.
 *
 * SAFETY: only ES is loaded (never DS/SS/CS/FS/GS) and every probe addresses the
 * dedicated test page, so no leg can disturb the C environment.
 */
#include "testcpu_common.h"
#include "pm_entry.h"          /* read_cs, w16/w32, set_desc/gate, put_pseudo, pm_build_pg */

#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_STK32  0x18
#define SEL_TEST   0x20                  /* GDT index 4: the swept test descriptor */
#define TEST_IDX   4
#define GDT_ENTS   5
#define NIDT       0x48

static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned long  g_linbase;

static unsigned char  g_stkA[256];
static unsigned long  g_espA;
static unsigned short g_saved_sp;

/* Paging: identity-map the low 4 MB with A+D PRE-SET (0x63) so a walk's A/D
 * writeback never produces a spurious HV-only dirtied-RAM diff (per tcpupf /
 * tcpumemp).  The test page gets its own 4 KB inside an over-allocated block. */
static unsigned char  g_pdblock[8192];
static unsigned char  g_ptblock[8192];
static unsigned char  g_testblock[8192];
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_off;                /* test page as a flat-DS offset  */
static unsigned char *g_pt;
static unsigned char  g_pgon[40], g_pgoff[16];

static unsigned short g_pmfvec;                  /* 0xFFFF = no fault              */
static unsigned short g_pmferr;
static unsigned short g_load_sel;
static unsigned char  g_warm, g_probe;
static unsigned char  g_stage;
static unsigned long  g_results[2];              /* [0] = read form, [1] = write   */
static unsigned g_sweep, g_count;

/* ---- fault handlers + recover (tcpusegc's model: END marker at recover) --- */
static unsigned char  g_hbuf[1024];
static int            g_hn;
static unsigned short g_recover;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v&0xFF)); hb((unsigned char)(v>>8)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }
    hb(0xB8); hw(SEL_DATA0);
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);
    hb(0x8E); hb(0xD0);
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);
    hb(0x5F); hb(0x5E); hb(0x5D);
    hb(0xFC); hb(0xC3);
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);
        hb(0x67); hb(0x8B); hb(0x04); hb(0x24);               /* mov ax,[esp] (errcode) */
        hb(0xA3); hw((unsigned)(void *)&g_pmferr);
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);
    }
}

/* ---- scenarios: [0] read probe, [1] write probe -------------------------- */
enum { F_READ = 0, F_WRITE, NFORMS };
static const char *g_ftag[NFORMS] = { "read", "write" };
static unsigned char g_scn[NFORMS][160];
static unsigned char *g_sb;
static int            g_sn;
static int            g_sel_off[NFORMS];
static int            g_off_off[NFORMS];
static int            g_back_off[NFORMS];   /* write form: the read-back disp16 */

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        g_sb = g_scn[f]; g_sn = 0;
        se(0x55); se(0x56); se(0x57);                              /* push bp,si,di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);
        if (g_sweep) { se(0xE6); se(0xE9); }                       /* START marker */

        /* ★WARM the test page through the FLAT DS, in the SAME direction as the
         * probe, so the TLB entry the stencil demands (valid+fast+accessed, and
         * dirty for the store tail) is live when the probe runs. */
        if (f == F_READ) {
            se(0xA0); sw(g_test_off);                              /* mov al, ds:[page] */
            se(0xA2); sw((unsigned)(void *)&g_warm);
        } else {
            se(0xB0); se(0x5A);                                    /* mov al, 0x5A      */
            se(0xA2); sw(g_test_off);                              /* mov ds:[page], al */
            se(0xA0); sw(g_test_off);
            se(0xA2); sw((unsigned)(void *)&g_warm);
        }

        se(0xB8); g_sel_off[f] = g_sn; sw(0);                      /* mov ax, <sel>  */
        se(0x8E); se(0xC0);                                        /* mov es, ax     */
        se(0xBB); g_off_off[f] = g_sn; sw(0);                      /* mov bx, <off>  */
        if (f == F_READ) {
            se(0x26); se(0x8A); se(0x07);                          /* mov al, es:[bx] */
            se(0xA2); sw((unsigned)(void *)&g_probe);
        } else {
            se(0xB0); se(0x3C);                                    /* mov al, 0x3C    */
            se(0x26); se(0x88); se(0x07);                          /* mov es:[bx], al */
            /* Read the SAME byte back through the flat DS (disp patched per case
             * to g_test_off + off) — so a store the segment check should have
             * refused shows up as 0x3C where the golden keeps the seed. */
            se(0xA0); g_back_off[f] = g_sn; sw(0);
            se(0xA2); sw((unsigned)(void *)&g_probe);
        }
        se(0xCD); se(0x45);                                        /* int 0x45 → recover */
        se(0xF4);
    }
}

/* ---- the swept descriptor ------------------------------------------------ *
 * base = the TEST PAGE (so every probe offset stays inside one page and the
 * warm-up's TLB entry is the one the probe needs), limit swept.  ★None of the
 * access bytes has bit0 (Accessed) set. */
enum { A_RW = 0, A_RO, A_CODE, A_ED, NACC };
static const unsigned char g_acc[NACC] = { 0x92, 0x90, 0x9A, 0x96 };
static const unsigned char g_lim[]     = { 0x00, 0x07, 0x0F, 0xFF };
#define NLIM (int)(sizeof(g_lim) / sizeof(g_lim[0]))
static const unsigned short g_off[]    = { 0, 1, 7, 8, 0x0F, 0x10, 0xFF, 0x100 };
#define NOFF (int)(sizeof(g_off) / sizeof(g_off[0]))

static void set_test_desc(int a, unsigned long limit)
{
    set_desc(&g_gdt[TEST_IDX * 8], g_test_lin, limit, g_acc[a], 0x00);
}

static void seed_frame(void)
{
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_warm = 0xFF; g_probe = 0xFF;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_stage);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, (unsigned long)g_warm);
    h = fold(h, (unsigned long)g_probe);
    return h;
}

static unsigned long shot(unsigned long h, int f, unsigned short sel,
                          unsigned short off, unsigned char stage)
{
    g_load_sel = sel; g_stage = stage;
    w16(&g_scn[f][g_sel_off[f]], sel);
    w16(&g_scn[f][g_off_off[f]], off);
    if (f == F_WRITE) w16(&g_scn[f][g_back_off[f]], (unsigned)(g_test_off + off));
    seed_frame();
    ((void (*)(void))(void *)g_scn[f])();
    return fold_case(h);
}

static unsigned long run_form(int f, int reduced)
{
    unsigned long h = 0x811c9dc5UL;
    int a, l, o, step = reduced ? 2 : 1;
    for (a = 0; a < NACC; a += step)
        for (l = 0; l < NLIM; l++)
            for (o = 0; o < NOFF; o += step) {
                set_test_desc(a, (unsigned long)g_lim[l]);
                h = shot(h, f, SEL_TEST, g_off[o], (unsigned char)(0x10 + a * 8 + l));
            }
    /* ★NULL selector under paging with a HOT tlb: the load is legal (unusable),
     * the reference must #GP(0).  Load a good descriptor first so the retained
     * base/limit point AT the test page — a check-free access then reads/writes
     * a known byte instead of faulting, which is exactly the miss to catch. */
    set_test_desc(A_RW, 0xFFul);
    h = shot(h, f, SEL_TEST, 0, 0x60);
    h = shot(h, f, 0x0000,   0, 0x61);
    h = shot(h, f, 0x0000,   8, 0x62);
    return h;
}

void run_suite(void);
void run_suite(void)
{
    int i, f;
    unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock);
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x63);  /* identity, A+D */
    for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
    w32(&pd[0], g_pt_lin | 0x23);

    g_rng = 0x12345678UL;
    ((void (*)(void))(void *)g_pgon)();          /* ★paging ON for the whole suite */
    for (f = 0; f < NFORMS; f++)
        g_results[f] = run_form(f, g_sweep);
    ((void (*)(void))(void *)g_pgoff)();
}

/* ---- PM-entry stub -------------------------------------------------------
 * pm_entry.h's 61-byte pm_stub_tmpl does NOT reload the real-mode IDTR on the
 * way out; tcpusegu/tcpusegc's 64-byte variant does (`lidt [idtr_real]` before
 * sti).  Use the validated 64-byte one — this COM returns to DOS. */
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
    0x0F, 0x01, 0x1E, 0x88, 0x88,
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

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

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test_off = (unsigned short)(g_test_lin - g_linbase);

    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code0 */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data0 (flat, C env) */
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* stack32 */
    set_test_desc(A_RW, 0x0Ful);

    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
    pm_build_pg(g_pgon, g_pgoff, g_pd_lin);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
    set_gate(&g_idt[0x45*8], g_recover, SEL_CODE0, 0x8E);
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
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_scenarios();
    build_idt();
    /* the test page: a KNOWN pattern, so a check-free read is unmistakable */
    for (i = 0; i < 0x1000; i++)
        *((unsigned char *)(unsigned)(g_test_off + (unsigned)i)) = (unsigned char)(0xA5 + i);
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    ((void (*)(void))(void *)g_stub)();

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_ftag[i]); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
