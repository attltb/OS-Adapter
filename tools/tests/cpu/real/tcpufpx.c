/*
 * tools/tests/tcpufpx.c
 *
 * x87 integer-bridge correctness exerciser — the CLS_FPX arm of the TESTCPU
 * oracle (Stage 5).  These are the x87 instructions that cross the FPU/integer
 * boundary, which the pure FPU-stack engine (tcpufpu.c) can't reach:
 *
 *   FILD m16/m32/m64        integer memory  -> FPU stack
 *   FIST/FISTP m16/m32/m64  FPU stack       -> integer memory
 *   FLDCW  m16              control word    <- memory  (rounding/precision/masks)
 *   FNSTCW m16              control word    -> memory
 *   FCMOVcc st0,sti         move gated by the *integer* EFLAGS (CF/ZF/PF)
 *   FCOMI/FCOMIP/FUCOMI[P]  compare, result to the *integer* EFLAGS (ZF/PF/CF)
 *
 * So the engine adds, around the usual FPU-stack seed + FNSAVE capture:
 *   - an integer scratch window addressed via [bx] (FILD input / FIST + FNSTCW
 *     output / FLDCW input),
 *   - a per-round control word loaded with FLDCW in the prologue (so the
 *     rounding mode varies — exercises FIST rounding — and FNSTCW has something
 *     non-trivial to store),
 *   - an integer-flags input set with SAHF (FCMOVcc / FCOMI conditions),
 *   - an EFLAGS capture with PUSHF in the epilogue (FCOMI result).
 * The checksum folds all of it (FCW, FSW C-codes, ST area, integer scratch,
 * the CF/PF/ZF of the captured EFLAGS, fault vector), with the history/undefined
 * fields masked as in tcpufpu.c.
 *
 * NB: the JIT has no x87 yet, so these fall back to the VM (VM-assisted)
 * — this builds the catalog + deterministic goldens.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- FPU stack seed + integer bridge state + saved image --------------- */
static double         g_fpval[8];     /* seeded operands loaded onto the stack   */
/* ★★정수 창 — FILD 입력 / FIST·FNSTCW 출력.  ★**env 저장 폼**이
 * 여기 쓴다: o32 FNSAVE 가 **108 바이트**다 — 창이 그보다 작으면 그 폼이
 * 조용히 이웃 정적을 넘어 쓴다.
 * ★★자리를 **둘로 나눈다**: `0..7` 은 정수 창(FILD/FIST 가 경계값으로 씨드한다),
 *   `16..123` 은 **env 입력 창**(적재 폼이 `[bx+16]` 으로 읽는다).  겹치면 정수
 *   경계값 씨드와 env 씨드가 서로를 지운다.  o32 FRSTOR 가 108 B 라 16+108=124. */
static unsigned char  g_iscratch[128];
static unsigned short g_cwseed;       /* control word loaded by the prologue     */
static unsigned char  g_ahflags;      /* SAHF source (integer flags input)       */
static unsigned char  g_fpimg[94];    /* FNSAVE image (16-bit real-mode format)  */
static unsigned short g_eflags_out;   /* PUSHF capture (FCOMI result)            */

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[80];   static int g_pro_len;
static unsigned char g_epi[16];   static int g_epi_len;
static unsigned char g_epi_light[16];  static int g_epi_light_len;  /* diff sweep: no EFLAGS store */

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

/* Epilogue: [pushf; pop ax; mov [g_eflags_out],ax] fnsave [g_fpimg]; ret.
 * with_flags=0 (g_epi_light, diff sweep) omits the integer-EFLAGS capture (FCOMI result),
 * leaving those flags in the live RFLAGS so no flags image lands in memory. */
static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) {   /* pushf; pop ax; mov [g_eflags_out],ax */
        unsigned off = (unsigned)(void *)&g_eflags_out;
        emit(b, &n, 0x9C); emit(b, &n, 0x58);
        emit(b, &n, 0xA3);
        emit(b, &n, (unsigned char)(off & 0xFF));
        emit(b, &n, (unsigned char)(off >> 8));
    }
    {   /* fnsave [g_fpimg] */
        unsigned off = (unsigned)(void *)g_fpimg;
        emit(b, &n, 0xDD); emit(b, &n, 0x36);
        emit(b, &n, (unsigned char)(off & 0xFF));
        emit(b, &n, (unsigned char)(off >> 8));
    }
    emit(b, &n, 0xC3);                                 /* ret */
    return n;
}

