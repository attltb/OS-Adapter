/* tools/tests/cpu/real/sxsem.c
 *
 * §sx-sem — CBW/CWDE/CWD/CDQ 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * JIT 은 이 부류를 호스트 `movsx`/`sar` 조합으로 번역한다 (reg.jem 의 CBW/CWD 꼴) —
 * 어느 자리를 몇 비트로 넓히는지는 우리 번역의 몫이다.  이 시험이 그 번역을 실리콘과
 * 맞댄다:
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 (`src/guest/cpu/x86/jit/emit/` 의 .jem 꼴) = **우리 번역**
 *
 * ★이 부류는 **플래그를 하나도 안 낸다** (`preserves` 여섯 전부).  ∴ 체크섬에
 *   플래그를 «넣는 것» 이 곧 그 선언의 검산이다 — 씨앗 플래그가 그대로 돌아와야
 *   한다.  값만 재면 그 절반을 안 재는 것이다.
 *
 * ★★**통과를 근거로 쓰기 전에 변종이 줄마다 무는지** 확인한다 — JIT 레그가 실제로
 *   번역을 안 태우면(HV 가 대신 돌면) 두 레그가 다 실리콘이라 «일치» 가 공허하다.
 *
 * Build:  make build/tests/sxsem.com && tools/build-testcpu-fixture.sh sxsem
 * Run:    experiments/ini/cpu/sxsem-rm.ini  (두 레그 대조는 tools/testcpu-pivot-campaign.sh)
 */
#include "test_lib.h"

/* ── CBW : AL → AX.  결과가 자리 하나라 [dx ax] 하나로 온다. */
unsigned long do_cbw(unsigned int a, unsigned int sd);
#pragma aux do_cbw = "push dx" "popf" "cbw" "pushf" "pop dx" \
    parm [ax] [dx] value [dx ax] modify [ax dx];

/* ── CWDE : AX → EAX.  32비트라 값과 플래그를 나눈다. */
unsigned long cwde_eax(unsigned int a);
#pragma aux cwde_eax = "cwde" "mov edx, eax" "shr edx, 16" \
    parm [ax] value [ax dx] modify [ax dx];
unsigned int cwde_fl(unsigned int a, unsigned int sd);
#pragma aux cwde_fl = "push dx" "popf" "cwde" "pushf" "pop ax" \
    parm [ax] [dx] value [ax] modify [ax dx];

/* ── CWD : AX → DX (다른 자원에 쓴다). */
unsigned int cwd_dx(unsigned int a);
#pragma aux cwd_dx = "cwd" "mov ax, dx" parm [ax] value [ax] modify [ax dx];
unsigned int cwd_fl(unsigned int a, unsigned int sd);
#pragma aux cwd_fl = "push dx" "popf" "cwd" "pushf" "pop ax" \
    parm [ax] [dx] value [ax] modify [ax dx];

/* ── CDQ : EAX → EDX. */
unsigned long cdq_edx(unsigned long a);
#pragma aux cdq_edx = "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" "cdq" \
    "mov eax, edx" "shr edx, 16" \
    parm [ax dx] value [ax dx] modify [ax dx];
unsigned int cdq_fl(unsigned long a, unsigned int sd);
#pragma aux cdq_fl = "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
    "push si" "popf" "cdq" "pushf" "pop ax" \
    parm [ax dx] [si] value [ax] modify [ax dx si];

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF)

/* ★부호가 갈리는 경계(0x7F/0x80 · 0x7FFF/0x8000)가 양쪽에 다 있어야 규칙이 실제로
 *   갈린다.  안 그러면 「언제나 0 을 펼친다」 같은 오답이 안 걸린다. */
static const unsigned int V16[14] = {
    0x0000u, 0x0001u, 0x007Fu, 0x0080u, 0x00FFu, 0x0100u, 0x7FFFu,
    0x8000u, 0xFFFFu, 0xAAAAu, 0x5555u, 0x8001u, 0x3C3Cu, 0xC3C3u
};
static const unsigned long V32[10] = {
    0x00000000UL, 0x00000001UL, 0x0000007FUL, 0x00000080UL, 0x00007FFFUL,
    0x00008000UL, 0x7FFFFFFFUL, 0x80000000UL, 0xFFFFFFFFUL, 0xDEADBEEFUL
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

void main(void)
{
    unsigned long h;
    int i, si;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[sxsem] begin"); log_nl();

    /* CBW — 값과 «불변이어야 할» 플래그를 한 번에. */
    h = 2166136261UL;
    for (i = 0; i < 14; i++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0AD7u : 0x0202u;   /* 여섯 비트를 골고루 */
            unsigned long r = do_cbw(V16[i] & 0xFFu, seed);
            h = h_(h, (unsigned long)((unsigned int)r));
            h = h_(h, (unsigned long)((unsigned int)(r >> 16) & F_ALL));
        }
    log_str("[sxsem] cbw  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 14; i++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0AD7u : 0x0202u;
            h = h_(h, cwde_eax(V16[i]));
            h = h_(h, (unsigned long)(cwde_fl(V16[i], seed) & F_ALL));
        }
    log_str("[sxsem] cwde def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 14; i++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0AD7u : 0x0202u;
            h = h_(h, (unsigned long)cwd_dx(V16[i]));
            h = h_(h, (unsigned long)(cwd_fl(V16[i], seed) & F_ALL));
        }
    log_str("[sxsem] cwd  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (si = 0; si < 2; si++) {
            unsigned int seed = si ? 0x0AD7u : 0x0202u;
            h = h_(h, cdq_edx(V32[i]));
            h = h_(h, (unsigned long)(cdq_fl(V32[i], seed) & F_ALL));
        }
    log_str("[sxsem] cdq  def="); log_hex32(h); log_nl();

    log_str("[sxsem] end"); log_nl();
    halt_guest();
}
