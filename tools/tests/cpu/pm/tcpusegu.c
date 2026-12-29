/*
 * tools/tests/cpu/pm/tcpusegu.c
 *
 * Segment-register load privilege at CPL3 — axis 2 of the mode-dependency
 * catalog (DESIGN-TESTCPU-MODES §4), the CPL3 (ring3) arm of segment loading.
 *
 * Loading a DS/ES/FS/GS data segment in PM walks the descriptor and classifies
 * a synchronous fault in Bochs order: descriptor fetch (#GP) → type (#GP) →
 * privilege (#GP) → present (#NP).  The privilege check is
 *     eff = max(selector.RPL, CPL);  if (eff > descriptor.DPL) #GP(sel)
 * so the CPL term only bites when CPL > 0.  tcpupmf sweeps all 256 access bytes
 * x RPL but runs at CPL0 (eff = RPL), so it never exercises the CPL term.  This
 * oracle is the CPL3 sibling: on tcpuiopl's ring3 scaffold it drops to CPL3 and
 * loads ES/FS/GS from a swept test descriptor, so eff = max(RPL,3) = 3 and a
 * DPL<3 segment #GPs where at CPL0 (with RPL<=DPL) it would have loaded.  It
 * verifies jit's pm_seg_walk_data threads the tracked c->cpl (=3 after the
 * IRETD to ring 3) into that privilege check.
 *
 * Per case CPL0 rewrites the test descriptor's access byte (sweeping type / DPL
 * / present over 0..255), drops to ring 3, and runs one MOV Sreg,sel:
 *   - privilege / type / null-table faults → #GP(sel) (vec 13)
 *   - present fault (P=0, type+priv ok)     → #NP(sel) (vec 11)
 *   - legal load (incl. null selector = unusable) → no fault, exit via INT 0x45
 * fold = fault vec + err.  golden (HV/KVM) and jit must agree byte-for-byte;
 * a wrong CPL-term #GP decision or errcode shows up as a diverging cksum / sweep
 * mismatch.  SAFETY: only ES/FS/GS are loaded (never DS/SS/CS), so a faulting or
 * null load never corrupts the ring-3 excursion.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_STK32  0x18
#define SEL_CODE3  0x23
#define SEL_STK3   0x2B
#define SEL_TSS    0x30
#define SEL_TEST   0x38                           /* GDT index 7: swept test descriptor */
#define TEST_IDX   7
#define NIDT       0x48

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[256];        /* 32-bit TSS (SS0:ESP0 for the ring transition) */
static unsigned long  g_linbase;

static unsigned char  g_stkA[256], g_stk0[256], g_stk3[256];

static unsigned long  g_espA, g_esp3;
static unsigned short g_saved_sp;
static unsigned short g_pmfvec;
static unsigned short g_pmferr;
static unsigned short g_load_sel;        /* selector loaded at ring 3 (patched per case) */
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

/* ---- fault handlers + recover (as tcpuiopl) ----------------------------- */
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

/* ---- load-instruction forms (MOV ES/FS/GS, ax) -------------------------- */
enum { F_ES, F_FS, F_GS, NFORMS };
static const char *g_tags[NFORMS] = { "es", "fs", "gs" };
static const unsigned char g_movbyte[NFORMS] = { 0xC0, 0xE0, 0xE8 };  /* modrm for mov Sreg,ax */

