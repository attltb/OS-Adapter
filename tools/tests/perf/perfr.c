/*
 * tools/tests/perf/perfr.c — PERFR.COM (리얼 · V86) / PERFP.EXE (PM32, DOS/4GW) 성능 케이스 커널
 *   (docs/cpu/DESIGN-PERF-CASES.md §2).  같은 소스를 두 번 빌드한다 — 데이터 폭은 u8/u16/u32 로 못 박아
 *   모드가 달라도 같은 일을 하고, 루프 계수기만 그 모드의 자연 폭(unsigned int)이다.
 *
 *   PERFR|PERFP <시나리오> [<시나리오> ...]      시나리오 이름은 아래 표 (없는 이름은 건너뛰고 알린다)
 *   PERFR *                                 전부
 *
 * 커널은 C 다 — 명령 빈도를 우리가 정하지 않는다.  시나리오마다 우리 축 계측 판(JIT_STATS=fam)이 빈도를 재고,
 * 이 .COM 은 시간만 잰다.  그래서 여기서 지킬 것은 셋: 긴 루프 · 섞임이 다른 변종 · 결정성(타이밍 루프·IO·IRQ
 * 의존 경로 없음).  결과는 sink 로 접어 찍는다 — 컴파일러가 일을 지우지 못하게.
 *
 * 한 국면: 경계 마커 → 시각 → 커널 × 반복 → 시각 → 경계 마커 → 한 줄
 *   [perf] <이름> reps=<outer×inner> pit=<PIT 단위 16진> sink=<16진>
 */
#include "perf_lib.h"

#define NBUF 8192u                          /* 바이트.  16 KB 두 개 = 같은 64 KB 세그먼트 안 */
static unsigned char  g_a[NBUF * 2u];
static unsigned char  g_b[NBUF * 2u];
static unsigned long  g_sink;

/* ---------------------------------------------------------------- 레지스터만 */
/* alu2 reg-reg 위주: 섞기(add/xor/sub/or/and).  곱·시프트는 다른 족이라 안 쓴다. */
static unsigned long k_regmix16(unsigned int n)
{
    u16 a = 0x1234u, b = 0x5678u, c = 0x9ABCu, d = 0xDEF0u;
    while (n--) {
        a += b; b ^= c; c -= d; d |= a; a &= c;
        b += d; c ^= a; d -= b; a |= c; b &= d;
    }
    return ((unsigned long)a << 16) ^ b ^ c ^ d;
}
static unsigned long k_regmix32(unsigned int n)
{
    u32 a = 0x12345678ul, b = 0x9ABCDEF0ul, c = 0x0F1E2D3Cul, d = 0x4B5A6978ul;
    while (n--) {
        a += b; b ^= c; c -= d; d |= a; a &= c;
        b += d; c ^= a; d -= b; a |= c; b &= d;
    }
    return a ^ b ^ c ^ d;
}
/* 몸체 대 골격 사다리 — 같은 섞기 줄을 U 번 (§2.1) */
#define MIX1  a += b; b ^= a;
#define MIX2  MIX1 MIX1
#define MIX4  MIX2 MIX2
#define MIX8  MIX4 MIX4
#define REGU(nm, BODY) \
static unsigned long nm(unsigned int n) { u16 a = 0x1357u, b = 0x2468u; while (n--) { BODY } return ((unsigned long)a << 16) | b; }
REGU(k_regu1, MIX1)
REGU(k_regu2, MIX2)
REGU(k_regu4, MIX4)
REGU(k_regu8, MIX8)

/* ---------------------------------------------------------------- 메모리 읽기 (합) */
static unsigned long k_sum8(unsigned int n)
{
    u16 s = 0; unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) s += g_a[i];
    return s;
}
static unsigned long k_sum16(unsigned int n)
{
    const u16 *p = (const u16 *)g_a; u16 s = 0; unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) s += p[i];
    return s;
}
static unsigned long k_sum32(unsigned int n)
{
    const u32 *p = (const u32 *)g_a; u32 s = 0; unsigned int i;
    while (n--) for (i = 0; i < NBUF / 2u; i++) s += p[i];
    return s;
}
/* 읽기 두 줄기 — 두 배열의 xor 합 */
static unsigned long k_xsum16(unsigned int n)
{
    const u16 *p = (const u16 *)g_a, *q = (const u16 *)g_b; u16 s = 0; unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) s += p[i] ^ q[i];
    return s;
}
/* 비교 — 문턱보다 큰 것 세기 (cmp mem + jcc) */
static unsigned long k_count16(unsigned int n)
{
    const u16 *p = (const u16 *)g_a; unsigned int c = 0, i;
    while (n--) for (i = 0; i < NBUF; i++) if (p[i] > 0x8000u) c++;
    return c;
}

/* ---------------------------------------------------------------- 메모리 쓰기 (채우기) */
static unsigned long k_fill8(unsigned int n)
{
    unsigned int i; u8 v = 0;
    while (n--) { for (i = 0; i < NBUF; i++) g_b[i] = v; v++; }
    return g_b[NBUF - 1u];
}
static unsigned long k_fill16(unsigned int n)
{
    u16 *p = (u16 *)g_b; unsigned int i; u16 v = 0;
    while (n--) { for (i = 0; i < NBUF; i++) p[i] = v; v++; }
    return p[NBUF - 1u];
}
static unsigned long k_fill32(unsigned int n)
{
    u32 *p = (u32 *)g_b; unsigned int i; u32 v = 0;
    while (n--) { for (i = 0; i < NBUF / 2u; i++) p[i] = v; v++; }
    return p[NBUF / 2u - 1u];
}

/* ---------------------------------------------------------------- 메모리 RMW (증분) */
static unsigned long k_inc8(unsigned int n)
{
    unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) g_b[i] += 3u;
    return g_b[7];
}
static unsigned long k_inc16(unsigned int n)
{
    u16 *p = (u16 *)g_b; unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) p[i] += 0x0301u;
    return p[7];
}
static unsigned long k_inc32(unsigned int n)
{
    u32 *p = (u32 *)g_b; unsigned int i;
    while (n--) for (i = 0; i < NBUF / 2u; i++) p[i] += 0x03010301ul;
    return p[7];
}
/* 읽기 + RMW — b[i] ^= a[i] */
static unsigned long k_xor16(unsigned int n)
{
    const u16 *p = (const u16 *)g_a; u16 *q = (u16 *)g_b; unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) q[i] ^= p[i];
    return q[5];
}
/* 읽기 + 쓰기 (다른 자리) — 복사하며 더하기 */
static unsigned long k_addcopy16(unsigned int n)
{
    const u16 *p = (const u16 *)g_a; u16 *q = (u16 *)g_b; unsigned int i;
    while (n--) for (i = 0; i < NBUF; i++) q[i] = (u16)(p[i] + n);
    return q[9];
}

/* ---------------------------------------------------------------- 루프 모양 (블록 안 되돌기 · 블록 건너기) */
/* 몸체는 같은 alu2 reg 두 줄(MIX1) — 루프 «모양» 만 바꾼다.  모양이 실제로 그렇게 나왔는지는 역어셈블로 확인한다. */
/* do-while: 꼬리의 dec/jne 가 머리로 — 블록 안 뒤로 점프 */
static unsigned long k_ldw1(unsigned int n) { u16 a = 0x1357u, b = 0x2468u; do { MIX1 } while (--n); return ((unsigned long)a << 16) | b; }
static unsigned long k_ldw2(unsigned int n) { u16 a = 0x1357u, b = 0x2468u; do { MIX2 } while (--n); return ((unsigned long)a << 16) | b; }
static unsigned long k_ldw8(unsigned int n) { u16 a = 0x1357u, b = 0x2468u; do { MIX8 } while (--n); return ((unsigned long)a << 16) | b; }
/* 몸체 안의 if/else — 반복마다 앞으로 가는 분기 + 합류 */
static unsigned long k_lif(unsigned int n)
{
    u16 a = 0x1357u, b = 0x2468u;
    do { if (a & 1u) a += b; else b ^= a; a ^= n; } while (--n);
    return ((unsigned long)a << 16) | b;
}
/* 반복마다 가까운 호출 — call/ret */
static u16 g_cv;
/* ★-ox 의 `e`(인라인 확장)는 이 호출을 없앴다 (실측) — 빌드가 -obmilr -s 로 `e` 만 뺀다 (Makefile) */
static void f_step(unsigned int x) { g_cv = (u16)((g_cv + x) ^ (g_cv >> 1)); }
static unsigned long k_lcall(unsigned int n) { g_cv = 1u; do { f_step(n); } while (--n); return g_cv; }
/* 짧은 안쪽 루프(4 회)를 바깥이 감싼다 — 루프 진입·탈출이 잦다 */
static unsigned long k_lnest4(unsigned int n)
{
    u16 a = 0x1357u, b = 0x2468u; unsigned int j;
    do { for (j = 0; j < 4u; j++) { MIX1 } } while (--n);
    return ((unsigned long)a << 16) | b;
}
/* switch — 점프 표(간접 jmp) */
static unsigned long k_lsw(unsigned int n)
{
    u16 a = 0x1357u, b = 0x2468u;
    do {
        switch (n & 7u) {
        case 0: a += b; break;   case 1: b ^= a; break;   case 2: a -= b; break;   case 3: b += a; break;
        case 4: a ^= b; break;   case 5: b -= a; break;   case 6: a |= b; break;   default: b &= a; break;
        }
    } while (--n);
    return ((unsigned long)a << 16) | b;
}
/* 긴 몸체 — 블록 캡을 넘겨 한 반복이 여러 블록 (직선 엣지로 이어진다) */
#define MIX32 MIX8 MIX8 MIX8 MIX8
static unsigned long k_lbig(unsigned int n) { u16 a = 0x1357u, b = 0x2468u; do { MIX32 MIX32 MIX32 MIX32 } while (--n); return ((unsigned long)a << 16) | b; }
/* 블록 진입을 분기와 «따로» 움직이는 사다리 — 몸체가 블록 캡을 여러 번 넘어 반복마다 직선 엣지로 블록이 k 번 끊기고, 분기는
 * 반복당 하나로 고정.  (lbig 는 pm32 에서 한 블록에 다 들어가 끊기지 않았다 — 블록 진입이 분기와 한 짝으로만 나와 못 갈랐다.) */
#define MIX128 MIX32 MIX32 MIX32 MIX32
static unsigned long k_lbig4(unsigned int n) { u16 a = 0x1357u, b = 0x2468u; do { MIX128 MIX128 MIX128 MIX128 } while (--n); return ((unsigned long)a << 16) | b; }
static unsigned long k_lbig16(unsigned int n)
{
    u16 a = 0x1357u, b = 0x2468u;
    do { MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 MIX128 } while (--n);
    return ((unsigned long)a << 16) | b;
}

