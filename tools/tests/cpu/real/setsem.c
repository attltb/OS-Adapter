/* tools/tests/cpu/real/setsem.c
 *
 * §setcc-sem — SETcc 열여섯 술어의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * JIT 은 SETcc 를 호스트 `setcc` 로 번역한다 (reg.jem f26) — **조건은 실리콘이
 * 판정**하고, 술어가 읽는 플래그(잔류·커밋)와 목적지 자리가 우리 번역의 몫이다.
 * 이 시험이 그 번역을 실리콘과 맞댄다:
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *
 * ★열여섯을 **따로** 찍는다.  짝수/홀수가 서로의 부정이라 규칙성이 오답을 가리기
 *   쉽다 — 합쳐 찍으면 «우연히» 맞는 절반이 결함을 가린다.
 * ★그리고 REG/MEM 두 목적지를 따로 찍는다: 술어는 같아야 하고, 갈리면 그건
 *   술어가 아니라 **접근 경로**가 범인이다.
 *
 * Build:  make build/tests/setsem.com && tools/build-testcpu-fixture.sh setsem
 * Run:    experiments/ini/cpu/setsem-rm.ini
 */
#include "test_lib.h"

/* ── 목적지 REG — `setcc al` 뒤에 상위를 0 으로 (mov 는 플래그를 안 건드린다) ── */
unsigned int sr_o(unsigned int sd);
#pragma aux sr_o = "push ax" "popf" "seto al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_no(unsigned int sd);
#pragma aux sr_no = "push ax" "popf" "setno al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_b(unsigned int sd);
#pragma aux sr_b = "push ax" "popf" "setb al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_ae(unsigned int sd);
#pragma aux sr_ae = "push ax" "popf" "setae al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_e(unsigned int sd);
#pragma aux sr_e = "push ax" "popf" "sete al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_ne(unsigned int sd);
#pragma aux sr_ne = "push ax" "popf" "setne al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_be(unsigned int sd);
#pragma aux sr_be = "push ax" "popf" "setbe al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_a(unsigned int sd);
#pragma aux sr_a = "push ax" "popf" "seta al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_s(unsigned int sd);
#pragma aux sr_s = "push ax" "popf" "sets al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_ns(unsigned int sd);
#pragma aux sr_ns = "push ax" "popf" "setns al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_p(unsigned int sd);
#pragma aux sr_p = "push ax" "popf" "setp al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_np(unsigned int sd);
#pragma aux sr_np = "push ax" "popf" "setnp al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_l(unsigned int sd);
#pragma aux sr_l = "push ax" "popf" "setl al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_ge(unsigned int sd);
#pragma aux sr_ge = "push ax" "popf" "setge al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_le(unsigned int sd);
#pragma aux sr_le = "push ax" "popf" "setle al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];
unsigned int sr_g(unsigned int sd);
#pragma aux sr_g = "push ax" "popf" "setg al" "mov ah, 0" \
    parm [ax] value [ax] modify [ax];

/* ── 목적지 MEM — `setcc byte ptr [bx]` 로 «메모리에 직접» 쓴다 ────────────── */
unsigned int sm_o(void *p, unsigned int sd);
#pragma aux sm_o = "push dx" "popf" "seto byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_no(void *p, unsigned int sd);
#pragma aux sm_no = "push dx" "popf" "setno byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_b(void *p, unsigned int sd);
#pragma aux sm_b = "push dx" "popf" "setb byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_ae(void *p, unsigned int sd);
#pragma aux sm_ae = "push dx" "popf" "setae byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_e(void *p, unsigned int sd);
#pragma aux sm_e = "push dx" "popf" "sete byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_ne(void *p, unsigned int sd);
#pragma aux sm_ne = "push dx" "popf" "setne byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_be(void *p, unsigned int sd);
#pragma aux sm_be = "push dx" "popf" "setbe byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_a(void *p, unsigned int sd);
#pragma aux sm_a = "push dx" "popf" "seta byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_s(void *p, unsigned int sd);
#pragma aux sm_s = "push dx" "popf" "sets byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_ns(void *p, unsigned int sd);
#pragma aux sm_ns = "push dx" "popf" "setns byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_p(void *p, unsigned int sd);
#pragma aux sm_p = "push dx" "popf" "setp byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_np(void *p, unsigned int sd);
#pragma aux sm_np = "push dx" "popf" "setnp byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_l(void *p, unsigned int sd);
#pragma aux sm_l = "push dx" "popf" "setl byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_ge(void *p, unsigned int sd);
#pragma aux sm_ge = "push dx" "popf" "setge byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_le(void *p, unsigned int sd);
#pragma aux sm_le = "push dx" "popf" "setle byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];
unsigned int sm_g(void *p, unsigned int sd);
#pragma aux sm_g = "push dx" "popf" "setg byte ptr [bx]" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [dx] value [ax] modify [ax dx];

