/*
 * tools/tests/cpu/pm/tcpuretf.c
 *
 * PM same-privilege far RET (RETF) return — axis 3b (DESIGN-TESTCPU-MODES §7-2),
 * the ih_retf sibling of tcpuiret.  RETF is the return pair of a far CALL and,
 * unlike IRET, restores NO flags — just CS:(E)IP and the stack pointer.  ih_retf's
 * same-level path (handlers.c) peeks (E)IP:CS off the stack and on RPL==CPL:
 *   - RPL<CPL → #GP(sel) (checked before the walk), null CS → #GP(0);
 *   - classifies the return CS via pm_check_cs(check_rpl=0, check_cpl=RPL) —
 *     same return-variant call as do_iret (tcpucsf verified the check_rpl=RPL
 *     variant);
 *   - #GP(0) if (E)IP > CS.limit (branch_far, before commit);
 *   - loads CS:(E)IP and advances SP by 2 frame elements.
 * Two forms: RETF (16-bit frame, opcode CB) and RETF32 (32-bit frame, 66 CB).
 * The RET-imm16 (CA) stack-argument release is a follow-up (needs dummy caller
 * args below the frame to avoid eating the harness return address).
 *
 * Built on tcpuiret's real->PM16->real CPL0 scaffold + landing pad: sweeps the
 * return-CS access byte (RPL 0) + specials (null #GP(0), data-as-CS / beyond-limit
 * #GP(sel), good-CS anchor).  A legal RETF lands (records CS); a fault is caught
 * by the PM IDT.  As in tcpuiret, a FAULTING RETF commits nothing (the 2-word
 * frame stays on the stack), so the fault-resume path pops it (add sp,frame)
 * while the success path (RETF consumed it) skips the fixup.
 *
 * SCOPE (this leaf): CPL0, GDT return selectors, RPL==0.  RPL>0 at CPL0 takes the
 * OUTER-privilege path (pops SS, mostly VM fallback) — a separate leaf.  fold =
 * fault vec + err + landed CS.  golden (HV/KVM) and jit must agree byte-for-byte.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables (as tcpuiret) ----------------------------------- */
#define NTEST_DESC  256
#define TBASE       8
#define GDT_ENTS    (TBASE + NTEST_DESC)
#define SEL_CODE0   0x08
#define SEL_DATA0   0x10
static unsigned char  g_gdt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

enum { F_RETF, F_RETF32, NFORMS };
static const char *g_tags[NFORMS] = { "retf", "retfd" };
static int            g_form;

static unsigned short g_cs_img;            /* frame CS selector this case         */
static unsigned short g_pmfvec;            /* fault vector (0xFFFF = none)         */
static unsigned short g_pmferr;            /* fault error code                     */
static unsigned short g_pmresume;          /* fault resume IP (past the END marker) */
static unsigned short g_landed_cs;         /* CS after a legal RETF (0 = faulted)  */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;

static void w16(unsigned char *p, unsigned v) { p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)(v>>8); }
static void wl(unsigned char *p, unsigned long v)
{ p[0]=(unsigned char)(v&0xFF); p[1]=(unsigned char)((v>>8)&0xFF); p[2]=(unsigned char)((v>>16)&0xFF); p[3]=(unsigned char)((v>>24)&0xFF); }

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

static int is_fb_access(unsigned char a)
{
    unsigned char t;
    if (a & 0x10u) return 0;
    t = a & 0x0Fu;
    return (t==0x1u || t==0x4u || t==0x5u || t==0x9u || t==0xCu);
}

/* ---- PM IDT fault-capture handlers (SMC, as tcpuiret) ------------------ */
static unsigned char  g_pmhandler[1280];
static unsigned short g_gate_off[32];

static int has_errcode(int v)
{
    return (v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17);
}

