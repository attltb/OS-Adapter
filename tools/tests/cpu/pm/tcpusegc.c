/*
 * tools/tests/cpu/pm/tcpusegc.c
 *
 * Segment-descriptor CACHE COHERENCE — the oracle that exists because we are
 * about to put a descriptor cache in front of pm_seg_walk_data.
 *
 * ★Why a new oracle.  The existing seg-load oracles are strong on the WALK but
 * structurally blind to a stale cache:
 *   - tcpupmf (CPL0) / tcpusegs (SS, CPL0) sweep 256 access bytes over 256
 *     DISTINCT descriptors, so every load is a cache MISS — the hit path is
 *     never taken and a broken hit path passes.
 *   - tcpusegu (CPL3) rewrites ONE descriptor per case, so a generation-bumping
 *     invalidator also misses every time.
 *   - No test loads the SAME selector with the SAME descriptor at TWO different
 *     CPLs, and the walk's verdict depends on c->cpl (eff = max(RPL,CPL)) — a
 *     cache keyed on the selector alone returns CPL0's verdict at CPL3.
 *   - No test switches GDTR/LDTR BETWEEN two loads of the same selector.
 *   - No PM test reads the descriptor's ACCESSED byte back, so a cache hit that
 *     skips touch_segment is architecturally wrong and invisible.
 * This oracle is exactly those four axes.
 *
 * ★What makes staleness OBSERVABLE.  Folding the fault vector alone is not
 * enough: a stale cache can keep the same verdict and still hand back the wrong
 * hidden base/limit.  So every legal load is followed by a DEREFERENCE through
 * the loaded segment at two offsets, and the bytes read are folded:
 *   - descriptor variants differ in BASE (buffer A = 0xA5.., buffer B = 0x5A..),
 *     so a stale base returns the wrong byte;
 *   - and in LIMIT (0x0F vs 0x07), so a stale limit changes whether the offset-8
 *     probe #GPs.
 * The descriptor's access byte is read back and folded too, which is what makes
 * the accessed-bit (touch_segment) side effect visible.
 *
 * Axes, all on the tcpusegu real->PM16->CPL3 scaffold:
 *   A  repeat      same selector + same descriptor loaded REP_N times (drives the
 *                  hit path; every repeat must fold identically, and the accessed
 *                  byte must be set by the first load and stay set)
 *   B  rewrite     ordered pairs (Vi,Vj): load Vi, deref, rewrite the descriptor
 *                  to Vj in place, load the SAME selector again, deref
 *   C  cpl         same selector + same descriptor at CPL0 then CPL3 (DPL 1/2
 *                  variants load at CPL0 and #GP at CPL3)
 *   D  lgdt        two GDTs identical except at the test index; LGDT between the
 *                  two loads of the same selector
 *   E  lldt        two LDTs identical except at the test index; TI=1 selector,
 *                  LLDT between the two loads
 *
 * SAFETY: only ES is loaded (never DS/SS/CS/FS/GS), the deref reads through ES
 * only, and a faulting load leaves ES untouched — so no leg can corrupt the C
 * environment or the ring-3 excursion.  fold = stage + fault vec + err + the two
 * probe bytes + the descriptor access byte.  golden (HV/KVM) and jit must
 * agree byte-for-byte.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

/* LLDT ax (0F 00 /2, mod=11 rm=000) and LGDT [si] (0F 01 /2, mod=00 rm=100).
 * Both privileged — run_suite executes at CPL0, so both are legal here. */
extern void load_ldt(unsigned short s);
#pragma aux load_ldt = 0x0F 0x00 0xD0 parm [ax] modify exact [ax];
extern void load_gdt(void *p);
#pragma aux load_gdt = 0x0F 0x01 0x14 parm [si] modify exact [];

#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_STK32  0x18
#define SEL_CODE3  0x23
#define SEL_STK3   0x2B
#define SEL_TSS    0x30
#define SEL_LDT    0x38                  /* GDT index 7: the LDT descriptor      */
#define SEL_TEST   0x40                  /* GDT index 8: the swept test slot     */
#define TEST_IDX   8
#define LDT_IDX    7
#define LTEST_IDX  1                     /* LDT index 1 (index 0 is left null)   */
#define SEL_LTEST  ((LTEST_IDX << 3) | 4u)   /* TI=1 selector into the LDT       */
#define GDT_ENTS   9
#define NIDT       0x48

