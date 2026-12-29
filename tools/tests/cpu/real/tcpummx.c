/*
 * tools/tests/tcpummx.c
 *
 * MMX correctness exerciser — the CLS_MMX arm of the TESTCPU oracle (Stage 5).
 * The MMX registers MM0-MM7 alias the x87 ST mantissas, so the engine seeds
 * them with MOVQ from a scratch array, runs the MMX op, and captures the state
 * with FNSAVE — the ST register area of that image holds the 8 MMX registers
 * (with the x87 exponent/sign bytes forced to 0xFFFF by MMX use).  The checksum
 * folds that 80-byte register area, the six GPRs the GPR forms read/write
 * (MOVD · PINSRW · PEXTRW · PMOVMSKB — seeded from g_gin, captured to g_gout)
 * and the seed array itself (the store forms — MOVQ/MOVD/MOVNTQ [m] — land there).
 *
 * As with x87, the JIT has no MMX yet, so these fall back to the VM
 * (VM-assisted) — this builds the MMX catalog + deterministic goldens.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

static unsigned char g_mmval[64];   /* 8 × 64-bit MMX seed values */
static unsigned char g_fpimg[94];   /* FNSAVE image */
static unsigned long g_gin[6];      /* EAX EBX ECX EDX ESI EDI — seeded before the op */
static unsigned long g_gout[6];     /* … captured after it */

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[128];  static int g_pro_len;   /* emms + 8 movq + gpr seed ≈ 76 */
static unsigned char g_epi[64];   static int g_epi_len;   /* fnsave + gpr capture ≈ 39 */
/* No EFLAGS image in this epilogue (fnsave only, no pushf) → the diff sweep's light
 * epilogue is identical to the full one. */
#define g_epi_light     g_epi
#define g_epi_light_len g_epi_len

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
/* 66 <op> <modrm> [disp16] — a 32-bit GPR load/store through an absolute address (16-bit code). */
static void emit66_abs(unsigned char *b, int *n, unsigned char op, unsigned char modrm, const void *p)
{
    unsigned off = (unsigned)(void *)p;
    emit(b, n, 0x66); emit(b, n, op); emit(b, n, modrm);
    emit(b, n, (unsigned char)(off & 0xFF)); emit(b, n, (unsigned char)(off >> 8));
}

static void build_engine(void)
{
    int n = 0, k;
    emit(g_pro, &n, 0x0F); emit(g_pro, &n, 0x77);          /* emms */
    for (k = 0; k < 8; k++) {                              /* movq mmK, [g_mmval+k*8] */
        unsigned off = (unsigned)(void *)g_mmval + (unsigned)(k * 8);
        emit(g_pro, &n, 0x0F); emit(g_pro, &n, 0x6F);
        emit(g_pro, &n, (unsigned char)(0x06 + k * 8));    /* ModRM: reg=mmK, rm=[disp16] */
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    /* GPRs — ESI/EDI are the caller's (push here, pop in the epilogue); EAX..EDI from g_gin */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x56);          /* push esi */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x57);          /* push edi */
    emit66_abs(g_pro, &n, 0x8B, 0x06, &g_gin[0]);          /* mov eax,[..] */
    emit66_abs(g_pro, &n, 0x8B, 0x1E, &g_gin[1]);          /* mov ebx,[..] */
    emit66_abs(g_pro, &n, 0x8B, 0x0E, &g_gin[2]);          /* mov ecx,[..] */
    emit66_abs(g_pro, &n, 0x8B, 0x16, &g_gin[3]);          /* mov edx,[..] */
    emit66_abs(g_pro, &n, 0x8B, 0x36, &g_gin[4]);          /* mov esi,[..] */
    emit66_abs(g_pro, &n, 0x8B, 0x3E, &g_gin[5]);          /* mov edi,[..] */
    g_pro_len = n;

    n = 0;
    {
        unsigned off = (unsigned)(void *)g_fpimg;
        emit(g_epi, &n, 0xDD); emit(g_epi, &n, 0x36);      /* fnsave [g_fpimg] */
        emit(g_epi, &n, (unsigned char)(off & 0xFF));
        emit(g_epi, &n, (unsigned char)(off >> 8));
    }
    emit66_abs(g_epi, &n, 0x89, 0x06, &g_gout[0]);         /* mov [..],eax */
    emit66_abs(g_epi, &n, 0x89, 0x1E, &g_gout[1]);         /* mov [..],ebx */
    emit66_abs(g_epi, &n, 0x89, 0x0E, &g_gout[2]);         /* mov [..],ecx */
    emit66_abs(g_epi, &n, 0x89, 0x16, &g_gout[3]);         /* mov [..],edx */
    emit66_abs(g_epi, &n, 0x89, 0x36, &g_gout[4]);         /* mov [..],esi */
    emit66_abs(g_epi, &n, 0x89, 0x3E, &g_gout[5]);         /* mov [..],edi */
    emit(g_epi, &n, 0x66); emit(g_epi, &n, 0x5F);          /* pop edi */
    emit(g_epi, &n, 0x66); emit(g_epi, &n, 0x5E);          /* pop esi */
    emit(g_epi, &n, 0xC3);                                 /* ret */
    g_epi_len = n;
}


