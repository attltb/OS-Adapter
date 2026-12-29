/*
 * tools/tests/device/x87unmsk.c
 *
 * Guest x87 with UNMASKED exceptions must not fault the HOST.
 *
 * Regression for the SIGFPE that killed the VMM outright: our x87 engine runs
 * guest FP instructions on the real host FPU (jit/fpu.c — the ih_x87
 * trampoline and the M1/M2 native block both XRSTOR the guest image onto it),
 * so the guest's control word became the HOST's control word.  A guest that
 * unmasks an exception therefore made the host trap, the kernel turned the x87
 * #MF into SIGFPE, and the process died.  Measured in the wild: Second Reality
 * runs with FCW 0x1370 (IM/DM/ZM/OM unmasked) and a stack-underflow `fiadd`
 * took the whole VMM down.
 *
 * Two things are checked, and the first is not incidental:
 *
 *   1. FLDCW round-trips.  The fix keeps the guest's real control word aside
 *      and forces the masks on only in the copy the host runs under — which
 *      means the write-back has to tell "the instruction did not touch CW"
 *      from "the instruction WAS an FLDCW".  Get that wrong and FLDCW silently
 *      becomes a no-op: the guest can never mask or unmask anything again, and
 *      nothing else in the suite would notice.
 *
 *   2. An unmasked exception is survivable and architecturally visible.  With
 *      IM unmasked, `fiadd` against an empty stack is an invalid-operation +
 *      stack fault.  The host must not trap, and FNSTSW must come back with
 *      IE|SF|ES set — matching 86Box's FPU_exception(), which sets
 *      FPU_SW_Summary|FPU_SW_Backward and delivers no trap (x87.c:333).
 *
 * Built as a DOS .COM via OpenWatcom, run through the FDAUTO.BAT fixture like
 * the other device scenarios.
 *
 * ★★2026-09-10 — 머리말의 옛 경고("INCOMPLETE … the DOS program itself dies …
 * never prints its closing end line")는 **틀렸다**.  실측: 배터리는 `end` 까지
 * 완주했고, 진짜 상태는 `masked_ie_no_summary` 가 **FAIL**(sw=80c1, ES 가 섰다)이었다
 * — 즉 「죽는다」가 아니라 «우리 엔진의 결함을 이 채널이 잡고 있었다» 다.  원인 셋:
 *
 *   D1  FNINIT 의 CW 쓰기가 조용히 먹혔다.  write-back 이 「CW 를 안 건드렸다」를
 *       **값 비교**(`post_cw == saved_cw|masks`)로 판정했고, 게스트 CW 가 0x037E 면
 *       FNINIT 의 결과 0x037F 가 그 식과 **정확히 같다**.
 *   D3  같은 함수가 이전 예외 비트를 무조건 OR 해서 **FNCLEX/FNINIT 가 플래그를
 *       못 지웠다** (case 5 가 그 칸이다).
 *   D2  네이티브 FLDCW 가 게스트의 진짜 CW 를 **호스트 FPU** 에 올려, 뒤따르는 FP op
 *       이 호스트를 트랩할 수 있었다 (case 6 이 그 칸이다).
 *
 * 고친 자리: `src/guest/cpu/x86/jit/fpu.c` §cwsw-writers (+ `jit_x87_mem_form` 이
 * FLDCW 를 네이티브에서 거절한다).  ∴ **여섯 케이스 전부 PASS + `end` 마커**가
 * 이 시나리오의 통과 조건이다.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[X87UNMSK] "

/* "[X87UNMSK] key=" — same shape as the other device scenarios' log lines. */
static void log_tag(const char *key)
{
    log_str(TAG); log_str(key); log_str("=");
}

/* x87 status/control bits */
#define SW_IE   0x0001      /* invalid operation      */
#define SW_ZE   0x0004      /* zero divide            */
#define SW_ES   0x0080      /* error summary          */
#define SW_SF   0x0040      /* stack fault            */
#define SW_B    0x8000      /* busy (mirrors ES)      */

#define CW_IM   0x0001
#define CW_ZM   0x0004
#define CW_ALL_MASKED  0x037F   /* post-FINIT default: all six masked */

/* Control/status word access.  The operand goes through the stack rather than a
 * named C symbol so no relocation has to be resolved inside the pragma; SS==DS
 * in this model, so [bx] reaches the pushed word. */
extern void          x87_fldcw(unsigned int cw);
#pragma aux x87_fldcw =         \
    "push ax"                    \
    "mov bx, sp"                 \
    "fldcw [bx]"                 \
    "pop ax"                     \
    parm [ax] modify exact [ax bx];

