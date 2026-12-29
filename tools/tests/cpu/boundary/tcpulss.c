/*
 * tools/tests/tcpulss.c
 *
 * LSS (0F B2 /r) far-pointer load exerciser — the CLS_LSS arm of the TESTCPU
 * oracle.  Verifies that ih_lss correctly loads SS:reg from a memory far
 * pointer: the SELECTOR, the descriptor CACHE (base/limit/B/attr), and the
 * destination register (incl. 16-op upper-half preservation of EBP).
 *
 * Why a dedicated harness (deferred from pmf): loading SS clobbers the stack,
 * and SS-load FAULT classification is delegated to the VM (only a VALID SS load
 * stays in-jit).  So this can't ride pmf's all-selector × RPL sweep (which
 * is built around recoverable #GP capture for ES/FS/GS).  Instead it (1) sweeps
 * VALID data descriptors only (RPL=DPL=CPL=0), and (2) saves/restores SS:SP
 * around the form (the tcpus32 pattern).
 *
 * Capture timing matters: the loaded SS is TRANSIENT (the epilogue restores
 * SS=data16 so the C stack survives).  The checksum reads g_out_ss / g_out_ebp
 * BEFORE the restore.  For the marker-bounded sweep the VERIFY_END marker is
 * emitted INSIDE the codebuf right after the LSS — so the region differential
 * captures the loaded SS descriptor, not the restored data16.
 *
 * Real mode can't build the descriptor variety (B=1, flat), so this enters PM16
 * like tcpus32 / tcpupmf.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, DBG_* */

extern unsigned short read_cs(void);
#pragma aux read_cs = "mov ax, cs" value [ax] modify exact [ax];

/* ---- descriptor tables ------------------------------------------------- */
static unsigned char  g_gdt[8 * 8];        /* null, code16, data16, data32-flat, ... */
static unsigned char  g_idt[32 * 8];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;           /* COMseg<<4 */

static void set_desc(unsigned char *d, unsigned long base, unsigned long limit,
                     unsigned char access, unsigned char flags)
{
    d[0] = (unsigned char)(limit & 0xFF);          d[1] = (unsigned char)((limit >> 8) & 0xFF);
    d[2] = (unsigned char)(base & 0xFF);           d[3] = (unsigned char)((base >> 8) & 0xFF);
    d[4] = (unsigned char)((base >> 16) & 0xFF);   d[5] = access;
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
    p[0] = (unsigned char)(limit & 0xFF);           p[1] = (unsigned char)(limit >> 8);
    p[2] = (unsigned char)(linbase & 0xFF);         p[3] = (unsigned char)((linbase >> 8) & 0xFF);
    p[4] = (unsigned char)((linbase >> 16) & 0xFF); p[5] = (unsigned char)((linbase >> 24) & 0xFF);
}
static void w16(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)(v >> 8); }

/* ---- PM-entry SMC stub: real -> PM16 (SS=0x10) -> run_suite() -> real --- */
/* ★실모드 IDTR 복원 (2026-09-16).  PM 을 나온 뒤 `sti` 하는데 IDTR 이 여전히 PM IDT 를
 *   가리켜 첫 IRQ 가 PM 게이트 바이트를 IVT 로 읽었다 — 두 레그 다 `[testcpu] end` 뒤에
 *   `[garbage-exec] 0:2cc` 로 죽었다 (형제 tcpupmf/tcpupmi 가 2026-09-13 에 고친 그것).
 *   limit 0x3FF, base 0. */
