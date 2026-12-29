/*
 * tools/tests/cpu/pm/tcpusys.c
 *
 * SYSENTER (0F 34) / SYSEXIT (0F 35) — DESIGN-P4-CLASS §5.2 C3.  SDM vol 2B «SYSENTER/SYSEXIT — Operation»:
 * the selectors come from IA32_SYSENTER_CS (MSR 174h) and the hidden caches are loaded flat (no descriptor read);
 * SYSENTER clears VM · IF · RF and lands at CPL0 on MSR 175h/176h, SYSEXIT keeps EFLAGS and lands at CPL3 on
 * ECX/EDX.  #GP(0): PE = 0 · CS[15:2] = 0 · (SYSEXIT) CPL ≠ 0.
 *
 * Built on tcpupriv's scaffold (real → PM16 entry · 32-bit TSS for the CPL3 fault switch).  The GDT carries the
 * four flat descriptors at SEL_SYS (code0 · stack0 · code3 · stack3) the way an OS lays them out, so a far JMP or
 * an IRET back through them would agree with the loaded caches.  Per case, the CPL0 prologue writes the three
 * MSRs (CS · random ESP0 · EIP of the ring-0 recorder), seeds EFLAGS (random arith bits · IF), loads ECX/EDX
 * (random ring-3 ESP · EIP of the ring-3 recorder) and runs the form's instruction:
 *   rt      SYSEXIT → ring 3 records CS SS ESP EFLAGS → SYSENTER → ring 0 records → far JMP to recover
 *   rpl     same with RPL bits set in the CS MSR (SYSENTER masks them · SYSEXIT ORs 3 into +16/+24)
 *   ent_cs0 MSR CS = 0 → SYSENTER at CPL0 → #GP(0)
 *   ext_cs0 MSR CS = 0 → SYSEXIT at CPL0 → #GP(0)
 *   ent_cs3 MSR CS = 3 (bits 15:2 zero) → SYSENTER → #GP(0)
 *   ext_cpl3 SYSEXIT → ring 3 → SYSEXIT at CPL3 → #GP(0) (TSS stack switch)
 * fold = fault vec · err · both recorders (CS SS ESP EFLAGS); golden (HV) and JIT must agree.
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
#define SEL_CODE3  0x23    /* code16 DPL3 | RPL3 — ring-3 code          */
#define SEL_STK3   0x2B    /* data32 FLAT DPL3 B=1 | RPL3 — ring-3 stack */
#define SEL_TSS    0x30    /* 32-bit TSS (type 9)                       */
#define SEL_SYS    0x38    /* IA32_SYSENTER_CS: code0 · +8 stack0 · +16 code3 · +24 stack3 (flat, 32-bit) */
#define NIDT       0x48

static unsigned char  g_gdt[11 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[104];
static unsigned long  g_linbase;

static unsigned char  g_stkA[256];        /* CPL0 scratch stack (flat SS:ESP) */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0    */
static unsigned char  g_stk3[256];        /* ring-3 stack                     */
static unsigned char  g_stkB[256];        /* SYSENTER stack (MSR 175h)        */


static unsigned long  g_espA, g_esp3, g_seed_fld;
static unsigned short g_saved_sp;
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = no fault) */
static unsigned short g_pmferr;           /* error code (privileged #GP → 0)  */
static unsigned long  g_results[16];
static unsigned long  g_syscs, g_esp0;
static unsigned long  g_r3cs, g_r3ss, g_r3esp, g_r3fl, g_r0cs, g_r0ss, g_r0esp, g_r0fl;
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

/* ---- handlers + recover stub (tcpupriv's) ------------------------------- */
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
    if (g_sweep) { hb(0xE6); hb(0xE9); }             /* END marker */
    hb(0xB8); hw(SEL_DATA0);                         /* mov ax,SEL_DATA0 */
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);          /* mov ds,ax; mov es,ax */
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);          /* mov fs,ax; mov gs,ax */
    hb(0x8E); hb(0xD0);                              /* mov ss,ax (data16) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);  /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                    /* pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                              /* cld; ret */
    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);           /* mov ax,SEL_DATA0; mov ds,ax */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);  /* mov word[g_pmfvec],v */
        hb(0x67); hb(0x8B); hb(0x04); hb(0x24);               /* mov ax,[esp] (addr32 → errcode) */
        hb(0xA3); hw((unsigned)(void *)&g_pmferr);            /* mov [g_pmferr],ax */
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                          /* jmp near recover */
    }
}

