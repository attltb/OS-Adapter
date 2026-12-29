/*
 * tools/tests/cpu/v86/tcpuv86u.c
 *
 * PM-only (descriptor/system) instruction #UD in virtual-8086 mode — the V86
 * arm of axis 7 (DESIGN-TESTCPU-MODES §4).  LAR / LSL / VERR / VERW / SLDT /
 * STR / ARPL / LLDT / LTR are legal only in protected mode; executed in real
 * mode or V86 mode they raise #UD (vector 6, NO error code) BEFORE decoding any
 * operand effect.  (SGDT/SIDT/SMSW are valid in every mode → out of scope.)
 *
 * The 3-way of axis 7 is: real → #UD, V86 → #UD, PM → the descriptor query /
 * system-register semantics.  The PM behaviour is already swept by tcpupm16
 * (256 access-bytes × 4 RPLs through LAR/LSL/VERR/VERW/ARPL/SLDT/STR); the
 * real-mode #UD stays a VM-delivered IVT fault (JIT fallback, out of scope
 * per §3).  This harness verifies the remaining arm — the V86 #UD — which the
 * JIT must vector IN-JIT (matching ih_arpl's existing V86 #UD path)
 * rather than round-tripping to the VM (which would freeze a pure-JIT oracle
 * leg).  Mirrors tcpuv86p's structure (axis-6 V86 #GP), the #GP forms swapped
 * for the axis-7 #UD forms and the errcode expectation dropped.
 *
 * Per case (all in PM16 at CPL0): save the C stack, switch to the flat 32-bit
 * CPL0 stack, build a 9-dword V86 IRETD frame (EFLAGS.VM=1 + IOPL=3) and
 * `o32 iret` into V86; the V86 body is <PM-only insn ; int 0x45 ; hlt>.  The
 * instruction #UDs → the CPU switches to ring 0 via TSS SS0:ESP0, pushes the
 * V86 frame (no error code for #UD), and vectors IDT[6] → the per-vector stub
 * records vec + the top-of-frame word (the pushed EIP, deterministic per form)
 * and jmps to recover.  If — a bug — the insn does NOT #UD (e.g. the jit
 * wrongly EXECUTES it in V86), it falls through to INT 0x45 (gate DPL3), whose
 * handler is recover with g_pmfvec left at 0xFFFF, which the fold catches as a
 * divergence.
 *
 * fold = fault vec + top-of-frame word; every form must yield vec 6, and golden
 * (HV/KVM) and jit must agree byte-for-byte.  IOPL=3 in the V86 frame proves
 * the #UD is opcode-driven (invalid-in-V86), NOT IOPL-gated.
 */
#include "testcpu_common.h"   /* e9 logging, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];

/* ---- descriptor tables / TSS -------------------------------------------- */
#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_STK32  0x18    /* data32 FLAT DPL0 B=1 — CPL0/ring0 stack  */
#define SEL_TSS    0x30    /* 32-bit TSS (type 9)                       */
#define NIDT       0x48

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[104];
static unsigned long  g_linbase;
static unsigned short g_comseg;           /* real-mode segment value (= V86 CS/DS/SS/ES) */

static unsigned char  g_stkA[256];        /* CPL0 scratch stack (flat SS:ESP) */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0    */
static unsigned char  g_v86stk[256];      /* V86 stack (SS=g_comseg, near SP)  */

static unsigned long  g_espA, g_seed_fld, g_v86flags;
static unsigned long  g_espV;             /* V86 (E)SP: low 16 = near SP in g_comseg, high = 0 */
static unsigned short g_saved_sp;
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = no fault) */
static unsigned short g_pmferr;           /* top-of-frame word (pushed EIP for #UD) */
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

/* ---- handlers + recover stub -------------------------------------------- */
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

    /* recover: reload data segs, restore the C data16 stack, ret to C. */
    g_recover = (unsigned short)(base + g_hn);
    if (g_sweep) { hb(0xE6); hb(0xE9); }             /* END marker */
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0 */
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);          /* mov ds,ax; mov es,ax */
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);          /* mov fs,ax; mov gs,ax */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax (data16) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                    /* pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                              /* cld; ret */

    /* per-vector fault stub: reload DS, record vec + top-of-frame word (for a
     * no-errcode vector like #UD this is the pushed EIP — deterministic per
     * form), jmp recover. */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);           /* mov ax,SEL_DATA0; mov ds,ax */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);  /* mov word[g_pmfvec],v */
        hb(0x67); hb(0x8B); hb(0x04); hb(0x24);               /* mov ax,[esp] (addr32 → frame top) */
        hb(0xA3); hw((unsigned)(void *)&g_pmferr);            /* mov [g_pmferr],ax */
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                          /* jmp near recover */
    }
}

/* ---- PM-only instruction forms (register form → #UD before any operand
 * effect in V86; all invalid-in-V86 regardless of IOPL) -------------------- */
static const unsigned char OP_lar[]  = {0x0F,0x02,0xC0};  /* lar ax,ax   */
static const unsigned char OP_lsl[]  = {0x0F,0x03,0xC0};  /* lsl ax,ax   */
static const unsigned char OP_verr[] = {0x0F,0x00,0xE0};  /* verr ax  /4 */
static const unsigned char OP_verw[] = {0x0F,0x00,0xE8};  /* verw ax  /5 */
static const unsigned char OP_sldt[] = {0x0F,0x00,0xC0};  /* sldt ax  /0 */
static const unsigned char OP_str[]  = {0x0F,0x00,0xC8};  /* str ax   /1 */
static const unsigned char OP_lldt[] = {0x0F,0x00,0xD0};  /* lldt ax  /2 */
static const unsigned char OP_ltr[]  = {0x0F,0x00,0xD8};  /* ltr ax   /3 */
static const unsigned char OP_arpl[] = {0x63,0xC0};       /* arpl ax,ax  */