static const unsigned char g_idtr_real[6] = { 0xFF, 0x03, 0, 0, 0, 0 };
static const unsigned char g_stub_tmpl[] = {
    0xFA,                               /*  0: cli                            */
    0x0F, 0x01, 0x16, 0x11, 0x11,       /*  1: lgdt [g_gdtr]      patch @4    */
    0x0F, 0x01, 0x1E, 0x22, 0x22,       /*  6: lidt [g_idtr]      patch @9    */
    0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0,  /* 11: cr0.PE=1          */
    0xEA, 0x33, 0x33, 0x08, 0x00,       /* 19: jmp 0x08:pm_entry  off @20     */
    /* pm_entry @24: */
    0xB8, 0x10, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,  /* 24: ds/es/ss=0x10 */
    0xB8, 0x55, 0x55,                   /* 33: mov ax,&run_suite  patch @34   */
    0xFF, 0xD0,                         /* 36: call ax                        */
    0x0F, 0x20, 0xC0, 0x24, 0xFE, 0x0F, 0x22, 0xC0,  /* 38: cr0.PE=0          */
    0xEA, 0x66, 0x66, 0x77, 0x77,       /* 46: jmp seg:real  off@47 seg@49    */
    /* real_entry @51: */
    0x8C, 0xC8, 0x8E, 0xD8, 0x8E, 0xC0, 0x8E, 0xD0,  /* 51: ds/es/ss=cs       */
    0x0F, 0x01, 0x1E, 0x44, 0x44,       /* 59: lidt [g_idtr_real] patch @62   */
    0xFB, 0xC3,                         /* 64: sti ; ret                      */
    0xF4,                               /* 66: hlt  (IDT catch-all)           */
};
static unsigned char g_stub[96];

/* ---- per-case inputs / recordings -------------------------------------- */
static unsigned long  g_in_ebp;            /* EBP seed (LSS16 preserves [31:16]) */
static unsigned char  g_farptr[6];         /* [offset32][selector16] for LSS     */
static unsigned short g_out_ss;            /* loaded SS selector                 */
static unsigned long  g_out_ebp;           /* loaded (E)BP (offset)              */
static unsigned short g_saved_sp;

/* valid SS candidates: RPL=DPL=CPL=0 data descriptors of varied shape.        */
static const unsigned short g_sels[] = { 0x10, 0x18, 0x20, 0x28 };
#define NSEL (int)(sizeof(g_sels) / sizeof(g_sels[0]))
static const unsigned long g_offs[] = {
    0x00000000UL, 0x00000001UL, 0x0000FFFFUL, 0x00010000UL,
    0x7FFFFFFFUL, 0xFFFFFFFFUL, 0x12345678UL, 0xFFFF0000UL,
};
#define NOFF (int)(sizeof(g_offs) / sizeof(g_offs[0]))

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_codebuf[112];
static unsigned char g_pro[64];   static int g_pro_len;
static unsigned char g_epi[64];   static int g_epi_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{ unsigned o = (unsigned)p; emit(b, n, (unsigned char)(o & 0xFF)); emit(b, n, (unsigned char)(o >> 8)); }

static unsigned g_sweep;       /* fwd: build_engine inlines the END marker only in sweep */

