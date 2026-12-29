/*
 * tools/tests/tcpufpu.c
 *
 * x87 FPU correctness exerciser — the CLS_FPU arm of the TESTCPU oracle
 * (DESIGN-TESTCPU-ORACLE §4).  Same VM-vs-jit deterministic-checksum principle,
 * but the operand and result state live in the FPU, so the engine seeds the
 * FPU stack and captures it with FNSAVE.
 *
 * Engine: the prologue is FNINIT + 8× FLD of a seeded double array (so ST0..ST7
 * hold known values), the template is the FPU op under test, and the epilogue is
 * FNSAVE of the 94-byte real-mode FPU image.  The checksum folds the 8 ST
 * registers (the computed results), the FSW condition codes (C0/C2/C3 — for
 * FCOM/FTST) and the last-INSTRUCTION pointer words (fp_ip/FOP — see fold_out), and
 * MASKS the remaining history-dependent fields (the C1/busy bits, the exception
 * flags).
 *
 * NB: the JIT does not implement x87 yet, so these forms fall back to the
 * VM (VM-assisted) — this builds the FPU catalog + the deterministic goldens and
 * the masking infrastructure; real jit-vs-FPU verification follows once the
 * JIT grows an FPU.
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */

/* ---- FPU input stack + saved image ------------------------------------- */
static double        g_fpval[8];    /* seeded operands loaded onto the stack  */
static unsigned char g_fpimg[94];   /* FNSAVE image (16-bit real-mode format) */

/* ---- self-modifying executor ------------------------------------------- */
static unsigned char g_pro[64];   static int g_pro_len;
static unsigned char g_epi[16];   static int g_epi_len;
/* No EFLAGS image in this epilogue (fnsave only, no pushf) → the diff sweep's light
 * epilogue is identical to the full one. */
#define g_epi_light     g_epi
#define g_epi_light_len g_epi_len

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

static void build_engine(void)
{
    int n = 0, k;
    emit(g_pro, &n, 0xDB); emit(g_pro, &n, 0xE3);          /* fninit */
    for (k = 7; k >= 0; k--) {                             /* fld val7..val0 */
        unsigned off = (unsigned)(void *)g_fpval + (unsigned)(k * 8);
        emit(g_pro, &n, 0xDD); emit(g_pro, &n, 0x06);      /* fld qword [imm16] */
        emit(g_pro, &n, (unsigned char)(off & 0xFF));
        emit(g_pro, &n, (unsigned char)(off >> 8));
    }
    /* pop 2 (content stays defined) so push-ops (FLD1/FSIN/FPTAN/…) have room;
     * now ST0=val2, ST1=val3, two free slots. */
    emit(g_pro, &n, 0xDD); emit(g_pro, &n, 0xD8);          /* fstp st0 */
    emit(g_pro, &n, 0xDD); emit(g_pro, &n, 0xD8);          /* fstp st0 */
    g_pro_len = n;

    n = 0;
    {
        unsigned off = (unsigned)(void *)g_fpimg;
        emit(g_epi, &n, 0xDD); emit(g_epi, &n, 0x36);      /* fnsave [imm16] */
        emit(g_epi, &n, (unsigned char)(off & 0xFF));
        emit(g_epi, &n, (unsigned char)(off >> 8));
    }
    emit(g_epi, &n, 0xC3);                                 /* ret */
    g_epi_len = n;
}


/* ---- per-instruction test ---------------------------------------------- */
#define NPRNG       2000          /* checksum: moderate random sweep (FPU → VM, slow) */
#define NPRNG_SWEEP LIGHT_N_SLOW   /* sweep: few cases per form */


/* Construct a normal IEEE-754 double bit pattern (moderate exponent so the value
 * is ~2^-3..2^13) directly, avoiding C floating point in the harness. */