typedef struct { const char *tag; const unsigned char *op; unsigned char oplen; } form_t;
static const form_t g_forms[] = {
    { "lar",  OP_lar,  sizeof(OP_lar)  },
    { "lsl",  OP_lsl,  sizeof(OP_lsl)  },
    { "verr", OP_verr, sizeof(OP_verr) },
    { "verw", OP_verw, sizeof(OP_verw) },
    { "sldt", OP_sldt, sizeof(OP_sldt) },
    { "str",  OP_str,  sizeof(OP_str)  },
    { "lldt", OP_lldt, sizeof(OP_lldt) },
    { "ltr",  OP_ltr,  sizeof(OP_ltr)  },
    { "arpl", OP_arpl, sizeof(OP_arpl) },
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

        /* prologue (PM16 CPL0): save C stack, switch to the flat 32-bit CPL0
         * stack, seed CPL0 EFLAGS, then IRETD into V86 (VM=1 needs the source
         * CPL=0 — which we are). */
        se(0x55); se(0x56); se(0x57);                 /* push bp; push si; push di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);  /* mov ax,SEL_STK32; mov ss,ax */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);    /* mov esp,[g_espA] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);/* push dword [eflags] */
        se(0x66); se(0x9D);                           /* popfd */
        if (g_sweep) { se(0xE6); se(0xE9); }          /* START marker */

        /* 9-dword V86 IRETD frame → V86 (VM=1|IOPL3).  Pop order: EIP,CS,EFLAGS,
         * ESP,SS,ES,DS,FS,GS — so push GS first (bottom), EIP last (top).  All
         * V86 segs = g_comseg (real-mode base = seg<<4). */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword GS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword FS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword DS */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword ES */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword SS */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_espV);    /* push dword [V86 ESP] */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86flags);/* push dword [V86 EFLAGS] */
        se(0x66); se(0x68); sd((unsigned long)g_comseg);   /* push dword CS */
        se(0x66); se(0x68); patch = g_sn; sd(0);           /* push dword EIP (backpatch) */
        se(0x66); se(0xCF);                                /* iretd → V86 */
        { unsigned long *pp = (unsigned long *)&g_scn[f][patch]; *pp = (unsigned long)(base + g_sn); }

        /* V86 body (CPL3): run the PM-only insn (→ #UD); if it wrongly executes,
         * fall through to INT 0x45 → recover (g_pmfvec stays 0xFFFF).  No DS
         * reload — V86 loaded DS=g_comseg from the frame, and the insn #UDs on
         * the opcode before touching any operand. */
        for (i = 0; i < (int)t->oplen; i++) se(t->op[i]);
        se(0xCD); se(0x45);                           /* int 0x45 → recover (only if no #UD) */
        se(0xF4);                                     /* hlt */
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real -------------- */
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli                          */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]    patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]    patch @9    */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0, /* 11: cr0 |= PE       */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20   */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10                  */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax              */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34 */
    0xFF, 0xD0,                         /* 36: call ax                      */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0, /* 38: cr0 &= ~PE      */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49  */
    0x8C, 0xC8,                         /* 51: mov ax,cs                    */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 53: mov ds/es/ss,ax              */
    0x0F, 0x01, 0x1E, 0x88, 0x88,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,                         /* 64: sti; ret                     */
};
static unsigned char g_stub[96];

/* ---- per-case seeding / fold -------------------------------------------- */
#define NPRNG 200

static void set_case(void)
{
    /* V86 EFLAGS: VM=1 (0x20000) | IOPL=3 (0x3000) | reserved bit 1.  IOPL=3
     * proves the #UD is opcode-driven (invalid-in-V86), NOT IOPL-gated: even at
     * the highest V86 IOPL these still #UD.  IF left clear (PIC masked anyway). */
    g_seed_fld  = 0x00000002UL;                /* CPL0 prologue flags (bit 1)   */
    g_v86flags  = 0x00023002UL;                /* VM=1 | IOPL=3 | bit 1         */
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_espV = (unsigned long)((unsigned)(void *)g_v86stk
             + sizeof(g_v86stk) - ((prng16() & 7u) << 2));   /* near SP in g_comseg, high=0 */
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }   /* TSS.ESP0 */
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

/* ---- table / stub builders (real mode) ---------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_comseg  = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0          */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0          */
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00); /* 32-bit TSS           */
    for (i = 0; i < (int)sizeof(g_tss); i++) g_tss[i] = 0;
    w16(&g_tss[8], SEL_STK32);                                /* SS0 (@ +8) */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    put_pseudo(g_idtr_real, 0x3FFul, 0ul);
}

static void build_idt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    for (i = 0; i < 32; i++)                                  /* fault capture (386 gates, DPL0) */
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);
    /* INT 0x45 no-fault exit: gate DPL3 (0xEE) so a V86 (CPL3) INT n passes the
     * gate DPL>=CPL check and reaches recover (the bug path). */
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
