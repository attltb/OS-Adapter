/* tools/tests/cpu/real/mulsem.c
 *
 * §mul-sem — 1-피연산자 MUL/IMUL 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * 왜 필요한가.  JIT 은 이 부류를 호스트 `mul`/`imul` 로 번역한다 — 곱과 CF/OF 는
 * 실리콘이 주지만 암묵 자리(누산기·DX)의 배치 · 폭 · 플래그 커밋은 우리 번역의 몫이다.
 * 이 시험이 그 번역을 실리콘과 맞댄다:
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 (`src/guest/cpu/x86/jit/emit/` 의 .jem 꼴) = **우리 번역**
 *
 * ★★그리고 **일치는 근거가 아니다.**  디스패치가 어긋나 JIT 레그에서도 HV 가 대신
 *   돌면 두 다리가 다 실리콘이라 «일치» 를 내면서 아무것도 안 잰다.  ∴ 이 시험의
 *   통과는 **변종**(번역에 결함을 일부러 심은 판)이 줄마다 무는지 확인한 뒤에만
 *   근거가 된다.
 *
 * ★판정 마스크가 **여섯 비트 전부**다: CF/OF 는 유도되고 SF/ZF/AF/PF 는 «보존»
 *   이므로 오라클이 계속 비교한다.
 *
 * ★`-3` 으로 컴파일한다 (imulsem 과 같은 이유) — 폭 4 를 재려면 32비트 폼이 든다.
 *
 * Build:  make build/tests/mulsem.com && tools/build-testcpu-fixture.sh mulsem
 * Run:    experiments/ini/cpu/mulsem-rm.ini  (두 레그 대조는 tools/testcpu-pivot-campaign.sh)
 */
#include "test_lib.h"

/* ── 폭 1 — AL × src → **AX**.  결과가 자리 하나이므로 [dx ax] 하나로 돌려준다. */
unsigned long mul8(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux mul8 = "mov cl,bl" "push dx" "popf" "mul cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long imul8(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux imul8 = "mov cl,bl" "push dx" "popf" "imul cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];

