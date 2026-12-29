/*
 * tools/tests/cpu/pm/tcpuiopl.c
 *
 * I/O-privilege check — axis 5 of the mode-dependency catalog (DESIGN-TESTCPU-
 * MODES §4).  A port I/O instruction at CPL>IOPL consults the TSS I/O permission
 * bitmap: a set bit (or an out-of-range / absent map) → #GP(0); a clear bit → the
 * I/O executes.  CPL<=IOPL is unconditionally allowed.  Real mode always permits
 * I/O, so the device verifiers (real mode) never reach this gate — this is the
 * CPL3 (ring3) sibling built on tcpupriv's ring3 scaffold (no paging: the I/O
 * decision is CPL/IOPL/IOPB, not a page walk).
 *
 * Per case: CPL0 seeds a swept IOPL (in the ring-3 IRETD frame) and a swept IOPB
 * byte (allow 0x00 / deny 0xFF for the port's byte in the TSS bitmap), drops to
 * ring 3, and runs one IN/OUT to port 0x2E8 (COM4 — UNMAPPED: IN→0xFF, OUT
 * dropped, identically on both legs, so no device-state confound).  IOPL=3 →
 * allowed (I/O executes, no fault); IOPL<3 → the IOPB byte decides: allow → I/O
 * executes, deny → #GP(0) via a vec-13 handler.  fold = fault vec + err.  golden
 * (HV/KVM, reading the same guest TSS) and jit (io_port_gp / the JIT IN/OUT
 * permission pre-check) must agree on the #GP decision byte-for-byte.
 *
 * This oracle drove the jit fix that added the missing IOPL/IOPB #GP check:
 * plain IN/OUT (JIT-emitted, jit_helper_io_gp pre-check + bail) and INS/OUTS
 * (do_insouts) previously did the port I/O with NO permission check.  V86 (IOPB
 * always consulted, IOPL-independent) is a separate arm — deferred.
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
#define NIDT       0x48

#define IO_PORT    0x2E8                          /* unmapped (COM4) test port          */
#define IOMAP_OFF  104                            /* iomap base within the TSS          */
#define IOPB_BYTE  (IOMAP_OFF + (IO_PORT >> 3))   /* TSS byte covering ports 0x2E8..0x2EF */

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[256];        /* 32-bit TSS + I/O permission bitmap (iomap @ +0x66) */
static unsigned long  g_linbase;

static unsigned char  g_stkA[256], g_stk0[256], g_stk3[256];

static unsigned long  g_espA, g_esp3, g_seed_fld;
static unsigned short g_saved_sp;
static unsigned short g_pmfvec;
static unsigned short g_pmferr;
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

/* ---- handlers + recover (same as tcpupriv) ------------------------------ */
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

/* ---- IN/OUT forms (DX-port to 0x2E8; imm8 port can't reach 0x2E8>0xFF) --- */
static const unsigned char OP_inb[]  = {0xEC};        /* in  al,dx  */
static const unsigned char OP_outb[] = {0xEE};        /* out dx,al  */
static const unsigned char OP_inw[]  = {0xED};        /* in  ax,dx  */
static const unsigned char OP_outw[] = {0xEF};        /* out dx,ax  */
static const unsigned char OP_ind[]  = {0x66,0xED};   /* in  eax,dx */
static const unsigned char OP_outd[] = {0x66,0xEF};   /* out dx,eax */

typedef struct { const char *tag; const unsigned char *op; unsigned char oplen; } form_t;
static const form_t g_forms[] = {
    { "in_b",  OP_inb,  sizeof(OP_inb)  },
    { "out_b", OP_outb, sizeof(OP_outb) },
    { "in_w",  OP_inw,  sizeof(OP_inw)  },
    { "out_w", OP_outw, sizeof(OP_outw) },
    { "in_d",  OP_ind,  sizeof(OP_ind)  },
    { "out_d", OP_outd, sizeof(OP_outd) },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

static unsigned char g_scn[NFORMS][96];
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }

static void build_scenarios(void)
{
    int f, i;
    for (f = 0; f < NFORMS; f++) {
        const form_t *t = &g_forms[f];
        unsigned base = (unsigned)(void *)g_scn[f];
        int patch;
        g_sb = g_scn[f]; g_sn = 0;

        se(0x55); se(0x56); se(0x57);
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
        se(0x66); se(0x9D);                           /* popfd (loads IOPL too, but CPL0) */
        if (g_sweep) { se(0xE6); se(0xE9); }          /* START marker */

        se(0x66); se(0x68); sd(SEL_STK3);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);   /* ring-3 EFLAGS (IOPL) */
        se(0x66); se(0x68); sd(SEL_CODE3);
        se(0x66); se(0x68); patch = g_sn; sd(0);
        se(0x66); se(0xCF);                           /* iretd → ring 3 */
        { unsigned long *pp = (unsigned long *)&g_scn[f][patch]; *pp = (unsigned long)(base + g_sn); }

        /* ring 3 (CPL3): DX = port, then the IN/OUT.  IOPL<3 & IOPB-deny → #GP(0);
         * else the I/O runs (unmapped port) and we exit via INT 0x45.  IN/OUT touch
         * no data segment, so the outer-IRETD's DS-null is irrelevant. */
        se(0xBA); sw(IO_PORT);                        /* mov dx, 0x2E8 */
        for (i = 0; i < (int)t->oplen; i++) se(t->op[i]);
        se(0xCD); se(0x45);                           /* int 0x45 → recover (allowed leg) */
        se(0xF4);                                     /* hlt */
    }
}

/* ---- PM-entry stub (identical to tcpupriv) ------------------------------ */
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
#define NPRNG 400

static void set_case(void)
{
    unsigned iopl = prng16() & 3u;                     /* IOPL 0..3 */
    g_seed_fld = 0x00000002UL | ((unsigned long)iopl << 12);
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 7u) << 2);
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }
    /* Sweep the IOPB byte for the test port's range: 0x00 = allow all 8 ports,
     * 0xFF = deny — so a CPL>IOPL access decides allow vs #GP for every I/O size. */
    g_tss[IOPB_BYTE] = (prng16() & 1u) ? 0xFFu : 0x00u;
    g_pmfvec = 0xFFFF; g_pmferr = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    return h;
}

static void run_one(int f) { ((void (*)(void))(void *)g_scn[f])(); }

void run_suite(void)
{
    int f;
    unsigned i, n;
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);
    for (f = 0; f < NFORMS; f++) {
        if (g_sweep) {
            n = g_count ? g_count : 8;
            for (i = 0; i < n; i++) { set_case(); run_one(f); }
        } else {
            unsigned long h = 0x811c9dc5UL;
            n = g_count ? g_count : NPRNG;
            for (i = 0; i < n; i++) { set_case(); run_one(f); h = fold_case(h); }
            g_results[f] = h;
        }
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
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS (limit covers IOPB) */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                  /* SS0 */
    w16(&g_tss[0x66], IOMAP_OFF);                               /* I/O map base offset */
    /* IOPB (g_tss[IOMAP_OFF ..]) left 0 = allow; set_case sweeps the test-port byte. */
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
    set_gate(&g_idt[0x45*8], g_recover, SEL_CODE0, 0xEE);       /* ring-3 allowed-leg exit (DPL3) */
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
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? 8u : (unsigned)NPRNG), 4); e9c('\n');

    ((void (*)(void))(void *)g_stub)();

    if (!g_sweep) {
        for (i = 0; i < NFORMS; i++) {
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
