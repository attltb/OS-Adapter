/*
 * tools/tests/tcpupmf.c
 *
 * Protected-mode segment-load FAULTS — the CLS_PMF arm of the TESTCPU oracle
 * (Stage 6b).  Loading a segment register from a bad selector in PM raises a
 * synchronous fault (#GP / #NP / #SS / #TS) whose vector + error code are part
 * of the architectural behaviour; this engine exercises that.
 *
 * Built on the 6a PM16 machinery (GDT seeded with all 256 access-byte values,
 * real->PM16->real transition stub), with a PM IDT whose gates point at SMC
 * fault-capture handlers: each vector's handler records the vector (+ error code
 * for the error-code faults), redirects the resume IP to the epilogue and IRETs
 * — the PM analogue of the real-mode IVT capture in testcpu_common.h.
 *
 * SAFETY: only ES/FS/GS are loaded (never DS/SS/CS), so a faulting or null load
 * never corrupts the C environment the suite runs in.  Forms: MOV ES/FS/GS,bx
 * and LES/LFS/LGS bx,[si].  The selector is swept over every descriptor x RPL +
 * a random sweep; fold = ES + FS + GS + BX + fault vector + error code.
 *
 * Two run modes, host-selected at the BREAK (`chk-cmd testcpu-cfg`, same
 * protocol as tcpupm16): checksum (full case set, FNV fold per form) and
 * sweep (reduced set, each case bracketed by the verify markers for the
 * marker-bounded jit-vs-HV differential — chk-cmd jit-markverify on).
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables ------------------------------------------------- */
#define NTEST_DESC 256
#define TBASE      8
#define GDT_ENTS   (TBASE + NTEST_DESC)
#define LDT_GDT_IDX 3                      /* free GDT slot (1=code16, 2=data16) */
#define LDT_SEL    (LDT_GDT_IDX << 3)      /* selector LLDT'd into LDTR (=0x18)  */
static unsigned char  g_gdt[GDT_ENTS * 8];
/* Bounded LDT, LLDT'd before the suite runs.  Without it the LDTR keeps its
 * real-mode reset state (base=0, limit=0xFFFF), so a random TI=1 selector from
 * rand_operand() reads VOLATILE low memory (IVT/BDA/live data) as a descriptor
 * — under a backend presenting the architectural LDTR reset (limit 0xFFFF, e.g.
 * KVM) es then loads garbage that VARIES run-to-run, making the cksum flaky on
 * BOTH jit and native HW (each leg samples different undefined memory).
 * Mirroring the GDT into a bounded LDT makes every TI=1 query deterministic
 * (defined descriptor within limit, #GP beyond).  Mirrors the tcpupmc fix. */
static unsigned char  g_ldt[GDT_ENTS * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

/* ---- SMC inputs / outputs ---------------------------------------------- */
static unsigned short g_sel;
static unsigned char  g_farptr[4];        /* [offset16][selector16] for LxS     */
static unsigned short g_out_es, g_out_fs, g_out_gs, g_out_bx;
static unsigned short g_pmfvec;           /* fault vector (0xFFFF = none)        */
static unsigned short g_pmferr;           /* fault error code                   */
static unsigned short g_pmresume;         /* epilogue offset (fault resume IP)   */
static unsigned long  g_results[16];
static unsigned g_sweep, g_count;         /* run mode + per-form random count (set in main before
                                           * build_handlers, which sweep-gates a fault-entry marker) */

static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);       d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);        d[3] = (unsigned char)((base >> 8) & 0xFF);
    d[4] = (unsigned char)((base >> 16) & 0xFF); d[5] = access;
    d[6] = (unsigned char)((flags & 0xF0) | ((limit >> 16) & 0x0F));
    d[7] = (unsigned char)((base >> 24) & 0xFF);
}
static void set_gate(unsigned char *g, unsigned short off, unsigned short sel, unsigned char type)
{
    g[0] = (unsigned char)(off & 0xFF);  g[1] = (unsigned char)(off >> 8);
    g[2] = (unsigned char)(sel & 0xFF);  g[3] = (unsigned char)(sel >> 8);
    g[4] = 0; g[5] = type; g[6] = 0; g[7] = 0;
}
static void put_pseudo(unsigned char *p, unsigned long limit, unsigned long linbase)
{
    p[0] = (unsigned char)(limit & 0xFF);          p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);        p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}

/* ---- PM IDT fault-capture handlers (SMC) ------------------------------- */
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
        /* sweep: an END marker (E6 E9 = OUT 0xE9,AL) at the handler entry closes the
         * marker-bounded region AT the fault-delivery point — a faulting template never
         * reaches the post-template END, so it ends its region here (exception frame
         * live), and the host snapshots jit-vs-HV delivery.  Register-transparent.
         * Checksum mode omits it. */
        if (g_sweep) { g_pmhandler[n++] = 0xE6; g_pmhandler[n++] = 0xE9; }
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