/* ================================================================ P3 — 경로 사건 (장치 · x87 · 코드 발자국 · 문자열) */
#ifdef __386__
#define FAR
#define VGA8  ((u8 *)0xA0000ul)                 /* DOS/4GW: 선형 1 MB 아래 = 물리 */
#define VGA16 ((u16 *)0xA0000ul)
#define VGA32 ((u32 *)0xA0000ul)
extern void set_vmode(unsigned char m);
#pragma aux set_vmode = "xor ah, ah" "int 10h" parm [al] modify [eax ebx ecx edx esi edi];
extern void rep_movsw(void *d, const void *s, unsigned int n);
#pragma aux rep_movsw = "cld" "rep movsw" parm [edi] [esi] [ecx] modify [edi esi ecx];
extern void rep_stosw(void *d, unsigned int v, unsigned int n);
#pragma aux rep_stosw = "cld" "rep stosw" parm [edi] [eax] [ecx] modify [edi ecx];
#else
#define FAR __far
#define VGA8  ((u8 __far *)0xA0000000ul)       /* A000:0000 */
#define VGA16 ((u16 __far *)0xA0000000ul)
#define VGA32 ((u32 __far *)0xA0000000ul)
extern void set_vmode(unsigned char m);
#pragma aux set_vmode = "xor ah, ah" "int 10h" parm [al] modify [ax bx cx dx si di];
/* tiny 모델이라 ES = DS */
extern void rep_movsw(void *d, const void *s, unsigned int n);
#pragma aux rep_movsw = "push ds" "pop es" "cld" "rep movsw" parm [di] [si] [cx] modify [di si cx es];
extern void rep_stosw(void *d, unsigned int v, unsigned int n);
#pragma aux rep_stosw = "push ds" "pop es" "cld" "rep stosw" parm [di] [ax] [cx] modify [di cx es];
#endif

/* ---- VGA 메모리 (모드 13h = 체인 4 선형, 64000 B) — 모드 전환은 시간 밖 (kern_t.vmode) */
static unsigned long k_v13w8(unsigned int n)
{
    u8 FAR *v = VGA8; unsigned int i; u8 c = 0;
    while (n--) { for (i = 0; i < 64000u; i++) v[i] = c; c++; }
    return c;
}
static unsigned long k_v13w16(unsigned int n)
{
    u16 FAR *v = VGA16; unsigned int i; u16 c = 0;
    while (n--) { for (i = 0; i < 32000u; i++) v[i] = c; c++; }
    return c;
}
static unsigned long k_v13w32(unsigned int n)
{
    u32 FAR *v = VGA32; unsigned int i; u32 c = 0;
    while (n--) { for (i = 0; i < 16000u; i++) v[i] = c; c++; }
    return c;
}
static unsigned long k_v13r8(unsigned int n)
{
    const u8 FAR *v = VGA8; unsigned int i; u16 s = 0;
    while (n--) for (i = 0; i < 64000u; i++) s += v[i];
    return s;
}
/* 모드 12h 평면 — 플레인마다 맵 마스크(3C4/3C5) 두 OUT + 38400 B 쓰기 */
static unsigned long k_v12pl(unsigned int n)
{
    u8 FAR *v = VGA8; unsigned int i, pl; u8 c = 0;
    while (n--) {
        for (pl = 0; pl < 4u; pl++) {
            out_byte(0x3C4, 2); out_byte(0x3C5, (unsigned char)(1u << pl));
            for (i = 0; i < 38400u; i++) v[i] = c;
        }
        c++;
    }
    out_byte(0x3C4, 2); out_byte(0x3C5, 0x0F);
    return c;
}

/* 모드 12h 평면 읽기 — 읽기 맵 0 (BIOS 기본 GR04) · 38400 B 합.  장치 «읽기» 경로 (Trio64 = 읽기 트랩) */
static unsigned long k_v12rd(unsigned int n)
{
    u8 FAR *v = VGA8; unsigned int i; u16 s = 0;
    static unsigned char filled;
    if (!filled) { filled = 1; for (i = 0; i < 38400u; i++) v[i] = (u8)(i * 7u + 3u); }   /* 첫 호출만 — 0 이면 읽기가 망가져도 sink 가 같다 */
    while (n--) for (i = 0; i < 38400u; i++) s += v[i];
    return s;
}
/* 모드 12h 평면 RMW — `v[i] ^= c` (읽기 = 래치 적재 · 쓰기 = 맵 마스크 0F).  장치 «RMW» 경로 */
static unsigned long k_v12xor(unsigned int n)
{
    u8 FAR *v = VGA8; unsigned int i; u8 c = 1;
    while (n--) { for (i = 0; i < 38400u; i++) v[i] ^= c; c++; }
    return ((unsigned long)c << 8) | v[0];
}

/* ---- 포트 IO 폭풍 */
static unsigned long k_dac(unsigned int n)                  /* 팔레트 한 벌 = OUT 3C8 + OUT 3C9 × 768 */
{
    unsigned int i; unsigned long s = 0;
    while (n--) { out_byte(0x3C8, 0); for (i = 0; i < 768u; i++) out_byte(0x3C9, (unsigned char)((i + n) & 63u)); s += n; }
    return s;
}
static unsigned long k_st3da(unsigned int n)                /* 입력 상태 1 폴링 (수직귀선 기다리기의 몸통) */
{
    unsigned int i; unsigned long s = 0;
    while (n--) for (i = 0; i < 1000u; i++) s += in_byte(0x3DA) & 9u;
    return s;
}

#ifndef __386__
/* ★.COM 에서 C 부동소수를 쓰면 clib 가 `_fltused_` 를 따라 x87 초기화(chk8087·fpe87 — 에뮬레이터 훅 설치)를
 *   끌고 오는데, 그 코드는 세그먼트 재배치를 요구하고 .COM 은 그걸 못 고친다 (wlink W1019 — 세그먼트 0 = IVT 에 쓴다).
 *   -fpi87 인라인 명령이라 초기화가 필요 없다 — 두 심볼(`_fltused_` · `__8087`)을 여기서 정의해 그 모듈을 안 끌려오게 한다.  FPU 는 FreeDOS·DOSBox
 *   모두 켜진 상태로 들어온다(FNINIT 은 setup 이 한다). */
char fltused_;
char _8087 = 3;          /* `__8087` — 컴파일러가 -fpi87 로 참조하는 FPU 종류 (3 = 387).  clib 판은 초기화 사슬을 끌고 온다 */
#endif
/* ---- x87 — 데이터는 시간 밖에서 채운다 (kern_t.setup).  바이트 무늬를 그대로 쓰면 NaN·비정규수가 섞인다. */
#define NDBL (NBUF * 2u / 8u)                               /* g_a 의 double 2048 개 */
#define NFLT (NBUF * 2u / 4u)                               /* g_a·g_b 의 float 4096 개 */
extern void fninit(void);
#pragma aux fninit = "fninit" modify exact [];
static void s_fninit(void) { fninit(); }
static void s_fp(void)
{
    double *d = (double *)g_a; float *f = (float *)g_b; unsigned int i;
    fninit();
    for (i = 0; i < NDBL; i++) d[i] = 1.0 + (double)i * 0.001;
    for (i = 0; i < NFLT; i++) f[i] = 0.5f + (float)(i & 255u) * 0.01f;
}
static void s_int16(void)
{
    u16 *p = (u16 *)g_a; unsigned int i;
    fninit();
    for (i = 0; i < NBUF; i++) p[i] = (u16)(i * 37u);
}
/* 결과를 «비트» 로 접는다 — 실수→정수 변환은 clib 도우미(__CHP)를 부르고 그게 x87 초기화 사슬을 끌고 온다 */
static unsigned long fold(double x) { const u32 *w = (const u32 *)&x; return w[0] ^ w[1]; }
static unsigned long k_fsum(unsigned int n)                 /* fld/fadd m64 */
{
    const double *d = (const double *)g_a; unsigned int i; double s = 0.0;
    while (n--) for (i = 0; i < NDBL; i++) s += d[i];
    return fold(s);
}
static unsigned long k_fdot(unsigned int n)                 /* float 두 줄기 곱합 — fld m32 · fmul m32 */
{
    const float *a = (const float *)g_b, *b = (const float *)g_b + NFLT / 2u; unsigned int i; double s = 0.0;
    while (n--) for (i = 0; i < NFLT / 2u; i++) s += a[i] * b[i];
    return fold(s);
}
static unsigned long k_fmix(unsigned int n)                 /* 레지스터 스택만 — fmul/fadd/fsub st */
{
    double x = 1.0, y = 0.5;
    do { x = x * 0.999 + y * 0.001; y = y * 0.998 - x * 0.002 + 0.5; } while (--n);
    return fold(x * 1000.0 + y);
}
static unsigned long k_fdiv(unsigned int n)                 /* fdiv */
{
    double x = 0.5;
    do { x = (x + 1.0) / (x + 2.0); } while (--n);
    return fold(x * 1e6);
}
static unsigned long k_fild(unsigned int n)                 /* 정수 → 실수 (fild m16) */
{
    const short *p = (const short *)g_a; unsigned int i; double s = 0.0;
    while (n--) for (i = 0; i < NBUF; i++) s += p[i];
    return fold(s);
}

/* ---- 큰 코드 발자국 — 서로 다른 함수 128 개를 차례로 (각자 블록 · 호출 · 복귀) */
static u16 g_x, g_y;
#define BF(i) static void bf##i(void) { u16 a = g_x, b = g_y; a += (u16)(i * 3u + 1u); b ^= a; a -= b; b += (u16)i; a ^= b; b |= a; g_x = a; g_y = b; }
#define BF8(i) BF(i##0) BF(i##1) BF(i##2) BF(i##3) BF(i##4) BF(i##5) BF(i##6) BF(i##7)
BF8(1) BF8(2) BF8(3) BF8(4) BF8(5) BF8(6) BF8(7) BF8(8) BF8(9) BF8(10) BF8(11) BF8(12) BF8(13) BF8(14) BF8(15) BF8(16)
#define CF8(i) bf##i##0(); bf##i##1(); bf##i##2(); bf##i##3(); bf##i##4(); bf##i##5(); bf##i##6(); bf##i##7();
static unsigned long k_bigcode(unsigned int n)
{
    g_x = 1u; g_y = 2u;
    do { CF8(1) CF8(2) CF8(3) CF8(4) CF8(5) CF8(6) CF8(7) CF8(8) CF8(9) CF8(10) CF8(11) CF8(12) CF8(13) CF8(14) CF8(15) CF8(16) } while (--n);
    return ((unsigned long)g_x << 16) | g_y;
}

/* 호출 목적지 수 사다리 — 반복당 호출 128 번은 같고 «서로 다른 함수 수» 만 1 · 8 · 32 · 128(bigcode).  목적지가 흩어질 때
 * 호출·복귀 한 번에 붙는 비용을 곡선으로 잰다 (bigcode 는 lcall 로 푼 호출 비용보다 우리 축에서 3 배 느렸다, 2026-09-28). */
