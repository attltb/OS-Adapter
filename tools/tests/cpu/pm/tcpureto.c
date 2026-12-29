/*
 * tools/tests/cpu/pm/tcpureto.c
 *
 * IRETD return to OUTER privilege — axis 3b of the mode-dependency catalog
 * (DESIGN-TESTCPU-MODES §4/§7-2), the less-privileged-return arm that the
 * same-level oracles (tcpuiret/tcpuretf) explicitly deferred.  When IRET(D)'s
 * return CS has RPL > CPL the CPU drops to a less-privileged ring: it pops a new
 * SS:eSP off the frame, loads SS at the new CPL, sets CPL = RPL, and then runs
 * the SDM validate_seg_regs step — NULLING any of DS/ES/FS/GS whose DPL < the
 * new CPL (conforming code segments are exempt).  do_iret's outer path
 * (handlers.c ~2619-2658) implements this in-jit; the SS-load FAULT edges
 * (null SS / SS.RPL≠CPL / walk-fault / SS.DPL≠CPL) still fall back to the VM, so
 * this oracle exercises only the VALID outer return and folds its observable
 * effects.
 *
 * Method: this IS the ring-0→ring-3 excursion tcpusegu uses as scaffolding, but
 * now the outer IRETD is the SUBJECT.  At CPL0 we pre-load ES/FS/GS with a swept
 * test descriptor (DPL 0/1/2/3 data, or a conforming readable code seg), push a
 * ring-3 return frame (SS3/ESP3/EFLAGS3/CS3/EIP3), and IRETD down to ring 3.  The
 * ring-3 landing pad captures SS3 / EFLAGS3 / SP3 into GPRs (bx/cx/si — a ring
 * transition preserves GPRs) and INT 0x45s back to ring 0, where the handler
 * reads the post-return ES/FS/GS SELECTORS (unchanged by the INT gate; nulled
 * segments read 0, kept ones read their selector) and folds everything.
 *
 * fold = ES + FS + GS (null-ing truth table) + SS3 + EFLAGS3 + SP3 + fault vec.
 * Expected at ring 3: DPL<3 data → nulled (0); DPL3 data / conforming code →
 * kept.  golden (HV/KVM) and jit must agree byte-for-byte; a wrong null-ing
 * decision, a botched SS/eSP load, or a wrong EFLAGS restore mask at the CPL
 * transition diverges the cksum / sweep.  A spurious fault (harness bug) records
 * a non-0xFFFF vector into the fold instead of freezing.
 *
 * SAFETY: only ES/FS/GS carry the swept descriptor (never CS/SS/DS as test
 * operands); the ring-3 pad makes no DS/ES/FS/GS memory reference, and the ring-0
 * handler reloads DS before storing, so a nulled segment never corrupts anything.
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

/* Swept ES/FS/GS test descriptors (GDT idx 7..11) and their RPL0 selectors. */
#define NKIND      5
static const unsigned short g_kind_sel[NKIND] = { 0x38, 0x40, 0x48, 0x50, 0x58 };
/*   0x38 DPL0 data · 0x40 DPL1 data · 0x48 DPL2 data · 0x50 DPL3 data · 0x58 conforming code
 * After the outer return to CPL3: DPL<3 data → nulled; DPL3 data / conforming code → kept. */