/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       2000          /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N_SLOW   /* sweep: few cases (MMX → VM, slow) */


static const unsigned char g_mmpat[] = { 0x00, 0xFF, 0x01, 0x80, 0x7F, 0xAA, 0x55, 0x10 };
/* NSPECIAL bakes in the LIGHT policy: uniform-byte patterns fill every MMX reg
 * identically (swap-blind) → the diff sweep skips them (0), heavy runs all. */
#define NSPECIAL       (int)(sizeof(g_mmpat))   /* checksum: uniform-byte patterns */
#define NSPECIAL_SWEEP 0                         /* sweep skips */

static void seed_special(int r)
{
    int i;
    unsigned long v = (unsigned long)g_mmpat[r] * 0x01010101UL;
    for (i = 0; i < 64; i++) g_mmval[i] = g_mmpat[r];
    for (i = 0; i < 6; i++) g_gin[i] = v;
}
static void seed_random(void)
{
    int i;
    for (i = 0; i < 64; i += 2) {
        unsigned short w = rand_operand();
        g_mmval[i] = (unsigned char)(w & 0xFF);
        g_mmval[i + 1] = (unsigned char)(w >> 8);
    }
    for (i = 0; i < 6; i++) {
        unsigned long hi = rand_operand();
        g_gin[i] = (hi << 16) | rand_operand();
    }
}

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    int i;
    (void)t;
    /* the 8 MMX registers live in the ST area, bytes 14..93 */
    for (i = 14; i < 94; i += 2)
        h = fold(h, (unsigned long)(g_fpimg[i] | (g_fpimg[i + 1] << 8)));
    for (i = 0; i < 6; i++) {                    /* GPR forms — both halves */
        h = fold(h, g_gout[i] & 0xFFFFUL);
        h = fold(h, (g_gout[i] >> 16) & 0xFFFFUL);
    }
    for (i = 0; i < 64; i += 2)                  /* store forms land in the seed array */
        h = fold(h, (unsigned long)(g_mmval[i] | (g_mmval[i + 1] << 8)));
    h = fold(h, (unsigned long)g_fault_vec);
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★모드 드라이버(pm/tcpuc32*.c 등)가 다른 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_mmx.inc"
#endif
#include TESTCPU_TABLE

/* ★[disp16] 폼의 절대 주소 = MMX 시드 배열 (읽기는 무작위 시드, 저장은 그 위에 — 결정적) */
#define RND_ABS16_VALUE() ((long)(unsigned)(void *)g_mmval)
#include "testcpu_engine.h"   /* shared run_one / run_test / main (seed_special/seed_random hooks) */