#define C16(f) f(); f(); f(); f(); f(); f(); f(); f(); f(); f(); f(); f(); f(); f(); f(); f();
#define C128(f) C16(f) C16(f) C16(f) C16(f) C16(f) C16(f) C16(f) C16(f)
static unsigned long k_bc1(unsigned int n) { g_x = 1u; g_y = 2u; do { C128(bf10) } while (--n); return ((unsigned long)g_x << 16) | g_y; }
static unsigned long k_bc8(unsigned int n)
{
    g_x = 1u; g_y = 2u;
    do { C16(bf10) C16(bf11) C16(bf12) C16(bf13) C16(bf14) C16(bf15) C16(bf16) C16(bf17) } while (--n);
    return ((unsigned long)g_x << 16) | g_y;
}
#define C4(f) f(); f(); f(); f();
static unsigned long k_bc32(unsigned int n)
{
    g_x = 1u; g_y = 2u;
    do { C4(bf10) C4(bf11) C4(bf12) C4(bf13) C4(bf14) C4(bf15) C4(bf16) C4(bf17)
         C4(bf20) C4(bf21) C4(bf22) C4(bf23) C4(bf24) C4(bf25) C4(bf26) C4(bf27)
         C4(bf30) C4(bf31) C4(bf32) C4(bf33) C4(bf34) C4(bf35) C4(bf36) C4(bf37)
         C4(bf40) C4(bf41) C4(bf42) C4(bf43) C4(bf44) C4(bf45) C4(bf46) C4(bf47) } while (--n);
    return ((unsigned long)g_x << 16) | g_y;
}

/* ---- 세그먼트 적재 · far 분기 — PM 에서는 디스크립터 walk 가 따라온다 (리얼·V86 은 셀렉터 << 4 뿐인 대조군).
 *   바이트로 적는다: 두 빌드가 «같은 모양» 이어야 하고, 목적지는 `call $+n ; pop` 으로 위치 무관하게 구한다.
 *   segld8  = (mov ax,ds ; mov es,ax) × 8 — 같은 셀렉터를 ES 에 다시 싣는다 (평탄 모델이라 값이 안 바뀐다)
 *   far_ret = push cs ; push <바로 다음> ; retf — CS 디스크립터 적재 하나
 *   far_call= push cs ; push <F> ; call far [sp 포인터] → F: retf → 포인터 두 칸 정리 — far call + far ret */
#ifdef __386__
extern void segld8(void);
#pragma aux segld8 = "mov ax, ds" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" \
    modify exact [eax];
extern void far_ret(void);
#pragma aux far_ret = 0xE8 0x00 0x00 0x00 0x00  0x58  0x83 0xC0 0x07  0x0E  0x50  0xCB  modify exact [eax];
extern void far_call(void);
#pragma aux far_call = 0xE8 0x00 0x00 0x00 0x00  0x58  0x83 0xC0 0x0F  0x0E  0x50  0x89 0xE3  0xFF 0x1B  0x83 0xC4 0x08  0xEB 0x01  0xCB \
    modify exact [eax ebx];
#else
extern void segld8(void);
#pragma aux segld8 = "mov ax, ds" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" "mov es, ax" \
    modify exact [ax];
extern void far_ret(void);
#pragma aux far_ret = 0xE8 0x00 0x00  0x58  0x83 0xC0 0x07  0x0E  0x50  0xCB  modify exact [ax];
extern void far_call(void);
#pragma aux far_call = 0xE8 0x00 0x00  0x58  0x83 0xC0 0x0F  0x0E  0x50  0x89 0xE3  0xFF 0x1F  0x83 0xC4 0x04  0xEB 0x01  0xCB \
    modify exact [ax bx];
#endif
static unsigned long k_segld(unsigned int n)   { do { segld8(); } while (--n); return n; }
static unsigned long k_farret(unsigned int n)  { do { far_ret(); } while (--n); return n; }
static unsigned long k_farcall(unsigned int n) { do { far_call(); } while (--n); return n; }

/* ---- 문자열 */
static unsigned long k_repmovs(unsigned int n) { while (n--) rep_movsw(g_b, g_a, NBUF); return g_b[3]; }
static unsigned long k_repstos(unsigned int n) { unsigned int c = 0; while (n--) rep_stosw(g_b, c++, NBUF); return g_b[5]; }

/* ---- ★코드 크기 사다리 (PM32 만) — 뜨거운 코드 발자국이 캐시 계층(op 캐시 · L1i · L2 512 KB · L3 4 MB)을 넘을 때 두 축의
 *   격차가 어떻게 움직이는가.  크기 N 의 게스트 코드를 시간 «밖»(setup)에서 버퍼에 짓고 한 번
 *   불러 번역까지 끝낸다.  커널은 그 코드를 통째로 한 번 지나가는 호출을 되풀이한다 — 반복 수는 크기에 반비례로 맞춰
 *   크기마다 게스트 명령 ≈ 2.4 억.
 *   단위 17 B · 6 명령: mov eax,[esi+d] · add ebx,eax · xor ecx,ebx · add [edi+d],ecx · inc edx · jo <에필로그> (안 타는 먼 분기 —
 *   블록을 끊는다: 앱처럼 짧은 블록 · 메모리 읽기와 RMW 섞임).  d 는 단위마다 달라 바이트가 반복되지 않는다.
 *   ★DOSBox 는 이 구간(≥ 256 KB)에서 자기 게스트 시계가 벽시계보다 크게 덜 흐른다 — 벽시계로 대조한다. */
#ifdef __386__
#include <stdlib.h>
static unsigned char *g_code;
static void cs_gen(unsigned int bytes)
{
    unsigned int units = (bytes - 40u) / 17u, i, o = 0, epi;
    unsigned long a = (unsigned long)g_a, b = (unsigned long)g_b;
    if (g_code) free(g_code);
    g_code = (unsigned char *)malloc(bytes);
    if (!g_code) { p_str("[perf] cs FAIL (malloc)\n"); return; }
    g_code[o++] = 0x53; g_code[o++] = 0x51; g_code[o++] = 0x52; g_code[o++] = 0x56; g_code[o++] = 0x57;   /* push ebx ecx edx esi edi */
    g_code[o++] = 0xBE; for (i = 0; i < 4u; i++) g_code[o++] = (unsigned char)(a >> (8u * i));          /* mov esi, g_a */
    g_code[o++] = 0xBF; for (i = 0; i < 4u; i++) g_code[o++] = (unsigned char)(b >> (8u * i));          /* mov edi, g_b */
    g_code[o++] = 0x31; g_code[o++] = 0xC0; g_code[o++] = 0x31; g_code[o++] = 0xDB;                       /* xor eax,eax · xor ebx,ebx */
    g_code[o++] = 0x31; g_code[o++] = 0xC9; g_code[o++] = 0x31; g_code[o++] = 0xD2;                       /* xor ecx,ecx · xor edx,edx — sink 가 앞 커널에 안 갈리게 */
    epi = 23u + units * 17u;                                            /* 에필로그 자리 (머리 23 B) */
    for (i = 0; i < units; i++) {
        unsigned char d = (unsigned char)((i * 4u) & 0x7Cu);
        g_code[o++] = 0x8B; g_code[o++] = 0x46; g_code[o++] = d;       /* mov eax,[esi+d] */
        g_code[o++] = 0x01; g_code[o++] = 0xC3;                         /* add ebx,eax */
        g_code[o++] = 0x31; g_code[o++] = 0xD9;                         /* xor ecx,ebx */
        g_code[o++] = 0x01; g_code[o++] = 0x4F; g_code[o++] = d;       /* add [edi+d],ecx */
        g_code[o++] = 0x42;                                             /* inc edx */
        { unsigned long rel = (unsigned long)epi - (unsigned long)(o + 6u);
          g_code[o++] = 0x0F; g_code[o++] = 0x80;                       /* jo rel32 → 에필로그 (edx 가 넘치지 않아 안 탄다) */
          g_code[o++] = (unsigned char)rel; g_code[o++] = (unsigned char)(rel >> 8);
          g_code[o++] = (unsigned char)(rel >> 16); g_code[o++] = (unsigned char)(rel >> 24); }
    }
    g_code[o++] = 0x5F; g_code[o++] = 0x5E; g_code[o++] = 0x5A; g_code[o++] = 0x59; g_code[o++] = 0x5B;   /* pop edi esi edx ecx ebx */
    g_code[o++] = 0xC3;
    ((void (*)(void))g_code)();                                         /* 시간 밖에서 한 번 — 번역까지 */
}
static unsigned long k_code(unsigned int n) { while (n--) ((void (*)(void))g_code)(); return g_b[7]; }
static void s_cs4k(void)   { cs_gen(4096u); }
static void s_cs16k(void)  { cs_gen(16384u); }
static void s_cs64k(void)  { cs_gen(65536u); }
static void s_cs256k(void) { cs_gen(262144u); }
static void s_cs1m(void)   { cs_gen(1048576u); }
static void s_cs2m(void)   { cs_gen(2097152u); }

/* ---- ★Quake 닮은꼴 (PM32 만) — 우리 축에서 Quake demo1 의 성질을 재현하는 합성 코드 (docs/cpu/DESIGN-PERF-CASES.md §9).
 *   단위 하나 = 블록 하나 ≈ 12 명령: alu2 메모리 읽기 2~3 · 레지스터 alu2 2~3 · 메모리 쓰기 1 · (x87 `fadd m64 ; fmul st,st1`)
 *   · shift · push/pop · unary 를 Quake 의 fam 비율로 섞고, 끝은 `mov eax,[esi+d] ; test eax,비트 ; jnz +한 단위` (안 타면
 *   다음 단위, 타면 한 단위 건너뜀).  9 단위마다 call(서로 다른 작은 함수), 25 단위마다 표를 거친 간접 jmp.
 *   노브: 단위 수(발자국 — 실행 명령 수는 같게 맞춘다) · 분기 방향 = 자리마다 고정(g_a 내용) 또는 반복마다 주기(EBP 계수기).
 *   레지스터: EAX~EDX 일 · ESI = g_a(읽기) · EDI = g_b(쓰기) · EBP = 반복 계수기.  x87: st1 = 0.5, st0 = (st0 + q) × 0.5. */