static void build_engine(void)
{
    int n = 0;
    /* prologue: save C regs, snapshot sp, seed EBP, point BX at the far ptr */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x55);                               /* push ebp     */
    emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57);                               /* push si; di  */
    emit(g_pro, &n, 0x89); emit(g_pro, &n, 0x26); emit_off(g_pro, &n, &g_saved_sp); /* mov [saved],sp */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x2E);        /* mov ebp,[..] */
    emit_off(g_pro, &n, &g_in_ebp);
    emit(g_pro, &n, 0xBB); emit_off(g_pro, &n, g_farptr);                       /* mov bx,&farptr */
    g_pro_len = n;

    n = 0;
    /* SWEEP: close the differential region right after the LSS (loaded SS is
     * transient — captured here before the data16 restore below) with an E6 E9
     * (OUT 0xE9,AL) END marker — body-bounding, register/flag-transparent so it
     * doesn't perturb the just-loaded SS/EBP (unlike the old outw 0x8A00 form which
     * had to reload AX).  The matching START marker is spliced before the template
     * by run_one_diff.  Omitted in checksum mode (no markverify reads it). */
    if (g_sweep) {
        emit(g_epi, &n, 0xE6); emit(g_epi, &n, 0xE9);                          /* OUT 0xE9,AL (END) */
    }
    emit(g_epi, &n, 0x8C); emit(g_epi, &n, 0xD0);                              /* mov ax,ss      */
    emit(g_epi, &n, 0xA3); emit_off(g_epi, &n, &g_out_ss);                      /* mov [out_ss],ax */
    emit(g_epi, &n, 0x66); emit(g_epi, &n, 0x89); emit(g_epi, &n, 0x2E);       /* mov [out_ebp],ebp */
    emit_off(g_epi, &n, &g_out_ebp);
    emit(g_epi, &n, 0xB8); emit(g_epi, &n, 0x10); emit(g_epi, &n, 0x00);        /* mov ax,0x10    */
    emit(g_epi, &n, 0x8E); emit(g_epi, &n, 0xD0);                              /* mov ss,ax      */
    emit(g_epi, &n, 0x8B); emit(g_epi, &n, 0x26); emit_off(g_epi, &n, &g_saved_sp); /* mov sp,[saved] */
    emit(g_epi, &n, 0x5F); emit(g_epi, &n, 0x5E);                              /* pop di; si     */
    emit(g_epi, &n, 0x66); emit(g_epi, &n, 0x5D);                              /* pop ebp        */
    emit(g_epi, &n, 0xC3);                                                     /* ret            */
    g_epi_len = n;
}

static void run_one(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];
    ((void (*)(void))(void *)g_codebuf)();
}

/* SWEEP variant: splice the START marker (E6 E9) right before the LSS template so the
 * body-bounded region opens just ahead of the instruction-under-test; g_epi already
 * carries the matching END marker right after it (built in build_engine under g_sweep),
 * so the host snapshots the loaded SS:descriptor while it is still live. */
static void run_one_diff(const unsigned char *tmpl, int tlen)
{
    int i, n = 0;
    for (i = 0; i < g_pro_len; i++) g_codebuf[n++] = g_pro[i];
    g_codebuf[n++] = 0xE6; g_codebuf[n++] = 0xE9;   /* START marker */
    for (i = 0; i < tlen;      i++) g_codebuf[n++] = tmpl[i];
    for (i = 0; i < g_epi_len; i++) g_codebuf[n++] = g_epi[i];   /* g_epi[0..1] = END marker (sweep) */
    ((void (*)(void))(void *)g_codebuf)();
}

/* ---- seeding ----------------------------------------------------------- */
static unsigned long rand_operand32(void) { return ((unsigned long)rand_operand() << 16) | rand_operand(); }

/* width = the operand size (2 = lss16: [off16][sel]; 4 = lss32: [off32][sel]) —
 * the selector sits right after the offset, so its byte position differs. */
static void seed_case(unsigned long off, unsigned short sel, int width)
{
    g_in_ebp = rand_operand32();
    g_farptr[0] = (unsigned char)off;         g_farptr[1] = (unsigned char)(off >> 8);
    if (width == 4) {
        g_farptr[2] = (unsigned char)(off >> 16); g_farptr[3] = (unsigned char)(off >> 24);
        g_farptr[4] = (unsigned char)sel;     g_farptr[5] = (unsigned char)(sel >> 8);
    } else {
        g_farptr[2] = (unsigned char)sel;     g_farptr[3] = (unsigned char)(sel >> 8);
    }
}

static unsigned long fold_out(unsigned long h)
{
    h = fold(h, (unsigned long)g_out_ss);
    h = fold(h, g_out_ebp);
    return h;
}

/* ---- per-form drivers (run in PM16) ------------------------------------ */
#define NPRNG 1500
static unsigned g_count;

static unsigned long compute_cksum(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL; int s, k, w = (t->tmpl[0] == 0x66) ? 4 : 2; unsigned i;
    for (s = 0; s < NSEL; s++) {
        for (k = 0; k < NOFF; k++) { seed_case(g_offs[k], g_sels[s], w); run_one(t->tmpl, t->tlen); h = fold_out(h); }
        for (i = 0; i < NPRNG; i++) { seed_case(rand_operand32(), g_sels[s], w); run_one(t->tmpl, t->tlen); h = fold_out(h); }
    }
    return h;
}

