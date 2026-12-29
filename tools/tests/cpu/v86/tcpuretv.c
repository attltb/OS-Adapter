/*
 * tools/tests/cpu/v86/tcpuretv.c   (COM: TCPURETV.COM — 8.3-constrained name)
 *
 * IRETD return to VIRTUAL-8086 mode — axis 3b of the mode-dependency catalog
 * (DESIGN-TESTCPU-MODES §4/§7-2), the last deferred 3b return path.  When IRETD's
 * popped EFLAGS has VM=1 the CPU enters V86 mode: it pops a 9-dword frame
 * (EIP,CS,EFLAGS,ESP,SS,ES,DS,FS,GS), loads all six segments real-mode style
 * (base = sel<<4), sets CPL 3, and runs the guest in V86.  do_iret's V86 arm
 * (handlers.c ~2538, `is_iretd && newfl.VM`, requires CPL0) implements it.
 *
 * Unlike tcpuirqv (async IRQ delivery INTO V86 — a KNOWN-ANSWER self-check,
 * because KVM #GPs on async injection into V86 so there is no HV golden), this is
 * a fully SYNCHRONOUS round trip: PM CPL0 → IRETD→V86 → the V86 body executes one
 * INT 0x45 → V86→ring0 monitor.  No async injection, so the jit-vs-HV
 * differential (checksum + sweep) applies and gives a stronger oracle.
 *
 * Method (the tcpureto pattern, one ring deeper): the IRETD→V86 is the SUBJECT.
 * At CPL0 we push a V86 frame whose five DATA/STACK segments (SS/ES/DS/FS/GS) are
 * swept with DISTINCT selectors — a wrong fr[] slot→segment mapping in do_iret
 * (e.g. loading DS from the SS slot) shows up as a swapped selector.  CS is fixed
 * (= g_comseg, so the V86 body is executable via base<<4+EIP); EIP is the body
 * offset; ESP is seeded; EFLAGS = VM|IOPL3.  The V86 body is just `int 0x45`,
 * which transitions V86→ring0 through a DPL3 386 gate and pushes the 9-dword V86
 * frame the monitor reads back.  The ring-0 handler captures that frame
 * (EIP/CS/EFLAGS/ESP/SS/ES/DS/FS/GS) and folds it.
 *
 * fold = the 9 captured frame dwords + fault vec.  golden (HV/KVM) and jit
 * must agree byte-for-byte; a wrong segment-load order, a botched EIP/ESP, or a
 * wrong EFLAGS (VM/IOPL) restore diverges the cksum / sweep.  A spurious fault
 * (harness bug) records a non-0xFFFF vector into the fold instead of freezing.
 *
 * SCAFFOLD: reuses tcpuirqv's/tcpuv86p's real→PM16 stub, 32-bit TSS (SS0:ESP0),
 * the 9-dword IRETD-into-V86 prologue, fault stubs, and the V86 `int 0x45` exit.
 * SAFETY: the V86 body touches no memory (only INT); the swept segments are never
 * dereferenced (INT uses the TSS ring-0 stack, not V86 SS), so any selector is safe.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];
extern void load_tr(unsigned short s);
#pragma aux load_tr = 0x0F 0x00 0xD8 parm [ax] modify exact [ax];
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

#define SEL_CODE0  0x08
#define SEL_DATA0  0x10
#define SEL_STK32  0x18    /* data32 FLAT DPL0 B=1 — CPL0/ring0 stack */
#define SEL_TSS    0x30    /* 32-bit TSS (type 9) */
#define NIDT       0x48