static unsigned char *g_qcode;
static unsigned long *g_qtab;
static double g_qd[512], g_qhalf = 0.5, g_qsink;
static unsigned long g_qiter;
static unsigned long g_qrng;
static unsigned int q_rnd(unsigned int m) { g_qrng = g_qrng * 1103515245ul + 12345ul; return (unsigned int)((g_qrng >> 8) % m); }
static unsigned int g_qo;
static void q_b(unsigned char v) { g_qcode[g_qo++] = v; }
static void q_d(unsigned long v) { unsigned int i; for (i = 0; i < 4u; i++) q_b((unsigned char)(v >> (8u * i))); }
static const unsigned char q_alu_rm[6] = { 0x03, 0x33, 0x2B, 0x0B, 0x23, 0x8B };   /* add xor sub or and mov  r,[m] */
static const unsigned char q_alu_rr[5] = { 0x01, 0x31, 0x29, 0x09, 0x89 };         /* add xor sub or mov  r/m,r */
static unsigned int q_disp(void) { return q_rnd(NBUF * 2u / 4u - 1u) * 4u; }
/* 단위 몸 (끝의 분기 앞).  간단히: 명령 종류를 Quake 비율로 고른 목록을 섞어서 낸다. */
static void q_body(int sub)
{
    unsigned char k[16]; unsigned int n = 0, i, j;
    unsigned int nrd = 2u + (q_rnd(100) < 70u), nrr = 2u + (q_rnd(100) < 50u);
    for (i = 0; i < nrd; i++) k[n++] = 1;                   /* alu2 r,[esi+d] */
    for (i = 0; i < nrr; i++) k[n++] = 2;                   /* alu2 r,r */
    k[n++] = 3; if (q_rnd(100) < 15u) k[n++] = 3;           /* alu2 [edi+d],r */
    if (!sub && q_rnd(100) < 80u) k[n++] = 4;               /* x87 짝 */
    if (q_rnd(100) < 35u) k[n++] = 5;                       /* shift */
    if (q_rnd(100) < 18u) k[n++] = 6;                       /* unary */
    if (q_rnd(100) < 16u) k[n++] = 7;                       /* push … pop 짝 (사이에 다른 명령) */
    for (i = n; i > 1u; i--) { unsigned char t; j = q_rnd(i); t = k[i - 1u]; k[i - 1u] = k[j]; k[j] = t; }
    for (i = 0; i < n; i++) {
        unsigned int r = q_rnd(4), s = (r + 1u + q_rnd(3)) & 3u;      /* 서로 다른 두 레지스터 (EAX~EDX) */
        switch (k[i]) {
        case 1: q_b(q_alu_rm[q_rnd(6)]); q_b((unsigned char)(0x86u | (r << 3))); q_d(q_disp()); break;
        case 2: q_b(q_alu_rr[q_rnd(5)]); q_b((unsigned char)(0xC0u | (s << 3) | r)); break;
        case 3: q_b(q_rnd(100) < 85u ? 0x89 : q_alu_rr[q_rnd(4)]); q_b((unsigned char)(0x87u | (r << 3))); q_d(q_disp()); break;   /* 대부분 mov (Quake 는 RMW 가 드물다) */
        case 4: q_b(0xDC); q_b(0x05); q_d((unsigned long)&g_qd[q_rnd(512)]);   /* fadd qword [abs] */
                q_b(0xD8); q_b(0xC9); break;                                     /* fmul st0, st1 */
        case 5: q_b(0xC1); q_b((unsigned char)((q_rnd(2) ? 0xE0u : 0xC8u) | r)); q_b((unsigned char)(1u + q_rnd(7))); break;   /* shl/ror r,imm */
        case 6: if (q_rnd(2)) q_b((unsigned char)(0x40u | r)); else { q_b(0xF7); q_b((unsigned char)(0xD8u | r)); } break;   /* inc / neg */
        case 7: q_b((unsigned char)(0x50u | r)); q_b(q_alu_rr[q_rnd(5)]); q_b((unsigned char)(0xC0u | (s << 3) | r)); q_b((unsigned char)(0x58u | r)); break;
        }
    }
}
/* 치우침 — 단위 16 개가 한 영역, 영역 r 은 호출마다 L[r] 번 돈다 (`mov [g_qcnt],L ; 몸 ; dec [g_qcnt] ; jnz`).  L 은 단위 순위의
 *   Zipf(0.71) 가중을 영역 평균으로 묶어 가장 가벼운 영역 = 1 로 반올림 — Quake 블록 분포(상위 16/64/256/1024 블록 = 15/34/64/90 %,
 *   분기 실패 샘플)에 맞춘 지수.  flat = 1 이면 모든 영역 L = 1 (균등). */
#include <math.h>
static unsigned long g_qcnt, g_qcalls;
#define QREG 16u
/* periodic = 0: 방향이 자리마다 고정 (g_a 의 그 dword 의 비트) · 1: EBP(반복 계수기)의 비트 — 주기 2~16 */
static void q_gen(unsigned int units, int periodic, int flat)
{
    unsigned int i, nsub = units / 9u + 1u, ntab = units / 25u + 1u, *ustart, *jfix, *cfix, nj = 0, nc = 0, jt = 0;
    unsigned int o_sub, si, nreg = units / QREG, r, *regend, *regloop;
    unsigned long base, *L, work = 0;
    if (g_qcode) free(g_qcode);
    if (g_qtab) free(g_qtab);
    g_qcode = (unsigned char *)malloc(units * 72u + nsub * 48u + 64u);
    g_qtab = (unsigned long *)malloc(ntab * sizeof(unsigned long));
    ustart = (unsigned int *)malloc((units + 2u) * sizeof(unsigned int));
    jfix = (unsigned int *)malloc(units * sizeof(unsigned int));
    cfix = (unsigned int *)malloc(units * sizeof(unsigned int));
    regend = (unsigned int *)malloc(nreg * sizeof(unsigned int)); regloop = (unsigned int *)malloc(nreg * sizeof(unsigned int));
    L = (unsigned long *)malloc(nreg * sizeof(unsigned long));
    if (!g_qcode || !g_qtab || !ustart || !jfix || !cfix || !regend || !regloop || !L) { p_str("[perf] q FAIL (malloc)\n"); return; }
    for (r = 0; r < nreg; r++) {
        double w = 0.0; unsigned int u;
        for (u = r * QREG; u < (r + 1u) * QREG; u++) w += pow((double)(u + 1u), -0.71);
        regloop[r] = 0; regend[r] = 0;
        { double wl = 0.0; for (u = (nreg - 1u) * QREG; u < nreg * QREG; u++) wl += pow((double)(u + 1u), -0.71);
          L[r] = flat ? 1ul : (unsigned long)(w / wl + 0.5); if (!L[r]) L[r] = 1; }
        work += L[r] * QREG;
    }
    g_qcalls = 160000000ul / work; if (!g_qcalls) g_qcalls = 1;
    for (i = 0; i < 512u; i++) g_qd[i] = (double)((i * 37u) % 1000u) / 1000.0;
    g_qrng = 0x5EEDu; g_qo = 0; base = (unsigned long)g_qcode;
    q_b(0x53); q_b(0x51); q_b(0x52); q_b(0x56); q_b(0x57); q_b(0x55);        /* push ebx ecx edx esi edi ebp */
    q_b(0xBE); q_d((unsigned long)g_a); q_b(0xBF); q_d((unsigned long)g_b);   /* mov esi,g_a · mov edi,g_b */
    q_b(0x8B); q_b(0x2D); q_d((unsigned long)&g_qiter);                       /* mov ebp,[g_qiter] */
    q_b(0xFF); q_b(0x05); q_d((unsigned long)&g_qiter);                       /* inc dword [g_qiter] */
    q_b(0x31); q_b(0xC0); q_b(0x31); q_b(0xDB); q_b(0x31); q_b(0xC9); q_b(0x31); q_b(0xD2);
    q_b(0xDD); q_b(0x05); q_d((unsigned long)&g_qhalf);                       /* fld qword [0.5] */
    q_b(0xD9); q_b(0xEE);                                                      /* fldz */
    for (i = 0; i < units; i++) {
        if (i % QREG == 0u) {                                                  /* 영역 머리: mov dword [g_qcnt], L */
            q_b(0xC7); q_b(0x05); q_d((unsigned long)&g_qcnt); q_d(L[i / QREG]);
            regloop[i / QREG] = g_qo;
        }
        ustart[i] = g_qo;
        q_body(0);
        if (i % 9u == 4u) { q_b(0xE8); cfix[nc++] = g_qo; q_d(0); }           /* call sub (뒤에서 채운다) */
        if (i % 25u == 12u && i % QREG != QREG - 1u) {                        /* jmp [표] → 다음 단위 (같은 영역 안) */
            q_b(0xFF); q_b(0x25); q_d((unsigned long)&g_qtab[jt]); jt++;
            jfix[nj++] = 0xFFFFFFFFu;                                          /* 표 칸 = 다음 단위 (아래) */
            continue;
        }
        {   unsigned int d = q_disp(), bit = q_rnd(32);
            if (!periodic) {
                unsigned long v = *(unsigned long *)(g_a + d);
                int want = q_rnd(100) < 25u;                                   /* 타는 쪽 몫 ≈ 25 % */
                for (bit = 0; bit < 32u && (((v >> bit) & 1u) != (unsigned long)want); bit++) ;
                if (bit == 32u) bit = 0;
                q_b(0x8B); q_b(0x86); q_d(d);                                  /* mov eax,[esi+d] */
                q_b(0xA9); q_d(1ul << bit);                                    /* test eax, 비트 */
            } else {
                q_b(0x8B); q_b(0x86); q_d(d);                                  /* mov eax,[esi+d] (같은 모양 유지) */
                q_b(0xF7); q_b(0xC5); q_d(1ul << q_rnd(4));                    /* test ebp, 비트 0~3 */
            }
            q_b(0x0F); q_b(0x85); jfix[nj++] = g_qo; q_d(i);                   /* jnz → 단위 i+2 (자리에 i 를 임시로) */
        }
        if (i % QREG == QREG - 1u) {                                           /* 영역 꼬리: dec dword [g_qcnt] ; jnz 머리 */
            regend[i / QREG] = g_qo;
            q_b(0xFF); q_b(0x0D); q_d((unsigned long)&g_qcnt);
            q_b(0x0F); q_b(0x85); q_d((unsigned long)regloop[i / QREG] - (unsigned long)(g_qo + 4u));
        }
    }
    ustart[units] = g_qo;
    q_b(0xDD); q_b(0x1D); q_d((unsigned long)&g_qsink);                       /* fstp qword [g_qsink] */
    q_b(0xDD); q_b(0xD8);                                                      /* fstp st0 */
    q_b(0x5D); q_b(0x5F); q_b(0x5E); q_b(0x5A); q_b(0x59); q_b(0x5B); q_b(0xC3);
    ustart[units + 1u] = ustart[units];
    /* 분기 채우기 */
    for (i = 0, jt = 0, si = 0; i < nj; i++) {
        if (jfix[i] == 0xFFFFFFFFu) continue;
        {   unsigned int at = jfix[i], u = *(unsigned long *)(g_qcode + at);
            unsigned int to = (u + 2u < (u / QREG + 1u) * QREG) ? ustart[u + 2u] : regend[u / QREG];   /* 영역 밖으로는 안 넘는다 */
            unsigned long rel = (unsigned long)to - (unsigned long)(at + 4u);
            g_qcode[at] = (unsigned char)rel; g_qcode[at + 1u] = (unsigned char)(rel >> 8);
            g_qcode[at + 2u] = (unsigned char)(rel >> 16); g_qcode[at + 3u] = (unsigned char)(rel >> 24); }
    }
    for (i = 0, jt = 0; i < units; i++) if (i % 25u == 12u && i % QREG != QREG - 1u) g_qtab[jt++] = base + ustart[i + 1u];
    /* 작은 함수들 — 몸(x87 없음) + ret.  call 자리 k 는 함수 k % nsub */
    o_sub = g_qo;
    {   unsigned int *sub_at = (unsigned int *)malloc(nsub * sizeof(unsigned int));
        if (!sub_at) { p_str("[perf] q FAIL (malloc)\n"); return; }
        for (si = 0; si < nsub; si++) { sub_at[si] = g_qo; q_body(1); q_b(0xC3); }
        for (i = 0; i < nc; i++) {
            unsigned int at = cfix[i]; unsigned long rel = (unsigned long)sub_at[i % nsub] - (unsigned long)(at + 4u);
            g_qcode[at] = (unsigned char)rel; g_qcode[at + 1u] = (unsigned char)(rel >> 8);
            g_qcode[at + 2u] = (unsigned char)(rel >> 16); g_qcode[at + 3u] = (unsigned char)(rel >> 24);
        }
        free(sub_at); }
    (void)o_sub;
    free(ustart); free(jfix); free(cfix); free(regend); free(regloop); free(L);
    p_str("[perf] q units="); p_dec(units); p_str(" calls="); p_dec(g_qcalls); p_str(" work/call="); p_dec(work); p_char('\n');
    ((void (*)(void))g_qcode)();                                               /* 시간 밖에서 한 번 — 번역까지 */
}
/* 호출 수는 생성기가 정한다 (영역 반복 합에 반비례 — 단위 실행 ≈ 1.6 억으로 맞춤).  표의 inner·outer 는 1 이다. */
static unsigned long k_q(unsigned int n) { unsigned long c = g_qcalls; (void)n; while (c--) ((void (*)(void))g_qcode)(); return g_b[11] ^ (unsigned long)g_qiter; }
static void s_q64(void)   { q_gen(64u, 0, 0); }
static void s_q96(void)   { q_gen(96u, 0, 0); }
static void s_q128(void)  { q_gen(128u, 0, 0); }
static void s_q256(void)  { q_gen(256u, 0, 0); }
static void s_q1k(void)   { q_gen(1024u, 0, 0); }
static void s_q4k(void)   { q_gen(4096u, 0, 0); }
static void s_q1kp(void)  { q_gen(1024u, 1, 0); }
static void s_q1kf(void)  { q_gen(1024u, 0, 1); }
#ifndef __NT__
/* ---- ★패스 단가 (2026-11-03, 차가운 길 판정 — docs/cpu/DESIGN-PERF-CASES.md) — 생성 코드 몸통 «한 번 실행» 의 시간을 RDTSC 로
 *   잰다.  모드: w = 연달아 (뜨겁다) · t = BIOS 틱마다 한 번 (~55 ms 간격 — 그 사이 작은 대기 루프만 돈다 = Win95 타이머 틱 경로의 꼴) ·
 *   e = 매번 16 MB 데이터를 훑어 캐시를 비운 뒤 (가장 차갑다).  몸통 = cs_gen (일렬 · 단위 6 명령) 또는 q_gen 균등 (분기 · 호출 · 간접 jmp).
 *   출력: `[perf] pass <이름> n=<패스> tsc=<패스 시간 합 16진> min=<가장 짧은 패스 16진>` — 게스트 TSC 단위 (우리 축 = 300 MHz 벽시계). */
