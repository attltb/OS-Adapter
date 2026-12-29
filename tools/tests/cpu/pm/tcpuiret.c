/*
 * tools/tests/cpu/pm/tcpuiret.c
 *
 * PM same-privilege IRET return — axis 3b (DESIGN-TESTCPU-MODES §7-2), the
 * round-trip pair of axis-3a's synchronous delivery.  3a (tcpupmi/tcpupm32)
 * verified the gated *entry*; this verifies the *return* the other half of the
 * transfer engine (§5) hinges on — the actual Win3.1 divergence surface.
 *
 * do_iret's same-level path (handlers.c) pops IP:CS:FLAGS, and on RPL==CPL:
 *   - classifies the return CS via pm_check_cs(check_rpl=0, check_cpl=RPL) —
 *     null → #GP(0), RPL<CPL → #GP(sel) (checked before), then #GP(sel)/#NP(sel)
 *     for non-code/DPL-mismatch/absent, else load;  (tcpucsf verified the
 *     check_rpl=RPL variant of pm_check_cs — this drives the check_rpl=0 return
 *     variant.)
 *   - #GP(0) if EIP > CS.limit (branch_far, before commit);
 *   - restores EFLAGS through do_iret's OWN change mask (distinct from do_popf's):
 *     arithmetic + TF/DF/NT always; IF only if CPL<=IOPL; IOPL only if CPL==0;
 *     AC/ID (+ VIF/VIP at CPL0) only on the 32-bit frame;
 *   - advances SP by 3 frame elements.
 * This oracle drives the same-level leaf at CPL0 (check_cpl = 0): the swept CS
 * access byte / DPL / present exercise both directions of the pm_check_cs
 * classification, and a swept frame-FLAGS image exercises the restore mask (the
 * CPL0 branch: IF + IOPL writable).  A legal IRET transfers to the return CS's
 * landing pad (records CS + restored FLAGS), a fault is caught by the PM IDT.
 *
 * Two forms: IRET (16-bit frame) and IRETD (32-bit frame — additionally sweeps
 * the AC/ID/VIF/VIP restore bits that only the 32-bit mask touches).
 *
 * SCOPE (this leaf): CPL0, GDT return selectors, RPL==0 only.  RPL>0 at CPL0
 * takes the OUTER-privilege path (pops SS, mostly VM fallback) — a separate leaf,
 * as are RETF (ih_retf) and the IRETD-to-V86 return.  The frame FLAGS are masked
 * to keep TF=0 (no post-IRET #DB), NT=0 (else the next IRET task-returns → VM),
 * and VM=0 (VM=1 is the IRETD-to-V86 leaf); IF/TF are cleared from the captured
 * result (do_iret declares them undefined — the post-IRET IF is clobbered by the
 * TF #DB interaction).  fold = fault vec + err + landed CS + landed FLAGS.
 * golden (HV/KVM) and jit must agree byte-for-byte.
 */
#include "testcpu_common.h"

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables (as tcpucsf) ------------------------------------ */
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

enum { F_IRET, F_IRETD, NFORMS };          /* 16-bit / 32-bit frame */
static const char *g_tags[NFORMS] = { "iret", "iretd" };
static int            g_form;              /* current form (F_IRET / F_IRETD) */

static unsigned short g_cs_img;            /* frame CS selector this case         */
static unsigned long  g_fl_img;            /* frame FLAGS image this case (32-bit) */
static unsigned short g_pmfvec;            /* fault vector (0xFFFF = none)         */
static unsigned short g_pmferr;            /* fault error code                     */
static unsigned short g_pmresume;          /* fault resume IP (past the END marker) */
static unsigned short g_landed_cs;         /* CS after a legal IRET (0 = faulted)  */
static unsigned long  g_landed_fl;         /* restored FLAGS (IF/TF masked; 16-bit for F_IRET) */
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

/* A return CS that resolves to a gate/TSS descriptor (S=0, type 1/4/5/9/C) makes
 * pm_check_cs FALLBACK (transfer mechanics → VM) — out of the in-jit oracle
 * scope (§3), so those access bytes are skipped identically on both legs. */
static int is_fb_access(unsigned char a)
{
    unsigned char t;
    if (a & 0x10u) return 0;
    t = a & 0x0Fu;
    return (t==0x1u || t==0x4u || t==0x5u || t==0x9u || t==0xCu);
}

