/*
 * tools/tests/tcpusse.c
 *
 * SSE/SSE2 correctness exerciser — the CLS_SSE arm of the TESTCPU oracle
 * (DESIGN-TESTCPU-ORACLE §4).  Same VM-vs-jit deterministic-checksum principle as
 * the x87/MMX engines, but the operands and results live in the XMM registers,
 * so the engine seeds XMM0..XMM7 with MOVUPS from a scratch array, runs the SSE
 * op, and captures the state with FXSAVE.  The checksum folds the 128-byte XMM
 * register area of that image plus the MXCSR control bits, and MASKS the
 * address/history fields (FIP/FDP/FOP) and the sticky exception flags (which are
 * undefined-by-construction differences).
 *
 * SSE requires CR4.OSFXSR=1 and CR0.EM=0 (no FPU-emulation trap); DOS leaves
 * OSFXSR clear, so main() runs a one-shot enable_sse() that clears CR0.EM/TS and
 * sets CR4.OSFXSR/OSXMMEXCPT before any XMM instruction executes.  This is legal
 * from a real-mode .COM because real mode runs at CPL 0.
 *
 * FXSAVE needs a 16-byte-aligned operand, so the 512-byte image is carved out of
 * an over-allocated buffer at a 16-aligned offset computed at startup.
 *
 * NB: the JIT does not implement SSE yet, so these forms fall back to the
 * VM (VM-assisted) — this builds the SSE catalog + deterministic goldens and the
 * masking/alignment infrastructure; real jit-vs-SSE verification follows once
 * the JIT grows SSE.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- XMM input seed + saved image -------------------------------------- */
static unsigned char g_xmmval[128 + 16]; /* 8 × 128-bit XMM seed values (+16: 정렬 폼의 16 정렬 여유) */
static unsigned char g_fxbuf[512 + 15];  /* over-allocated; 16-aligned view    */
static unsigned      g_fxoff;            /* 16-aligned offset of the FXSAVE area */

/* ---- one-shot SSE enable (clear CR0.EM/TS, set CR4.OSFXSR/OSXMMEXCPT) --- */
static const unsigned char g_enable_sse[] = {
    0x0F, 0x20, 0xC0,                   /* mov eax,cr0                         */
    0x66, 0x83, 0xE0, 0xF3,             /* and eax,~(EM|TS)  (0xFFFFFFF3)      */
    0x0F, 0x22, 0xC0,                   /* mov cr0,eax                         */
    0x0F, 0x20, 0xE0,                   /* mov eax,cr4                         */
    0x66, 0x0D, 0x00, 0x06, 0x00, 0x00, /* or  eax,0x600  (OSFXSR|OSXMMEXCPT)  */
    0x0F, 0x22, 0xE0,                   /* mov cr4,eax                         */
    0xC3,                               /* ret                                 */
};
static unsigned char g_enbuf[32];

static void enable_sse(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_enable_sse); i++) g_enbuf[i] = g_enable_sse[i];
    ((void (*)(void))(void *)g_enbuf)();
}

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[128];  static int g_pro_len;
static unsigned char g_epi[32];   static int g_epi_len;
/* ★§c2-gpr (DESIGN-P4-CLASS C2) — GPR/EFLAGS 결과 폼 (MOVD r32,xmm · PMOVMSKB · CVT*2SI · COMISS …) 을 위해
 *   에필로그가 EAX · ECX 와 (체크섬 판만) EFLAGS 를 g_gout 에 받는다.  스윕의 가벼운 에필로그는 레지스터만 —
 *   플래그는 살아 있는 RFLAGS 로 대조된다 (testcpu_engine.h 규약). */
static unsigned char g_epi_light[32]; static int g_epi_light_len;
static unsigned long g_gout[3];          /* [0] EAX · [1] ECX · [2] EFLAGS */

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    unsigned a = (unsigned)(void *)g_gout;
    emit(b, &n, 0x0F); emit(b, &n, 0xAE);                  /* fxsave [g_fxoff] */
    emit(b, &n, 0x06);
    emit(b, &n, (unsigned char)(g_fxoff & 0xFF));
    emit(b, &n, (unsigned char)(g_fxoff >> 8));
    if (with_flags) { emit(b, &n, 0x66); emit(b, &n, 0x9C); }      /* pushfd (먼저 — mov 는 플래그를 안 건드리지만 순서를 고정) */
    emit(b, &n, 0x66); emit(b, &n, 0xA3);                  /* mov [g_gout+0],eax */
    emit(b, &n, (unsigned char)(a & 0xFF)); emit(b, &n, (unsigned char)(a >> 8));
    emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, 0x0E);   /* mov [g_gout+4],ecx */
    emit(b, &n, (unsigned char)((a + 4u) & 0xFF)); emit(b, &n, (unsigned char)((a + 4u) >> 8));
    if (with_flags) {                                      /* pop dword [g_gout+8] */
        emit(b, &n, 0x66); emit(b, &n, 0x8F); emit(b, &n, 0x06);
        emit(b, &n, (unsigned char)((a + 8u) & 0xFF)); emit(b, &n, (unsigned char)((a + 8u) >> 8));
    }
    emit(b, &n, 0xC3);                                     /* ret */
    return n;
}