static void build_engine(void)
{
    int n = 0, k;
    emit(g_pro, &n, 0xDB); emit(g_pro, &n, 0xE3);          /* fninit */
    for (k = 5; k >= 0; k--) {                             /* fld val5..val0 -> ST5..ST0 */
        unsigned off = (unsigned)(void *)g_fpval + (unsigned)(k * 8);
        emit(g_pro, &n, 0xDD); emit(g_pro, &n, 0x06);      /* fld qword [imm16] */
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    {   /* fldcw [g_cwseed] — vary the rounding mode for this round */
        unsigned off = (unsigned)(void *)&g_cwseed;
        emit(g_pro, &n, 0xD9); emit(g_pro, &n, 0x2E);      /* fldcw [imm16] */
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    {   /* mov bx, &g_iscratch  (base for the [bx] integer operands) */
        unsigned off = (unsigned)(void *)g_iscratch;
        emit(g_pro, &n, 0xBB);
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    {   /* mov ah,[g_ahflags]; sahf — set the integer condition flags */
        unsigned off = (unsigned)(void *)&g_ahflags;
        emit(g_pro, &n, 0x8A); emit(g_pro, &n, 0x26);
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
        emit(g_pro, &n, 0x9E);                             /* sahf */
    }
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);    /* checksum: capture EFLAGS */
    g_epi_light_len = build_epi(g_epi_light, 0);    /* diff sweep: EFLAGS in RFLAGS */
}


/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       2000          /* checksum: random cases per form */
#define NPRNG_SWEEP LIGHT_N_SLOW   /* sweep: few cases (x87 → VM, slow) */


/* Normal IEEE-754 double (moderate exponent ~2^-3..2^13) built from raw bits. */
static void make_double(int k)
{
    unsigned char *p = (unsigned char *)&g_fpval[k];
    unsigned m0 = prng16(), m1 = prng16(), m2 = prng16();
    unsigned exp  = 1020u + (prng16() % 27u);
    unsigned sign = (prng16() & 1u);
    p[0] = (unsigned char)(m0 & 0xFF);  p[1] = (unsigned char)(m0 >> 8);
    p[2] = (unsigned char)(m1 & 0xFF);  p[3] = (unsigned char)(m1 >> 8);
    p[4] = (unsigned char)(m2 & 0xFF);  p[5] = (unsigned char)(m2 >> 8);
    p[6] = (unsigned char)(((exp & 0x0F) << 4) | (prng16() & 0x0F));
    p[7] = (unsigned char)((sign << 7) | ((exp >> 4) & 0x7F));
}

/* Special-value fixtures: canonical FPU stack + edge integer/flag/rounding. */
static const unsigned char g_fpspecial[][8] = {
    {0,0,0,0,0,0,0,0},                                  /* +0.0 */
    {0,0,0,0,0,0,0xF0,0x3F},                            /* +1.0 */
    {0,0,0,0,0,0,0xF0,0xBF},                            /* -1.0 */
    {0,0,0,0,0,0,0xF0,0x7F},                            /* +inf */
    {0,0,0,0,0,0,0xF8,0x7F},                            /* +nan */
    {0,0,0,0,0,0,0x00,0x40},                            /* +2.0 */
    {0x9A,0x99,0x99,0x99,0x99,0x99,0xB9,0x3F},          /* 0.1 */
    {0,0,0,0,0,0,0x24,0x40},                            /* 10.0 */
};
/* NSPECIAL bakes in the LIGHT policy: special-value seeds fill the slots identically
 * (swap-blind) → the diff sweep skips them (0), the heavy checksum pass runs them all. */
#define NSPECIAL       (int)(sizeof(g_fpspecial) / sizeof(g_fpspecial[0]))   /* checksum */
#define NSPECIAL_SWEEP 0                                                     /* sweep skips */

/* edge integers (64-bit little-endian), one per special round */
static const unsigned char g_ispecial[][8] = {
    {0,0,0,0,0,0,0,0},                                  /* 0 */
    {1,0,0,0,0,0,0,0},                                  /* 1 */
    {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF},          /* -1 */
    {0xFF,0x7F,0,0,0,0,0,0},                            /* +32767 */
    {0x00,0x80,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF},          /* -32768 */
    {0xFF,0xFF,0xFF,0x7F,0,0,0,0},                      /* +2^31-1 */
    {0x39,0x30,0,0,0,0,0,0},                            /* 0x3039 = 12345 */
    {0x7F,0x96,0x98,0,0,0,0,0},                         /* 10000000 */
};
/* edge flag bytes (SAHF source: SF7 ZF6 AF4 PF2 -- CF0) */
static const unsigned char g_fspecial[] = {
    0x00, 0xD5, 0x40 /*ZF*/, 0x01 /*CF*/, 0x04 /*PF*/, 0x41 /*ZF|CF*/, 0x45, 0x80 /*SF*/
};

static void seed_env(void);          /* 아래 env 입력 창 씨드 — 두 씨드 훅이 끝에서 부른다 */

static void seed_special(int r)
{
    int k, b;
    for (k = 0; k < 8; k++)
        for (b = 0; b < 8; b++)
            ((unsigned char *)&g_fpval[k])[b] = g_fpspecial[r][b];
    for (b = 0; b < 8; b++) g_iscratch[b] = g_ispecial[r][b];
    g_ahflags = g_fspecial[r];
    g_cwseed  = (unsigned short)(0x037F | ((r & 3) << 10));   /* each rounding mode */
    seed_env();                                               /* env 적재 폼의 입력 */
}
/* ── ★★env 입력 창 씨드 ───────────────────────────────────────────────────
 *
 * 적재 폼(FLDENV/FRSTOR)이 `[bx+16]` 에서 읽는 28/108 바이트.  **CW 자리(+0)만**
 * `g_cwseed`(전부 마스크, RC 만 변한다)로 고정하고 나머지는 난수다 — 두 포맷 다 CW 가
 * `+0` 이라 그 한 칸이면 「케이스마다 예외가 언마스크돼 블록 캐시가 통째로 비워지는」
 * 폭풍을 막을 수 있다.  나머지(SW/TW/포인터/ST 여덟)는 난수여야 판별력이 있다. */
static void seed_env(void)
{
    int b;
    g_iscratch[16] = (unsigned char)(g_cwseed & 0xFF);
    g_iscratch[17] = (unsigned char)(g_cwseed >> 8);
    for (b = 18; b < 124; b++) g_iscratch[b] = (unsigned char)(prng16() & 0xFF);
}

static void seed_random(void)
{
    int k, b;
    for (k = 0; k < 8; k++) make_double(k);
    for (b = 0; b < 8; b += 2) {
        unsigned short w = rand_operand();
        g_iscratch[b] = (unsigned char)(w & 0xFF);
        g_iscratch[b + 1] = (unsigned char)(w >> 8);
    }
    g_ahflags = (unsigned char)(prng16() & 0xFF);
    g_cwseed  = (unsigned short)(0x037F | ((prng16() & 3) << 10));
    seed_env();                                               /* env 적재 폼의 입력 */
}

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    unsigned short fcw = (unsigned short)(g_fpimg[0] | (g_fpimg[1] << 8));
    unsigned short fsw = (unsigned short)(g_fpimg[2] | (g_fpimg[3] << 8));
    int i;
    (void)t;
    h = fold(h, (unsigned long)(fcw & 0x0F3Fu));          /* control word (defined bits) */
    h = fold(h, (unsigned long)(fsw & 0x4500u));          /* C3/C2/C0 only */
    for (i = 14; i < 94; i += 2)                           /* the 8 ST registers */
        h = fold(h, (unsigned long)(g_fpimg[i] | (g_fpimg[i + 1] << 8)));
    /* ★정수 창 전체를 접는다 (env 저장 폼이 최대 108 B 를 쓴다).  씨드는 앞 8 B 만
     * 쓰고 나머지는 이전 폼이 남긴 잔류인데, 두 레그가 **같은 순서로** 돌므로
     * 결정적이다. */
    for (i = 0; i < (int)sizeof(g_iscratch); i += 2)
        h = fold(h, (unsigned long)(g_iscratch[i] | (g_iscratch[i + 1] << 8)));
    h = fold(h, (unsigned long)(g_eflags_out & 0x45u));   /* CF/PF/ZF (FCOMI result) */
    h = fold(h, (unsigned long)g_fault_vec);
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★모드 드라이버(pm/tcpuc32g.c 등)가 다른 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_fpx.inc"
#endif
#include TESTCPU_TABLE

#include "testcpu_engine.h"   /* shared run_one / run_test / main (seed_special/seed_random hooks) */