static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_gdt2[GDT_ENTS * 8];   /* alias GDT: differs only at TEST_IDX */
static unsigned char  g_ldt[2 * 8];
static unsigned char  g_ldt2[2 * 8];          /* alias LDT: differs only at LTEST_IDX */
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_gdtr2[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[256];
static unsigned long  g_linbase;

static unsigned char  g_stkA[256], g_stk0[256], g_stk3[256];
static unsigned long  g_espA, g_esp3;
static unsigned short g_saved_sp;

/* ---- the two dereference targets: a stale BASE returns the wrong byte ----- */
#define DATA_N 16
static unsigned char g_dataA[DATA_N];
static unsigned char g_dataB[DATA_N];

static unsigned short g_pmfvec;          /* 0xFFFF = no fault                   */
static unsigned short g_pmferr;
static unsigned short g_load_sel;        /* selector baked into the scenario    */
static unsigned char  g_probe0, g_probe8;/* bytes read through ES at off 0 / 8  */
static unsigned char  g_stage;           /* which leg produced this fold        */
static unsigned long  g_results[2];      /* [0] = CPL0 arm, [1] = CPL3 arm      */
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

/* ---- descriptor variants -------------------------------------------------
 * Chosen so that consecutive pairs differ in exactly the things a stale cache
 * would get wrong: BASE (A vs B buffer), LIMIT (deref at 8 legal vs #GP), DPL
 * (verdict differs between CPL0 and CPL3), and PRESENT.  ★None of the access
 * bytes has bit0 (Accessed) set — every legal load must WRITE it, which the
 * folded access byte then observes. */
enum { V_A_RW = 0, V_B_RW, V_A_SHORT, V_A_DPL1, V_A_DPL2, V_A_NP, V_A_RO, V_A_CODE, NVAR };
static const char *g_vtag[NVAR] = { "a-rw", "b-rw", "a-short", "a-dpl1",
                                    "a-dpl2", "a-np", "a-ro", "a-code" };

static void fill_variant(unsigned char *d, int v)
{
    unsigned long ba = g_linbase + (unsigned long)(unsigned)(void *)g_dataA;
    unsigned long bb = g_linbase + (unsigned long)(unsigned)(void *)g_dataB;
    switch (v) {
    case V_A_RW:    set_desc(d, ba, 0x0Ful, 0x92, 0x00); break;  /* P DPL0 data RW      */
    case V_B_RW:    set_desc(d, bb, 0x0Ful, 0x92, 0x00); break;  /* same, other BASE    */
    case V_A_SHORT: set_desc(d, ba, 0x07ul, 0x92, 0x00); break;  /* same, other LIMIT   */
    case V_A_DPL1:  set_desc(d, ba, 0x0Ful, 0xB2, 0x00); break;  /* DPL1 → CPL3 #GP     */
    case V_A_DPL2:  set_desc(d, ba, 0x0Ful, 0xD2, 0x00); break;  /* DPL2 → CPL3 #GP     */
    case V_A_NP:    set_desc(d, ba, 0x0Ful, 0x12, 0x00); break;  /* P=0  → #NP          */
    case V_A_RO:    set_desc(d, ba, 0x0Ful, 0x90, 0x00); break;  /* read-only data      */
    default:        set_desc(d, ba, 0x0Ful, 0x9A, 0x00); break;  /* code, readable      */
    }
}

/* ---- fault handlers + recover (as tcpusegu) ------------------------------ */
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

/* ---- scenarios: [0] load+deref at CPL0, [1] the same at CPL3 -------------
 * The load body is byte-identical in both so the only difference between the
 * two arms is the privilege level — which is the point of axis C. */
enum { SC_CPL0 = 0, SC_CPL3, NSCN };
static unsigned char g_scn[NSCN][160];
static unsigned char *g_sb;
static int            g_sn;
static int            g_sel_off[NSCN];

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }

/* mov ax,<sel> / mov es,ax / al=es:[0] -> g_probe0 / al=es:[8] -> g_probe8 /
 * int 0x45.  A faulting LOAD jumps to the handler with ES untouched, so neither
 * probe runs; a faulting PROBE (stale/short limit, null selector) is captured
 * the same way, and the probe byte keeps its pre-seeded 0xFF. */
static void emit_load_and_probe(int which)
{
    se(0xB8); g_sel_off[which] = g_sn; sw(0);                  /* mov ax, <sel> */
    se(0x8E); se(0xC0);                                        /* mov es, ax    */
    se(0x26); se(0xA0); sw(0x0000);                            /* mov al, es:[0]  */
    se(0xA2); sw((unsigned)(void *)&g_probe0);                 /* mov [g_probe0], al */
    se(0x26); se(0xA0); sw(0x0008);                            /* mov al, es:[8]  */
    se(0xA2); sw((unsigned)(void *)&g_probe8);                 /* mov [g_probe8], al */
    se(0xCD); se(0x45);                                        /* int 0x45 → recover */
    se(0xF4);                                                  /* hlt (unreached) */
}

