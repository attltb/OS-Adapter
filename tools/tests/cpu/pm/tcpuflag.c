/*
 * tools/tests/cpu/pm/tcpuflag.c
 *
 * Flag-image privilege — axis 4 of the mode-dependency catalog (DESIGN-TESTCPU-
 * MODES §4), protected-mode CPL3 arm.  The flag-modifying instructions carry
 * CPL/IOPL-dependent behaviour that real mode (always CPL0) never reaches:
 *
 *   - CLI / STI at CPL>IOPL raise #GP(0) (IF is IOPL-protected); at CPL<=IOPL
 *     they update IF.  (PM CLI/STI are NOT gated by the TSS I/O bitmap — only
 *     by CPL<=IOPL.  V86 IOPL<3 / VME is a separate arm — tcpuv86.)
 *   - POPF / POPFD never fault in PM, but their write mask is privilege-scoped:
 *     IF is updated only if CPL<=IOPL, IOPL only if CPL==0 (so at CPL3 both the
 *     IF and IOPL fields of the popped image may be silently ignored), and
 *     AC/ID only by the 32-bit POPFD form.
 *
 * Built on tcpuiopl's ring3 scaffold (32-bit TSS with SS0:ESP0, IRETD drop to
 * CPL3, vec-13 fault capture, INT 0x45 no-fault exit) — no paging: the decision
 * is CPL/IOPL only.  Per case CPL0 seeds a swept IOPL (in the ring-3 IRETD
 * frame) and, for POPF/POPFD, a swept popped-flags value, drops to ring 3, and
 * runs one flag instruction:
 *   - CLI/STI: IOPL<3 → #GP(0) (vec-13 handler); IOPL==3 → IF updated, exit
 *     via INT 0x45.
 *   - POPF/POPFD: always exits via INT 0x45; the masked EFLAGS result is what
 *     we compare.
 * INT 0x45 vectors to a capture handler that reads the pushed EFLAGS off the
 * inter-ring frame, masks it to the architectural bits under test (dropping TF/
 * RF/reserved), and stores it.  fold = fault vec + err + captured flags.
 *
 * golden (HV/KVM) and jit must agree byte-for-byte: KVM applies the real
 * CPU's CPL/IOPL gating; the JIT's do_popf write mask (if_writable /
 * iopl_upd) and ih_cli/ih_sti #GP decision must match it.  A #GP miss or a
 * wrong POPF mask bit shows up as a diverging cksum / sweep mismatch.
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

#define IOMAP_OFF  104                            /* iomap base within the TSS (no I/O here) */

/* Architectural flag bits captured for comparison — everything POPF can write
 * that is deterministic across the jit (software single-step) and HV legs.
 * TF (single-step clobbers it), RF, VM, and the reserved bits are excluded. */
#define FLAG_MASK  0x00247ED5UL   /* CF PF AF ZF SF IF DF OF IOPL NT AC ID */

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[256];        /* 32-bit TSS (SS0:ESP0 for the ring transition) */
static unsigned long  g_linbase;

static unsigned char  g_stkA[256], g_stk0[256], g_stk3[256];

static unsigned long  g_espA, g_esp3, g_seed_fld, g_popval;
static unsigned short g_saved_sp;
static unsigned short g_pmfvec;
static unsigned short g_pmferr;
static unsigned long  g_capflags;
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;

static void w16(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }

/* 32-bit random (testcpu_common only exposes the 16-bit prng16). */
static unsigned long prng32(void) { unsigned long hi = prng16(); return (hi << 16) | prng16(); }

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

/* ---- handlers + capture + recover --------------------------------------- */
static unsigned char  g_hbuf[1024];
static int            g_hn;
static unsigned short g_recover;
static unsigned short g_capture;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v&0xFF)); hb((unsigned char)(v>>8)); }
static void hd(unsigned long v)
{ hb((unsigned char)v); hb((unsigned char)(v>>8)); hb((unsigned char)(v>>16)); hb((unsigned char)(v>>24)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* recover: reload segments, drop the (int/fault) frame by restoring the
     * pre-scenario SP, and return to the suite loop.  Sweep END marker first. */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }
    hb(0xB8); hw(SEL_DATA0);
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);
    hb(0x8E); hb(0xD0);
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);
    hb(0x5F); hb(0x5E); hb(0x5D);
    hb(0xFC); hb(0xC3);

    /* capture (INT 0x45 target, no-fault exit): read the pushed EFLAGS off the
     * inter-ring frame ([esp+8] = EIP,CS,EFLAGS,...), mask to the bits under
     * test, store, then fall through to recover. */
    g_capture = (unsigned short)(base + g_hn);
    hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);          /* mov ax,SEL_DATA0; mov ds,ax */
    hb(0x66); hb(0x67); hb(0x8B); hb(0x44); hb(0x24); hb(0x08);  /* mov eax,[esp+8] (EFLAGS) */
    hb(0x66); hb(0x25); hd(FLAG_MASK);                   /* and eax, FLAG_MASK */
    hb(0x66); hb(0xA3); hw((unsigned)(void *)&g_capflags);      /* mov [g_capflags], eax */
    { int rel = (int)g_recover - (int)(base + g_hn + 3);
      hb(0xE9); hw((unsigned)rel); }                     /* jmp recover */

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

