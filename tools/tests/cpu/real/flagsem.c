/* tools/tests/cpu/real/flagsem.c
 *
 * §flagop-sem — CLC/STC/CMC/CLD/STD 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * ★JIT 은 CF 쪽 셋을 파일 플래그 위의 호스트 명령으로(reg.jem f29), DF 쪽 둘을
 *   파일 RFLAGS 의 DF 쓰기로(fe.jem f5) 번역한다 — 어느 쪽이든 «그 비트만 바뀌고
 *   나머지는 그대로» 를 지키는 것은 우리 번역의 몫이다.
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *
 * ★이 부류는 값을 하나도 안 낸다 — **플래그가 곧 산출물**이다.  ∴ 재는 것은
 *   「그 비트가 정확히 바뀌나」와 「**나머지는 안 바뀌나**」둘이고, 씨앗을 여러 개
 *   넣는 것이 후자의 검산이다.
 *
 * ★★그리고 **DF 를 잰다** (비트 10).  산술 여섯 밖의 플래그이고, 커밋 마스크도
 *   잔류도 그 여섯의 기구라 오늘까지 어떤 오라클도 DF 를 안 봤다.  `string` 이
 *   기댈 선행조건이므로 여기서 세워 둔다.
 *
 * Build:  make build/tests/flagsem.com && tools/build-testcpu-fixture.sh flagsem
 * Run:    experiments/ini/cpu/flagsem-rm.ini
 */
#include "test_lib.h"

/* ★각 폼은 「씨앗을 싣고 → 그 명령 → 플래그를 걷고 → CLD」다.  마지막 `cld` 가
 *   중요하다: STD 가 세운 DF 를 그대로 두면 뒤따르는 라이브러리의 문자열 연산이
 *   역방향으로 돈다 (측정은 그 앞의 `pushf` 에서 이미 끝났다). */
unsigned int fo_clc(unsigned int sd);
#pragma aux fo_clc = "push ax" "popf" "clc" "pushf" "pop ax" "cld" \
    parm [ax] value [ax] modify [ax];
unsigned int fo_stc(unsigned int sd);
#pragma aux fo_stc = "push ax" "popf" "stc" "pushf" "pop ax" "cld" \
    parm [ax] value [ax] modify [ax];
unsigned int fo_cmc(unsigned int sd);
#pragma aux fo_cmc = "push ax" "popf" "cmc" "pushf" "pop ax" "cld" \
    parm [ax] value [ax] modify [ax];
unsigned int fo_cld(unsigned int sd);
#pragma aux fo_cld = "push ax" "popf" "cld" "pushf" "pop ax" "cld" \
    parm [ax] value [ax] modify [ax];
unsigned int fo_std(unsigned int sd);
#pragma aux fo_std = "push ax" "popf" "std" "pushf" "pop ax" "cld" \
    parm [ax] value [ax] modify [ax];

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_DF 0x0400u
#define F_OF 0x0800u
/* ★측정 마스크에 **DF 가 들어간다** — 그게 이 시험이 앞의 것들과 갈리는 자리다. */
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF|F_DF)

/* ★씨앗은 「건드리면 안 되는 비트가 실제로 안 건드려지나」의 검산이다.  CF 와 DF 가
 *   **양쪽 값**으로 다 들어 있어야 CLC/STC/CLD/STD 가 「이미 그 값일 때」와 「반대일
 *   때」를 다 지난다 — 그게 없으면 「언제나 세운다」 같은 오답이 절반 가려진다
 *   (규칙성 있는 오답이 일부 씨앗에서 «우연히» 맞는 부류). */
static const unsigned int SEEDS[10] = {
    0x0000u,          /* 전부 0 */
    0x0001u,          /* CF=1 */
    0x0400u,          /* DF=1 */
    0x0401u,          /* CF=1 DF=1 */
    0x08D5u,          /* 산술 여섯 전부 1, DF=0 */
    0x0CD5u,          /* 산술 여섯 + DF 전부 1 */
    0x00C4u,          /* PF ZF SF */
    0x0810u,          /* AF OF */
    0x0455u,          /* 섞임 + DF */
    0x0084u           /* PF SF */
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

#define RUN(TAG, FN)                                                          \
    do {                                                                      \
        unsigned long h = 2166136261UL;                                       \
        int i;                                                                \
        for (i = 0; i < 10; i++)                                              \
            h = h_(h, (unsigned long)(FN(SEEDS[i]) & F_ALL));                 \
        log_str("[flagsem] " TAG " def="); log_hex32(h); log_nl();            \
    } while (0)

void main(void)
{
    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[flagsem] begin"); log_nl();

    RUN("clc", fo_clc);
    RUN("stc", fo_stc);
    RUN("cmc", fo_cmc);
    RUN("cld", fo_cld);
    RUN("std", fo_std);

    log_str("[flagsem] end"); log_nl();
    halt_guest();
}