/* ---- forms --------------------------------------------------------------- */
enum { K_RT, K_RPL, K_ENT_CS0, K_EXT_CS0, K_ENT_CS3, K_EXT_CPL3 };
typedef struct { const char *tag; unsigned char kind; } form_t;
static const form_t g_forms[] = {
    { "rt",       K_RT       },
    { "rpl",      K_RPL      },
    { "ent_cs0",  K_ENT_CS0  },
    { "ext_cs0",  K_EXT_CS0  },
    { "ent_cs3",  K_ENT_CS3  },
    { "ext_cpl3", K_EXT_CPL3 },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))

static unsigned char g_scn[NFORMS][192];
static unsigned char *g_sb;
static int            g_sn;

static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }
static void sadr(void *p)       { sd((unsigned long)(unsigned)p); }     /* disp32 = DS offset (DS base = linbase) */

/* 32-bit recorder: CS SS ESP EFLAGS → four dwords (DS = SEL_DATA0 stays loaded across SYSENTER/SYSEXIT). */
static void rec32(unsigned long *cs, unsigned long *ss, unsigned long *esp, unsigned long *fl)
{
    se(0x8C); se(0x0D); sadr(cs);                 /* mov [cs],cs  */
    se(0x8C); se(0x15); sadr(ss);                 /* mov [ss],ss  */
    se(0x89); se(0x25); sadr(esp);                /* mov [esp],esp */
    se(0x9C); se(0x58);                           /* pushfd; pop eax */
    se(0xA3); sadr(fl);                           /* mov [fl],eax */
}

static void wrmsr16(unsigned long idx, unsigned short src, unsigned long imm, int use_imm)
{
    se(0x66); se(0xB9); sd(idx);                  /* mov ecx,idx */
    if (use_imm) { se(0x66); se(0xB8); sd(imm); } /* mov eax,imm */
    else { se(0x66); se(0xA1); sw(src); }         /* mov eax,[src] */
    se(0x66); se(0x31); se(0xD2);                 /* xor edx,edx */
    se(0x0F); se(0x30);                           /* wrmsr */
}

static void build_scenarios(void)
{
    int f;
    for (f = 0; f < NFORMS; f++) {
        const unsigned char kd = g_forms[f].kind;
        unsigned long lin = g_linbase + (unsigned)(void *)g_scn[f];
        int p_r0, p_r3, at;
        g_sb = g_scn[f]; g_sn = 0;

        /* CPL0 16-bit prologue */
        se(0x55); se(0x56); se(0x57);                 /* push bp; push si; push di */
        se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);  /* mov [g_saved_sp],sp */
        se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);  /* mov ax,SEL_STK32; mov ss,ax */
        se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);    /* mov esp,[g_espA] */
        wrmsr16(0x174, (unsigned)(void *)&g_syscs, 0, 0);
        wrmsr16(0x175, (unsigned)(void *)&g_esp0, 0, 0);
        se(0x66); se(0xB9); sd(0x176);                /* mov ecx,176h */
        se(0x66); se(0xB8); p_r0 = g_sn; sd(0);       /* mov eax,EIP0 (backpatch) */
        se(0x66); se(0x31); se(0xD2); se(0x0F); se(0x30);
        se(0x66); se(0x8B); se(0x0E); sw((unsigned)(void *)&g_esp3);    /* mov ecx,[g_esp3] */
        se(0x66); se(0xBA); p_r3 = g_sn; sd(0);       /* mov edx,EIP3 (backpatch) */
        se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_seed_fld);/* push dword [eflags] */
        se(0x66); se(0x9D);                           /* popfd */
        if (g_sweep) { se(0xE6); se(0xE9); }          /* START marker */
        se(0x0F); se((kd == K_ENT_CS0 || kd == K_ENT_CS3) ? 0x34 : 0x35);
        se(0xCD); se(0x45); se(0xF4);                 /* int 0x45 → recover (only if no transfer/#GP) · hlt */

        /* ring 3 — 32-bit flat (CS = SYS+16|3) */
        at = g_sn; { unsigned long *pp = (unsigned long *)&g_scn[f][p_r3]; *pp = lin + (unsigned long)at; }
        rec32(&g_r3cs, &g_r3ss, &g_r3esp, &g_r3fl);
        se(0x0F); se(kd == K_EXT_CPL3 ? 0x35 : 0x34); /* SYSEXIT at CPL3 (#GP) · SYSENTER */
        se(0xCD); se(0x45); se(0xF4);

        /* ring 0 — 32-bit flat (CS = SYS) */
        at = g_sn; { unsigned long *pp = (unsigned long *)&g_scn[f][p_r0]; *pp = lin + (unsigned long)at; }
        rec32(&g_r0cs, &g_r0ss, &g_r0esp, &g_r0fl);
        se(0xEA); sd((unsigned long)g_recover); sw(SEL_CODE0);   /* jmp far 08:recover (32-bit form) */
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