static void build_scenarios(void)
{
    unsigned base;
    int patch;

    /* --- CPL0 arm ------------------------------------------------------- */
    g_sb = g_scn[SC_CPL0]; g_sn = 0;
    se(0x55); se(0x56); se(0x57);
    se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);
    se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);
    se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);
    if (g_sweep) { se(0xE6); se(0xE9); }
    emit_load_and_probe(SC_CPL0);

    /* --- CPL3 arm (IRETD to ring 3, then the same body) ------------------ */
    base = (unsigned)(void *)g_scn[SC_CPL3];
    g_sb = g_scn[SC_CPL3]; g_sn = 0;
    se(0x55); se(0x56); se(0x57);
    se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);
    se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);
    se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);
    if (g_sweep) { se(0xE6); se(0xE9); }
    se(0x66); se(0x68); sd(SEL_STK3);
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);
    se(0x66); se(0x68); sd(0x00000002UL);
    se(0x66); se(0x68); sd(SEL_CODE3);
    se(0x66); se(0x68); patch = g_sn; sd(0);
    se(0x66); se(0xCF);                                        /* iretd → ring 3 */
    { unsigned long *pp = (unsigned long *)&g_scn[SC_CPL3][patch]; *pp = (unsigned long)(base + g_sn); }
    emit_load_and_probe(SC_CPL3);
}

/* ---- PM-entry stub (identical to tcpusegu) ------------------------------ */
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

/* ---- per-case drive / fold ---------------------------------------------- */
static void seed_frame(void)
{
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 7u) << 2);
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_probe0 = 0xFF;   g_probe8 = 0xFF;
}

/* The descriptor byte the load may have TOUCHED (accessed bit) — read back from
 * whichever table this case is pointing the selector at. */
static unsigned char *g_acc_p;

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_stage);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, (unsigned long)g_probe0);
    h = fold(h, (unsigned long)g_probe8);
    h = fold(h, (unsigned long)*g_acc_p);      /* ★accessed-bit side effect */
    return h;
}

/* One load+probe at the given privilege arm, folded. */
static unsigned long shot(unsigned long h, int scn, unsigned short sel, unsigned char stage)
{
    g_load_sel = sel;
    g_stage    = stage;
    w16(&g_scn[scn][g_sel_off[scn]], sel);
    seed_frame();
    ((void (*)(void))(void *)g_scn[scn])();
    return fold_case(h);
}

#define REP_N 4

/* ---- axis A: the HIT path — same selector, same descriptor, REP_N times --- */
static unsigned long axis_repeat(unsigned long h, int scn)
{
    int v, r;
    g_acc_p = &g_gdt[TEST_IDX * 8 + 5];
    for (v = 0; v < NVAR; v++) {
        fill_variant(&g_gdt[TEST_IDX * 8], v);
        for (r = 0; r < REP_N; r++)
            h = shot(h, scn, SEL_TEST, (unsigned char)(0x10 + v));
    }
    return h;
}

/* ---- axis B: rewrite the SAME descriptor in place between two loads ------ */
static unsigned long axis_rewrite(unsigned long h, int scn)
{
    int i, j;
    g_acc_p = &g_gdt[TEST_IDX * 8 + 5];
    for (i = 0; i < NVAR; i++)
        for (j = 0; j < NVAR; j++) {
            fill_variant(&g_gdt[TEST_IDX * 8], i);
            h = shot(h, scn, SEL_TEST, (unsigned char)(0x20 + i));
            fill_variant(&g_gdt[TEST_IDX * 8], j);          /* ← in-place rewrite */
            h = shot(h, scn, SEL_TEST, (unsigned char)(0x30 + j));
        }
    return h;
}

/* ---- axis C: RPL sweep on both arms (the CPL term only bites at CPL3) ---- */
static unsigned long axis_rpl(unsigned long h, int scn)
{
    int v, rpl;
    g_acc_p = &g_gdt[TEST_IDX * 8 + 5];
    for (v = 0; v < NVAR; v++)
        for (rpl = 0; rpl < 4; rpl++) {
            fill_variant(&g_gdt[TEST_IDX * 8], v);
            h = shot(h, scn, (unsigned short)(SEL_TEST | rpl), (unsigned char)(0x40 + v));
        }
    /* null selector: a legal "unusable" load; the probe then #GPs. */
#if !defined(NO_NULL_CASE)
    h = shot(h, scn, 0x0000, 0x4F);
#endif
    return h;
}