extern unsigned long rdtsc_lo(void);
#pragma aux rdtsc_lo = 0x0F 0x31 value [eax] modify exact [eax edx];
static unsigned char *g_ev;
#define EV_BYTES (16ul << 20)
static void ev_touch(void)
{
    unsigned long i;
    if (!g_ev) { g_ev = (unsigned char *)malloc(EV_BYTES); if (!g_ev) return; }
    for (i = 0; i < EV_BYTES; i += 64ul) g_ev[i]++;
}
static void pass_run(const char *nm, void (*body)(void), unsigned int passes, int mode)
{
    unsigned long tot = 0, mn = 0xFFFFFFFFul, t0, t1; unsigned int i;
    for (i = 0; i < passes; i++) {
        if (mode == 1) { unsigned int t = peek_bda16(0x6c); while (peek_bda16(0x6c) == t) ; }
        else if (mode == 2) ev_touch();
        else if (mode >= 3000000) { volatile unsigned long z = (unsigned long)(mode - 3000000); while (z) z--; }   /* ALU 루프로 쉬기 (RDTSC 없음) */
        else if (mode >= 10) { unsigned long g0 = rdtsc_lo(); while (rdtsc_lo() - g0 < (unsigned long)mode * 300ul) ; }   /* mode µs 쉬기 (우리 축 TSC 300 MHz) */
        t0 = rdtsc_lo(); body(); t1 = rdtsc_lo();
        tot += t1 - t0; if (t1 - t0 < mn) mn = t1 - t0;
    }
    p_str("[perf] pass "); p_str(nm); p_str(" n="); p_dec(passes); p_str(" tsc="); p_hex32(tot); p_str(" min="); p_hex32(mn); p_char('\n');
}
static void b_cs(void) { ((void (*)(void))g_code)(); }
static void b_q(void)  { ((void (*)(void))g_qcode)(); }
static unsigned long k_pcsw(unsigned int n) { (void)n; pass_run("cs w", b_cs, 50000u, 0); return 0; }
static unsigned long k_pcsg1(unsigned int n)  { (void)n; pass_run("cs g1ms", b_cs, 1500u, 1000); return 0; }
static unsigned long k_pcsg10(unsigned int n) { (void)n; pass_run("cs g10ms", b_cs, 200u, 10000); return 0; }
static unsigned long k_pqg1(unsigned int n)   { (void)n; pass_run("q g1ms", b_q, 1500u, 1000); return 0; }
static unsigned long k_pqg10(unsigned int n)  { (void)n; pass_run("q g10ms", b_q, 200u, 10000); return 0; }
static unsigned long k_pqg10u(unsigned int n)  { (void)n; pass_run("q g10us", b_q, 30000u, 10); return 0; }
static unsigned long k_pqg100u(unsigned int n) { (void)n; pass_run("q g100us", b_q, 10000u, 100); return 0; }
static unsigned long k_pqa(unsigned int n)     { (void)n; pass_run("q alu", b_q, 1500u, 3000000 + 400000); return 0; }
static unsigned long k_pcst(unsigned int n) { (void)n; pass_run("cs t", b_cs, 40u, 1); return 0; }
static unsigned long k_pcse(unsigned int n) { (void)n; pass_run("cs e", b_cs, 40u, 2); return 0; }
static unsigned long k_pqw(unsigned int n)  { (void)n; pass_run("q w", b_q, 120000u, 0); return 0; }
static unsigned long k_pqt(unsigned int n)  { (void)n; pass_run("q t", b_q, 40u, 1); return 0; }
static unsigned long k_pqe(unsigned int n)  { (void)n; pass_run("q e", b_q, 40u, 2); return 0; }
static void s_pcs(void) { cs_gen(65536u); }
/* 크기 사다리 · 짧은 ALU 대기 — 패스 수 = 표의 inner (n).  ALU 대기 반복 수는 준비 때 한 번 잰다 (µs 당) */
static unsigned long g_alu_per_us = 100ul;
static void alu_cal(void) { unsigned long t0 = rdtsc_lo(), t1; volatile unsigned long z = 3000000ul; while (z) z--; t1 = rdtsc_lo(); if (t1 - t0 > 300ul) g_alu_per_us = 3000000ul * 300ul / (t1 - t0); if (!g_alu_per_us) g_alu_per_us = 1; }
static unsigned long k_qw_n(unsigned int n)    { pass_run("q w", b_q, n, 0); return 0; }
static unsigned long k_qg1_n(unsigned int n)   { pass_run("q g1ms", b_q, n, 1000); return 0; }
static unsigned long k_qa10u(unsigned int n)   { pass_run("q alu10us", b_q, n, (int)(3000000ul + 10ul * g_alu_per_us)); return 0; }
static unsigned long k_qa1m(unsigned int n)    { pass_run("q alu1ms", b_q, n, (int)(3000000ul + 1000ul * g_alu_per_us)); return 0; }
/* ★대조 — 레지스터만 쓰는 몸통 (메모리 접근 없음 → 게스트 명령당 호스트 코드가 작다).  단위 = 6 명령 (alu r,r × 5 + jo rel32 안 탐) ·
 *   q1k (~1.2 만 명령) 와 같은 명령 수 = 2000 단위.  g_code 를 쓴다 (b_cs 로 부른다). */
static void rg_gen(unsigned int units)
{
    unsigned int i, o = 0, epi;
    if (g_code) free(g_code);
    g_code = (unsigned char *)malloc(units * 16u + 64u);
    if (!g_code) return;
    g_code[o++] = 0x53; g_code[o++] = 0x51; g_code[o++] = 0x52;          /* push ebx ecx edx */
    g_code[o++] = 0x31; g_code[o++] = 0xD2;                              /* xor edx,edx */
    epi = o + units * 16u;
    for (i = 0; i < units; i++) {
        g_code[o++] = 0x01; g_code[o++] = 0xC3;                          /* add ebx,eax */
        g_code[o++] = 0x31; g_code[o++] = 0xD9;                          /* xor ecx,ebx */
        g_code[o++] = 0x29; g_code[o++] = 0xC8;                          /* sub eax,ecx */
        g_code[o++] = 0x09; g_code[o++] = 0xD8;                          /* or eax,ebx */
        g_code[o++] = 0x42;                                              /* inc edx */
        g_code[o++] = 0x90;                                              /* nop (단위 16 B 로) */
        { unsigned long rel = (unsigned long)epi - (unsigned long)(o + 6u);
          g_code[o++] = 0x0F; g_code[o++] = 0x80;                        /* jo rel32 → 끝 (안 탄다) */
          g_code[o++] = (unsigned char)rel; g_code[o++] = (unsigned char)(rel >> 8);
          g_code[o++] = (unsigned char)(rel >> 16); g_code[o++] = (unsigned char)(rel >> 24); }
    }
    g_code[o++] = 0x5A; g_code[o++] = 0x59; g_code[o++] = 0x5B; g_code[o++] = 0xC3;
    ((void (*)(void))g_code)();
    alu_cal();
}
static void s_prg2k(void) { rg_gen(2000u); }
static unsigned long k_rw_n(unsigned int n)  { pass_run("rg w", b_cs, n, 0); return 0; }
static unsigned long k_rg1_n(unsigned int n) { pass_run("rg g1ms", b_cs, n, 1000); return 0; }
static unsigned long k_rt_n(unsigned int n)  { pass_run("rg t", b_cs, n, 1); return 0; }
static unsigned long k_ra10_n(unsigned int n){ pass_run("rg alu10us", b_cs, n, (int)(3000000ul + 10ul * g_alu_per_us)); return 0; }
static unsigned long k_qt_n(unsigned int n)  { pass_run("q t", b_q, n, 1); return 0; }
static void s_pq256(void) { q_gen(256u, 0, 1); alu_cal(); }
static void s_pq1k(void)  { q_gen(1024u, 0, 1); alu_cal(); }
static void s_pq4k(void)  { q_gen(4096u, 0, 1); alu_cal(); }
static void s_pq(void)  { q_gen(1024u, 0, 1); }
#endif
#ifndef __NT__
static void s_z0chk(void);                       /* §z0chk — 아래 (DPMI·세그먼트 도구 뒤) */
static void s_zdchk(void);                       /* §zdchk — 같은 틀의 expand-down 판 (§zd-axis) */
static unsigned long k_z0(unsigned int n);
#endif
#endif

