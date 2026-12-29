/* tools/tests/cpu/real/movxsem.c
 *
 * §movx-sem — MOVZX/MOVSX 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * JIT 은 이 부류를 호스트 `movzx`/`movsx` 로 번역한다 — 읽는 폭 · 쓰는 폭 · 원천
 * 자리는 우리 번역의 몫이다.  이 시험이 그 번역을 실리콘과 맞댄다:
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 (`src/guest/cpu/x86/jit/emit/` 의 .jem 꼴) = **우리 번역**
 *
 * ★★**이 셰이프에서 판정자는 바이트 게이트가 아니라 이것이다.**  이 셰이프가 사는
 *   사실(「읽는 폭이 오퍼랜드 폭과 다르다」)은 번역의 여러 갈래(REG 원천 꼴 · MEM 원천
 *   재료 경로)에 **따로** 내려간다.  한 갈래가 읽는 폭 대신 오퍼랜드 폭(`opw`)을 읽는
 *   부류의 결함은 바이트 게이트를 통과하고 여기서만 문다.
 *
 * ★16 폼을 **따로** 찍는다 (읽는폭 2 × 부호 2 × 쓰는폭 2 × 원천 REG·MEM).  폭이 틀린
 *   결함은 일부 폼에서 «우연히» 맞아 절반이 가려진다 — 합쳐 찍으면 그게 안 보인다.
 *
 * ★이 부류는 **플래그를 하나도 안 낸다**.  ∴ 씨앗 플래그가 그대로 돌아오는지가 그
 *   선언의 검산이고, 값만 재면 절반을 안 재는 것이다.
 *
 * ★**MEM 원천을 뺀 판은 축의 절반을 안 잰다** — 그래서 MEM 원천 폼을 함께 든다.
 *
 * Build:  make build/tests/movxsem.com && tools/build-testcpu-fixture.sh movxsem
 * Run:    experiments/ini/cpu/movxsem-rm.ini  (두 레그 대조는 tools/testcpu-pivot-campaign.sh)
 */
#include "test_lib.h"

/* ── 목적지 16비트 — 값(ax)과 플래그(dx)를 한 번에 받는다 ─────────────────── */
/* ★읽는 폭 2 → 쓰는 폭 2 인 넷은 **바이트로 직접 낸다**.  Watcom 어셈블러가
 *   `movzx ax, bx` 를 「Operand 2 too big」으로 거절하기 때문인데, 인코딩은 멀쩡히
 *   존재한다 (0F B7 /r · 0F BF /r — 16비트 모드에서 접두사 없이).  ★어셈블러가
 *   «쓸모없다» 고 보는 폼이지 «없는» 폼이 아니고, 우리 축은 「의미가 있는 것」이
 *   아니라 「인코딩이 있는 것」을 센다.  ModRM: C3 = (ax, bx) · 07 = (ax, [bx]). */
unsigned long zx_b16_r(unsigned char s, unsigned int sd);
#pragma aux zx_b16_r = "push dx" "popf" "movzx ax, bl" "pushf" "pop dx" \
    parm [bl] [dx] value [dx ax] modify [ax dx];
unsigned long sx_b16_r(unsigned char s, unsigned int sd);
#pragma aux sx_b16_r = "push dx" "popf" "movsx ax, bl" "pushf" "pop dx" \
    parm [bl] [dx] value [dx ax] modify [ax dx];
unsigned long zx_w16_r(unsigned int s, unsigned int sd);
#pragma aux zx_w16_r = "push dx" "popf" "db 0Fh, 0B7h, 0C3h" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax dx];
unsigned long sx_w16_r(unsigned int s, unsigned int sd);
#pragma aux sx_w16_r = "push dx" "popf" "db 0Fh, 0BFh, 0C3h" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax dx];

unsigned long zx_b16_m(void *p, unsigned int sd);
#pragma aux zx_b16_m = "push dx" "popf" "movzx ax, byte ptr [bx]" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax dx];
unsigned long sx_b16_m(void *p, unsigned int sd);
#pragma aux sx_b16_m = "push dx" "popf" "movsx ax, byte ptr [bx]" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax dx];
unsigned long zx_w16_m(void *p, unsigned int sd);
#pragma aux zx_w16_m = "push dx" "popf" "db 0Fh, 0B7h, 007h" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax dx];
unsigned long sx_w16_m(void *p, unsigned int sd);
#pragma aux sx_w16_m = "push dx" "popf" "db 0Fh, 0BFh, 007h" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax dx];