static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[NIDT * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned char  g_idtr_real[6];
static unsigned char  g_tss[104];
static unsigned long  g_linbase;
static unsigned short g_comseg;           /* real-mode segment (= V86 CS) */

static unsigned char  g_stkA[256];        /* CPL0 scratch stack (flat SS:ESP) */
static unsigned char  g_stk0[256];        /* ring-0 stack via TSS SS0:ESP0    */
static unsigned char  g_v86stk[256];      /* V86 stack (unused — INT uses TSS stack) */

static unsigned long  g_espA, g_espV, g_v86flags;
static unsigned short g_saved_sp;
static unsigned short g_pmfvec, g_pmferr;

/* per-case swept V86 segment selectors (pushed in the IRETD frame) */
static unsigned long  g_v86_ss, g_v86_es, g_v86_ds, g_v86_fs, g_v86_gs;

/* captured V86 frame (written by the ring-0 INT 0x45 handler) */
static volatile unsigned long g_fr_eip, g_fr_cs, g_fr_flags, g_fr_esp;
static volatile unsigned long g_fr_ss, g_fr_es, g_fr_ds, g_fr_fs, g_fr_gs;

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

/* ---- handlers: g_capture (INT 0x45) + g_recover + fault stubs ----------- */
static unsigned char  g_hbuf[1024];
static int            g_hn;
static unsigned short g_capture, g_recover;
static unsigned short g_fault_off[32];

static void hb(unsigned char v) { g_hbuf[g_hn++] = v; }
static void hw(unsigned v)      { hb((unsigned char)(v&0xFF)); hb((unsigned char)(v>>8)); }

/* mov eax,[esp+d8] ; mov [dst],eax  (frame read off the ring-0 stack) */
static void grab(unsigned char d8, void *dst)
{
    hb(0x67); hb(0x66); hb(0x8B); hb(0x44); hb(0x24); hb(d8);   /* mov eax,[esp+d8] */
    hb(0x66); hb(0xA3); hw((unsigned)dst);                      /* mov [dst],eax    */
}

static void build_handlers(void)
{
    int v;
    unsigned base = (unsigned)(void *)g_hbuf;

    /* g_capture (INT 0x45 from V86 → ring0): DS/ES/FS/GS are null (SDM V86→PM), so
     * reload DS before storing; the 9-dword V86 frame sits at [esp+0x00..0x20]. */
    g_capture = (unsigned short)(base + g_hn);
    hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);                 /* mov ax,SEL_DATA0; mov ds,ax */
    grab(0x00, (void *)&g_fr_eip);
    grab(0x04, (void *)&g_fr_cs);
    grab(0x08, (void *)&g_fr_flags);
    grab(0x0C, (void *)&g_fr_esp);
    grab(0x10, (void *)&g_fr_ss);
    grab(0x14, (void *)&g_fr_es);
    grab(0x18, (void *)&g_fr_ds);
    grab(0x1C, (void *)&g_fr_fs);
    grab(0x20, (void *)&g_fr_gs);
    if (g_sweep) { hb(0xE6); hb(0xE9); }                        /* END marker (post-capture) */
    /* fall through to g_recover: restore data segs + C stack, ret to run_suite. */
    g_recover = (unsigned short)(base + g_hn);
    hb(0xB8); hw(SEL_DATA0);                                    /* mov ax,SEL_DATA0 */
    hb(0x8E); hb(0xD8); hb(0x8E); hb(0xC0);                     /* mov ds,ax; mov es,ax */
    hb(0x8E); hb(0xE0); hb(0x8E); hb(0xE8);                     /* mov fs,ax; mov gs,ax */
    hb(0x8E); hb(0xD0);                                         /* mov ss,ax (data16) */
    hb(0x8B); hb(0x26); hw((unsigned)(void *)&g_saved_sp);      /* mov sp,[g_saved_sp] */
    hb(0x5F); hb(0x5E); hb(0x5D);                               /* pop di; pop si; pop bp */
    hb(0xFC); hb(0xC3);                                         /* cld; ret */

    for (v = 0; v < 32; v++) {
        int rel;
        g_fault_off[v] = (unsigned short)(base + g_hn);
        hb(0xB8); hw(SEL_DATA0); hb(0x8E); hb(0xD8);           /* mov ax,SEL_DATA0; mov ds,ax */
        hb(0xC7); hb(0x06); hw((unsigned)(void *)&g_pmfvec); hw((unsigned)v);   /* mov [g_pmfvec],v */
        hb(0x67); hb(0x8B); hb(0x04); hb(0x24);               /* mov ax,[esp] (errcode) */
        hb(0xA3); hw((unsigned)(void *)&g_pmferr);            /* mov [g_pmferr],ax */
        rel = (int)g_recover - (int)(base + g_hn + 3);
        hb(0xE9); hw((unsigned)rel);                          /* jmp g_recover */
    }
}