/* ---- axis D: LGDT between two loads of the SAME selector ----------------- */
static unsigned long axis_lgdt(unsigned long h, int scn)
{
    int i, j;
    for (i = 0; i < NVAR; i++)
        for (j = 0; j < NVAR; j++) {
            fill_variant(&g_gdt[TEST_IDX * 8], i);
            fill_variant(&g_gdt2[TEST_IDX * 8], j);
            g_acc_p = &g_gdt[TEST_IDX * 8 + 5];
            load_gdt(g_gdtr);
            h = shot(h, scn, SEL_TEST, (unsigned char)(0x50 + i));
            g_acc_p = &g_gdt2[TEST_IDX * 8 + 5];
            load_gdt(g_gdtr2);                              /* ← table swap */
            h = shot(h, scn, SEL_TEST, (unsigned char)(0x60 + j));
            load_gdt(g_gdtr);                               /* restore */
        }
    return h;
}

/* ---- axis E: LLDT between two loads of the same TI=1 selector ------------ */
static unsigned long axis_lldt(unsigned long h, int scn)
{
    int i, j;
    for (i = 0; i < NVAR; i++)
        for (j = 0; j < NVAR; j++) {
            fill_variant(&g_ldt[LTEST_IDX * 8], i);
            fill_variant(&g_ldt2[LTEST_IDX * 8], j);
            g_acc_p = &g_ldt[LTEST_IDX * 8 + 5];
            load_ldt(SEL_LDT);
            h = shot(h, scn, SEL_LTEST, (unsigned char)(0x70 + i));
            g_acc_p = &g_ldt2[LTEST_IDX * 8 + 5];
            set_desc(&g_gdt[LDT_IDX * 8], g_linbase + (unsigned)(void *)g_ldt2,
                     (unsigned long)(sizeof(g_ldt2) - 1), 0x82, 0x00);
            load_ldt(SEL_LDT);                              /* ← LDT swap */
            h = shot(h, scn, SEL_LTEST, (unsigned char)(0x80 + j));
            set_desc(&g_gdt[LDT_IDX * 8], g_linbase + (unsigned)(void *)g_ldt,
                     (unsigned long)(sizeof(g_ldt) - 1), 0x82, 0x00);
            load_ldt(SEL_LDT);                              /* restore */
        }
    return h;
}

static unsigned long run_arm(int scn, int reduced)
{
    unsigned long h = 0x811c9dc5UL;
    h = axis_repeat (h, scn);
    h = axis_rpl    (h, scn);
    if (!reduced) {
        h = axis_rewrite(h, scn);
        h = axis_lgdt   (h, scn);
        h = axis_lldt   (h, scn);
    }
    return h;
}

void run_suite(void);
void run_suite(void)
{
    int s;
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);
    load_ldt(SEL_LDT);
    for (s = 0; s < NSCN; s++)
        g_results[s] = run_arm(s, g_sweep);
}

/* ---- table / stub builders ---------------------------------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);
    set_desc(&g_gdt[4*8], g_linbase, 0xFFFFul, 0xFA, 0x00);
    set_desc(&g_gdt[5*8], 0ul, 0xFFFFFul, 0xF2, 0xC0);
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);
    set_desc(&g_gdt[LDT_IDX*8], g_linbase + (unsigned)(void *)g_ldt,
             (unsigned long)(sizeof(g_ldt) - 1), 0x82, 0x00);     /* LDT descriptor */
    fill_variant(&g_gdt[TEST_IDX * 8], V_A_RW);

    /* The alias GDT is a byte copy — only TEST_IDX is ever made to differ, so a
     * LGDT swap can never invalidate the segments already loaded (CS/DS/SS). */
    for (i = 0; i < (int)sizeof(g_gdt2); i++) g_gdt2[i] = g_gdt[i];

    for (i = 0; i < (int)sizeof(g_ldt); i++)  { g_ldt[i] = 0; g_ldt2[i] = 0; }
    fill_variant(&g_ldt[LTEST_IDX * 8],  V_A_RW);
    fill_variant(&g_ldt2[LTEST_IDX * 8], V_B_RW);

    for (i = 0; i < DATA_N; i++) { g_dataA[i] = (unsigned char)(0xA5 + i);
                                   g_dataB[i] = (unsigned char)(0x5A + i); }

    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);
    w16(&g_tss[0x66], 104);
    put_pseudo(g_gdtr,  sizeof(g_gdt)  - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_gdtr2, sizeof(g_gdt2) - 1, g_linbase + (unsigned)(void *)g_gdt2);
    put_pseudo(g_idtr,  sizeof(g_idt)  - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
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

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

static const char *g_stag[NSCN] = { "cpl0", "cpl3" };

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
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NSCN, 2);
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    ((void (*)(void))(void *)g_stub)();

    if (!g_sweep) {
        for (i = 0; i < NSCN; i++) {
            e9s("[testcpu] "); e9s(g_stag[i]); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