extern unsigned int  x87_fnstcw(void);
#pragma aux x87_fnstcw =        \
    "push ax"                    \
    "mov bx, sp"                 \
    "fnstcw [bx]"                \
    "pop ax"                     \
    value [ax] modify exact [ax bx];

extern unsigned int  x87_fnstsw(void);
#pragma aux x87_fnstsw =        \
    "push ax"                    \
    "mov bx, sp"                 \
    "fnstsw [bx]"                \
    "pop ax"                     \
    value [ax] modify exact [ax bx];

extern void x87_finit(void);
#pragma aux x87_finit = "fninit" modify exact [];

extern void x87_fclex(void);
#pragma aux x87_fclex = "fnclex" modify exact [];

/* FIADD against whatever is on the stack.  Called with an EMPTY stack it is a
 * stack-underflow → invalid operation. */
extern void x87_fiadd_empty(void);
#pragma aux x87_fiadd_empty =   \
    "mov ax, 1"                  \
    "push ax"                    \
    "mov bx, sp"                 \
    "fiadd word ptr [bx]"        \
    "pop ax"                     \
    modify exact [ax bx];

/* ★★FLDCW(언마스크) «바로 뒤» 에 FP op — 한 블록 안에 붙여야 한다 (D2 회귀).
 *
 * 네이티브 FLDCW 는 게스트의 진짜 CW 를 **호스트 FPU** 에 올린다.  그 값이 예외를
 * 언마스크하면 뒤따르는 FP op 이 호스트를 트랩하고, 커널이 #MF 를 SIGFPE 로 바꿔
 * **VMM 이 통째로 죽는다** — §host-must-not-trap 이 「이미지의 마스크를 강제로
 * 켠다」로 막는 바로 그 사고인데, 블록 «안» 에서 CW 를 바꾸는 길이 그 방어를
 * 우회했다.  ★두 명령이 **붙어 있어야** 한다: 사이에 블록을 끊는 것이 들어가면
 * 창이 닫히고 이 케이스가 아무것도 안 문다.
 * 받는 값: FNSTSW 의 결과 (언마스크 IE 라 IE|SF|ES 여야 한다). */
extern unsigned int x87_fldcw_then_fiadd(unsigned int cw);
#pragma aux x87_fldcw_then_fiadd =  \
    "push ax"                        \
    "mov bx, sp"                     \
    "mov cx, 1"                      \
    "push cx"                        \
    "fnclex"                         \
    "fldcw [bx]"                     \
    "mov bx, sp"                     \
    "fiadd word ptr [bx]"            \
    0xD8 0xC0             /* fadd st0,st0 — ★waiting op: 언마스크 예외가 «여기서» \
                           * 보고된다.  이 칸이 없으면 D2 가 SIGFPE 창을 안 연다 \
                           * (예외는 다음 waiting op 에서 보고되고, FNSTSW 는 \
                           * no-wait 라 그 자리가 못 된다 — 실측). */ \
    "fnstsw [bx]"                    \
    "pop ax"                         \
    "pop cx"                         \
    parm [ax] value [ax] modify exact [ax bx cx];

/* ── ★★§x87-suppress 의 칸 — 「언마스크 예외는 결과를 안 쓴다」 ────────
 *
 * ST0 ← 1.0 을 놓고 메모리 피연산자로 나눈 뒤, 그 결과를 double 로 떠서 **상위
 * 워드**를 돌려준다 (1.0 = 0x3FF0 · +INF = 0x7FF0 · 1/3 = 0x3FD5).
 * ★`fnclex` 를 나눗셈 «뒤» 에 둔다 — ES 가 서 있으면 다음 waiting op(`fstp`)이
 *   실기에서 #MF 를 받는다.  이 칸이 보려는 것은 **목적지 값**이라 그 전에 지운다.
 * ★피연산자는 스택에 쌓는다 (이 파일의 관용구 — pragma 안에서 재배치를 안 만든다). */
extern unsigned int x87_div0_hi(unsigned int cw);
#pragma aux x87_div0_hi =       \
    "push ax"                    \
    "mov bx, sp"                 \
    "fldcw [bx]"                 \
    "pop ax"                     \
    "fnclex"                     \
    "fld1"                       \
    "xor ax, ax"                 \
    "push ax"                    \
    "push ax"                    \
    "mov bx, sp"                 \
    "fdiv dword ptr [bx]"        \
    "add sp, 4"                  \
    "fnclex"                     \
    "sub sp, 8"                  \
    "mov bx, sp"                 \
    "fstp qword ptr [bx]"        \
    "mov ax, [bx+6]"             \
    "add sp, 8"                  \
    parm [ax] value [ax] modify exact [ax bx];