/* inner = 커널 인수(한 호출의 작업량) · outer = 호출 수.  시나리오 작업량 = outer × inner.
 * ★둘 다 고정이다 — 바꾸면 빈도 표를 다시 잰다 (DESIGN-PERF-CASES §2).  outer 는 우리 축 약 4 초로 한 번 보정했다. */
/* setup = 시간 밖 준비 (없으면 기본 바이트 무늬) · vmode = 시간 밖에서 거는 비디오 모드 (0 = 그대로, 끝나면 3 으로) */
typedef struct { const char *name; unsigned long (*fn)(unsigned int); unsigned int inner; unsigned int outer;
                 void (*setup)(void); unsigned char vmode; } kern_t;
static const kern_t g_k[] = {
    { "warm",      k_regmix32,  60000u, 876u },   /* 워밍업 — DOSBox cycles=max 램프가 오르는 동안. 풀이에 안 쓴다 */
    { "regmix16",  k_regmix16,  60000u, 10242u },
    { "regmix32",  k_regmix32,  60000u, 876u },
    { "regu1",     k_regu1,     60000u, 10774u },
    { "regu2",     k_regu2,     60000u, 10798u },
    { "regu4",     k_regu4,     60000u, 11584u },
    { "regu8",     k_regu8,     60000u, 10536u },
    { "sum8",      k_sum8,        400u, 530u },
    { "sum16",     k_sum16,       400u, 533u },
    { "sum32",     k_sum32,       400u, 568u },
    { "xsum16",    k_xsum16,      400u, 278u },
    { "count16",   k_count16,     400u, 106u },
    { "fill8",     k_fill8,       400u, 238u },
    { "fill16",    k_fill16,      400u, 226u },
    { "fill32",    k_fill32,      400u, 230u },
    { "inc8",      k_inc8,        400u, 234u },
    { "inc16",     k_inc16,       400u, 218u },
    { "inc32",     k_inc32,       400u, 227u },
    { "xor16",     k_xor16,       400u, 161u },
    { "addcopy16", k_addcopy16,   400u, 162u },
    { "ldw1",      k_ldw1,      60000u, 32468u },
    { "ldw2",      k_ldw2,      60000u, 42237u },
    { "ldw8",      k_ldw8,      60000u, 11556u },
    { "lif",       k_lif,       60000u, 9820u },
    { "lcall",     k_lcall,     60000u, 1533u },
    { "lnest4",    k_lnest4,    60000u, 15346u },
    { "lsw",       k_lsw,       60000u, 2066u },
    { "lbig",      k_lbig,      60000u, 899u },
    { "lbig4",     k_lbig4,     60000u, 200u },
    { "lbig16",    k_lbig16,    10000u, 293u },
#ifndef __NT__   /* Win32 판: VGA 메모리·포트는 링 3 에서 못 짚는다 */
    { "v13w8",     k_v13w8,         10u, 300u, 0, 0x13 },
    { "v13w16",    k_v13w16,        10u, 495u, 0, 0x13 },
    { "v13w32",    k_v13w32,        10u, 514u, 0, 0x13 },
    { "v13r8",     k_v13r8,         10u, 233u, 0, 0x13 },
    { "v12pl",     k_v12pl,         10u, 135u, 0, 0x12 },
    { "v12rd",     k_v12rd,         10u, 300u, 0, 0x12 },
    { "v12xor",    k_v12xor,        10u, 300u, 0, 0x12 },
    { "dac",       k_dac,          100u, 225u, 0, 0 },
    { "st3da",     k_st3da,        100u, 50u, 0, 0 },
#endif
    { "fsum",      k_fsum,          10u, 24476u, s_fp, 0 },
    { "fdot",      k_fdot,          10u, 18217u, s_fp, 0 },
    { "fmix",      k_fmix,       10000u, 15909u, s_fninit, 0 },
    { "fdiv",      k_fdiv,       10000u, 34585u, s_fninit, 0 },
    { "fild",      k_fild,          10u, 10774u, s_int16, 0 },
    { "bigcode",   k_bigcode,      100u, 1197u, 0, 0 },
    { "bc1",       k_bc1,          100u, 1197u, 0, 0 },
    { "bc8",       k_bc8,          100u, 1197u, 0, 0 },
    { "bc32",      k_bc32,         100u, 1197u, 0, 0 },
    { "repmovs",   k_repmovs,       10u, 27588u, 0, 0 },
    { "repstos",   k_repstos,       10u, 36157u, 0, 0 },
    { "segld",     k_segld,      60000u, 100u, 0, 0 },
    { "farret",    k_farret,     60000u, 100u, 0, 0 },
    { "farcall",   k_farcall,    60000u, 100u, 0, 0 },
#ifdef __386__
    /* 코드 크기 사다리 — outer = 2.4 억 / (단위 수 × 6) */
    { "cs4k",      k_code,           1u, 167504u, s_cs4k, 0 },
    { "cs16k",     k_code,           1u, 41634u, s_cs16k, 0 },
    { "cs64k",     k_code,           1u, 10383u, s_cs64k, 0 },
    { "cs256k",    k_code,           1u, 2594u, s_cs256k, 0 },
    { "cs1m",      k_code,           1u, 648u, s_cs1m, 0 },
    { "cs2m",      k_code,           1u, 324u, s_cs2m, 0 },
    /* Quake 닮은꼴 — 호출 수는 생성기가 정한다 (reps 줄은 1).  q1kf = 균등(치우침 없음) · q1kp = 주기 분기 */
    { "q64",       k_q,              1u, 1u, s_q64, 0 },
    { "q96",       k_q,              1u, 1u, s_q96, 0 },
    { "q128",      k_q,              1u, 1u, s_q128, 0 },
    { "q256",      k_q,              1u, 1u, s_q256, 0 },
    { "q1k",       k_q,              1u, 1u, s_q1k, 0 },
    { "q4k",       k_q,              1u, 1u, s_q4k, 0 },
    { "q1kp",      k_q,              1u, 1u, s_q1kp, 0 },
    { "q1kf",      k_q,              1u, 1u, s_q1kf, 0 },
#ifndef __NT__
    /* ★패스 단가 — 한 번 실행의 시간 (w 연달아 · t 틱마다 · e 캐시 비운 뒤).  setup 이 번역까지 (시간 밖) */
    { "pcsw",      k_pcsw,           1u, 1u, s_pcs, 0 },
    { "pcst",      k_pcst,           1u, 1u, s_pcs, 0 },
    { "pcse",      k_pcse,           1u, 1u, s_pcs, 0 },
    { "pcsg1",     k_pcsg1,          1u, 1u, s_pcs, 0 },
    { "pcsg10",    k_pcsg10,         1u, 1u, s_pcs, 0 },
    { "pqw",       k_pqw,            1u, 1u, s_pq, 0 },
    { "pqg1",      k_pqg1,           1u, 1u, s_pq, 0 },
    { "pqg10",     k_pqg10,          1u, 1u, s_pq, 0 },
    { "pqg10u",    k_pqg10u,         1u, 1u, s_pq, 0 },
    { "pqg100u",   k_pqg100u,        1u, 1u, s_pq, 0 },
    { "pqa",       k_pqa,            1u, 1u, s_pq, 0 },
    { "zw256",     k_qw_n,      200000u, 1u, s_pq256, 0 },
    { "zg256",     k_qg1_n,       1500u, 1u, s_pq256, 0 },
    { "zw1k",      k_qw_n,       60000u, 1u, s_pq1k, 0 },
    { "zg1k",      k_qg1_n,       1500u, 1u, s_pq1k, 0 },
    { "za10u1k",   k_qa10u,      30000u, 1u, s_pq1k, 0 },
    { "za1m1k",    k_qa1m,        1500u, 1u, s_pq1k, 0 },
    { "rw2k",      k_rw_n,       60000u, 1u, s_prg2k, 0 },
    { "ra10u2k",   k_ra10_n,     30000u, 1u, s_prg2k, 0 },
    { "rg2k",      k_rg1_n,       1500u, 1u, s_prg2k, 0 },
    { "rt2k",      k_rt_n,          40u, 1u, s_prg2k, 0 },
    { "zt1k",      k_qt_n,          40u, 1u, s_pq1k, 0 },
    { "zw4k",      k_qw_n,       15000u, 1u, s_pq4k, 0 },
    { "zg4k",      k_qg1_n,       1500u, 1u, s_pq4k, 0 },
    { "pqt",       k_pqt,            1u, 1u, s_pq, 0 },
    { "pqe",       k_pqe,            1u, 1u, s_pq, 0 },
#endif
    /* §z0chk — 시간이 아니라 자가검사 (DESIGN-PERF-CASES §9): 한계 경계 접근의 폴트 여부·벡터·값 */
#ifndef __NT__
    { "z0chk",     k_z0,             1u, 1u, s_z0chk, 0 },
    { "zdchk",     k_z0,             1u, 1u, s_zdchk, 0 },
#endif
#endif
};
#define NK (sizeof(g_k) / sizeof(g_k[0]))

#if defined(__386__) && !defined(__NT__)
#include <i86.h>

/* ★`nf` — 비평탄 PM (DESIGN-PERF-CASES §4).  DJGPP 앱(Quake)은 DS·ES·SS 가 평탄하지 않다 (limit < 4 GB).
 *   DS 디스크립터를 복사해 limit 만 256 MB 로 줄인 LDT 셀렉터를 DPMI 로 만들고, 커널 «시간 구간» 동안 DS·ES·SS 에 싣는다.
 *   base 는 0 그대로 — 주소가 안 바뀌어 C 코드가 그대로 돈다.  «평탄하지 않다» 는 limit 로 충분하다: 우리 JIT 은 limit
 *   ≠ 4 GB 면 비평탄(세그먼트 게이트)으로 번역하고, 게이트 코드는 base 값에 무관하다.  DOSBox 는 모양을 가르지 않는다. */
static unsigned short g_nf_sel, g_nf_ds, g_nf_ss;
extern unsigned short rd_ds(void);
#pragma aux rd_ds = "mov ax, ds" value [ax];
extern unsigned short rd_ss(void);
#pragma aux rd_ss = "mov ax, ss" value [ax];
extern void ld_dses(unsigned short sel);
#pragma aux ld_dses = "mov ds, ax" "mov es, ax" parm [ax] modify exact [];
extern void ld_ss(unsigned short sel);
#pragma aux ld_ss = "mov ss, ax" parm [ax] modify exact [];
static unsigned short nf_make(void)
{
    union REGS r; struct SREGS sr; unsigned char d[8]; unsigned short sel;
    segread(&sr);
    r.w.ax = 0x0000; r.w.cx = 1; int386(0x31, &r, &r);             /* LDT 디스크립터 하나 */
    if (r.x.cflag) return 0;
    sel = r.w.ax;
    sr.es = sr.ds; r.w.ax = 0x000B; r.w.bx = sr.ds; r.x.edi = (unsigned int)d;
    int386x(0x31, &r, &r, &sr);                                     /* DS 디스크립터 복사 */
    if (r.x.cflag) return 0;
    d[0] = 0xFF; d[1] = 0xFF; d[6] = (unsigned char)((d[6] & 0xF0u) | 0x00u);   /* limit 필드 0x0FFFF (G=1) = 256 MB − 1 */
    r.w.ax = 0x000C; r.w.bx = sel; r.x.edi = (unsigned int)d;
    int386x(0x31, &r, &r, &sr);                                     /* 새 셀렉터에 쓴다 */
    if (r.x.cflag) return 0;
    return sel;
}
#endif