static void build_handlers(void)
{
    int v, n = 0;
    unsigned base = (unsigned)(void *)g_pmhandler;
    for (v = 0; v < 32; v++) {
        g_gate_off[v] = (unsigned short)(base + n);
        if (g_sweep) { g_pmhandler[n++] = 0xE6; g_pmhandler[n++] = 0xE9; }
        g_pmhandler[n++] = 0x55; g_pmhandler[n++] = 0x50;
        g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0xE5;
        g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;
        w16(&g_pmhandler[n], (unsigned)(void *)&g_pmfvec); n += 2;
        w16(&g_pmhandler[n], (unsigned)v); n += 2;
        if (has_errcode(v)) {
            g_pmhandler[n++] = 0x8B; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;
            g_pmhandler[n++] = 0xA3; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x06;
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D;
            g_pmhandler[n++] = 0x83; g_pmhandler[n++] = 0xC4; g_pmhandler[n++] = 0x02;
            g_pmhandler[n++] = 0xCF;
        } else {
            g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;
            w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2; w16(&g_pmhandler[n], 0u); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D; g_pmhandler[n++] = 0xCF;
        }
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real (tcpuiret) -- */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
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
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,
};
static unsigned char g_stub[96];

/* ---- same-level RETF test executor (PM16, CPL0) ------------------------ *
 * codebuf: [START] push CS; push IP(land); retf;
 *   succ: [END] jmp short ret;              <- SUCCESS lands here (via land's far jmp)
 *   fault: add sp,frame; ret: ret;          <- FAULT resumes here (g_pmresume)
 *   land: mov ax,cs; mov [landed_cs],ax; jmp far <cbbase+succ>:SEL_CODE0
 * A legal same-level RETF loads CS:(E)IP, commits SP += 2 elems, transfers to
 * land; a FAULTING RETF commits nothing, so the fault path pops the frame. */
static unsigned char g_codebuf[80];

static void run_one(void)
{
    unsigned cbbase = (unsigned)(void *)g_codebuf;
    int n = 0, ip_patch, off_succ, off_fault, off_ret, off_land, js_patch;
    int d32 = (g_form == F_RETF32);
    int fsz = d32 ? 8 : 4;                                             /* 2 frame elements */

    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }       /* START marker */
    if (d32) {                                                         /* push CS, IP dwords; retf32 */
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x68; wl(&g_codebuf[n], (unsigned long)g_cs_img); n += 4;
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x68; ip_patch = n; n += 4;
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0xCB;                    /* retf (32-bit) */
    } else {
        g_codebuf[n++] = 0x68; w16(&g_codebuf[n], g_cs_img); n += 2;
        g_codebuf[n++] = 0x68; ip_patch = n; n += 2;
        g_codebuf[n++] = 0xCB;                                          /* retf */
    }
    off_succ = n;
    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }       /* END marker (legal path) */
    g_codebuf[n++] = 0xEB; js_patch = n; n += 1;                       /* jmp short off_ret */
    off_fault = n;
    g_pmresume = (unsigned short)(cbbase + off_fault);
    g_codebuf[n++] = 0x83; g_codebuf[n++] = 0xC4; g_codebuf[n++] = (unsigned char)fsz;  /* add sp,fsz */
    off_ret = n;
    g_codebuf[n++] = 0xC3;                                             /* ret */
    g_codebuf[js_patch] = (unsigned char)(off_ret - (js_patch + 1));
    off_land = n;
    g_codebuf[n++] = 0x8C; g_codebuf[n++] = 0xC8;                       /* mov ax,cs */
    g_codebuf[n++] = 0xA3; w16(&g_codebuf[n], (unsigned)(void *)&g_landed_cs); n += 2;  /* mov [landed_cs],ax */
    g_codebuf[n++] = 0xEA; w16(&g_codebuf[n], (unsigned)(cbbase + off_succ)); n += 2;   /* jmp far succ */
    w16(&g_codebuf[n], SEL_CODE0); n += 2;
    if (d32) wl(&g_codebuf[ip_patch], (unsigned long)(cbbase + off_land));
    else     w16(&g_codebuf[ip_patch], (unsigned)(cbbase + off_land));

    g_pmfvec = 0xFFFF; g_pmferr = 0; g_landed_cs = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, (unsigned long)g_landed_cs);
    return h;
}

#define NPRNG 256

static unsigned long compute_cksum(void)
{
    unsigned long h = 0x811c9dc5UL;
    int k, i;
    for (k = 0; k < NTEST_DESC; k++) {
        if (is_fb_access((unsigned char)k)) continue;
        g_cs_img = (unsigned short)((TBASE + k) << 3);          /* RPL 0 (same level) */
        run_one(); h = fold_out(h);
    }
    {
        static const unsigned short sp[] = { 0x0000, SEL_DATA0, 0xFFF8, SEL_CODE0 };
        for (i = 0; i < 4; i++) { g_cs_img = sp[i]; run_one(); h = fold_out(h); }
    }
    /* random GDT return selectors forced to RPL 0 / TI 0 (RPL>0 would take the
     * outer-privilege path — pops SS, VM fallback — a separate leaf), skipping
     * gate/TSS-type test descriptors */
    for (i = 0; i < NPRNG; i++) {
        unsigned short s = (unsigned short)(rand_operand() & ~0x0007u);   /* RPL 0, TI 0 (same-level GDT) */
        unsigned idx = (s & 0xFFF8u) >> 3;
        if (idx >= TBASE && idx < TBASE + NTEST_DESC && is_fb_access((unsigned char)(idx - TBASE))) continue;
        g_cs_img = s; run_one(); h = fold_out(h);
    }
    return h;
}

static void compute_sweep(void)
{
    int k, i;
    unsigned n = g_count ? g_count : 8;
    for (k = 0; k < NTEST_DESC; k += 16) {
        if (is_fb_access((unsigned char)k)) continue;
        g_cs_img = (unsigned short)((TBASE + k) << 3);
        run_one();
    }
    {
        static const unsigned short sp[] = { 0x0000, SEL_DATA0, 0xFFF8, SEL_CODE0 };
        for (i = 0; i < 4; i++) { g_cs_img = sp[i]; run_one(); }
    }
    for (i = 0; i < (int)n; i++) {
        unsigned short s = (unsigned short)(rand_operand() & ~0x0007u);   /* RPL 0, TI 0 (same-level GDT) */
        unsigned idx = (s & 0xFFF8u) >> 3;
        if (idx >= TBASE && idx < TBASE + NTEST_DESC && is_fb_access((unsigned char)(idx - TBASE))) continue;
        g_cs_img = s; run_one();
    }
}

void run_suite(void)
{
    for (g_form = 0; g_form < NFORMS; g_form++) {
        g_rng = 0x12345678UL;
        if (g_sweep) compute_sweep();
        else         g_results[g_form] = compute_cksum();
    }
}

/* ---- table / stub builders (real mode, as tcpuiret) -------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 (SEL_CODE0) */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 (SEL_DATA0) */
    for (i = 0; i < NTEST_DESC; i++)
        set_desc(&g_gdt[(TBASE + i) * 8], g_linbase, 0xFFFFul, (unsigned char)i, 0x00);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

extern void run_suite(void);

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
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_gate_off[i], 0x08, 0x86);
}

void main(void)
{
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_stub();

    e9s("[testcpu] begin n=02");
    e9s(g_sweep ? " sweep\n" : " cksum\n");

    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        int f;
        for (f = 0; f < NFORMS; f++) {
            e9s("[testcpu] "); e9s(g_tags[f]); e9s(" cksum=");
            e9hex(g_results[f], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
}