/* ── 목적지 32비트 — 값이 32비트라 값과 플래그를 나눈다 ────────────────────── */
unsigned long zx_b32_r(unsigned char s);
#pragma aux zx_b32_r = "movzx eax, bl" "mov edx, eax" "shr edx, 16" \
    parm [bl] value [ax dx] modify [ax dx];
unsigned long sx_b32_r(unsigned char s);
#pragma aux sx_b32_r = "movsx eax, bl" "mov edx, eax" "shr edx, 16" \
    parm [bl] value [ax dx] modify [ax dx];
unsigned long zx_w32_r(unsigned int s);
#pragma aux zx_w32_r = "movzx eax, bx" "mov edx, eax" "shr edx, 16" \
    parm [bx] value [ax dx] modify [ax dx];
unsigned long sx_w32_r(unsigned int s);
#pragma aux sx_w32_r = "movsx eax, bx" "mov edx, eax" "shr edx, 16" \
    parm [bx] value [ax dx] modify [ax dx];

unsigned long zx_b32_m(void *p);
#pragma aux zx_b32_m = "movzx eax, byte ptr [bx]" "mov edx, eax" "shr edx, 16" \
    parm [bx] value [ax dx] modify [ax dx];
unsigned long sx_b32_m(void *p);
#pragma aux sx_b32_m = "movsx eax, byte ptr [bx]" "mov edx, eax" "shr edx, 16" \
    parm [bx] value [ax dx] modify [ax dx];
unsigned long zx_w32_m(void *p);
#pragma aux zx_w32_m = "movzx eax, word ptr [bx]" "mov edx, eax" "shr edx, 16" \
    parm [bx] value [ax dx] modify [ax dx];
unsigned long sx_w32_m(void *p);
#pragma aux sx_w32_m = "movsx eax, word ptr [bx]" "mov edx, eax" "shr edx, 16" \
    parm [bx] value [ax dx] modify [ax dx];

/* 32비트 폼의 플래그 — 「하나도 안 낸다」의 검산. */
unsigned int zx_b32_rf(unsigned char s, unsigned int sd);
#pragma aux zx_b32_rf = "push dx" "popf" "movzx eax, bl" "pushf" "pop ax" \
    parm [bl] [dx] value [ax] modify [ax dx];
unsigned int sx_b32_rf(unsigned char s, unsigned int sd);
#pragma aux sx_b32_rf = "push dx" "popf" "movsx eax, bl" "pushf" "pop ax" \
    parm [bl] [dx] value [ax] modify [ax dx];
unsigned int zx_w32_rf(unsigned int s, unsigned int sd);
#pragma aux zx_w32_rf = "push dx" "popf" "movzx eax, bx" "pushf" "pop ax" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sx_w32_rf(unsigned int s, unsigned int sd);
#pragma aux sx_w32_rf = "push dx" "popf" "movsx eax, bx" "pushf" "pop ax" \
    parm [bx] [dx] value [ax] modify [ax dx];

unsigned int zx_b32_mf(void *p, unsigned int sd);
#pragma aux zx_b32_mf = "push dx" "popf" "movzx eax, byte ptr [bx]" "pushf" "pop ax" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sx_b32_mf(void *p, unsigned int sd);
#pragma aux sx_b32_mf = "push dx" "popf" "movsx eax, byte ptr [bx]" "pushf" "pop ax" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int zx_w32_mf(void *p, unsigned int sd);
#pragma aux zx_w32_mf = "push dx" "popf" "movzx eax, word ptr [bx]" "pushf" "pop ax" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sx_w32_mf(void *p, unsigned int sd);
#pragma aux sx_w32_mf = "push dx" "popf" "movsx eax, word ptr [bx]" "pushf" "pop ax" \
    parm [bx] [dx] value [ax] modify [ax dx];

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF)

/* ★부호가 갈리는 경계(0x7F/0x80 · 0x7FFF/0x8000)가 양쪽에 다 있어야 규칙이 실제로
 *   갈린다.  안 그러면 「언제나 0 을 펼친다」 같은 오답이 안 걸린다 — 그게 이
 *   셰이프의 가장 그럴듯한 오답이다 (zx 와 sx 가 갈리는 유일한 자리다). */