#if defined(__386__) && !defined(__NT__)
/* ══ §z0chk — Z0 축(ES·SS·DS = base 0 · expand-up · 한계 < 4G)의 한계 경계 자가검사 ═══════════════════════════════
 *   힙의 페이지 P 끝이 한계가 되는 셀렉터(base 0 · G=1 · limit 필드 P>>12 → 한계 L = P + 0xFFF)를 DS·ES·SS 에 싣고,
 *   연산 × 세그먼트 × 위치(off = L − w + 1 + d, d = −2..+2) 마다 생성한 작은 함수를 부른다.  기대: d > 0 이면 폴트
 *   (SS 면 #SS=12, 그 밖 #GP=13) · 아니면 폴트 없음 + 값.  IDT 12·13 을 잠시 우리 처리기로 (DOS/4GW 원시 = 링 0) —
 *   처리기는 벡터를 적고 복구 지점으로 iretd.  케이스는 cli 안에서 두 번(번역 · 캐시) 돈다.  어긋난 줄만 찍고 합계. */
#include <string.h>
static unsigned long g_zarg, g_zval, g_zvec, g_zrec, g_zflat, g_znf, g_zfail, g_zpass;
extern unsigned int rd_cs16(void);
#pragma aux rd_cs16 = "xor eax, eax" "mov ax, cs" value [eax];
static unsigned char *g_zcode, *g_zbuf, *g_zh;
extern void z_sidt(void *p);
#pragma aux z_sidt = "sidt [eax]" parm [eax] modify exact [];
extern void z_cli(void);
#pragma aux z_cli = "cli" modify exact [];
extern void z_sti(void);
#pragma aux z_sti = "sti" modify exact [];
extern unsigned long z_esp(void);
#pragma aux z_esp = "mov eax, esp" value [eax];
static unsigned int g_zo;
static void zb(unsigned char v) { g_zcode[g_zo++] = v; }
static void zd(unsigned long v) { unsigned int i; for (i = 0; i < 4u; i++) zb((unsigned char)(v >> (8u * i))); }
/* 연산: 0 r1 · 1 r2 · 2 r4 · 3 w1 · 4 w2 · 5 w4 · 6 rmw4 · 7 fld m64 · 8 fld m80 · 9 fstp m64 · 10 movsd · 11 stosd · 12 r4 평탄 전환 */
static const char *const g_zop_nm[13] = { "r1","r2","r4","w1","w2","w4","rmw4","fld64","fld80","fst64","movsd","stosd","flatsw" };
static const unsigned char g_zop_w[13] = { 1,2,4,1,2,4,4,8,10,8,4,4,4 };
/* seg: 0 DS · 1 ES · 2 SS(ebp) */
static unsigned int z_gen(unsigned int op, unsigned int seg)
{
    unsigned int rec_at;
    g_zo = 0;
    zb(0x53); zb(0x51); zb(0x52); zb(0x56); zb(0x57); zb(0x55);           /* push ebx ecx edx esi edi ebp */
    zb(0xDB); zb(0xE3);                                                   /* fninit — 폴트로 남은 x87 스택을 비운다 */
    zb(0x8B); zb(0x35); zd((unsigned long)&g_zarg);                       /* mov esi,[g_zarg] */
    zb(0x89); zb(0xF7); zb(0x89); zb(0xF5);                               /* mov edi,esi · mov ebp,esi */
    zb(0xB8); zd(0x11223344ul);                                           /* mov eax, 무늬 */
    {   unsigned char pre = (seg == 1u) ? 0x26 : 0;                        /* ES 덮어쓰기 */
        unsigned char rm = (seg == 2u) ? 0x45 : 0x06;                      /* [ebp+0] (SS) · [esi] */
#define ZM() do { if (pre) zb(pre); } while (0)
#define ZRM() do { zb(rm); if (seg == 2u) zb(0); } while (0)
        switch (op) {
        case 0: ZM(); zb(0x8A); ZRM(); break;
        case 1: zb(0x66); ZM(); zb(0x8B); ZRM(); break;
        case 2: ZM(); zb(0x8B); ZRM(); break;
        case 3: ZM(); zb(0x88); ZRM(); break;
        case 4: zb(0x66); ZM(); zb(0x89); ZRM(); break;
        case 5: ZM(); zb(0x89); ZRM(); break;
        case 6: ZM(); zb(0x01); ZRM(); break;
        case 7: ZM(); zb(0xDD); zb((unsigned char)(rm & 0xC7u)); if (seg == 2u) zb(0); zb(0xDD); zb(0xD8); break;   /* fld qword ; fstp st0 */
        case 8: ZM(); zb(0xDB); zb((unsigned char)((rm & 0xC7u) | 0x28u)); if (seg == 2u) zb(0); zb(0xDD); zb(0xD8); break;   /* fld tbyte */
        case 9: zb(0xD9); zb(0xEE); ZM(); zb(0xDD); zb((unsigned char)((rm & 0xC7u) | 0x18u)); if (seg == 2u) zb(0); break;   /* fldz ; fstp qword */
        case 10: zb(0xA5); break;                                          /* movsd  ds:esi → es:edi */
        case 11: zb(0xAB); break;                                          /* stosd  es:edi */
        case 12:                                                           /* DS 평탄 → 읽기(폴트 없음) → DS nf → 읽기 */
            zb(0x8B); zb(0x1D); zd((unsigned long)&g_zflat);               /* mov ebx,[g_zflat] */
            zb(0x8B); zb(0x0D); zd((unsigned long)&g_znf);                 /* mov ecx,[g_znf] */
            zb(0x8E); zb(0xDB);                                            /* mov ds,bx */
            zb(0x8B); zb(0x06);                                            /* mov eax,[esi] */
            zb(0x8E); zb(0xD9);                                            /* mov ds,cx */
            zb(0x8B); zb(0x06);                                            /* mov eax,[esi] */
            break;
        }
#undef ZM
#undef ZRM
    }
    zb(0xA3); zd((unsigned long)&g_zval);                                  /* mov [g_zval],eax */
    zb(0xEB); zb(0x07);                                                    /* jmp +7 (복구 건너뜀) */
    rec_at = g_zo;
    zb(0xC7); zb(0x05); zd((unsigned long)&g_zval); zd(0xDEADu);           /* REC: (아래 jmp 와 합쳐 10+? — 길이는 위 jmp 가 건넌다) */
    g_zcode[rec_at - 1u] = (unsigned char)(g_zo - rec_at);                 /* jmp 거리 맞춤 */
    zb(0x5D); zb(0x5F); zb(0x5E); zb(0x5A); zb(0x59); zb(0x5B); zb(0xC3);
    return rec_at;
}
static void z_handlers(void)
{
    unsigned int o = 0, c;
    for (c = 12; c <= 13; c++) {
        g_zh[o++] = 0xC7; g_zh[o++] = 0x05;                                /* mov dword [g_zvec], c */
        { unsigned long a = (unsigned long)&g_zvec; unsigned int i; for (i = 0; i < 4u; i++) g_zh[o++] = (unsigned char)(a >> (8u * i)); }
        g_zh[o++] = (unsigned char)c; g_zh[o++] = 0; g_zh[o++] = 0; g_zh[o++] = 0;
        g_zh[o++] = 0x83; g_zh[o++] = 0xC4; g_zh[o++] = 0x04;              /* add esp,4 (오류 코드) */
        g_zh[o++] = 0xA1;                                                  /* mov eax,[g_zrec] */
        { unsigned long a = (unsigned long)&g_zrec; unsigned int i; for (i = 0; i < 4u; i++) g_zh[o++] = (unsigned char)(a >> (8u * i)); }
        g_zh[o++] = 0x89; g_zh[o++] = 0x04; g_zh[o++] = 0x24;              /* mov [esp],eax */
        g_zh[o++] = 0xCF;                                                  /* iretd */
        o = (o + 15u) & ~15u;
    }
}
static unsigned short z_make_sel(unsigned long limit_pages, int zd)
{
    union REGS r; struct SREGS sr; unsigned char d[8]; unsigned short sel;
    segread(&sr);
    r.w.ax = 0x0000; r.w.cx = 1; int386(0x31, &r, &r);
    if (r.x.cflag) return 0;
    sel = r.w.ax;
    sr.es = sr.ds; r.w.ax = 0x000B; r.w.bx = sr.ds; r.x.edi = (unsigned int)d;
    int386x(0x31, &r, &r, &sr);
    if (r.x.cflag) return 0;
    d[0] = (unsigned char)limit_pages; d[1] = (unsigned char)(limit_pages >> 8);
    d[6] = (unsigned char)((d[6] & 0xF0u) | ((limit_pages >> 16) & 0x0Fu));
    if (zd) d[5] |= 0x04u;                                         /* §zd — 아래로 확장 (E) · B=1 은 DS 의 것 그대로 */
    r.w.ax = 0x000C; r.w.bx = sel; r.x.edi = (unsigned int)d;
    int386x(0x31, &r, &r, &sr);
    if (r.x.cflag) return 0;
    return sel;
}
/* zd = 0: Z0 판 (expand-up · 한계 L = P + 0xFFF — 상한 경계).  zd = 1: §zd-axis 판 — expand-down · 한계 P − 1 (유효 = off ≥ P · 4G−1 이하):
 *   하한 경계 off = P + d (d < 0 이면 폴트) 와 4G 넘김 off = 2³² − w + d (d = 1·2 — 폭이 2 이상인 비문자열 연산) 를 본다. */