/* ★씨앗은 술어가 «갈리는» 자리를 다 지나야 한다.  특히 SF 와 OF 의 **네 조합**이
 *   전부 있어야 `l`/`ge`/`le`/`g` 가 시험된다 — 그게 없으면 「SF 만 본다」 같은
 *   오답이 절반 가려진다.  CF·ZF 도 같은 이유로 양쪽 값을 다 넣는다. */
static const unsigned int SEEDS[16] = {
    0x0000u,          /* 전부 0                  */
    0x0001u,          /* CF                      */
    0x0040u,          /* ZF                      */
    0x0041u,          /* CF ZF                   */
    0x0080u,          /* SF                      */
    0x0800u,          /* OF                      */
    0x0880u,          /* SF OF                   */
    0x0084u,          /* SF PF                   */
    0x0804u,          /* OF PF                   */
    0x00C0u,          /* ZF SF                   */
    0x0840u,          /* ZF OF                   */
    0x08C0u,          /* ZF SF OF                */
    0x0004u,          /* PF                      */
    0x0885u,          /* CF PF SF OF             */
    0x08D5u,          /* 산술 여섯 전부          */
    0x0041u | 0x0880u /* CF ZF SF OF             */
};

static unsigned char mb_;

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

#define RUNR(TAG, FN)                                                         \
    do {                                                                      \
        unsigned long h = 2166136261UL; int i;                                \
        for (i = 0; i < 16; i++) h = h_(h, (unsigned long)FN(SEEDS[i]));      \
        log_str("[setsem] r " TAG " def="); log_hex32(h); log_nl();           \
    } while (0)

#define RUNM(TAG, FN)                                                         \
    do {                                                                      \
        unsigned long h = 2166136261UL; int i;                                \
        for (i = 0; i < 16; i++) {                                            \
            mb_ = 0xA5u;             /* ★쓰기 전 값 — 안 쓰면 걸린다 */       \
            h = h_(h, (unsigned long)FN(&mb_, SEEDS[i]));                     \
        }                                                                     \
        log_str("[setsem] m " TAG " def="); log_hex32(h); log_nl();           \
    } while (0)

void main(void)
{
    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[setsem] begin"); log_nl();

    RUNR("o ", sr_o);
    RUNR("no", sr_no);
    RUNR("b ", sr_b);
    RUNR("ae", sr_ae);
    RUNR("e ", sr_e);
    RUNR("ne", sr_ne);
    RUNR("be", sr_be);
    RUNR("a ", sr_a);
    RUNR("s ", sr_s);
    RUNR("ns", sr_ns);
    RUNR("p ", sr_p);
    RUNR("np", sr_np);
    RUNR("l ", sr_l);
    RUNR("ge", sr_ge);
    RUNR("le", sr_le);
    RUNR("g ", sr_g);

    RUNM("o ", sm_o);
    RUNM("no", sm_no);
    RUNM("b ", sm_b);
    RUNM("ae", sm_ae);
    RUNM("e ", sm_e);
    RUNM("ne", sm_ne);
    RUNM("be", sm_be);
    RUNM("a ", sm_a);
    RUNM("s ", sm_s);
    RUNM("ns", sm_ns);
    RUNM("p ", sm_p);
    RUNM("np", sm_np);
    RUNM("l ", sm_l);
    RUNM("ge", sm_ge);
    RUNM("le", sm_le);
    RUNM("g ", sm_g);

    log_str("[setsem] end"); log_nl();
    halt_guest();
}