/* ---- PM IDT fault-capture handlers (SMC, as tcpucsf) ------------------- */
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
        if (g_sweep) { g_pmhandler[n++] = 0xE6; g_pmhandler[n++] = 0xE9; }   /* END marker at delivery */
        g_pmhandler[n++] = 0x55; g_pmhandler[n++] = 0x50;             /* push bp; push ax  */
        g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0xE5;             /* mov bp,sp         */
        g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;             /* mov word [pmfvec],v */
        w16(&g_pmhandler[n], (unsigned)(void *)&g_pmfvec); n += 2;
        w16(&g_pmhandler[n], (unsigned)v); n += 2;
        if (has_errcode(v)) {
            g_pmhandler[n++] = 0x8B; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;  /* mov ax,[bp+4] (err) */
            g_pmhandler[n++] = 0xA3; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x06;  /* mov [bp+6],ax (IP) */
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D;                          /* pop ax; pop bp */
            g_pmhandler[n++] = 0x83; g_pmhandler[n++] = 0xC4; g_pmhandler[n++] = 0x02;  /* add sp,2 (errcode) */
            g_pmhandler[n++] = 0xCF;                                                  /* iret */
        } else {
            g_pmhandler[n++] = 0xC7; g_pmhandler[n++] = 0x06;                          /* mov word [pmferr],0 */
            w16(&g_pmhandler[n], (unsigned)(void *)&g_pmferr); n += 2; w16(&g_pmhandler[n], 0u); n += 2;
            g_pmhandler[n++] = 0xA1; w16(&g_pmhandler[n], (unsigned)(void *)&g_pmresume); n += 2;
            g_pmhandler[n++] = 0x89; g_pmhandler[n++] = 0x46; g_pmhandler[n++] = 0x04;  /* mov [bp+4],ax (IP) */
            g_pmhandler[n++] = 0x58; g_pmhandler[n++] = 0x5D; g_pmhandler[n++] = 0xCF;  /* pop ax; pop bp; iret */
        }
    }
}

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real (tcpucsf) --- */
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

/* ---- same-level IRET test executor (PM16, CPL0) ------------------------ *
 * codebuf: [START] push FLAGS; push CS; push land; iret;
 *   succ: [END] jmp short ret;              <- SUCCESS lands here (via land's far jmp)
 *   fault: add sp,6; ret: ret;              <- FAULT resumes here (g_pmresume)
 *   land: mov ax,cs; mov [landed_cs],ax; pushf; pop ax; and ax,~(IF|TF);
 *         mov [landed_fl],ax; jmp far <cbbase+succ>:SEL_CODE0
 * All return code segments share base = linbase, so the pushed IP (cbbase+land)
 * resolves to `land` for any successful return selector.  A LEGAL same-level
 * IRET restores FLAGS, commits SP += 6, and transfers to land — SP is already
 * correct, so the success path skips the fixup and rets.  A FAULTING IRET is
 * delivered on the still-valid stack (no CPL change) with NOTHING committed —
 * the 3-word frame I pushed is STILL on the stack — so the fault path pops it
 * (add sp,6) before ret.  The PM IDT handler already emitted its END marker at
 * delivery, so the fault path bypasses the codebuf END. */
static unsigned char g_codebuf[96];

static void run_one(void)
{
    unsigned cbbase = (unsigned)(void *)g_codebuf;
    int n = 0, ip_patch, off_succ, off_fault, off_ret, off_land, js_patch;
    int d32 = (g_form == F_IRETD);
    int fsz = d32 ? 12 : 6;                                            /* frame byte size to discard on fault */

    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }       /* START marker */
    if (d32) {                                                         /* 32-bit frame: push FLAGS/CS/IP dwords */
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x68; wl(&g_codebuf[n], g_fl_img); n += 4;
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x68; wl(&g_codebuf[n], (unsigned long)g_cs_img); n += 4;
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x68; ip_patch = n; n += 4;
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0xCF;                    /* iretd */
    } else {                                                          /* 16-bit frame */
        g_codebuf[n++] = 0x68; w16(&g_codebuf[n], (unsigned)g_fl_img); n += 2;
        g_codebuf[n++] = 0x68; w16(&g_codebuf[n], g_cs_img); n += 2;
        g_codebuf[n++] = 0x68; ip_patch = n; n += 2;
        g_codebuf[n++] = 0xCF;                                          /* iret */
    }
    off_succ = n;
    if (g_sweep) { g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9; }       /* END marker (legal path) */
    g_codebuf[n++] = 0xEB; js_patch = n; n += 1;                       /* jmp short off_ret (patched) */
    off_fault = n;
    g_pmresume = (unsigned short)(cbbase + off_fault);                  /* fault resume: frame NOT consumed */
    g_codebuf[n++] = 0x83; g_codebuf[n++] = 0xC4; g_codebuf[n++] = (unsigned char)fsz;  /* add sp,fsz */
    off_ret = n;
    g_codebuf[n++] = 0xC3;                                             /* ret */
    g_codebuf[js_patch] = (unsigned char)(off_ret - (js_patch + 1));    /* success skips the fixup */
    off_land = n;
    g_codebuf[n++] = 0x8C; g_codebuf[n++] = 0xC8;                       /* mov ax,cs */
    g_codebuf[n++] = 0xA3; w16(&g_codebuf[n], (unsigned)(void *)&g_landed_cs); n += 2;  /* mov [landed_cs],ax */
    if (d32) {                                                         /* capture 32-bit EFLAGS */
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x9C;                    /* pushfd */
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x58;                    /* pop eax */
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0x25; wl(&g_codebuf[n], 0xFFFFFCFFul); n += 4; /* and eax,~(IF|TF) */
        g_codebuf[n++] = 0x66; g_codebuf[n++] = 0xA3; w16(&g_codebuf[n], (unsigned)(void *)&g_landed_fl); n += 2; /* mov [landed_fl],eax */
    } else {                                                          /* capture 16-bit FLAGS (high word stays 0) */
        g_codebuf[n++] = 0x9C;                                          /* pushf */
        g_codebuf[n++] = 0x58;                                          /* pop ax */
        g_codebuf[n++] = 0x25; w16(&g_codebuf[n], 0xFCFFu); n += 2;      /* and ax,~(IF|TF) */
        g_codebuf[n++] = 0xA3; w16(&g_codebuf[n], (unsigned)(void *)&g_landed_fl); n += 2; /* mov [landed_fl],ax */
    }
    g_codebuf[n++] = 0xEA; w16(&g_codebuf[n], (unsigned)(cbbase + off_succ)); n += 2;   /* jmp far succ */
    w16(&g_codebuf[n], SEL_CODE0); n += 2;
    if (d32) wl(&g_codebuf[ip_patch], (unsigned long)(cbbase + off_land));
    else     w16(&g_codebuf[ip_patch], (unsigned)(cbbase + off_land));  /* bake the landing IP */

    g_pmfvec = 0xFFFF; g_pmferr = 0; g_landed_cs = 0; g_landed_fl = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