static unsigned char  g_gdt[12 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[256];        /* 32-bit TSS (SS0:ESP0 for the ring transition) */
static unsigned long  g_linbase;

static unsigned char  g_stkA[256], g_stk0[256], g_stk3[256];
static unsigned long  g_espA, g_esp3;
static unsigned short g_saved_sp;

static unsigned short g_es, g_fs, g_gs;  /* post-return ES/FS/GS selectors (0 = nulled)  */
static unsigned short g_ss3, g_efl3, g_sp3;  /* ring-3 SS / EFLAGS-low / SP captured        */
static unsigned short g_pmfvec, g_pmferr;    /* spurious-fault sentinel (0xFFFF = none)     */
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

/* ---- handlers: g_capture (INT 0x45) + g_recover + per-vector fault ------ */
static unsigned char  g_hbuf[1536];
static int            g_hn;
static unsigned short g_capture;         /* INT 0x45 target: fold observables, then recover */
static unsigned short g_recover;         /* shared unwind tail (also fault-handler target)  */
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v&0xFF)); hb((unsigned char)(v>>8)); }

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* g_capture (INT 0x45 from ring 3): DS was nulled by the outer return, so
     * reload it before storing.  ES/FS/GS still hold the post-return (ring-3)
     * selectors — the INT gate does not touch them.  bx/cx/si carry the ring-3
     * SS/EFLAGS/SP captured at the landing pad.  Fall through to g_recover. */
    g_capture = (unsigned short)(base + g_hn);
    hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);                  /* mov ax,SEL_DATA0; mov ds,ax */
    hb(0x89); hb(0x1E); hw((unsigned)(void *)&g_ss3);            /* mov [g_ss3],bx  */
    hb(0x89); hb(0x0E); hw((unsigned)(void *)&g_efl3);           /* mov [g_efl3],cx */
    hb(0x89); hb(0x36); hw((unsigned)(void *)&g_sp3);            /* mov [g_sp3],si  */
    hb(0x8C); hb(0x06); hw((unsigned)(void *)&g_es);             /* mov [g_es],es   */
    hb(0x8C); hb(0x26); hw((unsigned)(void *)&g_fs);             /* mov [g_fs],fs   */
    hb(0x8C); hb(0x2E); hw((unsigned)(void *)&g_gs);             /* mov [g_gs],gs   */

    /* g_recover: END marker (sweep), then restore all segs + SP and C-return. */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }
    hb(0xB8); hw(SEL_DATA0);                                     /* mov ax,SEL_DATA0 */
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);                      /* mov ds,ax; mov es,ax */
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);                      /* mov fs,ax; mov gs,ax */
    hb(0x8E); hb(0xD0);                                          /* mov ss,ax */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);       /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                                /* pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                                          /* cld; ret */

    /* per-vector fault capture (safety net: a spurious fault records its vector
     * and unwinds instead of freezing the pure-jit leg). */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);            /* mov ax,SEL_DATA0; mov ds,ax */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);   /* mov [g_pmfvec],v */
        hb(0x67); hb(0x8B); hb(0x04); hb(0x24);                 /* mov ax,[esp] (errcode) */
        hb(0xA3); hw((unsigned)(void *)&g_pmferr);              /* mov [g_pmferr],ax */
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                            /* jmp g_recover */
    }
}

/* ---- the outer-IRETD scenario (single, per-case ES/FS/GS selectors) ----- */
static unsigned char g_scn[256];
static unsigned char *g_sb;
static int            g_sn;
static int            g_es_off, g_fs_off, g_gs_off;   /* patched per case */

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }

static void build_scenario(void)
{
    unsigned base = (unsigned)(void *)g_scn;
    int patch_eip, land;
    g_sb = g_scn; g_sn = 0;

    se(0x55); se(0x56); se(0x57);                              /* push bp,si,di */
    se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);     /* mov [g_saved_sp], sp (on the entry stack) */
    se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);               /* mov ax,SEL_STK32; mov ss,ax */
    se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);   /* mov esp,[g_espA] */

    /* pre-load ES/FS/GS with the swept selector (patched per case) at CPL0. */
    se(0xB8); g_es_off = g_sn; sw(0); se(0x8E); se(0xC0);      /* mov ax,<es>; mov es,ax */
    se(0xB8); g_fs_off = g_sn; sw(0); se(0x8E); se(0xE0);      /* mov ax,<fs>; mov fs,ax */
    se(0xB8); g_gs_off = g_sn; sw(0); se(0x8E); se(0xE8);      /* mov ax,<gs>; mov gs,ax */

    if (g_sweep) { se(0xE6); se(0xE9); }                       /* START marker (before the subject) */

    /* push the ring-3 outer-return frame: SS3, ESP3, EFLAGS3, CS3, EIP3. */
    se(0x66); se(0x68); sd(SEL_STK3);                          /* push dword SS3 */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_esp3);   /* push dword [g_esp3] */
    se(0x66); se(0x68); sd(0x000000C3UL);                      /* push dword EFLAGS3 (bit1|CF|ZF|SF; VM=TF=IF=0) */
    se(0x66); se(0x68); sd(SEL_CODE3);                         /* push dword CS3 */
    se(0x66); se(0x68); patch_eip = g_sn; sd(0);              /* push dword EIP3 (patched) */
    se(0x66); se(0xCF);                                        /* iretd → ring 3 (THE SUBJECT) */

    /* ring 3 (CPL3) landing pad — capture SS3/EFLAGS3/SP3, then INT 0x45. */
    land = g_sn;
    { unsigned long *pp = (unsigned long *)&g_scn[patch_eip]; *pp = (unsigned long)(base + land); }
    se(0x8C); se(0xD3);                                        /* mov bx, ss  (ring-3 SS) */
    se(0x9C); se(0x59);                                        /* pushf; pop cx  (ring-3 EFLAGS low) */
    se(0x89); se(0xE6);                                        /* mov si, sp  (ring-3 SP) */
    se(0xCD); se(0x45);                                        /* int 0x45 → g_capture (ring 0) */
    se(0xF4);                                                  /* hlt (unreached) */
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