static void make_double(int k)
{
    unsigned char *p = (unsigned char *)&g_fpval[k];   /* little-endian 8 bytes */
    unsigned m0 = prng16(), m1 = prng16(), m2 = prng16();
    unsigned exp  = 1020u + (prng16() % 27u);          /* biased exponent 1020..1046 */
    unsigned sign = (prng16() & 1u);
    p[0] = (unsigned char)(m0 & 0xFF);  p[1] = (unsigned char)(m0 >> 8);
    p[2] = (unsigned char)(m1 & 0xFF);  p[3] = (unsigned char)(m1 >> 8);
    p[4] = (unsigned char)(m2 & 0xFF);  p[5] = (unsigned char)(m2 >> 8);
    p[6] = (unsigned char)(((exp & 0x0F) << 4) | (prng16() & 0x0F));
    p[7] = (unsigned char)((sign << 7) | ((exp >> 4) & 0x7F));
}
/* Special-value stacks for the boundary rounds: all the same canonical double. */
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
/* NSPECIAL bakes in the LIGHT policy: the special-value stacks fill every ST slot
 * identically (swap-blind), so the diff sweep skips them (0) and relies on the
 * distinct random rounds; the heavy checksum pass runs them all. */
#define NSPECIAL       (int)(sizeof(g_fpspecial) / sizeof(g_fpspecial[0]))   /* checksum */
#define NSPECIAL_SWEEP 0                                                     /* sweep skips */

static void seed_special(int r)
{
    int k, b;
    for (k = 0; k < 8; k++)
        for (b = 0; b < 8; b++)
            ((unsigned char *)&g_fpval[k])[b] = g_fpspecial[r][b];
}
static void seed_random(void)
{
    int k;
    for (k = 0; k < 8; k++) make_double(k);
}

/* ── ★★HV 레그가 «피연산자» 포인터를 구조적으로 잃는 폼 ──────────────────────
 *
 * VM 종료가 나면 우리 VMRUN FPU 컨텍스트 스위치가 돌고, 64비트 호스트의 `fxsave`/
 * `fxrstor` 는 FPU 포인터 레지스터를 **round-trip 하지 않는다** (fpu.c 머리말).  그
 * 손실은 보통 **비결정적**이라 아래 «재관측» 이 덮지만, 템플릿 자체에 I/O 명령이
 * 들어 있으면 VM 종료가 **매 케이스 확정**이다.
 * ★그때 «명령» 포인터(FIP/FCS/FOP)는 그 뒤의 FP op 이 다시 기록해 복구되지만,
 *   **«피연산자» 포인터(FDP/FDS)는 메모리 폼만 기록**하므로 뒤가 reg-form 이면
 *   영원히 0 으로 남는다.  실측(`fpruniow` = `fadd; out 0x80,al; fmul`):
 *   골든 `dp=0000 dhi=0000` · 우리 `dp=36be dhi=1000` — **우리 값이 옳고** HV 가
 *   그 두 단어에 대해 오라클이 아니다.
 * ∴ 그 폼에서는 피연산자 포인터를 **접지 않는다**.  판정은 «관측된 값» 이 아니라
 *   폼의 **정적 서술**에서 온다 — 두 레그가 반드시 같은 결정을 해야 하기 때문이다.
 * ★바이트 훑기라 보수적이다: 즉치/ModRM 이 우연히 `E4..E7`/`EC..EF` 여도 그 폼의
 *   두 단어를 안 접을 뿐, 다른 축은 그대로 문다. */
static int form_forces_vmexit(const test_t *t)
{
    int i;
    for (i = 0; i < (int)t->tlen; i++) {
        unsigned char b = t->tmpl[i];
        if (b >= 0xE4 && b <= 0xE7) return 1;      /* IN/OUT imm8 */
        if (b >= 0xEC && b <= 0xEF) return 1;      /* IN/OUT dx   */
    }
    return 0;
}

/* ★`run_one` 은 아래 엔진 헤더가 정의한다 — 포인터 단어의 «재관측» 이 그것을 부른다
 * (곧 아래 fold_out 의 포인터 단어 주석).  이 파일이 엔진보다 먼저 오므로 선언만 앞세운다. */