static void set_case(int f)
{
    const unsigned char kd = g_forms[f].kind;
    unsigned r = prng16();
    g_seed_fld = 0x00000002UL | (unsigned long)(r & 0x0CD5u) | ((r & 0x8000u) ? 0x200UL : 0UL);   /* arith bits · DF · IF */
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_esp3 = g_linbase + (unsigned long)(unsigned)(void *)g_stk3
             + sizeof(g_stk3) - ((prng16() & 15u) << 2) - (prng16() & 3u);
    g_esp0 = g_linbase + (unsigned long)(unsigned)(void *)g_stkB
             + sizeof(g_stkB) - ((prng16() & 15u) << 2) - (prng16() & 3u);
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }   /* TSS.ESP0 */
    g_syscs = (kd == K_ENT_CS0 || kd == K_EXT_CS0) ? 0UL : (kd == K_ENT_CS3) ? 3UL
            : (kd == K_RPL) ? (unsigned long)(SEL_SYS | 3) : (unsigned long)SEL_SYS;
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_r3cs = g_r3ss = g_r3esp = g_r3fl = 0; g_r0cs = g_r0ss = g_r0esp = g_r0fl = 0;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, g_r3cs & 0xFFFFUL); h = fold(h, g_r3ss & 0xFFFFUL); h = fold(h, g_r3esp); h = fold(h, g_r3fl);
    h = fold(h, g_r0cs & 0xFFFFUL); h = fold(h, g_r0ss & 0xFFFFUL); h = fold(h, g_r0esp); h = fold(h, g_r0fl);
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
            for (i = 0; i < n; i++) { set_case(f); run_one(f); }
        } else {
            unsigned long h = 0x811c9dc5UL;
            n = g_count ? g_count : NPRNG;
            for (i = 0; i < n; i++) { set_case(f); run_one(f); h = fold_case(h); }
            g_results[f] = h;
        }
    }
}

/* ---- table / stub builders (real mode) ---------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0          */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0          */
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[4*8], g_linbase, 0xFFFFul, 0xFA, 0x00);   /* code16 DPL3          */
    set_desc(&g_gdt[5*8], 0ul, 0xFFFFFul, 0xF2, 0xC0);        /* data32 FLAT DPL3 B=1 */
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00); /* 32-bit TSS           */
    set_desc(&g_gdt[7*8],  0ul, 0xFFFFFul, 0x9B, 0xC0);       /* SEL_SYS:    code32 flat DPL0 */
    set_desc(&g_gdt[8*8],  0ul, 0xFFFFFul, 0x93, 0xC0);       /* SEL_SYS+8:  data32 flat DPL0 */
    set_desc(&g_gdt[9*8],  0ul, 0xFFFFFul, 0xFB, 0xC0);       /* SEL_SYS+16: code32 flat DPL3 */
    set_desc(&g_gdt[10*8], 0ul, 0xFFFFFul, 0xF3, 0xC0);       /* SEL_SYS+24: data32 flat DPL3 */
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
    set_gate(&g_idt[0x45*8], g_recover, SEL_CODE0, 0xEE);     /* ring-3 no-fault exit (DPL3) */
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