/* ---- the IRETD→V86 scenario --------------------------------------------- */
static unsigned char g_scn[128];
static unsigned char *g_sb;
static int            g_sn;
static void se(unsigned char v) { g_sb[g_sn++] = v; }
static void sw(unsigned v)      { se((unsigned char)(v&0xFF)); se((unsigned char)(v>>8)); }
static void sd(unsigned long v)
{ se((unsigned char)v); se((unsigned char)(v>>8)); se((unsigned char)(v>>16)); se((unsigned char)(v>>24)); }

static void build_scenario(void)
{
    unsigned base = (unsigned)(void *)g_scn;
    int patch_eip, body;
    g_sb = g_scn; g_sn = 0;

    se(0x55); se(0x56); se(0x57);                             /* push bp; push si; push di */
    se(0x89); se(0x26); sw((unsigned)(void *)&g_saved_sp);    /* mov [g_saved_sp],sp */
    se(0xB8); sw(SEL_STK32); se(0x8E); se(0xD0);              /* mov ax,SEL_STK32; mov ss,ax */
    se(0x66); se(0x8B); se(0x26); sw((unsigned)(void *)&g_espA);   /* mov esp,[g_espA] */

    if (g_sweep) { se(0xE6); se(0xE9); }                      /* START marker (before the subject) */

    /* 9-dword IRETD→V86 frame.  Pop order EIP,CS,EFLAGS,ESP,SS,ES,DS,FS,GS →
     * push GS first (bottom), EIP last (top).  Data/stack segs swept per case. */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86_gs);   /* push dword GS */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86_fs);   /* push dword FS */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86_ds);   /* push dword DS */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86_es);   /* push dword ES */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86_ss);   /* push dword SS */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_espV);     /* push dword ESP */
    se(0x66); se(0xFF); se(0x36); sw((unsigned)(void *)&g_v86flags); /* push dword EFLAGS (VM|IOPL3) */
    se(0x66); se(0x68); sd((unsigned long)g_comseg);          /* push dword CS (= g_comseg) */
    se(0x66); se(0x68); patch_eip = g_sn; sd(0);             /* push dword EIP (patched) */
    se(0x66); se(0xCF);                                       /* iretd → V86 (THE SUBJECT) */

    /* V86 body (CPL3, IOPL=3): a single INT 0x45 back to the ring-0 monitor.
     * No memory reference — the swept data segs are never dereferenced. */
    body = g_sn;
    { unsigned long *pp = (unsigned long *)&g_scn[patch_eip]; *pp = (unsigned long)(base + body); }
    se(0xCD); se(0x45);                                       /* int 0x45 → g_capture (ring 0) */
    se(0xF4);                                                 /* hlt (unreached) */
}

/* ---- PM-entry SMC stub: real → PM16 → run_suite() → real (tcpuirqv) ----- */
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
    0xC3,
};
static unsigned char g_stub[96];

/* ---- per-case seeding / fold -------------------------------------------- */
static void seed_case(void)
{
    g_v86flags = 0x00023002UL;                /* VM=1 | IOPL=3 | bit1 (IF=0) */
    g_espA = g_linbase + (unsigned long)(unsigned)(void *)g_stkA
             + sizeof(g_stkA) - ((prng16() & 7u) << 2);
    g_espV = (unsigned long)((unsigned)(void *)g_v86stk
             + sizeof(g_v86stk) - ((prng16() & 7u) << 2));       /* near SP, high=0 */
    { unsigned long *pp = (unsigned long *)&g_tss[4];
      *pp = g_linbase + (unsigned long)(unsigned)(void *)g_stk0
            + sizeof(g_stk0) - ((prng16() & 7u) << 2); }
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    g_fr_eip = g_fr_cs = g_fr_flags = g_fr_esp = 0xFFFFFFFFul;
    g_fr_ss = g_fr_es = g_fr_ds = g_fr_fs = g_fr_gs = 0xFFFFFFFFul;
}