static void compute_sweep(const test_t *t)
{
    unsigned i, n = g_count ? g_count : LIGHT_N; int s, k, w = (t->tmpl[0] == 0x66) ? 4 : 2;
    for (s = 0; s < NSEL; s++) {
        for (k = 0; k < NOFF; k++) {
            seed_case(g_offs[k], g_sels[s], w);
            run_one_diff(t->tmpl, t->tlen);              /* START/END markers in the codebuf */
        }
        for (i = 0; i < n; i++) {
            seed_case(rand_operand32(), g_sels[s], w);
            run_one_diff(t->tmpl, t->tlen);
        }
    }
}

/* ---- form table -------------------------------------------------------- */
static const unsigned char t_lss16[] = { 0x0F, 0xB2, 0x2F };       /* lss bp,[bx]      */
static const unsigned char t_lss32[] = { 0x66, 0x0F, 0xB2, 0x2F }; /* o32 lss ebp,[bx] */
static const test_t g_tests[] = {
    { "lss16", t_lss16, 3, 0, 0, 0, 0 },
    { "lss32", t_lss32, 4, 0, 0, 0, 0 },
};
#define NTESTS (int)(sizeof(g_tests) / sizeof(g_tests[0]))
static unsigned long g_results[NTESTS];

void run_suite(void)
{
    int f;
    g_rng = 0x12345678UL;
    for (f = 0; f < NTESTS; f++) {
        if (g_sweep) compute_sweep(&g_tests[f]);
        else         g_results[f] = compute_cksum(&g_tests[f]);
    }
}

/* ---- table / stub builders (real mode) --------------------------------- */
static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[8],  g_linbase, 0xFFFFul,   0x9A, 0x00);  /* code16              sel 0x08 */
    set_desc(&g_gdt[16], g_linbase, 0xFFFFul,   0x92, 0x00);  /* data16 (C/DS/ES/SS) 0x10, B=0 */
    set_desc(&g_gdt[24], 0ul,       0xFFFFFul,  0x92, 0xC0);  /* data32 FLAT B=1 G=1  0x18    */
    set_desc(&g_gdt[32], g_linbase, 0x0FFFul,   0x92, 0x00);  /* data16 small limit   0x20    */
    set_desc(&g_gdt[40], g_linbase, 0xFFFFFul,  0x92, 0xC0);  /* data32 B=1 G=1 base!=0 0x28  */
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}
extern void run_suite(void);
static void build_stub(void)
{
    int i;
    unsigned base = (unsigned)(void *)g_stub;
    unsigned short hlt_off;
    for (i = 0; i < (int)sizeof(g_stub_tmpl); i++) g_stub[i] = g_stub_tmpl[i];
    w16(&g_stub[4],  (unsigned)(void *)g_gdtr);
    w16(&g_stub[9],  (unsigned)(void *)g_idtr);
    w16(&g_stub[20], base + 24);
    w16(&g_stub[34], (unsigned)(void *)run_suite);
    w16(&g_stub[47], base + 51);
    w16(&g_stub[49], read_cs());
    w16(&g_stub[62], (unsigned)(const void *)g_idtr_real);
    hlt_off = (unsigned short)(base + 66);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], hlt_off, 0x08, 0x8E);
}

void main(void)
{
    int i;
    unsigned cfg;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    build_tables();
    build_engine();
    build_stub();
    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep" : " prng="); if (!g_sweep) e9hex(NPRNG, 4); e9c('\n');
    ((void (*)(void))(void *)g_stub)();
    if (!g_sweep) {
        for (i = 0; i < NTESTS; i++) {
            e9s("[testcpu] "); e9s(g_tests[i].tag); e9s(" cksum=");
            e9hex(g_results[i], 8); e9c('\n');
        }
    }
    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
}