#define NPRNG 512

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    h = fold(h, (unsigned long)g_landed_cs);
    h = fold(h, (unsigned long)g_landed_fl);
    return h;
}

/* Frame FLAGS sanitize: bit1 set (reserved 1); TF/NT/VM cleared — TF avoids the
 * post-IRET #DB, NT avoids the next IRET task-returning to the VM, VM keeps the
 * 32-bit frame on the same-level path (VM=1 is the separate IRETD-to-V86 leaf). */
static unsigned long fl_sane(unsigned long v) { return (v & ~0x24100ul) | 0x0002ul; }

/* Swept FLAGS image width tracks the frame: 32-bit for IRETD (exercise AC/ID/
 * VIF/VIP), 16-bit for IRET. */
static unsigned long rand_fl(void)
{
    if (g_form == F_IRETD)
        return ((unsigned long)rand_operand() << 16) | (unsigned long)rand_operand();
    return (unsigned long)rand_operand();
}

/* Phase A — return-CS classification: swept access byte at RPL 0, benign FLAGS.
 * Phase B — EFLAGS restore mask: fixed good CS (SEL_CODE0), swept FLAGS image. */
static unsigned long compute_cksum(void)
{
    unsigned long h = 0x811c9dc5UL;
    int k, i, nbits = (g_form == F_IRETD) ? 22 : 16;
    /* A: CS classification */
    g_fl_img = 0x0002u;
    for (k = 0; k < NTEST_DESC; k++) {
        if (is_fb_access((unsigned char)k)) continue;
        g_cs_img = (unsigned short)((TBASE + k) << 3);          /* RPL 0 (same level) */
        run_one(); h = fold_out(h);
    }
    /* A-specials (RPL 0, no outer-path RPL>0): null #GP(0), data-as-CS #GP(sel),
     * beyond-GDT #GP(sel), SEL_CODE0 legal anchor. */
    {
        static const unsigned short sp[] = { 0x0000, SEL_DATA0, 0xFFF8, SEL_CODE0 };
        for (i = 0; i < 4; i++) { g_cs_img = sp[i]; run_one(); h = fold_out(h); }
    }
    /* B: FLAGS mask — each single bit, then random images, over the good CS. */
    g_cs_img = SEL_CODE0;
    for (i = 0; i < nbits; i++) { g_fl_img = fl_sane(1ul << i); run_one(); h = fold_out(h); }
    for (i = 0; i < NPRNG; i++) { g_fl_img = fl_sane(rand_fl()); run_one(); h = fold_out(h); }
    return h;
}

static void compute_sweep(void)
{
    int k, i, nbits = (g_form == F_IRETD) ? 22 : 16;
    unsigned n = g_count ? g_count : 8;
    g_fl_img = 0x0002u;
    for (k = 0; k < NTEST_DESC; k += 16) {
        if (is_fb_access((unsigned char)k)) continue;
        g_cs_img = (unsigned short)((TBASE + k) << 3);
        run_one();
    }
    {
        static const unsigned short sp[] = { 0x0000, SEL_DATA0, 0xFFF8, SEL_CODE0 };
        for (i = 0; i < 4; i++) { g_cs_img = sp[i]; run_one(); }
    }
    g_cs_img = SEL_CODE0;
    for (i = 0; i < nbits; i++) { g_fl_img = fl_sane(1ul << i); run_one(); }
    for (i = 0; i < (int)n; i++) { g_fl_img = fl_sane(rand_fl()); run_one(); }
}

void run_suite(void)
{
    for (g_form = 0; g_form < NFORMS; g_form++) {
        g_rng = 0x12345678UL;
        if (g_sweep) compute_sweep();
        else         g_results[g_form] = compute_cksum();
    }
}

/* ---- table / stub builders (real mode, as tcpucsf) --------------------- */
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