static void s_zchk(int zd)
{
    unsigned char idtr[6]; unsigned char *idt, save[16];
    unsigned long P, L, raw; unsigned short sel, ds0, ss0, cs0;
    unsigned int op, seg, rep; int dd;
    g_zfail = g_zpass = 0;
    g_zcode = (unsigned char *)malloc(256); g_zh = (unsigned char *)malloc(64);
    {   /* 시험 페이지는 전역·스택·코드보다 «위» 여야 한다 (한계 아래에서 C 와 처리기가 돈다) — 큰 덩어리를 잡아 그 안에서 고른다 */
        unsigned long lo = z_esp(), sz = 4ul << 20;
        if ((unsigned long)&g_zpass > lo) lo = (unsigned long)&g_zpass;
        if ((unsigned long)g_zcode > lo) lo = (unsigned long)g_zcode;
        if ((unsigned long)g_zh > lo) lo = (unsigned long)g_zh;
        lo += 0x10000ul;
        if (zd) {
            /* §zd — 유효 구간이 «위» 라 시험 페이지가 전역·코드·스택·처리기보다 «아래» 여야 한다 (SS 도 그 셀렉터 — push 가
             *   한계 위를 짚어야 한다).  1 MB 아래 DOS 메모리 블록(DPMI 0100h)을 잡아 그 안에 둔다 — 프로그램은 1 MB 위에 산다. */
            union REGS r;
            r.w.ax = 0x0100; r.w.bx = (unsigned short)((4u * 4096u) >> 4); int386(0x31, &r, &r);
            if (!g_zcode || !g_zh || r.x.cflag) { p_str("[z0] FAIL DOS 메모리\n"); g_zfail = 1; return; }
            raw = (unsigned long)r.w.ax << 4;
            P = (raw + 4095ul) & ~4095ul;
        } else {
        raw = (unsigned long)malloc(sz);
        if (!g_zcode || !g_zh || !raw) { p_str("[z0] FAIL malloc\n"); g_zfail = 1; return; }
        P = ((raw > lo ? raw : lo) + 4095ul) & ~4095ul;
        if (P + 3ul * 4096ul > raw + sz) { p_str("[z0] SKIP 덩어리가 낮다 raw="); p_hex32(raw); p_str(" lo="); p_hex32(lo); p_char('\n'); g_zfail = 1; return; }
        }
    }
    L = P + 0xFFFul; g_zbuf = (unsigned char *)P;
    if (zd ? ((unsigned long)&g_zarg < P + 3ul * 4096ul || (unsigned long)g_zcode < P + 3ul * 4096ul || (unsigned long)g_zh < P + 3ul * 4096ul
              || z_esp() < P + 3ul * 4096ul)
           : ((unsigned long)&g_zarg > P || (unsigned long)g_zcode > P || (unsigned long)g_zh > P || z_esp() > P)) {
        p_str("[z0] SKIP 전역·코드·스택이 한계 위에 있다 g="); p_hex32((unsigned long)&g_zarg); p_str(" esp="); p_hex32(z_esp());
        p_str(" P="); p_hex32(P); p_char('\n'); g_zfail = 1; return; }
    ds0 = rd_ds(); ss0 = rd_ss(); cs0 = (unsigned short)rd_cs16();
    sel = z_make_sel(zd ? (P >> 12) - 1ul : (P >> 12), zd);
    if (!sel) { p_str("[z0] FAIL DPMI\n"); g_zfail = 1; return; }
    g_zflat = ds0; g_znf = sel;
    p_str(zd ? "[z0] zd P=" : "[z0] L="); p_hex32(zd ? P : L); p_str(" sel="); p_hex32(sel); p_char('\n');
    z_handlers();
    z_sidt(idtr); idt = (unsigned char *)(*(unsigned long *)(idtr + 2));
    memcpy(save, idt + 12 * 8, 16);
    {   unsigned int v;
        for (v = 12; v <= 13; v++) {
            unsigned long h = (unsigned long)g_zh + (v - 12u) * 32u;   /* 처리기 둘은 16 정렬 — 첫 판이 ≤ 32 */
            unsigned char *g = idt + v * 8;
            g[0] = (unsigned char)h; g[1] = (unsigned char)(h >> 8); g[2] = (unsigned char)cs0; g[3] = (unsigned char)(cs0 >> 8);
            g[4] = 0; g[5] = 0x8E; g[6] = (unsigned char)(h >> 16); g[7] = (unsigned char)(h >> 24);
        }
    }
    for (op = 0; op < 13u; op++)
        for (seg = 0; seg < 3u; seg++) {
            unsigned int rec; unsigned long w = g_zop_w[op];
            if ((op >= 10u || op == 12u) && seg) continue;                  /* 문자열·전환은 DS/ES 고정 꼴 하나 */
            rec = z_gen(op, seg);
            for (dd = -2; dd <= 4; dd++)
                for (rep = 0; rep < 2u; rep++) {
                    unsigned long off, i, expv, fv = (seg == 2u ? 12ul : 13ul);
                    if (dd > 2) {                                           /* §zd — 4G 넘김 (d = 1·2) */
                        if (!zd || w < 2u || op >= 10u) continue;
                        off = 0ul - w + (unsigned long)(dd - 2); expv = fv;
                    } else if (zd) { off = P + (unsigned long)(long)dd; expv = (dd < 0) ? fv : 0ul; }
                    else { off = L - w + 1ul + (unsigned long)(long)dd; expv = (dd > 0) ? fv : 0ul; }
                    for (i = 0; i < 3u * 4096u; i++) g_zbuf[i] = (unsigned char)(i * 29u + 7u);
                    if (op == 12u) { off = zd ? P - 1ul : L + 1ul; expv = 13; }   /* 평탄일 땐 통과, 시험 셀렉터로 바꾼 뒤 폴트 */
                    g_zarg = off; g_zvec = 0; g_zval = 0; g_zrec = (unsigned long)g_zcode + rec;
                    z_cli();
                    ld_dses(sel); ld_ss(sel);
                    ((void (*)(void))g_zcode)();
                    ld_ss(ss0); ld_dses(ds0);
                    z_sti();
                    {   int bad = (g_zvec != expv);
                        if (!bad && !expv && op <= 2u) {                     /* 읽기 값 */
                            unsigned long m = (op == 0u) ? 0xFFul : (op == 1u) ? 0xFFFFul : 0xFFFFFFFFul;
                            unsigned long want = (*(unsigned long *)(g_zbuf + (off - P))) & m;
                            unsigned long got = g_zval & m;
                            bad = (got != want);
                        }
                        if (!bad && !expv && (op >= 3u && op <= 5u)) {       /* 쓰기 값 (eax 무늬) */
                            unsigned long m = (op == 3u) ? 0xFFul : (op == 4u) ? 0xFFFFul : 0xFFFFFFFFul;
                            bad = ((*(unsigned long *)(g_zbuf + (off - P)) & m) != (0x11223344ul & m));
                        }
                        if (bad) { g_zfail++;
                            p_str("[z0] BAD "); p_str(g_zop_nm[op]); p_str(seg == 0u ? " DS" : seg == 1u ? " ES" : " SS");
                            p_str(" d="); p_char(dd < 0 ? '-' : '+'); p_char((char)('0' + (dd < 0 ? -dd : dd))); p_str(dd > 2 ? "(4G)" : ""); p_str(" rep="); p_dec(rep);
                            p_str(" vec="); p_dec(g_zvec); p_str(" exp="); p_dec(expv); p_str(" val="); p_hex32(g_zval); p_char('\n');
                        } else g_zpass++;
                    }
                }
        }
    memcpy(idt + 12 * 8, save, 16);
    p_str("[z0] pass "); p_dec(g_zpass); p_str(" fail "); p_dec(g_zfail); p_char('\n');
}
static void s_z0chk(void) { s_zchk(0); }
static void s_zdchk(void) { s_zchk(1); }
static unsigned long k_z0(unsigned int n) { (void)n; return g_zfail; }
#endif

#ifdef __386__
#include <process.h>
static char g_cmd[130];
#endif
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static void run_one(const kern_t *k)
{
    ptime_t t0, t1;
    unsigned long s = 0;
    unsigned int i, r;
    for (i = 0; i < NBUF * 2u; i++) { g_a[i] = (unsigned char)(i * 7u + 1u); g_b[i] = (unsigned char)(i * 13u); }
    if (k->setup) k->setup();
    p_str("[perf] begin "); p_str(k->name); p_char('\n');
    perf_phase_mark();
    if (k->vmode) set_vmode(k->vmode);
#if defined(__386__) && !defined(__NT__)
    if (g_nf_sel) { ld_dses(g_nf_sel); ld_ss(g_nf_sel); }            /* §nf — 시간 구간만 비평탄 */
#endif
    ptime_now(&t0);
    for (r = 0; r < k->outer; r++) s += k->fn(k->inner);
    ptime_now(&t1);
#if defined(__386__) && !defined(__NT__)
    if (g_nf_sel) { ld_ss(g_nf_ss); ld_dses(g_nf_ds); }
#endif
    if (k->vmode) set_vmode(3);
    perf_phase_mark();
    g_sink ^= s;
    p_str("[perf] "); p_str(k->name);
    p_str(" reps="); p_dec((unsigned long)k->outer * k->inner);
    p_str(" pit="); p_hex32(ptime_diff(&t0, &t1));
    p_str(" sink="); p_hex32(s);
    p_char('\n');
}


void main(void)
{
#ifdef __386__
    char *tail = getcmd(g_cmd);                  /* DOS/4GW — 명령줄 꼬리 (clib) */
#else
    /* 명령줄 = PSP:80 (tiny 모델이라 DS = PSP) */
    unsigned char len = *(unsigned char *)0x80;
    char *tail = (char *)0x81;
#endif
    char word[16];
    unsigned int i = 0, w, k;
#ifndef __386__
    tail[len] = 0;
#endif
    pit_mode2();
    p_str("[perf] start perfr\n");
#if defined(__NT__)
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); p_str("[perf] qpf="); p_dec((unsigned long)f.QuadPart); p_str(" (pit= 값의 단위)\n"); }
#endif
#if defined(__386__) && !defined(__NT__)
    /* 모드 검증 — 같은 PERFP.EXE 가 확장기 진입 방식(원시 · VCPI)에 따라 페이징이 켜지기도 꺼지기도 한다.  두 축이
     * 같은 조건인지를 게스트 자신이 말하게 한다 (CR0.PG = 비트 31).  DOS/4GW 는 원시·VCPI 모두 링 0 이라 읽힌다. */
    { extern unsigned long rd_cr0(void);
#pragma aux rd_cr0 = "mov eax, cr0" value [eax];
      extern unsigned long rd_cs(void);
#pragma aux rd_cs = "xor eax, eax" "mov ax, cs" value [eax];
      p_str("[perf] cpu cs="); p_hex32(rd_cs()); p_str(" cr0="); p_hex32(rd_cr0()); p_char('\n'); }
#endif
    for (;;) {
        while (tail[i] == ' ') i++;
        if (!tail[i] || tail[i] == '\r') break;
        w = 0;
        while (tail[i] && tail[i] != ' ' && tail[i] != '\r' && w < sizeof(word) - 1u) {
            char c = tail[i++];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);    /* DOS 는 명령줄을 대문자로 줄 수 있다 */
            word[w++] = c;
        }
        word[w] = 0;
#if defined(__386__) && !defined(__NT__)
        if (streq(word, "nf")) {                                        /* §nf — 이후 커널을 비평탄 DS·ES·SS 로 */
            g_nf_ds = rd_ds(); g_nf_ss = rd_ss(); g_nf_sel = nf_make();
            p_str("[perf] nf sel="); p_hex32(g_nf_sel); p_str(" ds="); p_hex32(g_nf_ds); p_str(" ss="); p_hex32(g_nf_ss); p_char('\n');
            if (!g_nf_sel) { p_str("[perf] nf FAIL (DPMI)\n"); break; }
            continue;
        }
#endif
        if (streq(word, "*")) { for (k = 0; k < NK; k++) run_one(&g_k[k]); continue; }
        for (k = 0; k < NK; k++) if (streq(word, g_k[k].name)) break;
        if (k < NK) run_one(&g_k[k]);
        else { p_str("[perf] unknown "); p_str(word); p_char('\n'); }
    }
    pit_mode3();
    p_str("[perf] end sink="); p_hex32(g_sink); p_char('\n');
}