static void run_one(const test_t *t);

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    unsigned short fsw = (unsigned short)(g_fpimg[2] | (g_fpimg[3] << 8));
    int i;
    (void)t;
    /* FSW condition codes C3/C2/C0 (bits 14/10/8); C1, busy, TOP and the sticky
     * exception flags are masked (history/undefined). */
    h = fold(h, (unsigned long)(fsw & 0x4500u));
    /* ── ★★the last-INSTRUCTION pointer words ──────────────────────────────────
     *
     * fp_ip[15:0]@6 and (fp_ip[19:16]<<12 | FOP)@8.  They are folded, not masked:
     * our engine keeps a guest-semantic FIP/FCS/FOP shadow (fpu.c
     * x87_track_ptrs + the native block's §x87-ptr emitter) that FNSAVE
     * synthesizes the image from, so HV and JIT must agree on them.
     * ★This is the ONLY channel for that axis: markverify's state compare sees
     *   the guest fxsave AREA, whose pointer fields read back as zeros on BOTH
     *   legs (64-bit host silicon records none), so nothing else in the suite can
     *   tell a right FIP from a stale one.  (A native block that records no
     *   pointer turns every form RED here.)
     * ★fp_dp/fp_ds (bytes 10..13) — the operand-pointer half, folded too: the
     *   native mem-form path's staging helper already computes that EA and
     *   records the shadow there.  A path that drops it shows up as ours
     *   0000/0000 against the golden leg's real DP/DS.
     *
     * ── ★★why ONCE PER FORM, and why the re-observe ─────────────────────────
     *
     * The value is a function of the FORM (the template's address + its opcode),
     * not of the seeded operands — folding it per case would add 2000 identical
     * folds and no information.
     * ★And the HV leg LOSES it intermittently: an async VM exit between the last
     *   FP op and the FNSAVE runs our VMRUN FPU context switch, whose fxsave/
     *   fxrstor in 64-bit host mode does NOT round-trip the pointer registers
     *   (fpu.c preamble, measured) — so the image comes back with them ZERO.
     *   Measured on the golden leg: 3-4 such cases per run, at case indices that
     *   MOVE between runs, while our leg is bit-identical run to run.  All-zero
     *   is therefore not a value here but a LOST OBSERVATION (a recorded non-
     *   control op can never leave fp_ip=0 AND FOP=0 in this engine), so
     *   re-observe instead of folding it.  run_one re-runs the same seeded
     *   operands, so the ST fold below is unaffected. */
    {
        static const test_t *ptr_seen;
        if (t != ptr_seen) {
            int tries = 0;
            while (!(g_fpimg[6] | g_fpimg[7] | g_fpimg[8] | g_fpimg[9]) && ++tries <= 8)
                run_one(t);
            ptr_seen = t;
            h = fold(h, (unsigned long)(g_fpimg[6]  | (g_fpimg[7]  << 8)));
            h = fold(h, (unsigned long)(g_fpimg[8]  | (g_fpimg[9]  << 8)));
            if (!form_forces_vmexit(t)) {
                h = fold(h, (unsigned long)(g_fpimg[10] | (g_fpimg[11] << 8)));
                h = fold(h, (unsigned long)(g_fpimg[12] | (g_fpimg[13] << 8)));
            }
        }
    }
    /* the 8 ST registers (physical order), bytes 14..93 */
    for (i = 14; i < 94; i += 2)
        h = fold(h, (unsigned long)(g_fpimg[i] | (g_fpimg[i + 1] << 8)));
    h = fold(h, (unsigned long)g_fault_vec);
    return h;
}


/* ---- instruction templates (generated catalog) ------------------------- */
#ifndef TESTCPU_TABLE                 /* ★모드 드라이버(pm/tcpuc32*.c 등)가 다른 표로 바꿔 include 한다 */
#define TESTCPU_TABLE "testcpu_table_fpu.inc"
#endif
#include TESTCPU_TABLE

#include "testcpu_engine.h"   /* shared run_one / run_test / main (seed_special/seed_random hooks) */
