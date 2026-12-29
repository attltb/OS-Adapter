/* tools/tests/cpu/real/shiftsem.c
 *
 * §shift-sem — 그룹 2 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * 왜 필요한가.  JIT 은 시프트·회전을 호스트 명령으로 번역한다 (reg.jem f25) — 결과와
 * 플래그는 실리콘이 주지만, 카운트 0 일 때 안 부르는 일 · 마스킹 · 플래그 커밋은 우리
 * 번역의 몫이다.  이 시험이 그 번역을 실리콘과 맞댄다.
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *
 * 판정은 체크섬 둘이다:
 *   all=  전 플래그 (미정의 비트 포함).  SEM 판정은 줄을 통째로 대조하므로 이것도
 *         실리콘과 같아야 통과한다 — def 만 갈리면 정의된 규칙의 결함이다.
 *   def=  ★규격이 **정의한** 비트만.
 *           · 마스킹된 카운트 0 → 아무것도 안 바뀐다 → 여섯 비트 전부 정의됨
 *           · 시프트 → CF/SF/ZF/PF (AF 는 언제나 미정의)
 *           · 회전   → CF + 보존되는 SF/ZF/AF/PF (★`preserves` 가 여기서 검산된다)
 *           · OF     → 마스킹된 카운트가 1 일 때만
 *
 * 폭은 1·2 만 돈다 — .COM 이 8086 코드젠(-0)이라 32비트 폼을 못 쓴다.  폭이 바꾸는
 * 것은 `bits`(그리고 RCL/RCR 의 모듈러 9/17)뿐이라 규칙은 둘로 다 태워진다.
 *
 * Build:  make build/tests/shiftsem.com && tools/build-testcpu-fixture.sh shiftsem
 * Run:    experiments/ini/cpu/shiftsem-rm.ini  (두 레그 대조는 tools/testcpu-pivot-campaign.sh)
 */
#include "test_lib.h"

/* (flags << 16) | result 를 돌려준다.  parm: ax=값 bx=카운트 dx=씨앗플래그 */

unsigned long shl8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux shl8 = "mov cl,bl" "push dx" "popf" "shl al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long shr8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux shr8 = "mov cl,bl" "push dx" "popf" "shr al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long sar8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux sar8 = "mov cl,bl" "push dx" "popf" "sar al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long rol8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux rol8 = "mov cl,bl" "push dx" "popf" "rol al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long ror8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux ror8 = "mov cl,bl" "push dx" "popf" "ror al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long rcl8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux rcl8 = "mov cl,bl" "push dx" "popf" "rcl al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long rcr8(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux rcr8 = "mov cl,bl" "push dx" "popf" "rcr al,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];

unsigned long shl16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux shl16 = "mov cl,bl" "push dx" "popf" "shl ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long shr16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux shr16 = "mov cl,bl" "push dx" "popf" "shr ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long sar16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux sar16 = "mov cl,bl" "push dx" "popf" "sar ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long rol16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux rol16 = "mov cl,bl" "push dx" "popf" "rol ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long ror16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux ror16 = "mov cl,bl" "push dx" "popf" "ror ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long rcl16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux rcl16 = "mov cl,bl" "push dx" "popf" "rcl ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];
unsigned long rcr16(unsigned int v, unsigned int n, unsigned int sd);
#pragma aux rcr16 = "mov cl,bl" "push dx" "popf" "rcr ax,cl" "pushf" "pop dx" \
    parm [ax] [bx] [dx] value [dx ax] modify [ax bx cx dx];

/* ★`#pragma aux` 는 «인라인 시퀀스» 라 주소를 못 준다 — 함수 포인터로 부르려면
 *   진짜 함수로 한 겹 싸야 한다 (안 그러면 링커가 `shl8_` 를 찾는다). */
/* ── 한 자리 (INC/DEC/NOT/NEG) — ★여섯 비트가 «전부 정의» 다 ────────────────
 * INC/DEC 의 CF **보존**과 NOT 의 «아무것도 안 바뀜» 이 그 안에 들어 있으므로,
 * 마스크 없이 전량 비교하는 것이 곧 그 선언들의 검산이다. */
unsigned long inc8(unsigned int v, unsigned int sd);
#pragma aux inc8 = "push dx" "popf" "inc al" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long dec8(unsigned int v, unsigned int sd);
#pragma aux dec8 = "push dx" "popf" "dec al" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long not8(unsigned int v, unsigned int sd);
#pragma aux not8 = "push dx" "popf" "not al" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long neg8(unsigned int v, unsigned int sd);
#pragma aux neg8 = "push dx" "popf" "neg al" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long inc16(unsigned int v, unsigned int sd);
#pragma aux inc16 = "push dx" "popf" "inc ax" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long dec16(unsigned int v, unsigned int sd);
#pragma aux dec16 = "push dx" "popf" "dec ax" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long not16(unsigned int v, unsigned int sd);
#pragma aux not16 = "push dx" "popf" "not ax" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];
unsigned long neg16(unsigned int v, unsigned int sd);
#pragma aux neg16 = "push dx" "popf" "neg ax" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];