/* ---- PM-entry SMC stub: real -> PM16 -> run_suite() -> real ------------ */
/* ★실모드 IDTR 복원.  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리키면 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽는다 (HV 골든 레그 DELIVERY_EV/EMULATION 내부 오류 —
 *   타이밍에 따라 간헐적).  tcpupmi 와 같은 복원 — limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]   patch @4  */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]   patch @9  */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,  /* 11: set CR0.PE */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20 */
    0xB8, 0x10, 0x00,                   /* 24: mov ax,0x10 */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 27: mov ds/es/ss,ax */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34 */
    0xFF, 0xD0,                         /* 36: call ax */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,  /* 38: clear CR0.PE */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49 */
    0x8C, 0xC8,                         /* 51: mov ax,cs */
    0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0, /* 53: mov ds/es/ss,ax */
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62 */
    0xFB, 0xC3,                         /* 64: sti; ret */
};
static unsigned char g_stub[96];

/* ---- SMC test executor (runs in PM16) ---------------------------------- */
static unsigned char g_codebuf[64];
static unsigned char g_pro[32];   static int g_pro_len;
static unsigned char g_epi[32];   static int g_epi_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

static void build_engine(void)
{
    int n = 0;
    emit(g_pro, &n, 0xB8); emit(g_pro, &n, 0x10); emit(g_pro, &n, 0x00);  /* mov ax,0x10 */
    emit(g_pro, &n, 0x8E); emit(g_pro, &n, 0xC0);                         /* mov es,ax */
    emit(g_pro, &n, 0x8E); emit(g_pro, &n, 0xE0);                         /* mov fs,ax */
    emit(g_pro, &n, 0x8E); emit(g_pro, &n, 0xE8);                         /* mov gs,ax */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x1E);                         /* mov bx,[g_sel] */
    w16(&g_pro[n], (unsigned)(void *)&g_sel); n += 2;
    emit(g_pro, &n, 0xBE);                                                /* mov si,&g_farptr */
    w16(&g_pro[n], (unsigned)(void *)g_farptr); n += 2;
    g_pro_len = n;

    n = 0;
    emit(g_epi, &n, 0x8C); emit(g_epi, &n, 0xC0);                         /* mov ax,es */
    emit(g_epi, &n, 0xA3); w16(&g_epi[n], (unsigned)(void *)&g_out_es); n += 2;
    emit(g_epi, &n, 0x8C); emit(g_epi, &n, 0xE0);                         /* mov ax,fs */
    emit(g_epi, &n, 0xA3); w16(&g_epi[n], (unsigned)(void *)&g_out_fs); n += 2;
    emit(g_epi, &n, 0x8C); emit(g_epi, &n, 0xE8);                         /* mov ax,gs */
    emit(g_epi, &n, 0xA3); w16(&g_epi[n], (unsigned)(void *)&g_out_gs); n += 2;
    emit(g_epi, &n, 0x89); emit(g_epi, &n, 0x1E);                         /* mov [g_out_bx],bx */
    w16(&g_epi[n], (unsigned)(void *)&g_out_bx); n += 2;
    emit(g_epi, &n, 0xC3);                                                /* ret */
    g_epi_len = n;
}

static void run_one(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    g_pmresume = (unsigned short)((unsigned)(void *)g_codebuf + n);   /* epilogue offset */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- per-instruction test (executed in PM16) --------------------------- */
#define NPRNG 2000


static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_out_es);
    h = fold(h, (unsigned long)g_out_fs);
    h = fold(h, (unsigned long)g_out_gs);
    h = fold(h, (unsigned long)g_out_bx);
    h = fold(h, (unsigned long)g_pmfvec);
    h = fold(h, (unsigned long)g_pmferr);
    return h;
}

static void set_sel(unsigned short s)
{
    g_sel = s;
    g_farptr[0] = 0x34; g_farptr[1] = 0x12;                 /* offset (LxS) */
    g_farptr[2] = (unsigned char)(s & 0xFF);
    g_farptr[3] = (unsigned char)(s >> 8);                  /* selector */
}

static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL;
    int k, rpl, i;
    for (k = 0; k < NTEST_DESC; k++)
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one(t->tmpl, t->tlen);
            h = fold_out(h);
        }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0004 };
        for (i = 0; i < 6; i++) { set_sel(sp[i]); run_one(t->tmpl, t->tlen); h = fold_out(h); }
    }
    for (i = 0; i < NPRNG; i++) {
        set_sel((unsigned short)rand_operand());
        run_one(t->tmpl, t->tlen);
        h = fold_out(h);
    }
    return h;
}

/* SWEEP: the codebuf carries E6 E9 (OUT 0xE9,AL) START/END markers around JUST the
 * template (body-bounding — see testcpu_engine.h / project_codepatch_bp_diff_methodology).
 * A faulting template (#GP/#NP/#SS/#TS on a bad selector) never reaches the post-template
 * END; instead build_handlers placed an END marker at each fault-handler ENTRY, so the
 * region closes at the delivery point with the exception frame live — the host then
 * snapshots jit-vs-HV fault delivery (vector + error code + pushed frame).  The
 * immediate-port OUT is register/flag-transparent (no AX/DX setup), so undef mask = 0 and
 * no DBG_VERIFY_UNDEF_PORT write.  Reduced case set — the mv replay makes each case ~3
 * orders slower than a checksum case. */