/* ── 폭 2 — AX × src → **DX:AX**.  결과가 32비트라 플래그를 따로 부른다. */
unsigned long mul16r(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux mul16r = "mov cx,bx" "push si" "popf" "mul cx" \
    parm [ax] [bx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned int mul16f(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux mul16f = "mov cx,bx" "push si" "popf" "mul cx" "pushf" "pop ax" \
    parm [ax] [bx] [si] value [ax] modify [ax bx cx dx si];
unsigned long imul16r(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux imul16r = "mov cx,bx" "push si" "popf" "imul cx" \
    parm [ax] [bx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned int imul16f(unsigned int a, unsigned int b, unsigned int sd);
#pragma aux imul16f = "mov cx,bx" "push si" "popf" "imul cx" "pushf" "pop ax" \
    parm [ax] [bx] [si] value [ax] modify [ax bx cx dx si];

/* ── 폭 4 — EAX × src → **EDX:EAX**.  64비트라 아래·위·플래그 셋으로 나눈다.
 *   ★16비트 타겟이라 aux 표기에 확장 레지스터 «이름» 을 못 쓴다 — 인수는 DX:AX /
 *     CX:BX 로 오고 명령 안에서 붙인다 (strrun·imulsem 과 같은 관용구). */
#define GLUE32 "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
               "shl ecx, 16" "and ebx, 0FFFFh" "or ebx, ecx"

unsigned long mul32lo(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux mul32lo = GLUE32 "push si" "popf" "mul ebx" \
    "mov edx, eax" "shr edx, 16" \
    parm [ax dx] [bx cx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned long mul32hi(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux mul32hi = GLUE32 "push si" "popf" "mul ebx" \
    "mov eax, edx" "shr edx, 16" \
    parm [ax dx] [bx cx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned int mul32f(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux mul32f = GLUE32 "push si" "popf" "mul ebx" "pushf" "pop ax" \
    parm [ax dx] [bx cx] [si] value [ax] modify [ax bx cx dx si];

unsigned long imul32lo(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux imul32lo = GLUE32 "push si" "popf" "imul ebx" \
    "mov edx, eax" "shr edx, 16" \
    parm [ax dx] [bx cx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned long imul32hi(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux imul32hi = GLUE32 "push si" "popf" "imul ebx" \
    "mov eax, edx" "shr edx, 16" \
    parm [ax dx] [bx cx] [si] value [ax dx] modify [ax bx cx dx si];
unsigned int imul32f(unsigned long a, unsigned long b, unsigned int sd);
#pragma aux imul32f = GLUE32 "push si" "popf" "imul ebx" "pushf" "pop ax" \
    parm [ax dx] [bx cx] [si] value [ax] modify [ax bx cx dx si];

typedef unsigned long (*m8fn_t)(unsigned int, unsigned int, unsigned int);
#define WRAP8(N) static unsigned long w_##N(unsigned int a, unsigned int b, \
                                            unsigned int sd) { return N(a, b, sd); }
WRAP8(mul8) WRAP8(imul8)

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF)

/* ★잘림 «넘는 쌍과 안 넘는 쌍» 이 둘 다 있어야 CF/OF 가 실제로 갈린다.  그리고
 *   부호 있는 판과 없는 판이 **다르게** 갈리는 값(0xFF·0x80)이 들어 있어야
 *   `sgn` 인수가 무의미해지지 않는다. */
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

/* 폭 1 — 결과(AX)와 플래그가 한 번에 온다. */
static void run8(const char *tag, m8fn_t fn)
{
    unsigned long h = 2166136261UL;
    int i, j, si;
    for (i = 0; i < 12; i++)
        for (j = 0; j < 12; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;   /* CF=1 / CF=0 */
                unsigned long r = fn(V16[i] & 0xFFu, V16[j] & 0xFFu, seed);
                h = h_(h, (unsigned long)((unsigned int)r));
                h = h_(h, (unsigned long)((unsigned int)(r >> 16) & F_ALL));
            }
    log_str("[mulsem] "); log_str(tag);
    log_str(" def="); log_hex32(h); log_nl();
}

void main(void)
{
    unsigned long h;
    int i, j, si;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[mulsem] begin"); log_nl();

    run8("mul8  ", w_mul8);
    run8("imul8 ", w_imul8);

    /* 폭 2 — DX:AX 를 32비트 하나로 받고 플래그는 따로. */
    h = 2166136261UL;
    for (i = 0; i < 12; i++)
        for (j = 0; j < 12; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;
                h = h_(h, mul16r(V16[i], V16[j], seed));
                h = h_(h, (unsigned long)(mul16f(V16[i], V16[j], seed) & F_ALL));
            }
    log_str("[mulsem] mul16  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 12; i++)
        for (j = 0; j < 12; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;
                h = h_(h, imul16r(V16[i], V16[j], seed));
                h = h_(h, (unsigned long)(imul16f(V16[i], V16[j], seed) & F_ALL));
            }
    log_str("[mulsem] imul16 def="); log_hex32(h); log_nl();

    /* 폭 4 — EDX:EAX 를 아래·위로 나눠 받는다. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;
                h = h_(h, mul32lo(V32[i], V32[j], seed));
                h = h_(h, mul32hi(V32[i], V32[j], seed));
                h = h_(h, (unsigned long)(mul32f(V32[i], V32[j], seed) & F_ALL));
            }
    log_str("[mulsem] mul32  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++)
            for (si = 0; si < 2; si++) {
                unsigned int seed = si ? 0x0203u : 0x0202u;
                h = h_(h, imul32lo(V32[i], V32[j], seed));
                h = h_(h, imul32hi(V32[i], V32[j], seed));
                h = h_(h, (unsigned long)(imul32f(V32[i], V32[j], seed) & F_ALL));
            }
    log_str("[mulsem] imul32 def="); log_hex32(h); log_nl();

    log_str("[mulsem] end"); log_nl();
    halt_guest();
}
