/* tools/tests/cpu/real/imulsem.c
 *
 * §imul-sem — IMUL 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * 왜 필요한가.  JIT 은 이 부류를 호스트 `imul` 로 번역한다 — 곱과 CF/OF 는 실리콘이
 * 주지만 자리 배치 · 즉치 폭 · 플래그 커밋은 우리 번역의 몫이다.  이 시험이 그 번역을
 * 실리콘과 맞댄다.
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 (`src/guest/cpu/x86/jit/emit/` 의 .jem 꼴) = **우리 번역**
 *
 * ★판정 마스크가 **여섯 비트 전부**다 — 시프트와 다른 자리이고, 그게 이 부류의
 *   요점이다:
 *     · CF/OF — 유도된다.  「전체 곱이 잘린 결과의 부호확장과 다른가」
 *     · SF/ZF/AF/PF — SDM 은 미정의로 두지만 **우리는 보존한다**.  보존은
 *       「우리 마음대로」가 아니라 「그대로 남는다」이므로 오라클이 **계속 비교**
 *       한다.  ∴ 마스크가 없다.
 *
 * ★`-3` 으로 컴파일한다 (lfbtest·strrun 전례).  0F AF 는 386, 69/6B 는 186 이라
 *   공용 `-0` 8086 코드젠으로는 인코딩 자체가 안 나온다.  덕분에 **폭 4 도 잰다**
 *   — `shiftsem` 이 -0 이라 못 쟀던 자리다.
 *
 * Build:  make build/tests/imulsem.com && tools/build-testcpu-fixture.sh imulsem
 * Run:    experiments/ini/cpu/imulsem-rm.ini  (두 레그 대조는 tools/testcpu-pivot-campaign.sh)
 */
#include "test_lib.h"

/* ── 2-피연산자 (0F AF) ────────────────────────────────────────────────────
 * 16비트는 결과와 플래그를 한 번에 돌려준다 ([dx ax]).  32비트는 48비트를 못
 * 돌려주므로 **결과 함수와 플래그 함수로 나눈다** — 같은 입력으로 두 번 부른다. */

unsigned long imul2_16(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux imul2_16 = "push dx" "popf" "imul ax,bx" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx dx];

/* ★16비트 타겟이라 aux 표기에 확장 레지스터 «이름» 을 못 쓴다 — 인수는 DX:AX /
 *   CX:BX 로 오고, 명령 안에서 붙여 쓴다 (strrun 의 `rep stosd` 와 같은 관용구). */