static const unsigned char V8[12] = {
    0x00u, 0x01u, 0x7Fu, 0x80u, 0xFFu, 0xAAu, 0x55u, 0x7Eu, 0x81u, 0x3Cu,
    0xC3u, 0xF0u
};
static const unsigned int V16[12] = {
    0x0000u, 0x0001u, 0x7FFFu, 0x8000u, 0xFFFFu, 0xAAAAu, 0x5555u, 0x00FFu,
    0x0100u, 0x3C3Cu, 0xC3C3u, 0x8001u
};

static unsigned char mb_;                  /* MEM 원천 — 바이트 */
static unsigned int  mw_;                  /* MEM 원천 — 워드  */

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

/* 목적지 16비트 — 값과 플래그가 한 번에 온다 ([dx ax]). */
#define RUN16(TAG, FN, VS, N, LOAD)                                           \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        int i, si;                                                            \
        for (i = 0; i < (N); i++)                                             \
            for (si = 0; si < 2; si++) {                                      \
                unsigned int seed = si ? 0x0AD7u : 0x0202u;                   \
                unsigned long r;                                              \
                LOAD;                                                         \
                r = FN;                                                       \
                h = h_(h, (unsigned long)((unsigned int)r));                  \
                h = h_(h, (unsigned long)((unsigned int)(r >> 16) & F_ALL));  \
            }                                                                 \
        log_str("[movxsem] " TAG " def="); log_hex32(h); log_nl();            \
    } while (0)

/* 목적지 32비트 — 값 함수와 플래그 함수를 «같은» 해시에 넣는다. */
#define RUN32(TAG, VFN, FFN, N, LOAD)                                         \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        int i, si;                                                            \
        for (i = 0; i < (N); i++)                                             \
            for (si = 0; si < 2; si++) {                                      \
                unsigned int seed = si ? 0x0AD7u : 0x0202u;                   \
                LOAD;                                                         \
                h = h_(h, VFN);                                               \
                h = h_(h, (unsigned long)(FFN & F_ALL));                      \
            }                                                                 \
        log_str("[movxsem] " TAG " def="); log_hex32(h); log_nl();            \
    } while (0)

void main(void)
{
    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[movxsem] begin"); log_nl();

    /* ── 원천 REG ─────────────────────────────────────────────────────── */
    RUN16("zx b>16 r", zx_b16_r(V8[i], seed),  V8,  12, (void)0);
    RUN16("sx b>16 r", sx_b16_r(V8[i], seed),  V8,  12, (void)0);
    RUN16("zx w>16 r", zx_w16_r(V16[i], seed), V16, 12, (void)0);
    RUN16("sx w>16 r", sx_w16_r(V16[i], seed), V16, 12, (void)0);

    RUN32("zx b>32 r", zx_b32_r(V8[i]),  zx_b32_rf(V8[i], seed),  12, (void)0);
    RUN32("sx b>32 r", sx_b32_r(V8[i]),  sx_b32_rf(V8[i], seed),  12, (void)0);
    RUN32("zx w>32 r", zx_w32_r(V16[i]), zx_w32_rf(V16[i], seed), 12, (void)0);
    RUN32("sx w>32 r", sx_w32_r(V16[i]), sx_w32_rf(V16[i], seed), 12, (void)0);

    /* ── 원천 MEM — ★축의 나머지 절반.  접근 경로가 값도 플래그도 안 깨는지. ── */
    RUN16("zx b>16 m", zx_b16_m(&mb_, seed), V8,  12, mb_ = V8[i]);
    RUN16("sx b>16 m", sx_b16_m(&mb_, seed), V8,  12, mb_ = V8[i]);
    RUN16("zx w>16 m", zx_w16_m(&mw_, seed), V16, 12, mw_ = V16[i]);
    RUN16("sx w>16 m", sx_w16_m(&mw_, seed), V16, 12, mw_ = V16[i]);

    RUN32("zx b>32 m", zx_b32_m(&mb_), zx_b32_mf(&mb_, seed), 12, mb_ = V8[i]);
    RUN32("sx b>32 m", sx_b32_m(&mb_), sx_b32_mf(&mb_, seed), 12, mb_ = V8[i]);
    RUN32("zx w>32 m", zx_w32_m(&mw_), zx_w32_mf(&mw_, seed), 12, mw_ = V16[i]);
    RUN32("sx w>32 m", sx_w32_m(&mw_), sx_w32_mf(&mw_, seed), 12, mw_ = V16[i]);

    log_str("[movxsem] end"); log_nl();
    halt_guest();
}