static unsigned char g_scn[NFORMS][128];
static unsigned char *g_sb;
static int            g_sn;
static int            g_sel_off[NFORMS];   /* offset of the mov ax,imm16 selector in each scenario */

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch;
        g_sb = g_scn[f]; g_sn = 0;

        se(0x55); se(0x56); se(0x57);                              /* push bp,si,di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);     /* mov [g_saved_sp], sp */
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);               /* mov ax,SEL_STK32; mov ss,ax */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);   /* mov esp,[g_espA] */
        if (g_sweep) { se(0xE6); se(0xE9); }                       /* START marker */

        se(0x66); se(0x68); sd(SEL_STK3);                          /* push SS3   */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);   /* push ESP3 */
        se(0x66); se(0x68); sd(0x00000002UL);                     /* push ring-3 EFLAGS (IOPL0) */
        se(0x66); se(0x68); sd(SEL_CODE3);                         /* push CS3   */
        se(0x66); se(0x68); patch = g_sn; sd(0);                   /* push ring-3 EIP (patched) */
        se(0x66); se(0xCF);                                        /* iretd → ring 3 */
        { unsigned long *pp = (unsigned long *)&g_scn[f][patch]; *pp = (unsigned long)(base + g_sn); }

        /* ring 3 (CPL3): load the swept selector into ES/FS/GS.  A fault is
         * captured by the vec-13/11 handler; a legal load exits via INT 0x45. */
        se(0xB8); g_sel_off[f] = g_sn; sw(0);                      /* mov ax, <sel> (patched) */
        se(0x8E); se(g_movbyte[f]);                                /* mov ES/FS/GS, ax */
        se(0xCD); se(0x45);                                        /* int 0x45 → recover (legal leg) */
        se(0xF4);                                                  /* hlt (unreached) */
    }
}

/* ---- PM-entry stub (identical to tcpuiopl) ------------------------------ */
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

/* ---- per-case seeding / fold -------------------------------------------- */
static void set_test_desc(unsigned char acc)
{
    /* base 0, limit 0x0FFF, byte-granular 16-bit; access byte swept (P/DPL/S/
     * type).  A successful load never dereferences ES/FS/GS, so base/limit are
     * irrelevant — only the fault decision matters. */
    set_desc(&g_gdt[TEST_IDX * 8], 0ul, 0x0FFFul, acc, 0x00);
}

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
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    return h;
}

static void run_one(int f)
{
    w16(&g_scn[f][g_sel_off[f]], g_load_sel);      /* bake the swept selector */
    ((void (*)(void))(void *)g_scn[f])();
}

/* Special selectors (non-test-slot): null (legal unusable), beyond-limit #GP,
 * code0 into a data reg at CPL3 (non-conforming DPL0 → #GP). */
static const unsigned short g_special[] = { 0x0000, 0xFFF8, 0x0008, 0x0010 };
#define NSPECIAL (int)(sizeof(g_special) / sizeof(g_special[0]))

static void run_form_cksum(int f)
{
    unsigned long h = 0x811c9dc5UL;
    int acc, rpl, i;
    for (acc = 0; acc < 256; acc++)
        for (rpl = 0; rpl < 4; rpl++) {
            set_test_desc((unsigned char)acc);
            g_load_sel = (unsigned short)(SEL_TEST | rpl);
            seed_frame(); run_one(f); h = fold_case(h);
        }
    for (i = 0; i < NSPECIAL; i++) {
        g_load_sel = g_special[i];
        seed_frame(); run_one(f); h = fold_case(h);
    }
    g_results[f] = h;
}

static void run_form_sweep(int f)
{
    int acc, rpl, i;
    for (acc = 0; acc < 256; acc += 16)
        for (rpl = 0; rpl < 4; rpl++) {
            set_test_desc((unsigned char)acc);
            g_load_sel = (unsigned short)(SEL_TEST | rpl);
            seed_frame(); run_one(f);
        }
    for (i = 0; i < NSPECIAL; i++) {
        g_load_sel = g_special[i];
        seed_frame(); run_one(f);
    }
}

void run_suite(void)
{
    int f;
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);
    for (f = 0; f < NFORMS; f++) {
        if (g_sweep) run_form_sweep(f);
        else         run_form_cksum(f);
    }
}

/* ---- table / stub builders --------------------------------------------- */
extern void run_suite(void);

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
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS */
    set_test_desc(0x00);                                        /* index 7: seeded per case */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                  /* SS0 */
    w16(&g_tss[0x66], 104);                                     /* I/O map base (unused) */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
    set_gate(&g_idt[0x45*8], g_recover, SEL_CODE0, 0xEE);       /* ring-3 legal-leg exit (DPL3) */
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

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2);
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    ((void (*)(void))(void *)g_stub)();

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_tags[i]); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