unsigned long imul2_32r(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux imul2_32r =                          \
    "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
    "shl ecx, 16" "and ebx, 0FFFFh" "or ebx, ecx" \
    "push si" "popf"                             \
    "imul eax, ebx"                              \
    "mov edx, eax" "shr edx, 16"                 \
    parm [ax dx] [bx cx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned int imul2_32f(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux imul2_32f =                          \
    "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
    "shl ecx, 16" "and ebx, 0FFFFh" "or ebx, ecx" \
    "push si" "popf"                             \
    "imul eax, ebx"                              \
    "pushf" "pop ax"                             \
    parm [ax dx] [bx cx] [si] value [ax] modify [ax bx cx dx si];

/* ── 3-피연산자 (69 = imm 전폭 · 6B = imm8 부호확장) ────────────────────────
 * ★즉치는 «코드 안의 값» 이라 인수로 못 준다 — 즉치마다 함수가 하나다.  그래서
 *   대표를 셋 고른다: 작은 양수(6B) · 작은 음수(6B) · 큰 값(69).  ★어느 인코딩이
 *   나오는지는 어셈블러가 정하고, 우리 emit 은 둘 다 호스트 69 폼으로 낸다 —
 *   그 «둘이 하나로» 는 emitter 의 사실이지 의미론이 아니다. */

unsigned long imul3_16_p5(unsigned int b, unsigned int sd);
#pragma aux imul3_16_p5 = "push dx" "popf" "imul ax,bx,5" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax bx dx];
unsigned long imul3_16_m5(unsigned int b, unsigned int sd);
#pragma aux imul3_16_m5 = "push dx" "popf" "imul ax,bx,-5" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax bx dx];
unsigned long imul3_16_big(unsigned int b, unsigned int sd);
#pragma aux imul3_16_big = "push dx" "popf" "imul ax,bx,4660" "pushf" "pop dx" \
    parm [bx] [dx] value [dx ax] modify [ax bx dx];

unsigned long imul3_32r(unsigned long b, unsigned int sd);
#pragma aux imul3_32r =                          \
    "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
    "push si" "popf"                             \
    "imul eax, eax, 305419896"                   \
    "mov edx, eax" "shr edx, 16"                 \
    parm [ax dx] [si] value [ax dx] modify [ax dx si];
unsigned int imul3_32f(unsigned long b, unsigned int sd);
#pragma aux imul3_32f =                          \
    "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
    "push si" "popf"                             \
    "imul eax, eax, 305419896"                   \
    "pushf" "pop ax"                             \
    parm [ax dx] [si] value [ax] modify [ax dx si];

/* ★`#pragma aux` 는 «인라인 시퀀스» 라 주소를 못 준다 — 함수 포인터로 부르려면
 *   진짜 함수로 한 겹 싸야 한다 (shiftsem 과 같은 이유). */
typedef unsigned long (*m2fn_t)(unsigned int, unsigned int, unsigned int);
typedef unsigned long (*m1fn_t)(unsigned int, unsigned int);
#define WRAP2(N) static unsigned long w_##N(unsigned int a, unsigned int b, \
                                            unsigned int sd) { return N(a, b, sd); }
#define WRAP1(N) static unsigned long w_##N(unsigned int b, unsigned int sd) \
                     { return N(b, sd); }
WRAP2(imul2_16)
WRAP1(imul3_16_p5) WRAP1(imul3_16_m5) WRAP1(imul3_16_big)

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF)

/* ★잘림 경계를 «넘는 쌍과 안 넘는 쌍» 이 둘 다 있어야 CF/OF 규칙이 실제로
 *   갈린다.  0x0100*0x0100 은 16비트를 넘고, 0x00FF*0x0002 는 안 넘는다. */
static const unsigned int V16[12] = {
    0x0000u, 0x0001u, 0xFFFFu, 0x0002u, 0x007Fu, 0x0080u,
    0x00FFu, 0x0100u, 0x7FFFu, 0x8000u, 0xAAAAu, 0x5555u
};
static const unsigned long V32[10] = {
    0x00000000UL, 0x00000001UL, 0xFFFFFFFFUL, 0x00000002UL, 0x0000FFFFUL,
    0x00010000UL, 0x7FFFFFFFUL, 0x80000000UL, 0xDEADBEEFUL, 0x0000007FUL
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

/* 2-피연산자 16비트 — 값 쌍 전부 × 씨앗 둘. */
static void run2_16(const char *tag, m2fn_t fn)
{
    unsigned long h = 2166136261UL;
    int i, j, si;
    for (i = 0; i < 12; i++)
        for (j = 0; j < 12; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;   /* CF=1 / CF=0 */
                unsigned long r = fn(V16[i], V16[j], seed);
                h = h_(h, (unsigned long)((unsigned int)r));
                h = h_(h, (unsigned long)((unsigned int)(r >> 16) & F_ALL));
            }
    log_str("[imulsem] "); log_str(tag);
    log_str(" def="); log_hex32(h); log_nl();
}

/* 3-피연산자 16비트 — 즉치가 코드 안에 있으므로 인수는 하나다. */
static void run1_16(const char *tag, m1fn_t fn)
{
    unsigned long h = 2166136261UL;
    int j, si;
    for (j = 0; j < 12; j++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0203u : 0x0202u;
            unsigned long r = fn(V16[j], seed);
            h = h_(h, (unsigned long)((unsigned int)r));
            h = h_(h, (unsigned long)((unsigned int)(r >> 16) & F_ALL));
        }
    log_str("[imulsem] "); log_str(tag);
    log_str(" def="); log_hex32(h); log_nl();
}

void main(void)
{
    unsigned long h;
    int i, j, si;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[imulsem] begin"); log_nl();

    run2_16("2op16 ", w_imul2_16);
    run1_16("3op16p", w_imul3_16_p5);
    run1_16("3op16m", w_imul3_16_m5);
    run1_16("3op16b", w_imul3_16_big);

    /* 2-피연산자 32비트 — 결과와 플래그를 따로 부른다 (48비트를 못 돌려준다). */
    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;
                h = h_(h, imul2_32r(V32[i], V32[j], seed));
                h = h_(h, (unsigned long)(imul2_32f(V32[i], V32[j], seed) & F_ALL));
            }
    log_str("[imulsem] 2op32  def="); log_hex32(h); log_nl();

    /* 3-피연산자 32비트. */
    h = 2166136261UL;
    for (j = 0; j < 10; j++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0203u : 0x0202u;
            h = h_(h, imul3_32r(V32[j], seed));
            h = h_(h, (unsigned long)(imul3_32f(V32[j], seed) & F_ALL));
        }
    log_str("[imulsem] 3op32  def="); log_hex32(h); log_nl();

    log_str("[imulsem] end"); log_nl();
    halt_guest();
}