static void run_one_diff(const test_t *t)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* START marker (OUT 0xE9,AL) */
    for (i = 0; i < t->tlen;  i++) g_codebuf[n++] = t->tmpl[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* END marker (non-fault path) */
    g_pmresume = (unsigned short)((unsigned)(void *)g_codebuf + n);   /* fault resume = epilogue */
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    g_pmfvec = 0xFFFF; g_pmferr = 0;
    ((void (*)(void))(void *)g_codebuf)();
}

static void compute_sweep(const test_t *t)
{
    int k, rpl, i;
    unsigned n = g_count ? g_count : 8;
    /* every 16th access byte x 4 RPLs (the full 256 set is the checksum's) */
    for (k = 0; k < NTEST_DESC; k += 16)
        for (rpl = 0; rpl < 4; rpl++) {
            set_sel((unsigned short)(((TBASE + k) << 3) | rpl));
            run_one_diff(t);
        }
    {
        static const unsigned short sp[] = { 0x0000, 0x0008, 0x0010, 0xFFF8, 0x0007, 0x0004 };
        for (i = 0; i < 6; i++) { set_sel(sp[i]); run_one_diff(t); }
    }
    for (i = 0; i < (int)n; i++) {
        set_sel((unsigned short)rand_operand());
        run_one_diff(t);
    }
}

#include "testcpu_table_pmf.inc"

/* LLDT LDT_SEL — load the LDTR from a self-modifying blob (PM16, CPL0). */
static const unsigned char g_lldt_tmpl[] = {
    0xB8, (unsigned char)(LDT_SEL & 0xFF), (unsigned char)(LDT_SEL >> 8), /* mov ax,LDT_SEL */
    0x0F, 0x00, 0xD0,                                                     /* lldt ax        */
    0xC3,                                                                 /* ret            */
};
static unsigned char g_lldt_buf[16];
static void load_ldt(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_lldt_tmpl); i++) g_lldt_buf[i] = g_lldt_tmpl[i];
    ((void (*)(void))(void *)g_lldt_buf)();
}

void run_suite(void)
{
    int i;
    load_ldt();                    /* LDTR <- bounded LDT (deterministic TI=1 queries) */
    g_rng = 0x12345678UL;
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) {
            /* ★`nosweep` 폼은 «조용히» 빼지 않는다 (testcpu_engine.h 의 그 규율) —
             *   `mf_div0`: 언마스크 예외의 FCS 를 64 비트 실리콘은 0 으로 두고 우리는
             *   CS 를 적는다.  그 워드에서 HV 는 오라클이 아니다. */
            if (g_tests[i].nosweep) { e9s("[testcpu] "); e9s(g_tests[i].tag);
                                      e9s(" sweep-skip=hv-replay-cannot-hold-x87-ptrs\n"); }
            else compute_sweep(&g_tests[i]);
        }
        else         g_results[i] = compute_cksum(&g_tests[i]);
    }
}

/* ---- table / stub builders (real mode) --------------------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 */
    for (i = 0; i < NTEST_DESC; i++)
        set_desc(&g_gdt[(TBASE + i) * 8], 0ul,
                 (unsigned long)(0x1000u + i * 0x111u),
                 (unsigned char)i, (unsigned char)((i << 4) & 0xF0));
    /* GDT[LDT_GDT_IDX] = LDT descriptor (P=1, S=0, type=2), bounded to g_ldt;
     * mirror the GDT contents into the LDT so TI=1 selectors are deterministic
     * (defined within limit, #GP beyond) instead of reading undefined memory. */
    set_desc(&g_gdt[LDT_GDT_IDX * 8], g_linbase + (unsigned)(void *)g_ldt,
             (unsigned long)(sizeof(g_ldt) - 1), 0x82, 0x00);
    for (i = 0; i < (int)sizeof(g_ldt); i++) g_ldt[i] = g_gdt[i];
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
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);   /* snapshot point (real mode) */

    /* Run mode + count, set by the host (`chk-cmd testcpu-cfg`) while halted at
     * the BREAK: bit15 sweep/checksum, bits14..0 per-form random count. */
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    build_tables();
    build_handlers();
    build_engine();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep" : " prng="); if (!g_sweep) e9hex(NPRNG, 4); e9c('\n');

    /* Freeze virtual time across the PM excursion.  The suite runs thousands of
     * intercepted #GP faults with interrupts disabled; without this the
     * unserviced virtual-timer (PIT) IRQ backlog stalls the hypervisor's tick
     * catch-up.  tsc_pause stops the guest-clock timers from firing for the
     * duration.  RESUME must balance PAUSE (emitted right after the excursion). */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();      /* real -> PM16 -> run_suite -> real */
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
}