/* ---- per-case seeding / fold -------------------------------------------- */
static void seed_frame(void)
{
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 7u) << 2);
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }
    g_es = g_fs = g_gs = 0xFFFF; g_ss3 = g_efl3 = g_sp3 = 0xFFFF;
    g_pmfvec = 0xFFFF; g_pmferr = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_es);
    h = fold(h, (unsigned long)g_fs);
    h = fold(h, (unsigned long)g_gs);
    h = fold(h, (unsigned long)g_ss3);
    h = fold(h, (unsigned long)g_efl3);
    h = fold(h, (unsigned long)g_sp3);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    return h;
}

static void run_one(int ke, int kf, int kg)
{
    w16(&g_scn[g_es_off], g_kind_sel[ke]);
    w16(&g_scn[g_fs_off], g_kind_sel[kf]);
    w16(&g_scn[g_gs_off], g_kind_sel[kg]);
    seed_frame();
    ((void (*)(void))(void *)g_scn)();
}

static unsigned long run_cksum(void)
{
    unsigned long h = 0x811c9dc5UL;
    int a, b, c;
    for (a = 0; a < NKIND; a++)
        for (b = 0; b < NKIND; b++)
            for (c = 0; c < NKIND; c++) {
                run_one(a, b, c); h = fold_case(h);
            }
    return h;
}

static void run_sweep(void)
{
    int a, b;
    for (a = 0; a < NKIND; a++) run_one(a, a, a);          /* diagonal */
    for (a = 0; a < NKIND; a++) run_one(a, 0, 3);          /* ES swept, FS/GS fixed */
    for (b = 0; b < NKIND; b++) run_one(3, b, 0);          /* FS swept */
}

void run_suite(void)
{
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);
    if (g_sweep) run_sweep();
    else         g_results[0] = run_cksum();
}

/* ---- table / stub builders --------------------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);            /* CODE0 (16-bit) */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);            /* DATA0 (16-bit) */
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);                /* STK32 (32-bit flat) */
    set_desc(&g_gdt[4*8], g_linbase, 0xFFFFul, 0xFA, 0x00);            /* CODE3 (16-bit, DPL3) */
    set_desc(&g_gdt[5*8], 0ul, 0xFFFFFul, 0xF2, 0xC0);                /* STK3  (32-bit flat, DPL3) — g_esp3 = linbase+off */
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00);         /* 32-bit TSS */
    set_desc(&g_gdt[7*8],  0ul, 0x0FFFul, 0x92, 0x00);                /* test: DPL0 data */
    set_desc(&g_gdt[8*8],  0ul, 0x0FFFul, 0xB2, 0x00);                /* test: DPL1 data */
    set_desc(&g_gdt[9*8],  0ul, 0x0FFFul, 0xD2, 0x00);                /* test: DPL2 data */
    set_desc(&g_gdt[10*8], 0ul, 0x0FFFul, 0xF2, 0x00);                /* test: DPL3 data */
    set_desc(&g_gdt[11*8], g_linbase, 0xFFFFul, 0x9E, 0x00);          /* test: conforming code DPL0 */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                        /* SS0 */
    w16(&g_tss[0x66], 104);                                           /* I/O map base (unused) */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);       /* 32-bit interrupt gate */
    set_gate(&g_idt[0x45*8], g_capture, SEL_CODE0, 0xEE);            /* ring-3 exit (32-bit trap, DPL3) */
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
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_scenario();
    build_idt();
    build_stub();

    e9s("[testcpu] begin n=01");
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        e9s("[testcpu] iretd cksum="); e9hex(g_results[0], 8); e9c('\n');
    }
    e9s("[testcpu] end\n");
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