static void build_engine(void)
{
    int n = 0, k;
    g_fxoff = ((unsigned)(void *)g_fxbuf + 15u) & ~15u;
    for (k = 0; k < 8; k++) {                              /* movups xmmK,[g_xmmval+k*16] */
        unsigned off = (unsigned)(void *)g_xmmval + (unsigned)(k * 16);
        emit(g_pro, &n, 0x0F); emit(g_pro, &n, 0x10);
        emit(g_pro, &n, (unsigned char)(0x06 + k * 8));   /* ModRM: reg=xmmK, rm=[disp16] */
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    for (k = 0; k < 8; k++) {                              /* movq mmK,[g_xmmval+k*8] — MMX 원천 폼 (CVTPI2PS · MOVQ2DQ) */
        unsigned off = (unsigned)(void *)g_xmmval + (unsigned)(k * 8 + 64);
        emit(g_pro, &n, 0x0F); emit(g_pro, &n, 0x6F);
        emit(g_pro, &n, (unsigned char)(0x06 + k * 8));
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    {   unsigned off = (unsigned)(void *)g_xmmval;         /* mov eax,[seed] · mov ecx,[seed+4] — GPR 원천 폼 */
        emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1);
        emit(g_pro, &n, (unsigned char)(off & 0xFF)); emit(g_pro, &n, (unsigned char)(off >> 8));
        off += 4u;
        emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x0E);
        emit(g_pro, &n, (unsigned char)(off & 0xFF)); emit(g_pro, &n, (unsigned char)(off >> 8)); }
    g_pro_len = n;

    g_epi_len = build_epi(g_epi, 1);
    g_epi_light_len = build_epi(g_epi_light, 0);
}


/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       2000          /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N_SLOW   /* sweep: few cases (SSE → VM, slow) */


static const unsigned char g_pat[] = { 0x00, 0xFF, 0x01, 0x80, 0x7F, 0xAA, 0x55, 0x10 };
/* NSPECIAL bakes in the LIGHT policy: uniform-byte patterns fill every XMM reg
 * identically (swap-blind) → the diff sweep skips them (0), heavy runs all. */
#define NSPECIAL       (int)(sizeof(g_pat))   /* checksum: uniform-byte patterns */
#define NSPECIAL_SWEEP 0                       /* sweep skips */

static void seed_special(int r)
{
    int i;
    for (i = 0; i < 128; i++) g_xmmval[i] = g_pat[r];
}
/* A round of random IEEE-754 floats/doubles bias toward usable magnitudes by
 * forcing moderate exponents, so divides/sqrts produce defined finite results
 * across most lanes (the byte-pattern rounds cover the raw-bits corner cases). */
static void seed_random(void)
{
    int i;
    for (i = 0; i < 128; i += 2) {
        unsigned short w = rand_operand();
        g_xmmval[i] = (unsigned char)(w & 0xFF);
        g_xmmval[i + 1] = (unsigned char)(w >> 8);
    }
    /* tame the float32 exponents (bytes 3,7,11,15 of each 16) and float64
     * exponents (high byte of each 8) toward the 2^0 range to avoid all-inf */
    for (i = 0; i < 128; i += 16) {
        g_xmmval[i + 3]  = (unsigned char)(0x3E + (g_xmmval[i + 3] & 1));
        g_xmmval[i + 7]  = (unsigned char)(0x3E + (g_xmmval[i + 7] & 1));
        g_xmmval[i + 11] = (unsigned char)(0x3E + (g_xmmval[i + 11] & 1));
        g_xmmval[i + 15] = (unsigned char)(0x3F + (g_xmmval[i + 15] & 1));
    }
}

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    unsigned char *img = (unsigned char *)g_fxoff;   /* fxsave wrote to this near-offset */
    unsigned short mxcsr;
    int i;
    (void)t;
    /* XMM0..XMM7 occupy bytes 160..287 of the FXSAVE image */
    for (i = 160; i < 288; i += 2)
        h = fold(h, (unsigned long)(img[i] | (img[i + 1] << 8)));
    /* MXCSR (offset 24): keep rounding/mask/flush-control, mask the sticky
     * exception flags (bits 0..5) which are undefined-by-construction diffs */
    mxcsr = (unsigned short)(img[24] | (img[25] << 8));
    h = fold(h, (unsigned long)(mxcsr & 0xFFC0u));
    h = fold(h, (unsigned long)g_fault_vec);
    /* §c2-gpr — MM0-7 (가수 8 B · 바이트 32+16k) · EAX · ECX · EFLAGS (산술 여섯) */
    for (i = 0; i < 8; i++) {
        int j;
        for (j = 0; j < 8; j += 2)
            h = fold(h, (unsigned long)(img[32 + i * 16 + j] | (img[32 + i * 16 + j + 1] << 8)));
    }
    h = fold(h, g_gout[0] & 0xFFFFUL); h = fold(h, g_gout[0] >> 16);
    h = fold(h, g_gout[1] & 0xFFFFUL); h = fold(h, g_gout[1] >> 16);
    h = fold(h, g_gout[2] & 0x08D5UL);
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★모드 드라이버(pm/tcpuc32*.c 등)가 다른 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_sse.inc"
#endif
#include TESTCPU_TABLE

#define ENGINE_SETUP enable_sse   /* one-shot CR0.EM/TS clear + CR4.OSFXSR before any XMM op */
/* ★[disp16] 폼의 절대 주소 = 16 정렬된 XMM 시드 (정렬 요구 폼이 #GP 를 안 낸다) */
#define RND_ABS16_VALUE() ((long)(((unsigned)(void *)g_xmmval + 15u) & ~15u))
#include "testcpu_engine.h"   /* shared run_one / run_test / main (seed_special/seed_random hooks) */