static void set_segs(unsigned ss, unsigned es, unsigned ds, unsigned fs, unsigned gs)
{
    g_v86_ss = ss; g_v86_es = es; g_v86_ds = ds; g_v86_fs = fs; g_v86_gs = gs;
}

static unsigned long fold_case(unsigned long h)
{
    h = fold(h, g_fr_eip & 0xFFFFul);
    h = fold(h, g_fr_cs & 0xFFFFul);
    h = fold(h, g_fr_flags & 0x0003FFFFul);   /* incl. VM(17)/IOPL/IF/arith; excl. AC/ID/VIF/VIP noise */
    h = fold(h, g_fr_esp);
    h = fold(h, g_fr_ss & 0xFFFFul);
    h = fold(h, g_fr_es & 0xFFFFul);
    h = fold(h, g_fr_ds & 0xFFFFul);
    h = fold(h, g_fr_fs & 0xFFFFul);
    h = fold(h, g_fr_gs & 0xFFFFul);
    h = fold(h, (unsigned long)g_pmfvec);
    return h;
}

static void run_one(void) { seed_case(); ((void (*)(void))(void *)g_scn)(); }

#define NPRNG 1000

static unsigned long run_cksum(void)
{
    unsigned long h = 0x811c9dc5UL;
    int i;
    /* distinctive: distinct per-seg patterns catch a wrong fr[] slot→seg mapping */
    set_segs(0x1000, 0x2000, 0x3000, 0x4000, 0x5000); run_one(); h = fold_case(h);
    set_segs(0x5000, 0x4000, 0x3000, 0x2000, 0x1000); run_one(); h = fold_case(h);
    /* edges: null (base 0) and high (base 0xFFFF0) selectors */
    set_segs(0x0000, 0xFFFF, 0x0000, 0xFFFF, 0x0000); run_one(); h = fold_case(h);
    set_segs(0xFFFF, 0x0000, 0xFFFF, 0x0000, 0xFFFF); run_one(); h = fold_case(h);
    for (i = 0; i < NPRNG; i++) {
        set_segs((unsigned)prng16(), (unsigned)prng16(), (unsigned)prng16(),
                 (unsigned)prng16(), (unsigned)prng16());
        run_one(); h = fold_case(h);
    }
    return h;
}

static void run_sweep(void)
{
    int i;
    unsigned n = g_count ? g_count : 8;
    set_segs(0x1000, 0x2000, 0x3000, 0x4000, 0x5000); run_one();
    set_segs(0x0000, 0xFFFF, 0x0000, 0xFFFF, 0x0000); run_one();
    for (i = 0; i < (int)n; i++) {
        set_segs((unsigned)prng16(), (unsigned)prng16(), (unsigned)prng16(),
                 (unsigned)prng16(), (unsigned)prng16());
        run_one();
    }
}

extern void run_suite(void);
void run_suite(void)
{
    g_rng = 0x12345678UL;
    load_tr(SEL_TSS);
    if (g_sweep) run_sweep();
    else         g_results[0] = run_cksum();
}

/* ---- table / stub builders (real mode) ---------------------------------- */
static void build_tables(void)
{
    int i;
    g_comseg  = read_cs();
    g_linbase = ((unsigned long)g_comseg) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[1*8], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0 */
    set_desc(&g_gdt[2*8], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0 */
    set_desc(&g_gdt[3*8], 0ul, 0xFFFFFul, 0x92, 0xC0);        /* data32 FLAT DPL0 B=1 */
    set_desc(&g_gdt[6*8], g_linbase + (unsigned)(void *)g_tss,
             (unsigned long)(sizeof(g_tss) - 1), 0x89, 0x00); /* 32-bit TSS */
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
    for (i = 0; i < 32; i++)
        set_gate(&g_idt[i*8], g_fault_off[i], SEL_CODE0, 0x8E);   /* fault capture (386 gate, DPL0) */
    set_gate(&g_idt[0x45*8], g_capture, SEL_CODE0, 0xEE);         /* V86 exit: 32-bit trap gate DPL3 */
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
        e9s("[testcpu] iretv cksum="); e9hex(g_results[0], 8); e9c('\n');
    }
    e9s("[testcpu] end\n");
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