typedef unsigned long (*shfn_t)(unsigned int, unsigned int, unsigned int);
typedef unsigned long (*unfn_t)(unsigned int, unsigned int);
#define WRAP1(N) static unsigned long w_##N(unsigned int v, unsigned int sd) \
                     { return N(v, sd); }
WRAP1(inc8)  WRAP1(dec8)  WRAP1(not8)  WRAP1(neg8)
WRAP1(inc16) WRAP1(dec16) WRAP1(not16) WRAP1(neg16)
#define WRAP(N) static unsigned long w_##N(unsigned int v, unsigned int n, \
                                           unsigned int sd) { return N(v, n, sd); }
WRAP(shl8)  WRAP(shr8)  WRAP(sar8)  WRAP(rol8)  WRAP(ror8)  WRAP(rcl8)  WRAP(rcr8)
WRAP(shl16) WRAP(shr16) WRAP(sar16) WRAP(rol16) WRAP(ror16) WRAP(rcl16) WRAP(rcr16)

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF)

static const unsigned int VALS[10] = {
    0x0000u, 0x0001u, 0x007Fu, 0x0080u, 0x00FFu,
    0xAAAAu, 0x5555u, 0x8001u, 0x3C3Cu, 0xC3C3u
};

/* 규격이 «정의한» 비트 — 이 마스크가 이 시험의 판정이다. */
static unsigned int defmask(int is_rot, unsigned int n)
{
    unsigned int mn = n & 0x1Fu;
    if (mn == 0u) return F_ALL;               /* 아무것도 안 바뀐다 */
    if (is_rot)   return (unsigned int)(F_CF | F_PF | F_AF | F_ZF | F_SF
                                        | ((mn == 1u) ? F_OF : 0u));
    return (unsigned int)(F_CF | F_PF | F_ZF | F_SF | ((mn == 1u) ? F_OF : 0u));
}

static void run(const char *tag, shfn_t fn, int is_rot, unsigned int vmask)
{
    unsigned long hall = 2166136261UL, hdef = 2166136261UL;
    int vi, si; unsigned int n;
    for (vi = 0; vi < 10; vi++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0203u : 0x0202u;   /* CF=1 / CF=0 */
            for (n = 0; n < 34u; n++) {
                unsigned long r = fn(VALS[vi] & vmask, n, seed);
                unsigned int res = (unsigned int)r & vmask;
                unsigned int fl  = (unsigned int)(r >> 16) & F_ALL;
                unsigned int dm  = defmask(is_rot, n);
                hall = (hall ^ res) * 16777619UL;
                hall = (hall ^ fl)  * 16777619UL;
                hdef = (hdef ^ res)       * 16777619UL;
                hdef = (hdef ^ (fl & dm)) * 16777619UL;
            }
        }
    log_str("[shiftsem] "); log_str(tag);
    log_str(" all="); log_hex32(hall);
    log_str(" def="); log_hex32(hdef); log_nl();
}

/* 한 자리 — 카운트가 없다.  ★마스크가 없다: 여섯 비트가 전부 정의다. */
static void run1(const char *tag, unfn_t fn, unsigned int vmask)
{
    unsigned long h = 2166136261UL;
    int vi, si;
    for (vi = 0; vi < 10; vi++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0203u : 0x0202u;
            unsigned long r = fn(VALS[vi] & vmask, seed);
            h = (h ^ ((unsigned int)r & vmask))          * 16777619UL;
            h = (h ^ ((unsigned int)(r >> 16) & F_ALL))  * 16777619UL;
        }
    log_str("[shiftsem] "); log_str(tag);
    log_str(" def="); log_hex32(h); log_nl();
}

void main(void)
{
    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[shiftsem] begin"); log_nl();
    run("shl8 ", w_shl8,  0, 0x00FFu);  run("shl16", w_shl16, 0, 0xFFFFu);
    run("shr8 ", w_shr8,  0, 0x00FFu);  run("shr16", w_shr16, 0, 0xFFFFu);
    run("sar8 ", w_sar8,  0, 0x00FFu);  run("sar16", w_sar16, 0, 0xFFFFu);
    run("rol8 ", w_rol8,  1, 0x00FFu);  run("rol16", w_rol16, 1, 0xFFFFu);
    run("ror8 ", w_ror8,  1, 0x00FFu);  run("ror16", w_ror16, 1, 0xFFFFu);
    run("rcl8 ", w_rcl8,  1, 0x00FFu);  run("rcl16", w_rcl16, 1, 0xFFFFu);
    run("rcr8 ", w_rcr8,  1, 0x00FFu);  run("rcr16", w_rcr16, 1, 0xFFFFu);
    run1("inc8 ", w_inc8,  0x00FFu);  run1("inc16", w_inc16, 0xFFFFu);
    run1("dec8 ", w_dec8,  0x00FFu);  run1("dec16", w_dec16, 0xFFFFu);
    run1("not8 ", w_not8,  0x00FFu);  run1("not16", w_not16, 0xFFFFu);
    run1("neg8 ", w_neg8,  0x00FFu);  run1("neg16", w_neg16, 0xFFFFu);
    log_str("[shiftsem] end"); log_nl();
    halt_guest();
}