/* ---- flag-instruction forms --------------------------------------------- */
enum { F_CLI, F_STI, F_POPF, F_POPFD, NFORMS };
static const char *g_tags[NFORMS] = { "cli", "sti", "popf", "popfd" };

static unsigned char g_scn[NFORMS][128];
static unsigned char *g_sb;
static int            g_sn;
static int            g_popval_off[NFORMS];   /* scenario offset of the swept popped-flags imm (0 = none) */
static int            g_popval_w[NFORMS];     /* width of that imm (2 = POPF, 4 = POPFD)                  */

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
        g_popval_off[f] = 0; g_popval_w[f] = 0;

        se(0x55); se(0x56); se(0x57);                              /* push bp,si,di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);     /* mov [g_saved_sp], sp */
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);               /* mov ax,SEL_STK32; mov ss,ax */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);   /* mov esp,[g_espA] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);
        se(0x66); se(0x9D);                                        /* popfd (CPL0 seeds flags) */
        if (g_sweep) { se(0xE6); se(0xE9); }                       /* START marker */

        se(0x66); se(0x68); sd(SEL_STK3);                          /* push SS3   */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);   /* push ESP3 */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);  /* push ring-3 EFLAGS (IOPL) */
        se(0x66); se(0x68); sd(SEL_CODE3);                         /* push CS3   */
        se(0x66); se(0x68); patch = g_sn; sd(0);                   /* push ring-3 EIP (patched) */
        se(0x66); se(0xCF);                                        /* iretd → ring 3 */
        { unsigned long *pp = (unsigned long *)&g_scn[f][patch]; *pp = (unsigned long)(base + g_sn); }

        /* ring 3 (CPL3): the flag instruction.  IN/OUT touch no data segment;
         * likewise CLI/STI/POPF/POPFD here read only the immediate/stack, so
         * the outer-IRETD's DS-null is irrelevant. */
        switch (f) {
        case F_CLI:  se(0xFA); break;                             /* cli  */
        case F_STI:  se(0xFB); break;                             /* sti  */
        case F_POPF:                                              /* push imm16 <popval>; popf */
            se(0x68); g_popval_off[f] = g_sn; g_popval_w[f] = 2; sw(0);
            se(0x9D);
            break;
        case F_POPFD:                                             /* push imm32 <popval>; popfd */
            se(0x66); se(0x68); g_popval_off[f] = g_sn; g_popval_w[f] = 4; sd(0);
            se(0x66); se(0x9D);
            break;
        }
        se(0xCD); se(0x45);                                       /* int 0x45 → capture (no-fault leg) */
        se(0xF4);                                                 /* hlt (unreached) */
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
#define NPRNG 400

static void set_case(void)
{
    unsigned iopl = prng16() & 3u;                     /* IOPL 0..3 */
    g_seed_fld = 0x00000002UL | ((unsigned long)iopl << 12);
    /* Popped-flags value: sweep the architectural bits POPF/POPFD can write
     * (FLAG_MASK), so IF/IOPL masking and AC/ID (POPFD-only) get exercised.
     * TF/RF/VM excluded — TF would #DB the following INT, VM is IRET-only. */
    g_popval = 0x00000002UL | ((unsigned long)prng32() & FLAG_MASK);
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 7u) << 2);
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_capflags = 0xFFFFFFFFUL;                          /* sentinel: fault leg never reaches capture */
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, g_capflags);
    return h;
}

static void run_one(int f)
{
    if (g_popval_off[f]) {                              /* bake the swept popped-flags imm */
        if (g_popval_w[f] == 4) {
            unsigned long *pp = (unsigned long *)&g_scn[f][g_popval_off[f]];
            *pp = g_popval;
        } else {
            w16(&g_scn[f][g_popval_off[f]], (unsigned)(g_popval & 0xFFFFu));
        }
    }
    ((void (*)(void))(void *)g_scn[f])();
}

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
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);   /* 32-bit TSS */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                  /* SS0 */
    w16(&g_tss[0x66], IOMAP_OFF);                               /* I/O map base (unused) */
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
    set_gate(&g_idt[0x45*8], g_capture, SEL_CODE0, 0xEE);       /* ring-3 no-fault exit (DPL3) → capture */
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
            e9s("[testcpu] "); e9s(g_tags[i]); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