/* 같은 모양이되 나누는 값이 3.0f — 결과가 **부정확**(#P)하다. */
extern unsigned int x87_div3_hi(unsigned int cw);
#pragma aux x87_div3_hi =       \
    "push ax"                    \
    "mov bx, sp"                 \
    "fldcw [bx]"                 \
    "pop ax"                     \
    "fnclex"                     \
    "fld1"                       \
    "mov ax, 0x4040"             \
    "push ax"                    \
    "xor ax, ax"                 \
    "push ax"                    \
    "mov bx, sp"                 \
    "fdiv dword ptr [bx]"        \
    "add sp, 4"                  \
    "fnclex"                     \
    "sub sp, 8"                  \
    "mov bx, sp"                 \
    "fstp qword ptr [bx]"        \
    "mov ax, [bx+6]"             \
    "add sp, 8"                  \
    parm [ax] value [ax] modify exact [ax bx];

#define CW_PM   0x0020
#define HI_ONE  0x3FF0      /* 1.0        */
#define HI_INF  0x7FF0      /* +INF       */
#define HI_3RD  0x3FD5      /* 0.3333...  */

int main(void)
{
    unsigned int cw, sw;

    log_str(TAG); log_str("begin\n");

    /* ---- Case 1: FLDCW round-trip (all masked -> unmask IE -> back) ---- */
    x87_finit();
    cw = x87_fnstcw();
    log_tag("finit_cw"); log_hex16(cw);
    log_str(" "); log_pass(cw == CW_ALL_MASKED);
    log_nl();

    /* Unmask invalid-operation only.  This is the write the fix must not eat. */
    x87_fldcw(CW_ALL_MASKED & ~CW_IM);
    cw = x87_fnstcw();
    log_tag("fldcw_unmask_ie"); log_str("wrote="); log_hex16(CW_ALL_MASKED & ~CW_IM);
    log_str(" read="); log_hex16(cw);
    log_str(" "); log_pass(cw == (CW_ALL_MASKED & ~CW_IM));
    log_nl();

    /* ---- Case 2: unmasked invalid-operation must not kill the host ---- */
    x87_fclex();
    x87_fiadd_empty();          /* <-- pre-fix: host SIGFPE, VMM gone */
    sw = x87_fnstsw();
    log_tag("unmasked_ie_survived"); log_str("sw="); log_hex16(sw);
    log_str(" ie="); log_dec((sw & SW_IE) != 0);
    log_str(" sf="); log_dec((sw & SW_SF) != 0);
    log_str(" es="); log_dec((sw & SW_ES) != 0);
    log_str(" "); log_pass((sw & SW_IE) && (sw & SW_ES));
    log_nl();

    /* (An unmasked zero-divide case lived here.  Dropped: hand-written x87
     * inline asm for 1/0 kept killing the DOS program itself rather than
     * testing the emulator, and it adds nothing over the IE case above —
     * both ask the one question that matters, "does an unmasked guest
     * exception fault the host".) */

    /* ---- Case 4: masked exceptions must NOT set the summary ---- */
    x87_finit();                /* all masked again */
    x87_fclex();
    x87_fiadd_empty();
    sw = x87_fnstsw();
    log_tag("masked_ie_no_summary"); log_str("sw="); log_hex16(sw);
    log_str(" ie="); log_dec((sw & SW_IE) != 0);
    log_str(" es="); log_dec((sw & SW_ES) != 0);
    log_str(" "); log_pass((sw & SW_IE) && !(sw & SW_ES));
    log_nl();

    /* ---- Case 5: FNCLEX must actually CLEAR the sticky exception flags ----
     *
     * ★이 케이스의 근거: 마스크 왕복의 write-back 이 「명령이 SW 를 안 건드렸다」를
     *   전제로 **이전 예외 비트를 무조건 OR 해서 되돌렸다** → FNCLEX 가 플래그에
     *   대해 무동작이었다 (2026-09-10, fpu.c §cwsw-writers).  위 case 4 는 FIADD 가
     *   IE 를 «다시» 세우므로 그것을 못 잡는다 — 그래서 지우는 것만 보는 칸이 따로
     *   있어야 한다. */
    x87_finit();
    x87_fiadd_empty();          /* masked IE → IE|SF set */
    sw = x87_fnstsw();
    x87_fclex();                /* must clear IE|SF (and ES/B) */
    cw = x87_fnstsw();          /* (reuse `cw` as the post-FNCLEX status) */
    log_tag("fnclex_clears"); log_str("before="); log_hex16(sw);
    log_str(" after="); log_hex16(cw);
    log_str(" "); log_pass((sw & SW_IE) && !(cw & (SW_IE | SW_SF | SW_ES)));
    log_nl();

    /* ---- Case 6: FLDCW(unmask) immediately followed by FP ops ----
     *
     * ★**무엇을 무는지** (실측, 2026-09-10): 네이티브 FLDCW 를 허용한 변종에서 이 칸은
     *   `sw=0041 es=0` 로 **FAIL** 한다 — 게스트의 FLDCW 가 통째로 먹히기 때문이다
     *   (블록 leave 의 write-back 은 「네이티브는 CW 를 안 쓴다」를 전제로 옛 CW 를
     *   되돌린다).  즉 이 칸의 1차 판정력은 **CW 계약**이다.
     * ★2차는 **호스트가 트랩하지 않는다** 다 (그게 이 파일이 존재하는 이유다).  그
     *   창은 「공격 op + 다음 waiting op 이 **같은 상주 구간**」일 때만 열린다 —
     *   x87 은 예외를 다음 waiting op 에서 보고하고, 구간이 끝나면 XRSTOR 가 호스트
     *   FPU 를 되돌려 조건이 사라진다.  그래서 `fadd st0,st0` 을 붙였지만, 이
     *   픽스처에서는 그 셋이 한 구간에 안 모였다 (변종에서도 SIGFPE 가 안 났다).
     *   ∴ 트랩 축은 **구조로 닫았다** (네이티브 op 이 CW 를 못 쓴다) 이고, 이 칸이
     *   그것을 직접 재현하지는 «못한다» — 적어 둔다
     *   ([[feedback_mutate_your_verifier_to_prove_it_bites]] 의 경계). */
    x87_finit();
    sw = x87_fldcw_then_fiadd(CW_ALL_MASKED & ~CW_IM);
    log_tag("fldcw_adjacent_fp_survived"); log_str("sw="); log_hex16(sw);
    log_str(" ie="); log_dec((sw & SW_IE) != 0);
    log_str(" es="); log_dec((sw & SW_ES) != 0);
    log_str(" "); log_pass((sw & SW_IE) && (sw & SW_ES));
    log_nl();

    /* ---- Case 7: ★언마스크 ZE 는 **결과를 안 쓴다** (§x87-suppress) ----
     *
     * 정본 86Box `x87.c:316` 의 호출 관용구가 규칙이다:
     *   `if (!FPU_exception(...)) FPU_save_regi(result, 0);`
     * 우리는 호스트를 «마스크 강제» 로 돌리므로 실리콘이 +INF 를 써 놓는다 — 그것을
     * 되돌리지 않으면 게스트가 실기와 다른 ST0 을 본다. */
    x87_finit();
    sw = x87_div0_hi(CW_ALL_MASKED & ~CW_ZM);
    log_tag("unmasked_ze_no_store"); log_str("st0hi="); log_hex16(sw);
    log_str(" "); log_pass(sw == HI_ONE);
    log_nl();

    /* ---- Case 8: **마스크된** ZE 는 결과를 쓴다 — 과억제 방지 ----
     *
     * ★이 칸이 없으면 「언제나 억제」로 고쳐도 case 7 이 통과한다.  마스킹의 뜻이
     *   곧 「예외를 삼키고 **결과를 쓴다**」이므로 그 반대편을 같이 세운다. */
    x87_finit();
    sw = x87_div0_hi(CW_ALL_MASKED);
    log_tag("masked_ze_stores"); log_str("st0hi="); log_hex16(sw);
    log_str(" "); log_pass(sw == HI_INF);
    log_nl();

    /* ---- Case 9: ★언마스크 **#P 는 억제하지 않는다** (규칙 ③) ----
     *
     * 정본 주석 그대로: "If #P unmasked exception occurred the result still has
     * to be written to the destination."  1/3 은 부정확하므로 PE 가 서고, 그래도
     * ST0 은 **몫**이어야 한다 (1.0 이면 우리가 과억제한 것이다). */
    x87_finit();
    sw = x87_div3_hi(CW_ALL_MASKED & ~CW_PM);
    log_tag("unmasked_pe_stores"); log_str("st0hi="); log_hex16(sw);
    log_str(" "); log_pass(sw == HI_3RD);
    log_nl();

    /* Leave the FPU as we found it so nothing downstream inherits a
     * half-unmasked control word. */
    x87_finit();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
