/*
 * fpu.c — x87/MMX/SSE engine (host-FPU delegation).  Each guest FP instruction
 * runs ON THE HOST FPU via a staged fxsave/trampoline/fxsave around the guest's
 * 512-byte fxsave image.
 *
 * Exposes ih_x87 (the FP handler entry the JIT translator dispatches to);
 * consumes the shared decode vocab + lmem_off/xlate/advance_rip via jit_internal.h.
 */
#include "guest/cpu/x86/jit/jit_internal.h"  /* vocab + jit_cpu_t + lmem_off/xlate/advance_rip + ih_x87 */
#include "guest/command.h"                    /* mem_read8 / mem_write8 */
#include "guest/mmio.h"                       /* mmio_is_mmio */
#include "cpu.h"                              /* host FPU asm helpers */
#include "tools/pmm.h"                        /* executable trampoline page */
#include "tools/serial.h"
#include "tools/tsc.h"                          /* §simd-meter */
#include "guest/cpuid/cpuid.h"              /* cpuid_mxcsr_mask */
#include <string.h>
#include <stdlib.h>

/* ===== x87 FPU engine — host-FPU delegation (CHECKLIST stage 6) =========== *
 *
 * The guest x87/MMX/SSE state canonically lives in the backend's 512-byte
 * guest fxsave area (context-switched around VMRUN since 9499a2b; snapshot
 * v5).  The engine executes each guest x87 instruction ON THE HOST FPU:
 *
 *   fxsave host → fxrstor guest-image → trampoline(insn) → fxsave guest-image
 *   → fxrstor host                                  (cli-bracketed)
 *
 * Register forms run verbatim (D8-DF reg encodings are identical in 64-bit
 * mode); memory forms have their ModRM rewritten to [rbx] pointing at a host
 * staging buffer (loads: guest mem → stage before; stores: stage → guest mem
 * after).  This is byte-identical with the HV golden BY CONSTRUCTION — same
 * silicon computes both legs, including transcendentals, C1/rounding, tag
 * classification and denormal edge cases (a softfloat port would diverge in
 * last-ulp transcendentals and is NOT the canonical behavior of this CPU).
 * The trampoline page comes from the PMM pool — host-executable by the same
 * identity-mapped-RWX precedent the AP trampoline relies on.
 *
 * The one asymmetry silicon can't hide: the FPU's last-instruction/operand
 * pointers (FIP/FCS/FDP/FDS/FOP).  In LEGACY guest mode every non-control op
 * records them (measured: the HV-golden FNSAVE image carries FIP=offset/
 * FCS=selector/FOP/FDP/FDS), but in 64-bit HOST mode this silicon (AMD)
 * neither records them on masked ops NOR round-trips them through fxsave/
 * fxrstor (measured: planted image fields come back as zeros).  Two
 * consequences:
 *   - The guest fxsave IMAGE pointer fields are zeros in BOTH legs (the HV
 *     leg's at-VMEXIT fxsave zeroes them just the same) — so the engine must
 *     NOT write guest values into the image, or the hw_state compare
 *     diverges.
 *   - The guest-semantic pointers live in a separate JIT-tracked
 *     SHADOW (classic model, Bochs FPU_update_last_instruction: FIP=offset +
 *     FCS=selector + FOP on every non-control op; FDP/FDS on memory
 *     operands), consumed only when an env-saving instruction (FNSAVE) has
 *     to synthesize them.  Within one jit stretch the shadow is exact;
 *     across a VM excursion it is exactly as stale as the VMRUN FPU
 *     context-switch leaves the internal registers (same host-silicon
 *     limitation, same fidelity slack).
 *
 * Gates (→ VM fallback, which raises the architectural fault in-guest):
 * CR0.EM/TS (#NM), pending unmasked #MF before a waiting instruction, MMIO
 * operands, and the env/state formats not implemented yet (FLDENV/FNSTENV/
 * FRSTOR + PM-format FNSAVE — PM track).  Unmasked CW itself is NOT gated:
 * raising an unmasked exception under the trampoline is deferred (never
 * faults the host); when ES becomes pending the engine patches the image
 * pointer fields from the shadow (legacy-mode fxsave saves the recorded
 * pointers when ES=1, which the 64-bit host never records). */

static BOOLEAN g_x87_probed  = FALSE;
static UINT8  *g_x87_tramp   = NULL;    /* executable trampoline (PMM page)    */
/* JIT-tracked last-instruction/operand pointer shadow (see above).
 * ★★칸 다섯이 **한 구조체**로 모여 있다 (`jit_internal.h` §x87-ptr) — 쓰는
 *   쪽이 이제 둘이라서다: 여기 C 위임 경로와, 네이티브 FP op 자리에서 JIT 이 낸
 *   코드.  뒤엣것은 주소를 즉치로 굽기 때문에 전역 다섯이면 `movabs` 가 다섯 번
 *   난다. */
x87_ptrs_t g_x87_ptrs;
static UINT8   g_x87_stage[512]  __attribute__((aligned(16)));  /* mem operand staging (max: FXSAVE m512) */
/* §x87-suppress — op «앞» 의 FPU 이미지.  위임 경로가 memcpy 로, 네이티브 팔은
 * **JIT 이 낸 `fxsave`** 가 채운다 (그래서 16 바이트 정렬이 계약이다). */
static UINT8   g_x87_pre[512]    __attribute__((aligned(16)));
static UINT8   g_x87_hostfx[512] __attribute__((aligned(16)));  /* host FPU across swap */
/* XSAVE-format area (512 legacy + 64 header) for moving the guest x87 between the image and the silicon
 * (§x87-always — jit_x87_import/export).  Aligned 64 (XSAVE requirement).  Only the x87 component (bit0) moves. */
static UINT8   g_x87_gxs[512 + 64]    __attribute__((aligned(64)));  /* guest x87 working XSAVE area */

static UINT16 fx_r16(const UINT8 *p, UINT32 off)
{ return (UINT16)(p[off] | ((UINT16)p[off + 1] << 8)); }
static UINT32 fx_r32(const UINT8 *p, UINT32 off)
{ return (UINT32)p[off] | ((UINT32)p[off + 1] << 8) |
         ((UINT32)p[off + 2] << 16) | ((UINT32)p[off + 3] << 24); }
static void fx_w16(UINT8 *p, UINT32 off, UINT16 v)
{ p[off] = (UINT8)v; p[off + 1] = (UINT8)(v >> 8); }
static void fx_w32(UINT8 *p, UINT32 off, UINT32 v)
{ p[off] = (UINT8)v; p[off + 1] = (UINT8)(v >> 8);
  p[off + 2] = (UINT8)(v >> 16); p[off + 3] = (UINT8)(v >> 24); }

/* ---- guest-vs-host x87 exception masking (§host-must-not-trap) --------------
 *
 * The host runs guest x87 instructions on its OWN FPU (x87_exec's trampoline
 * and the M1/M2 native block bracket both FXRSTOR/XRSTOR the guest image onto
 * it).  That means the guest's control word — including its exception MASKS —
 * becomes the host FPU's control word, so a guest that unmasks an exception
 * makes the HOST trap: the kernel turns the x87 #MF into SIGFPE and the VMM
 * dies.  Measured: Second Reality runs with FCW 0x1370 (IM/DM/ZM/OM unmasked,
 * only UM/PM masked) and a stack-underflow `fiadd` killed the process.
 *
 * Nothing the guest does may fault the host, so the image the host runs under
 * always has all six masks forced ON and any pending summary cleared.  The
 * guest's ARCHITECTURAL view is kept exact separately:
 *
 *   - its real FCW is restored into the image afterwards (never the masked one)
 *   - the exception bits it had already accumulated are OR'd back in
 *   - ES|B are set iff an exception occurred that the guest's own FCW leaves
 *     unmasked — which is precisely what 86Box's FPU_exception() does
 *     (FPU_SW_Summary | FPU_SW_Backward, x87.c:333).
 *
 * ★No #MF is injected, and that follows the oracle rather than convenience:
 * 86Box/Bochs record ES and suppress the result store, they do NOT deliver a
 * trap.  Trap delivery would also need CR0.NE and the FERR#/IGNNE pin pair,
 * neither of which we model — synthesizing a vector without them would invent
 * a delivery rule instead of reproducing one.  DOS-era x87 code polls FNSTSW,
 * so a faithful ES is what that code actually reads.
 *
 * ★ES must be cleared in the host image too, not just the masks: with ES set
 * the next FP instruction raises #MF regardless of the mask bits, so leaving it
 * would fault the host on the very first op of the block. */
#define X87_CW_EXC_MASKS  0x003Fu   /* IM DM ZM OM UM PM */
#define X87_SW_EXC_FLAGS  0x003Fu   /* IE DE ZE OE UE PE */
#define X87_SW_ES         0x0080u   /* error summary */
#define X87_SW_B          0x8000u   /* busy — mirrors ES on 387+ */

/* Prepare `img` (the copy the host FPU will run) so it cannot trap, and hand
 * back the guest's real CW plus the exception bits it had already collected. */
static void x87_host_mask_enter(UINT8 *img, UINT16 *saved_cw, UINT16 *saved_exc)
{
    UINT16 cw = fx_r16(img, 0);
    UINT16 sw = fx_r16(img, 2);
    *saved_cw  = cw;
    *saved_exc = (UINT16)(sw & X87_SW_EXC_FLAGS);
    fx_w16(img, 0, (UINT16)(cw | X87_CW_EXC_MASKS));
    fx_w16(img, 2, (UINT16)(sw & ~(X87_SW_EXC_FLAGS | X87_SW_ES | X87_SW_B)));
}

/* TRUE while the guest's control word leaves any exception unmasked.  Read by
 * the JIT's FP-block prologue (jit_emit_fpblock_prologue) to refuse the native
 * multi-op block for such a guest: inside a block the sticky FSW flags say only
 * THAT an exception happened, not which op, so the store-suppression and
 * FIP/FDP attribution a real CPU gives would be wrong.  One instruction per
 * bracket (the ih_x87 delegation path) keeps both exact.  Updated on every
 * bracket, which is also every path that can change the CW. */
/* ★★`g_x87_guest_unmasked`(emit 시점 «언마스크 축»)는 **지웠다** (2026-09-12).
 *   네이티브 블록이 게스트의 CW 를 «그대로» 얹고 돌므로(아래 §x87-silicon-trap)
 *   언마스크 게스트에게만 다른 바이트를 낼 이유도, 그 축을 토글마다 블록 캐시를
 *   비워 지킬 이유도 없다.  위임 경로(`x87_exec`)만 이미지의 CW 에서 그때그때 본다. */

/* ── ★★§cwsw-writers — 「이 명령이 CW/SW 를 «자기가» 쓴다」 ──────────────────
 *
 * 마스크 왕복의 write-back(`x87_host_mask_leave`)은 「명령이 CW/SW 를 안 건드렸다」를
 * 전제로 옛 값을 되돌린다.  그 전제가 거짓인 명령이 몇 개 있고, 전에는 그것을
 * **값 비교**로 가렸다 (`post_cw == (saved_cw | masks)` 면 「안 건드렸다」).
 *
 * ★★그 비교는 **모호했고 실제로 물렸다** (2026-09-10, `x87unmsk` 채널이 잡았다):
 *   게스트 CW 가 `0x037E`(IM 언마스크)일 때 `saved_cw | 0x3F` 가 **0x037F** 이고
 *   그것은 **FNINIT 의 결과와 정확히 같다** → FNINIT 의 CW 쓰기가 조용히 먹혀
 *   게스트는 영원히 언마스크 상태로 남는다.  실측: `masked_ie_no_summary` 가
 *   `sw=80c1`(ES 가 섰다)로 FAIL.
 * ★같은 함수가 `saved_exc` 를 **무조건 OR** 해서 되돌렸으므로 **FNCLEX·FNINIT 가
 *   예외 플래그를 못 지웠다** — 같은 부류의 둘째 결함이다.
 * ∴ 「안 건드렸다」를 **추론하지 않고 옵코드로 말한다**.  칸은 둘이다: CW 를 쓰는
 *   명령과 SW 를 쓰는 명령이 **같은 집합이 아니다** (FLDCW 는 CW 만, FNCLEX 는 SW 만)
 *   ([[feedback_nothing_and_failure_must_not_share_a_value]]).
 *
 * ★네이티브 블록(`jit_x87_export`)은 **언제나 0** 이다 — 그 집합의 어느 것도
 *   네이티브로 안 난다 (FLDCW 는 `jit_x87_mem_form` 이 명시적으로 거절한다; 나머지는
 *   제어/env 폼이라 `ih_x87` 로 간다).  그 거절이 곧 「네이티브 op 은 호스트 CW 를
 *   못 쓴다」= §host-must-not-trap 이 블록 안에서도 성립하는 근거다. */
#define X87_WROTE_CW  1u
#define X87_WROTE_SW  2u
static UINT8 x87_writes_cwsw(UINT8 opc, UINT8 modrm)
{
    UINT8 rg = (UINT8)((modrm >> 3) & 7u);
    if (modrm < 0xC0u) {
        if (opc == 0xD9 && rg == 4) return X87_WROTE_CW | X87_WROTE_SW;  /* FLDENV */
        if (opc == 0xD9 && rg == 5) return X87_WROTE_CW;                 /* FLDCW  */
        if (opc == 0xDD && rg == 4) return X87_WROTE_CW | X87_WROTE_SW;  /* FRSTOR */
        if (opc == 0xDD && rg == 6) return X87_WROTE_CW | X87_WROTE_SW;  /* FNSAVE — FNINIT 부작용 */
        return 0;
    }
    if (opc == 0xDB && modrm == 0xE2) return X87_WROTE_SW;               /* FNCLEX */
    if (opc == 0xDB && modrm == 0xE3) return X87_WROTE_CW | X87_WROTE_SW;/* FNINIT */
    return 0;
}

/* Put the guest's architectural CW/SW back into `img` after the host run.
 * `wrote` = X87_WROTE_* for the instruction just executed (§cwsw-writers): a칸이
 * 세워진 쪽은 **이미지의 값이 정본**이고, 안 세워진 쪽만 되돌린다. */
static void x87_host_mask_leave(UINT8 *img, UINT16 saved_cw, UINT16 saved_exc,
                                UINT8 wrote)
{
    UINT16 cw = (wrote & X87_WROTE_CW) ? fx_r16(img, 0) : saved_cw;
    UINT16 sw = (wrote & X87_WROTE_SW) ? fx_r16(img, 2)
                                      : (UINT16)(fx_r16(img, 2) | saved_exc);
    UINT16 unmasked = (UINT16)(sw & ~cw & X87_SW_EXC_FLAGS);
    if (unmasked) sw |= (UINT16)(X87_SW_ES | X87_SW_B);
    fx_w16(img, 0, cw);
    fx_w16(img, 2, sw);
}


/* ── ★★§x87-suppress — 언마스크 예외는 **결과를 목적지에 안 쓴다** ───────────
 *
 * 우리는 호스트를 «마스크 강제» 로 돌린다 (§host-must-not-trap).  그래서 실기라면
 * 안 썼을 자리에 **마스크된 결과**가 쓰인다 — 실기는 예외를 보고하고 목적지를
 * 그대로 둔다.  정본은 86Box `FPU_exception` (`x87.c:316`)이고 그 호출 관용구가
 * 규칙 그 자체다: `if (!FPU_exception(...)) FPU_save_regi(result, 0);`
 *
 * 규칙 넷 — 마지막 둘이 «억제 안 하는» 경우라 빠뜨리면 과억제가 된다:
 *   ① `unm = raised & ~CW` (마스크된 예외는 결과를 쓴다 — 그것이 마스킹의 뜻이다)
 *   ② IE·ZE 가 났으면 **그 둘만** 남는다 (다른 예외는 같이 보고 안 한다)
 *   ③ ★**#P 는 억제하지 «않는다»** — 정본 주석 그대로: "If #P unmasked exception
 *      occurred the result still has to be written to the destination."
 *   ④ ★**UE·OE 는 목적지가 «메모리» 일 때만** 억제한다.  레지스터 스택이면
 *      «조정된» 값을 쓴다 (정본 `store` 인자가 그 갈림이다).
 *
 * ★★그리고 **호스트가 이미 바꾼 것을 되돌리는** 것이 우리 쪽 일이다: 레지스터
 *   파일 · 태그워드 · **TOP**(밀거나 뽑았을 수 있다).  SW 의 나머지(예외 비트 ·
 *   ES|B · C0..C3)는 **호스트 실리콘이 낸 것을 그대로 둔다** — 같은 op 을 같은
 *   아키텍처로 돌린 값이라 우리가 다시 지어낼 것이 아니다. */
#define X87_EX_IE 0x0001u
#define X87_EX_DE 0x0002u
#define X87_EX_ZE 0x0004u
#define X87_EX_OE 0x0008u
#define X87_EX_UE 0x0010u
#define X87_EX_PE 0x0020u
#define X87_SW_TOP 0x3800u          /* SW 비트 11..13 */

UINT64 g_x87_suppressed;            /* §x87-suppress 발화 — 「이 팔이 탔나」 */
/* ★계수기는 «자기 눈금» 으로 찍는다 — 남의 눈금에 실으면 조용히 0 으로 읽힌다
 *   ([[feedback_a_counters_report_cadence_is_part_of_the_counter]]).  보고 함수는
 *   아래 브래킷 절에 있다 (같은 §x87-unmasked 태그를 쓴다). */
static void x87_count_report(const char *tag, UINT64 n);

static UINT16 x87_suppress_unm(UINT16 raised, UINT16 cw, BOOLEAN mem_dst)
{
    UINT16 unm = (UINT16)(raised & ~cw & X87_SW_EXC_FLAGS);
    if (raised & (X87_EX_IE | X87_EX_ZE))
        unm &= (UINT16)(X87_EX_IE | X87_EX_ZE);              /* ② */
    unm &= (UINT16)~X87_EX_PE;                               /* ③ */
    if (!mem_dst) unm &= (UINT16)~(X87_EX_UE | X87_EX_OE);   /* ④ */
    return unm;
}

/* op «앞» 의 레지스터 파일을 이미지에 되돌린다.  ST 여덟(32..159) · 축약 태그워드
 * (4) · SW 의 TOP.  ★나머지 SW 비트는 안 건드린다 (위 머리말). */
static void x87_suppress_apply(UINT8 *img, const UINT8 *pre_img)
{
    UINT16 sw = fx_r16(img, 2);
    __builtin_memcpy(img + 32, pre_img + 32, 128);           /* ST0..ST7 */
    img[4] = pre_img[4];                                     /* 축약 태그워드 */
    fx_w16(img, 2, (UINT16)((sw & ~X87_SW_TOP) | (fx_r16(pre_img, 2) & X87_SW_TOP)));
    x87_count_report("억제", ++g_x87_suppressed);
}

/* Swap the guest FPU image onto the live FPU, run the trampoline, swap back.
 * Guest arithmetic flags (OF|SF|ZF|AF|PF|CF = 0x8D5) are spliced into host
 * RFLAGS before the call (FCMOVcc reads them) and captured after (FCOMI
 * family writes them).  No interrupt bracket: §2.8 — interpretation runs
 * with host interrupts masked throughout, so no ISR can clobber the live
 * FPU inside the swap window (the splice keeps IF clear in the loaded
 * image regardless: ~0xAD5 masks it out of the host base). */
/* ★`mem_dst` — 목적지가 게스트 «메모리» 인가 (§x87-suppress ④).  반환값은 억제한
 * 예외 집합이고 0 이면 평소대로 저장됐다 — 메모리 폼의 호출처는 그 값이 0 이 아니면
 * **되쓰기도 하지 않는다** (실기가 안 쓴 자리다). */
static UINT16 x87_exec(UINT8 *gfx, UINT64 *fl_io, UINT8 wrote, BOOLEAN mem_dst)
{
    UINT64 hostfl;
    /* §host-must-not-trap.  One instruction per bracket, so whatever exception
     * bit comes back IS this instruction's — the exact attribution the native
     * block path cannot offer. */
    UINT16 sv_cw, sv_exc, sup = 0;
    /* ★§x87-suppress — op «앞» 상태를 뜬다.  **언마스크 게스트에서만**: 전부
     *   마스크된 게스트(= DOS 게임 대부분)는 `unm` 이 구조적으로 0 이라 이 복사가
     *   할 일이 없다. */
    BOOLEAN watch = (BOOLEAN)((fx_r16(gfx, 0) & X87_CW_EXC_MASKS) != X87_CW_EXC_MASKS);
    if (watch) __builtin_memcpy(g_x87_pre, gfx, 512);
    x87_host_mask_enter(gfx, &sv_cw, &sv_exc);
    __asm__ volatile("pushfq\n\tpopq %0" : "=r"(hostfl) : : "memory");
    __asm__ volatile("fxsave %0"  : "=m"(g_x87_hostfx) : : "memory");
    __asm__ volatile("fxrstor %0" : : "m"(*(const UINT8(*)[512])gfx) : "memory");
    UINT64 fl = (hostfl & ~0xAD5ull) | (*fl_io & 0x8D5ull);
    __asm__ volatile(
        "pushq %0\n\t"
        "popfq\n\t"
        "callq *%1\n\t"
        "pushfq\n\t"
        "popq %0"
        : "+r"(fl)
        : "r"(g_x87_tramp), "b"(g_x87_stage)
        : "cc", "memory");
    __asm__ volatile("fxsave %0"  : "=m"(*(UINT8(*)[512])gfx) : : "memory");
    __asm__ volatile("fxrstor %0" : : "m"(g_x87_hostfx) : "memory");
    /* ★이 op 이 «올린» 예외 — 진입에서 플래그를 지웠으므로 이미지의 것이 곧 그것이다
     *   (`x87_host_mask_leave` 가 옛 비트를 OR 하기 «전» 에 읽어야 한다). */
    {   UINT16 raised = (UINT16)(fx_r16(gfx, 2) & X87_SW_EXC_FLAGS);
        x87_host_mask_leave(gfx, sv_cw, sv_exc, wrote);
        if (watch) {
            sup = x87_suppress_unm(raised, fx_r16(gfx, 0), mem_dst);
            if (sup) x87_suppress_apply(gfx, g_x87_pre);
        }
    }
    *fl_io = (*fl_io & ~0x8D5ull) | (fl & 0x8D5ull);
    return sup;
}

/* ---- block-level FPU bracket (JIT native-x87, DESIGN-JIT-X87 M1/M2) -------- *
 * The FN-less analogue of x87_exec's two halves: instead of bracketing ONE
 * delegated instruction, these bracket a whole native FP-run block — load the
 * guest FP image onto the host FPU at block ENTRY, save it back at block EXIT,
 * so the native x87 ops in between run directly on the host FPU.
 *
 * M2 swaps ONLY the x87 component via XSAVE/XRSTOR with RFBM = EDX:EAX = 0:1
 * (component 0).  SSE (bit1: XMM + MXCSR) and above stay OUT of the mask, so a
 * mid-block mem-staging helper CALL that clobbers host XMM (C code, SysV: XMM is
 * caller-saved scratch) can no longer corrupt the guest XMM — the leave XSAVE
 * never writes XMM back to fp_area.  This is why M2 spans CAN hold a helper
 * where M1's plain FXSAVE bracket could not.  The bracket itself does no
 * guest-flag splice — XSAVE/XRSTOR leave EFLAGS intact; the FCOMI/FCMOVcc flag
 * interaction is handled at the EMIT layer (jit.c x87_reg_class →
 * je_load_flags / flags_live merge), independent of this swap.  v is the global
 * singleton baked by the emitter (g_jit_vcpu), matching the handler-CALL ABI.
 *
 * Only the x87 region (bytes [0,24) control + [32,160) ST0..7) is memcpy'd
 * to/from the canonical 512-byte fp_area, so fp_area's MXCSR@24 and XMM@160.. —
 * still owned by the delegation path (ih_x87) and the backend — are preserved.
 * MXCSR round-trips untouched: enter copies fp_area's MXCSR into g_x87_gxs@24,
 * the x87-only leave XSAVE never overwrites it, so the copy-back is the same
 * value.  fp_area stays the single canonical image shared with ih_x87.
 *
 * Init-optimization note: plain XSAVE clears XSTATE_BV bit0 and skips writing
 * the x87 bytes iff the component is in its INIT configuration (FCW=0x037F,
 * FSW=0, all-empty FTW, FIP/FDP=0, ST0..7=0) at leave.  Unreachable for the M2
 * arithmetic load/store subset: any such block executed >=1 FP op, which leaves
 * FSW/FTW/ST in a non-init state — so the x87 bytes are always written. */
static void x87_xsave_x87(UINT8 *area)      /* XSAVE component 0 -> area (needs 64B-aligned area) */
{ __asm__ volatile("xsave %0" : "=m"(*(UINT8(*)[512 + 64])area) : "a"(1u), "d"(0u) : "memory"); }
static void x87_xrstor_x87(const UINT8 *area)   /* XRSTOR component 0 <- area */
{ __asm__ volatile("xrstor %0" : : "m"(*(const UINT8(*)[512 + 64])area), "a"(1u), "d"(0u) : "memory"); }

static void x87_copy_x87_region(UINT8 *dst, const UINT8 *src)  /* [0,24) + [32,160): x87 only, skip MXCSR */
{ __builtin_memcpy(dst, src, 24); __builtin_memcpy(dst + 32, src + 32, 160 - 32); }

/* ── ★★§x87-silicon-trap — 네이티브 블록은 게스트의 CW «그대로» 돈다 (2026-09-12) ──
 *
 * 전에는 브래킷이 호스트 CW 의 마스크를 강제로 켜고(§host-must-not-trap) 그 대가로
 * 언마스크 게스트의 실기 동작 셋 — 「언마스크 예외를 올린 op 은 결과를 안 쓴다」·
 * 「다음 waiting op 에서 #MF」· 「그 사이 블록 경계를 넘는 보류」 — 을 JIT 이 낸 op
 * 마다의 손 바이트(`exc_pre`/`exc_arm`)와 emit 시점 축(`g_x87_guest_unmasked` +
 * 토글마다 블록 캐시 비움)으로 흉내 냈다.  ★그 셋은 실리콘이 정의된 대로 해 준다:
 *   · 보류 = FSW 의 ES·B·플래그 비트뿐이고 XSAVE/XRSTOR(non-waiting)가 트랩 없이
 *     왕복한다 → 블록 경계를 넘는 보류가 이 브래킷으로 **공짜** (OS 문맥 전환·KVM 이
 *     같은 원리다 — KVM 도 게스트 CW 를 그대로 얹고 #MF 를 가로채지 않는다).
 *   · 언마스크 예외를 올린 op 은 실리콘이 결과를 **안 쓴다** (실측 2026-09-12:
 *     ZM 끄고 fdiv 1/0 뒤 ST0 = 1.0).
 *   · 다음 waiting op 에서 #MF → 우리 프로세스의 **SIGFPE** → 핸들러가 «VM exit +
 *     #MF 주입» 역할 (`jit_fpu_sigfpe`, ③).
 * ∴ 마스크 강제·토글·`g_x87_blk_unm`·op 마다의 팔이 전부 사라진다.  마스크된
 *   게스트(= DOS 게임 대부분)는 트랩이 원리적으로 없어 한 바이트도 안 변한다.
 * ★위임 엔진(`x87_exec`)은 **그대로 마스크 + 소프트 판정**이다 — 한 명령짜리
 *   트램폴린이 C 안에서 돌므로 시그널을 JIT 블록 안으로 한정하려고. */
UINT64 g_x87_mf_reserved;       /* §x87-mf-arm 이 #MF 를 예약한 횟수 (겹의 소프트 판정) */
/* ★리얼/V86 SIGFPE 정책이 호스트 CW 에 강제한 마스크 — 브래킷 leave 가 되돌린다. */
volatile UINT16 g_x87_cw_patch; volatile UINT8 g_x87_cw_patched;
static void x87_count_report(const char *tag, UINT64 n)
{
    UINT64 p10 = 1;
    while (p10 < n) p10 *= 10;
    if (p10 == n && jit_stats_fire_on())
        serial_printf("[jit] §x87-unmasked: %a %lu\n", tag, (UINT64)n);
}

/* ★★§x87-always — 「vCPU 스레드의 호스트 x87 은 곧 게스트 x87 이다」 (2026-11-29 사용자 결정 · DESIGN-P4-CLASS §10 §pf-cost).
 *
 * JIT 창 (`jit_run`: `jit_load_cpu` … `jit_store_cpu`) 안에서는 게스트 x87 이 호스트 FPU 에 «늘» 얹혀 있다 — 올렸나/내렸나를
 * 묻는 상태가 없다.  fxsave 이미지 (`fpu_area`) 는 정본이 아니라 «필요한 자리가 뽑는 사본» 이다:
 *   · 들여오기 `jit_x87_import` — 이미지 → 실리콘.  창 시작 (`jit_load_cpu` — HV · 스냅샷 로드 · 리셋이 이미지를 바꿨다) ·
 *     이미지 위에서 일한 겹의 끝 (`x87_img_end`).
 *   · 내보내기 `jit_x87_export` — 실리콘 → 이미지 (+ 보정).  창 끝 (`jit_store_cpu` — HV 로 넘김) · 스냅샷 저장
 *     (`iops_save_hw_state`) · 이미지 위에서 일할 겹의 머리 (`x87_img_begin`).  실리콘은 안 바뀐다.
 * ★성립 조건 = 「vCPU 스레드의 C 는 호스트 x87 을 안 쓴다」 — 2026-11-29 전수 조사: 바이너리에서 x87 명령이 든 함수는 JIT 의
 *   x87 자리 · 링 0 입구 · `ring0_call` (FPU 를 XSAVE 로 운반) 뿐 (MT-32 합성은 오디오 스레드 · libstdc++ long double 로캘은 안 부름) ·
 *   바이너리가 부르는 libm 14 개 x87 0.  HV 로 돌 때는 KVM 이 자기 게스트 FPU 와 바꿔 끼우고 돌아오면 호스트 것을 되돌린다.
 * ★예전 (§x87-chain-entry · §x87-deferred-flush) 은 C→JIT 진입마다 올리고 C 로 돌아오면 내렸다 — 폴트·INVLPG·IRET 처럼 C 를 거치는
 *   명령마다 XSAVE/XRSTOR 두 쌍 (pfcost 고리 구간 21 %). */
static void x87_patch_internals_if_es(UINT8 *gfx);
void jit_x87_import(vcpu_t *v)
{
    if (!v->ops->fpu_area) return;
    JIT_XMM_GUARD();                                      /* §xmm-res — x87 영역 복사가 XMM 을 쓴다 (memcpy) */
    UINT8 *gfx = v->ops->fpu_area(v);
    x87_copy_x87_region(g_x87_gxs, gfx);         /* guest x87 image -> XSAVE area       */
    /* ★§x87-silicon-trap — 마스크를 **강제하지 않는다**.  게스트 CW 그대로, ES 가
     *   서 있으면 선 채로 얹는다 (XRSTOR 는 non-waiting 이라 여기서 트랩하지 않고,
     *   블록 안 첫 waiting op 에서 실리콘이 #MF → SIGFPE 를 낸다). */
    __builtin_memcpy(g_x87_gxs + 24, gfx + 24, 8);   /* carry MXCSR for the round-trip  */
    *(UINT64 *)(g_x87_gxs + 512) = 1;            /* XSTATE_BV bit0 -> XRSTOR loads x87  */
    x87_xrstor_x87(g_x87_gxs);                   /* guest x87 onto host FPU (XMM kept)  */
    g_x87_cw_patched = 0;                        /* 실리콘의 CW = 이미지의 (게스트) CW — 강제 마스크가 없다 */
}
void jit_x87_export(vcpu_t *v)
{
    if (!v->ops->fpu_area) return;
    JIT_XMM_GUARD();                                      /* §xmm-res — x87 영역 복사가 XMM 을 쓴다 (memcpy) */
    UINT8 *gfx = v->ops->fpu_area(v);
    x87_xsave_x87(g_x87_gxs);                    /* host FPU (guest x87) -> area — 실리콘은 그대로 */
    /* ★§x87-silicon-trap — 실리콘이 언마스크 예외에서 **호스트 주소**의 FIP/FOP 를 이미지에
     *   적는다 (64 비트 실리콘은 ES 보류 때만 기록한다 — `fpu.c` 머리말 실측).  그 칸
     *   [6,24)(FOP·FIP·FCS·FDP·FDS)은 게스트에게 «우리 그림자»(`g_x87_ptrs`)가 정본이라
     *   (`x87_patch_internals_if_es` · env 저장 겹) 이미지의 옛 값을 지킨다 — 마스크를
     *   강제하던 때와 같은 동작이다.  실측: 안 지키면 SWEEP 이 fxsave+8 에서 갈린다. */
    __builtin_memcpy(g_x87_gxs + 6, gfx + 6, 24 - 6);
    x87_copy_x87_region(gfx, g_x87_gxs);         /* x87 region -> fp_area (MXCSR/XMM kept) — CW/SW 도 실리콘의 것 그대로 */
    /* ★ES 가 섰으면 그림자를 이미지에 적는다 — 실기는 언마스크 예외에서 그 op 의
     *   FOP/FIP/FDP 를 기록하고(HV 레그가 그 값을 보인다: SWEEP fxsave+6) 그것이 곧
     *   #MF 핸들러가 FNSTENV 로 읽는 값이다.  그림자는 마지막으로 «돈» op 의 것 =
     *   예외를 올린 op (트랩한 waiting op 은 안 돌아 그림자를 안 썼다). */
    x87_patch_internals_if_es(gfx);
    /* ★리얼/V86 의 SIGFPE 정책(「ES 는 남기고 명령은 돈다」)이 호스트 CW 에 보류 중인
     *   종류의 마스크를 «강제» 했을 수 있다 (`jit_fpe_handler` ③).  이미지에는 원래 CW 를 적고 ES|B 를
     *   「플래그 & ~마스크」에서 다시 세운다 — 위임 엔진의 `x87_host_mask_leave` 와 같은 식.  ★실리콘은 덮인 채 남으므로
     *   표시 (`g_x87_cw_patched`) 는 그대로 둔다 — 다음 들여오기가 게스트 CW 를 실으며 지운다.  PM 에서는 무동작. */
    if (g_x87_cw_patched) fx_w16(gfx, 0, g_x87_cw_patch);
    {   UINT16 cw = fx_r16(gfx, 0), sw = fx_r16(gfx, 2);
        if (sw & ~cw & X87_SW_EXC_FLAGS) fx_w16(gfx, 2, (UINT16)(sw | X87_SW_ES | X87_SW_B)); }
}

/* One-time init: allocate the executable trampoline page. */
static void x87_probe_silicon(void)
{
    g_x87_tramp = (UINT8 *)(UINTN)pmm_alloc_pages(1);
    serial_printf("[x87] engine: tramp=%lx\n", (UINT64)(UINTN)g_x87_tramp);
    g_x87_probed = TRUE;
}

/* x87 memory operand transfers — per-byte xlate (page-split transparent),
 * offset wrap per address size on EVERY byte (Bochs: (eaddr+k) & asize_mask),
 * device bytes through `mmio_try_access` (the `lin_read_split` / `lin_write_split`
 * rule) — `mem_read8`/`mem_write8` alone would touch the page's raw backing behind the card. */
#define X87_MEM_MAX 512u
/* ★is_write is not decoration.  This used to call the presence-only xlate(), so
 * an x87 STORE into a page the guest had made read-only (or supervisor-only) was
 * performed instead of faulting — the same defect the string path had
 * (`951b3723`).  xlate_data applies U/S, R/W and CR0.WP and records g_pgflt on a
 * violation; returning FALSE with g_pgflt set is the established convention
 * (lmem_get/put).  PG_FALLBACK is the 4 MB large-page case, which xlate_data now
 * permission-checks BEFORE handing back, so the presence-only address
 * computation below it is safe. */
/* ★★정수 경로와 같은 모양으로 가른다 — 코어가 받는 것은 «세그먼트 · 주소 크기 ·
 * 이미 계산된 오프셋» 셋이다 (`lmem_get_core` 가 그 규율의 정본) — 주소 «필드» 를 어떤
 * 그릇이 싣느냐는 `lmem_off_*` 의 몫이지 이 전송 규칙의 일이 아니다. */
static BOOLEAN x87_mem_xl_o(jit_cpu_t *c, UINT8 seg, BOOLEAN a32, UINT64 off,
                            UINT32 len, BOOLEAN is_write, UINT32 *gpas, BOOLEAN *dev)
{
    UINT64 amask = a32 ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64 base  = c->seg[seg].base;
    {   UINT8 sv = seg_access_vec(c, seg, (UINT32)(off & amask), len, is_write);   /* §seg-gate (2026-09-18 감사) */
        if (sv) { pm_fault(sv, 0); return FALSE; } }
    /* §x87-page — 피연산자가 오프셋 랩 없이 한 페이지 안이면 변환 한 번 · 장치 판정 한 번 (바이트마다 하던 것:
     *   qword 하나가 xlate_data·region_for 8 번 — DH4PK 페이드에서 vCPU 의 ~20 %).  권한·A/D·#PF 주소는 바이트 0 의
     *   것과 같다 (같은 페이지).  걸침 · 랩 · 4 MB (PG_FALLBACK) · 페이지 안에서 장치 경계가 갈리면 아래 바이트 길. */
    if (((off & amask) + len - 1u) <= amask) {
        UINT32 lin0 = (UINT32)(base + (off & amask)), g0;
        if (((lin0 & 0xFFFu) + len) <= 0x1000u) {
            pg_res_t pr = xlate_data(c, lin0, len, is_write, &g0);
            if (pr == PG_FAULT) return FALSE;                    /* g_pgflt set */
            if (pr == PG_OK) {
                BOOLEAN d0 = mmio_is_mmio(g0, is_write);
                if (d0 == mmio_is_mmio(g0 + len - 1u, is_write)) {
                    for (UINT32 i = 0; i < len; i++) { gpas[i] = g0 + i; dev[i] = d0; }
                    return TRUE;
                }
            }
        }
    }
    for (UINT32 i = 0; i < len; i++) {
        UINT32 lin = (UINT32)(base + ((off + i) & amask));
        pg_res_t pr = xlate_data(c, lin, 1, is_write, &gpas[i]);
        if (pr == PG_FAULT) return FALSE;                        /* g_pgflt set */
        if (pr == PG_FALLBACK && !xlate(c, lin, 1, &gpas[i])) return FALSE;
        dev[i] = mmio_is_mmio(gpas[i], is_write);
    }
    return TRUE;
}
/* §vram-direct — 피연산자 전체가 «메모리 + 버스 값» 장치 영역 하나 안의 연속 바이트면 그 호스트 포인터 (버스 주기만큼
 *   청구됨).  아니면 NULL — 바이트마다 장치를 부르는 원래 길.  qword 하나가 콜백 8 번 · 바이트 쓰기 8 번 청구이던
 *   것 (DH4PK 페이드: fistp qword 로 LFB 를 채운다 — 2 초에 860 만 번) 이 memcpy 하나 · dword 두 주기가 된다. */
static UINT8 *x87_dev_direct(const UINT32 *g, const BOOLEAN *d, UINT32 len, BOOLEAN is_write)
{
    if (!d[0]) return NULL;
    for (UINT32 i = 1; i < len; i++) if (!d[i] || g[i] != g[0] + i) return NULL;
    return mmio_direct_span(g[0], len, is_write);
}
/* §x87-dev-dword — 장치로 가는 피연산자는 32 비트 버스의 주기로 나간다 (§dev-m64 · HV 의 exit 과 같은 폭): 정렬된 dword 는 4 바이트
 *   한 번, 2 바이트 피연산자는 워드 한 번, 나머지는 바이트.  바이트로만 보내면 qword 하나가 콜백도 버스 시간도 8 번이다
 *   (Test Drive 6 동영상: Voodoo LFB 한 장 56 ms → 33 ms 를 넘겨 게임이 그림 없이 화면을 넘긴다 = 깜빡임). */
static UINT32 x87_dev_piece(const UINT32 *g, const BOOLEAN *d, UINT32 i, UINT32 len)
{
    UINT32 n = (len - i >= 4u && !(g[i] & 3u)) ? 4u : (len == 2u && i == 0u && !(g[0] & 1u)) ? 2u : 1u;
    for (UINT32 k = 1; k < n; k++) if (!d[i + k] || g[i + k] != g[i] + k) return 1u;
    return n;
}
static BOOLEAN x87_mem_probe_o(jit_cpu_t *c, UINT8 seg, BOOLEAN a32, UINT64 off,
                               UINT32 len, BOOLEAN is_write)
{ UINT32 g[X87_MEM_MAX]; BOOLEAN d[X87_MEM_MAX]; return x87_mem_xl_o(c, seg, a32, off, len, is_write, g, d); }
static BOOLEAN x87_mem_read_o(jit_cpu_t *c, UINT8 seg, BOOLEAN a32, UINT64 off,
                              UINT32 len, UINT8 *dst)
{
    UINT32 g[X87_MEM_MAX]; BOOLEAN d[X87_MEM_MAX];
    if (!x87_mem_xl_o(c, seg, a32, off, len, FALSE, g, d)) return FALSE;
    {   UINT8 *hp = x87_dev_direct(g, d, len, FALSE);         /* §vram-direct */
        if (hp) { __builtin_memcpy(dst, hp, len); return TRUE; } }
    for (UINT32 i = 0, n; i < len; i += n) {
        n = 1u;
        if (d[i]) {                                           /* §x87-dev-dword */
            UINT32 mv = 0; n = x87_dev_piece(g, d, i, len);
            jit_dev_enter(); mmio_try_access(g[i], FALSE, n, &mv); jit_dev_leave();
            __builtin_memcpy(dst + i, &mv, n);
        } else dst[i] = mem_read8(g[i]);
    }
    return TRUE;
}
static BOOLEAN x87_mem_write_o(jit_cpu_t *c, UINT8 seg, BOOLEAN a32, UINT64 off,
                               UINT32 len, const UINT8 *src)
{
    UINT32 g[X87_MEM_MAX]; BOOLEAN d[X87_MEM_MAX];
    if (!x87_mem_xl_o(c, seg, a32, off, len, TRUE, g, d)) return FALSE;
    {   UINT8 *hp = x87_dev_direct(g, d, len, TRUE);          /* §vram-direct */
        if (hp) { __builtin_memcpy(hp, src, len); return TRUE; } }   /* VRAM 은 코드가 아니다 — 아래 자기 블록 판정은 RAM 몫 */
    for (UINT32 i = 0, n; i < len; i += n) {
        n = 1u;
        if (d[i]) {                                           /* §x87-dev-dword */
            UINT32 mv = 0; n = x87_dev_piece(g, d, i, len);
            __builtin_memcpy(&mv, src + i, n);
            jit_dev_enter(); mmio_try_access(g[i], TRUE, n, &mv); jit_dev_leave();
        } else mem_write8(g[i], src[i]);
    }
    /* ★쓴 «뒤» 자기 블록 판정 — 지금 도는 블록의 바이트를 덮었으면 표식 (받는 쪽이 이 명령 끝에서 나간다). */
    for (UINT32 i = 0; i < len; i++) if (jit_write_hits_cur_block(g[i], 1u)) { jit_selfmod_mark(); break; }
    return TRUE;
}

/* ★x87_mem_len — x87 mem 꼴의 겹이 전송 길이·방향을 얻는다. */
/* Memory-form transfer length + direction by (opcode, modrm.reg) — the
 * canonical x87 opcode map.  0 = not handled generically (env/state forms and
 * the specially-routed FNSTSW/FNSTCW). */
static UINT32 x87_mem_len(UINT8 opc, UINT8 rg, BOOLEAN *store)
{
    *store = FALSE;
    switch (opc) {
    case 0xD8: return 4;                                    /* m32fp arith     */
    case 0xD9: switch (rg) {
               case 0: return 4;                            /* FLD m32fp       */
               case 2: case 3: *store = TRUE; return 4;     /* FST/FSTP m32fp  */
               case 5: return 2;                            /* FLDCW m16       */
               default: return 0; }                         /* env forms       */
    case 0xDA: return 4;                                    /* m32int arith    */
    case 0xDB: switch (rg) {
               case 0: return 4;                            /* FILD m32int     */
               case 1: case 2: case 3: *store = TRUE; return 4; /* FISTTP/FIST/FISTP */
               case 5: return 10;                           /* FLD m80fp       */
               case 7: *store = TRUE; return 10;            /* FSTP m80fp      */
               default: return 0; }
    case 0xDC: return 8;                                    /* m64fp arith     */
    case 0xDD: switch (rg) {
               case 0: return 8;                            /* FLD m64fp       */
               case 1: case 2: case 3: *store = TRUE; return 8; /* FISTTP/FST/FSTP */
               default: return 0; }                         /* FRSTOR/FNSAVE/FNSTSW */
    case 0xDE: return 2;                                    /* m16int arith    */
    case 0xDF: switch (rg) {
               case 0: return 2;                            /* FILD m16int     */
               case 1: case 2: case 3: *store = TRUE; return 2; /* FISTTP/FIST/FISTP */
               case 4: return 10;                           /* FBLD m80bcd     */
               case 5: return 8;                            /* FILD m64int     */
               case 6: *store = TRUE; return 10;            /* FBSTP m80bcd    */
               case 7: *store = TRUE; return 8;             /* FISTP m64int    */
               default: return 0; }
    }
    return 0;
}

/* ---- x87 mem-operand staging for native mem-form FP (DESIGN-JIT-X87 M2) ---- *
 * The emitter CALLs these from inside a native FP block (rdi=c, rsi=&jea,
 * edx=len).  They move the guest memory operand to/from g_x87_stage using the
 * same per-byte xlate the delegation path uses — PURE INTEGER, no x87 or SSE, so
 * the guest FP state resident on the host FPU survives the CALL.  READ/PROBE run
 * BEFORE the native FP op (a #PF/MMIO returns FALSE so the block bails with no FP
 * state change); WRITE runs AFTER a store op on an operand PROBEd beforehand, so
 * it cannot fault.  jit_x87_stage_addr bakes g_x87_stage as the FP op's [mem]. */
/* ── ★★§x87-ptr 의 «나머지 절반» — FDP/FDS ──────────────────────────────────
 *
 * 메모리 폼은 FIP/FCS/FOP 에 더해 **피연산자의 오프셋과 세그먼트 셀렉터**도 기록한다
 * (Bochs `FPU_update_last_instruction`).  FIP 쪽 셋은 배치 시점에 알 수 있어 JIT 이
 * 낸 코드가 적지만(`jit_emit_x87_ptrs`), 이 둘은 **런타임 EA** 라 그럴 수 없다.
 * ★그런데 그 EA 를 이미 «여기» 서 계산하고 있다 — staging 헬퍼가 그것이다.  ∴ 새 코드를
 *   내는 대신 **이미 그 사실을 아는 자리**에 한 줄을 얹는다 (사본 0).
 * ★**성공한 뒤에만** 적는다 — 번역이 실패하면(#PF/MMIO) 블록이 바일하고 그 명령은
 *   «안 돈 것» 이라 그림자가 그것을 가리키면 안 된다.
 * ★WRITE 는 안 적는다 — 같은 명령의 PROBE 가 이미 적었다 (그 쌍이 한 명령이다). */
static void x87_note_dptr(jit_cpu_t *c, UINT8 seg, UINT64 off)
{
    g_x87_ptrs.fdp = (UINT32)off;
    g_x87_ptrs.fds = (UINT16)c->seg[seg].selector;
}
/* ★★JIT 의 mem-form 은 피연산자를 «복사» 하지 않고 «호스트 주소» 로 짚는다 (아래) —
 *   그래서 JIT 쪽 staging 진입점은 없다.
 * ★`g_x87_stage` 는 위임 엔진(`ih_x87`)의 트램폴린이 피연산자 자리로 쓴다
 *   (`x87_mem_read_o`/`_write_o`).
 * ★`x87_note_dptr` 는 위임 경로가 FDP/FDS 를 적는 자리다. */
/* §x87-suppress — JIT 이 낸 `fxsave` 의 목적지. */

/* ── ★★mem-form 피연산자의 «호스트 주소» (느린 팔) ──────────────────────────────
 *
 * 빠른 팔은 정수 경로와 **같은 게이트**를 인라인으로 지나 `lea` 한 줄로 끝난다
 * (`jit_emit_x87_ptr`).  여기는 그 게이트가 떨어진 자리다: TLB 를 채우고(=
 * `xlate_data`) 검사한 뒤 호스트 포인터를 준다.  못 주면 0 이고, 그러면 블록이
 * 바일해 그 명령을 `ih_x87` 위임이 받는다 — 위임은 페이지 걸침·MMIO·env 폼을
 * 이미 다 아는 경로다.  ∴ **staging 버퍼가 JIT 경로에서 사라진다**.
 *
 * ★못 주는 경우를 «전부» 여기서 끊는 것이 규율이다 (§store-native 의 그것):
 *   · 페이지 걸침 — 연속한 호스트 바이트가 없다
 *   · MMIO·레거시 창(A0000–FFFFF) — `mem_fast_hostptr` 이 판정한다 (규칙 한 벌)
 *   · 쓰기인데 워치포인트/VGA 기록기/브레이크포인트가 무장 — 게이트 워드가 말한다
 *   · 쓰기가 «코드 라인» 에 닿음 — 직접 쓰면 SMC 스탬프를 못 올린다
 * ★#PF/권한/dirty 는 `xlate_data(is_write)` 가 본다 (그 자리가 정본이다).
 * ★그림자(FDP/FDS)는 **번역이 성공한 뒤**에 적는다 — 정본 Bochs 도 그 순서다
 *   (`FLD_SINGLE_REAL`: `read_virtual_dword` → `FPU_update_last_instruction`). */
UINT64 g_x87_ptr_slow, g_x87_ptr_fail;   /* 겹이 불린 횟수 / 못 준 횟수 */

/* ── ★★§x87-ptr-why — 「왜 못 줬나」를 **갭 줄이 든다** ──────────────────────
 *
 * 이 거절은 블록을 바일시키고, 바일은 곧장 VM 이다(`run.c` §2: 「a JIT miss is a
 * coverage gap to surface」) — 즉 **저장 하나당 `[jit-gap]` 한 줄**이다.  그런데
 * 그 줄은 여태 «무엇이» 아니라 «누가» 만 말했다: `fst`/`fstp` 는 다섯 갈래 중 어느
 * 것으로도 여기 온다.
 * ★그리고 그 귀속을 **로그 순서에 걸 수 없다** — 호스트 로그는 128KB 링이라 이
 *   폭풍이면 몇 초에 감긴다(원인을 말하는 `[jit] §store-native OFF` 같은 «앞줄» 이
 *   먼저 사라진다).  ∴ 원인을 **매 줄에** 싣는다: 링이 감겨도 살아남은 아무 한 줄이
 *   답한다.  `intr_pm bail:` / `callf bail:` / `x87env:` 와 같은 관용구다.
 * ★신선도 계약도 그 셋과 같다: **부를 때마다 비우고**(성공/실패 무관) 갭 로거가
 *   곧바로 읽고 **다시 비운다**.  ∴ 살아 있는 값은 「방금 바일시킨 그 거절」뿐이다.
 *   (`ih_x87` 자신의 바일은 이 겹을 안 지나므로 0 으로 남고, 줄도 안 붙는다.) */
UINT8  g_x87_ptr_why;                    /* X87WHY_* — 마지막 거절의 이유       */
UINT32 g_x87_ptr_why_lin;                /* 그 피연산자의 «선형» 주소           */
UINT8  g_x87_ptr_why_w;                  /* 쓰기였나 (저장 전용 갈래의 판별)    */
/* ★★판정이 실제로 쓰는 값은 `gpa` 다 (`dc_range_is_code`·`mem_fast_hostptr`).  `lin`
 * 과는 페이징에서도, 페이징이 꺼져 있어도 **A20 마스크**에서도 갈린다 — 「어느 라인이
 * 코드로 남아 있나」를 말하려면 찍어야 하는 것이 이쪽이다.
 * ★그런데 갈래마다 «있냐» 가 다르다: `span`/`store-native-off` 는 번역 전이고
 *   `pgfault`/`xlate` 는 번역이 실패했다.  ∴ 「없음」을 **값으로 말하지 않는다** —
 *   별도 칸이 든다 (0 은 멀쩡한 gpa 다).
 *   → [[feedback_nothing_and_failure_must_not_share_a_value]] */
UINT32 g_x87_ptr_why_gpa;
UINT8  g_x87_ptr_why_gpa_ok;             /* 0 = 그 갈래엔 gpa 가 «없다» */
const char *const g_x87_why_name[X87WHY_N] = {
    "-", "span", "store-native-off", "pgfault", "xlate", "codeline", "hostptr", "selfmod", "seg"
};

/* ★env 폼(FNSTENV/FLDENV/FNSAVE/FRSTOR)의 «길이» 는 접두사(유효 오퍼랜드 크기)에 달린다: 14/28 · 94/108.
 * `jit_x87_mem_form` 은 두 바이트만 보므로 못 답하고(env 폼에 0), 방출 코드는 그 사실을
 * 즉치의 세째 바이트(`opsz` = 2·4)로 실어 온다 (ENTER 의 관용구).  ★같은 표를 두 번
 * 적지 않는다 — 길이 규칙은 `x87_env_store/load` 의 `envn + (full ? 80 : 0)` 그것이다. */
BOOLEAN jit_x87_env_form(UINT8 op, UINT8 modrm, UINT8 opsz, UINT32 *len, BOOLEAN *store)
{
    UINT8 rg = (UINT8)((modrm >> 3) & 7u);
    BOOLEAN full;
    if ((modrm >> 6) == 3u || (opsz != 2u && opsz != 4u)) return FALSE;
    if (op == 0xD9u && (rg == 4u || rg == 6u))      full = FALSE;    /* FLDENV · FNSTENV */
    else if (op == 0xDDu && (rg == 4u || rg == 6u)) full = TRUE;     /* FRSTOR · FNSAVE  */
    else return FALSE;
    *store = (rg == 6u);
    *len   = (opsz == 4u ? 28u : 14u) + (full ? 80u : 0u);
    return TRUE;
}

/* §x87-stage-wb — 걸친 «제어» 저장의 되쓰기 예약 (jit_x87_ptr 이 세우고, 겹이 끝에 흘린다). */
static UINT8  g_x87_wb_seg, g_x87_wb_a32; static UINT64 g_x87_wb_off;
/* §x87-dev-once (12-31) — 되쓸 곳이 «한 페이지 안의 장치 · 정렬된 dword 들» 이면 jit_x87_ptr 이 이미 검사하고 변환한 주소다: 되쓰기는
 *   그 gpa 로 곧장 dword 주기만 낸다 (세그먼트 검사 · 변환 · 영역 판정을 두 번 하지 않는다).  장치 프레임엔 블록이 없어 자기 블록 판정도
 *   필요 없다.  Test Drive 6 의 MMX 저장: 640×480 한 장 = 76 800 번. */
static UINT8  g_x87_wb_dev; static UINT32 g_x87_wb_gpa;
UINT32 g_x87_wb_len;                     /* ★번역 코드가 읽는다 (JSYM X87_WB_LEN) — 0 이면 흘리기 겹을 안 부른다 */
UINT64 g_x87_ptr_stage;                  /* staging 으로 받은 횟수 (통계) */
JIT_ABI BOOLEAN jit_x87_stage_commit(jit_cpu_t *c)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    if (!g_x87_wb_len) return TRUE;
    if (g_x87_wb_dev && !(g_x87_wb_len & 3u)) {           /* §x87-dev-once (겹이 길이를 줄였으면 아래 길) */
        const UINT32 n = g_x87_wb_len;
        g_x87_wb_len = 0; g_x87_wb_dev = 0;
        for (UINT32 i = 0; i < n; i += 4u) {
            UINT32 v; __builtin_memcpy(&v, g_x87_stage + i, 4u);
            jit_dev_enter(); mmio_try_access(g_x87_wb_gpa + i, TRUE, 4u, &v); jit_dev_leave();
        }
        return TRUE;
    }
    {   BOOLEAN ok = x87_mem_write_o(c, g_x87_wb_seg, (BOOLEAN)g_x87_wb_a32, g_x87_wb_off, g_x87_wb_len, g_x87_stage);
        g_x87_wb_len = 0;
        return ok; }
}
/* ★JIT 바이트가 부르는 입구 — RSI = 편 그릇 (`jea_pack`, 블록에 표가 없다). */
JIT_ABI UINT8 *jit_x87_ptr_p(jit_cpu_t *c, UINT64 pj, UINT32 len, UINT32 is_write)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */ jea_t J; jea_unpack(pj, &J); return jit_x87_ptr(c, &J, len, is_write); }
UINT8 *jit_x87_ptr(jit_cpu_t *c, const jea_t *J, UINT32 len, UINT32 is_write)
{
    UINT8 why = X87WHY_NONE;
    BOOLEAN have_gpa = FALSE;            /* §x87-ptr-why — gpa 가 확정된 뒤부터 참 */
    BOOLEAN ctrl = (is_write & 2u) != 0u; /* env 폼: 그림자를 안 적는다 */
    g_x87_ptr_slow++;
    g_x87_ptr_why = X87WHY_NONE;         /* §x87-ptr-why — 신선도: 부를 때마다 비운다 */
    UINT64 amask = J->a32 ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64 off   = lmem_off_j(c, J) & amask;
    UINT32 lin   = (UINT32)(c->seg[J->seg].base + off);
    UINT32 gpa;
    UINT8 *p;
    pg_res_t pr;
    g_x87_wb_len = 0; g_x87_wb_dev = 0;  /* §x87-stage-wb — 지난 되쓰기 예약은 없다 */
    if (!len) { why = X87WHY_SPAN; goto nope; }
    /* ★★§seg-gate (2026-09-18 감사) — 이 경로엔 세그먼트 검사가 «없었다» (페이징만).  정본 `lmem_get_core` 와 같은
     *   함수: usable · 쓰기 권한 · 한계(expand-down 포함).  벡터가 나오면 `pm_fault` 로 무장하고 물러난다 — 블록이
     *   바일하고 `jit_deliver_pending` 이 전달한다 (lmem 과 같은 규약).  ★오라클 폼은 아직 없다 (tcpusegp 에 FLD 폼). */
    {   UINT8 sv = seg_access_vec(c, J->seg, (UINT32)off, len, (BOOLEAN)((is_write & 1u) != 0u));
        if (sv) { pm_fault(sv, 0); why = X87WHY_SEG; goto nope; } }
    /* ★§clflush — CLFLUSH (0F AE /7) 은 «1 B 읽기와 같은 세그먼트·페이징 검사» 만 한다 (Bochs proc_ctrl.cc · SDM — 실행 전용
     *   세그먼트도 받는다: 위 읽기 검사는 원래 읽기 권한을 안 본다).  데이터는 안 옮긴다 — 장치 페이지를 읽으면 부작용이 난다.
     *   캐시 줄 비우기는 게스트가 볼 효과가 없다 (단일 vCPU · 장치는 동기).  돌려주는 포인터는 쓰이지 않는다. */
    if (len == X87_LEN_CLFLUSH) {
        pr = xlate_data(c, lin, 1u, FALSE, &gpa);
        if (pr == PG_FAULT) { why = X87WHY_PGFLT; goto nope; }
        if (pr == PG_FALLBACK && !xlate(c, lin, 1u, &gpa)) { why = X87WHY_XLATE; goto nope; }
        return g_x87_stage;
    }
    /* ★§xmm-r2 — 16 B 정렬 폼 (비트 2 · MOVAPS·MOVDQA·FXSAVE …) 의 #GP(0) 는 «게스트 선형 주소» 로 여기서 본다.  번역 코드의
     *   `test al, 15` 는 돌려준 호스트 포인터를 보는데, 아래 staging 갈래 (걸침 · 코드 페이지 쓰기 · 호스트 포인터 없음) 는
     *   16 정렬된 `g_x87_stage` 를 돌려줘 어긋남이 숨는다 — 실측: 코드와 같은 페이지의 MOVAPS 비정렬 쓰기가 폴트 없이 썼다 (simdsem ⑤). */
    if ((is_write & 4u) && (lin & 15u)) { pm_fault(13u, 0); why = X87WHY_SEG; goto nope; }
    if (((lin & 0xFFFu) + len) > 0x1000u) {                                /* 걸침 */
        /* ★R3 ⓚ — 걸침은 호스트 주소 대신 **staging** 으로 받는다: 읽기는 지금 페이지마다 옮겨 두고,
         *   쓰기는 되쓰기를 예약해 명령의 꼬리(`jit_x87_stage_commit` — x87m/simd 는 꼬리 호출,
         *   SSE 는 `jit_simd_xmm_leave` 안, 제어 폼은 겹 끝)가 흘린다 (위임 엔진의 x87_mem_read/write 와
         *   같은 기구).  실측: PM16 드라이버의 FNSAVE 버퍼 · c32x 의 MMX 시드가 페이지를 걸쳐 VM 으로 샜다. */
        if (len > (UINT32)sizeof g_x87_stage) { why = X87WHY_SPAN; goto nope; }
        if (is_write & 1u) {
            if (!x87_mem_probe_o(c, J->seg, (BOOLEAN)J->a32, off, len, TRUE)) { why = X87WHY_XLATE; goto nope; }
            g_x87_wb_seg = J->seg; g_x87_wb_a32 = (UINT8)J->a32; g_x87_wb_off = off; g_x87_wb_len = len;
        } else {
            if (!x87_mem_read_o(c, J->seg, (BOOLEAN)J->a32, off, len, g_x87_stage)) { why = X87WHY_XLATE; goto nope; }
        }
        if (!ctrl) x87_note_dptr(c, J->seg, off);
        g_x87_ptr_stage++;
        return g_x87_stage;
    }
    is_write &= 1u;                      /* 비트 1 은 위 «제어» 표식 — 여기서 뗀다 */
    if (is_write && g_jit_store_native_off) { why = X87WHY_STORENAT; goto nope; }     /* 깔때기가 필요하다 */
    pr = xlate_data(c, lin, len, (BOOLEAN)(is_write != 0u), &gpa);
    if (pr == PG_FAULT) { why = X87WHY_PGFLT; goto nope; }                            /* g_pgflt set */
    if (pr == PG_FALLBACK && !xlate(c, lin, len, &gpa)) { why = X87WHY_XLATE; goto nope; }
    have_gpa = TRUE;                     /* 여기부터의 거절은 «주소로» 짚을 수 있다 */
    /* ★★§direct-write-note — 쓰기는 알리고 그대로 쓴다 (포인터를 준다).  알림(`dc_note_write` — §smc-guard 장부 ·
     *   §pte-watch)은 깔때기가 그 자리에서 하던 일을 대신한다.  보호된 코드 페이지는 아래 staging 으로 «쓴 뒤» 알린다. */
    /* ★보호된 코드 페이지 · 지금 블록의 바이트 — 둘 다 «쓴 뒤» 에 알려야 한다 (`sg_enforce_block` 은 지금 메모리를 블록
     *   원본과 댄다 — 쓰기 전에 대면 «같다» 로 살린다; 자기 블록 표식을 쓰기 전에 세우면 드라이버가 «저장은 끝났다» 로 읽고
     *   이 명령을 건너뛴다).  걸침과 같은 staging 으로 받아 꼬리의 되쓰기(`jit_x87_stage_commit`)가 `mem_write8`(→ 알림)로
     *   흘리고 자기 블록이면 표식을 세운다 — 되쓰기 자리가 그 명령 끝에서 k 로 나간다 (레시피 12 · 레시피 2 · 겹의 BAIL). */
    if (is_write && (jit_sg_write_after(gpa) || jit_write_hits_cur_block(gpa, len))) {
        if (len > (UINT32)sizeof g_x87_stage) { why = X87WHY_SPAN; goto nope; }
        g_x87_wb_seg = J->seg; g_x87_wb_a32 = (UINT8)J->a32; g_x87_wb_off = off; g_x87_wb_len = len;
        if (!ctrl) x87_note_dptr(c, J->seg, off);
        g_x87_ptr_stage++;
        return g_x87_stage;
    }
    p = mem_fast_hostptr(gpa, (BOOLEAN)(is_write != 0u));
    if (!p) {
        /* ★§vram-direct-ptr — 직행 영역(페이서 판 LFB)이면 버스 값을 청구하고 그 자리 포인터를 준다.
         *   staging 으로 받으면 쓰기 하나가 변환 둘 · region_for 넷 · 되쓰기 겹이다 — DirectDraw HEL 의
         *   MMX 런 블리터(`movq [edi],mm0`)가 표면당 수십만 번 돈다 (18marine LT: 호스트 ~15 ms/프레임).
         *   쓰기 알림이 없는 것은 x87_mem_write_o 의 직행 갈래와 같다 (VRAM 은 코드가 아니다). */
        {   UINT8 *hp = mmio_direct_span(gpa, len, (BOOLEAN)(is_write != 0u));
            if (hp) { if (!ctrl) x87_note_dptr(c, J->seg, off); return hp; } }
        /* ★호스트 포인터가 없는 페이지 (MMIO · PAM 쓰기 버림 = ROM 섀도 · 레거시 창) — 걸침과 같은 staging 으로 받는다:
         *   읽기는 지금 C 깔때기로 옮기고(`x87_mem_read_o` — 장치·ROM 을 안다), 쓰기는 되쓰기를 예약해 꼬리가
         *   `x87_mem_write_o` 로 흘린다 (PAM 이 쓰기를 버리면 실기처럼 버려지고 다음 명령으로 간다).  전에는 여기서
         *   물러나 VM 으로 샜다 — NeoPaint(JemmEx I=TEST) 가 F000 섀도에 FIST 를 쓴 자리 (2026-10-02). */
        if (len > (UINT32)sizeof g_x87_stage) { why = X87WHY_HOSTPTR; goto nope; }
        if (is_write) {
            g_x87_wb_seg = J->seg; g_x87_wb_a32 = (UINT8)J->a32; g_x87_wb_off = off; g_x87_wb_len = len;
            if ((len == 4u || len == 8u || len == 16u) && !(gpa & 3u) && mmio_is_mmio(gpa, TRUE) && mmio_is_mmio(gpa + len - 1u, TRUE)) {
                g_x87_wb_dev = 1u; g_x87_wb_gpa = gpa; }      /* §x87-dev-once */
        } else if (!x87_mem_read_o(c, J->seg, (BOOLEAN)J->a32, off, len, g_x87_stage)) { why = X87WHY_HOSTPTR; goto nope; }
        if (!ctrl) x87_note_dptr(c, J->seg, off);
        g_x87_ptr_stage++;
        return g_x87_stage;
    }
    if (is_write && !jit_note_direct_write(gpa, len)) { why = X87WHY_SELFMOD; goto nope; }
    /* ★비트 1 = «제어 명령» (env 폼) — 포인터 그림자를 안 건드린다
     *   (`x87_is_control` 의 그 집합; FNSTENV 가 «지금의» FDP 를 내려야 한다). */
    if (!ctrl) x87_note_dptr(c, J->seg, off);
    return p;
nope:
    g_x87_ptr_fail++;
    /* ★«제어» 폼의 물러남은 드물고 값지다 — 이유마다 한 번 찍는다 (env·FXSAVE 가 VM 으로 새는 자리). */
    {   static UINT8 seen_[2][X87WHY_N];                  /* 이유마다 한 번 (제어/일반 따로) */
        if (why < X87WHY_N && !seen_[ctrl ? 1 : 0][why]) { seen_[ctrl ? 1 : 0][why] = 1;
            serial_printf("[x87-ptr] %a 폼 물러남 why=%a lin=%x len=%u w=%u\n", ctrl ? "제어" : "접근",
                          g_x87_why_name[why], (UINT64)lin, (UINT64)len, (UINT64)(is_write & 1u)); } }
    g_x87_ptr_why = why; g_x87_ptr_why_lin = lin; g_x87_ptr_why_w = (UINT8)(is_write != 0u);
    g_x87_ptr_why_gpa_ok = (UINT8)have_gpa; g_x87_ptr_why_gpa = have_gpa ? gpa : 0u;
    return (UINT8 *)0;
}

/* Native mem-form classifier: TRUE + (len,store) for the arithmetic/load/store
 * memory forms the JIT emits natively; FALSE for env/state forms (FLDENV/FNSTENV/
 * FNSAVE/FRSTOR/FNSTSW), which x87_mem_len returns 0 for and which stay on the
 * ih_x87 delegation path (they read/write the FIP shadow and env layout).
 *
 * ★★**FLDCW 는 «명시적으로» 거절한다** (§cwsw-writers).  길이 표는 그것에
 * 2 를 주지만, 네이티브 FLDCW 는 **게스트의 진짜 CW 를 호스트 FPU
 * 에 올린다** — 그 값이 예외를 언마스크하면 블록 안 뒤따르는 FP op 이 **호스트를
 * 트랩**한다 (커널이 #MF 를 SIGFPE 로 바꿔 VMM 이 죽는다).  §host-must-not-trap 이
 * 「이미지의 마스크를 강제로 켠다」로 막는 바로 그 사고인데, 블록 «안» 에서 CW 를
 * 바꾸는 길은 그 방어를 우회한다.  정수 명령도 상주 구간 안에서 돌므로 그 창은
 * 블록 전체다.
 * ∴ CW 를 쓰는 유일한 네이티브 후보를 여기서 끊는다.  그러면 **「네이티브 op 은 CW 를
 *   못 쓴다」가 불변식**이 되고, `jit_x87_export` 가 `wrote=0` 을 넘기는 것이
 *   추론이 아니라 사실이 된다 — 그리고 그것이 언마스크 게이트 없이 도는 전제다
 *   (§x87-mf-arm · §x87-unmasked-arm).
 * ★값은 제어 명령 하나의 위임뿐이다 (FLDCW 는 루프 안에서 도는 물건이 아니다). */
BOOLEAN jit_x87_mem_form(UINT8 op, UINT8 modrm, UINT32 *len, BOOLEAN *store)
{
    if (op < 0xD8u || op > 0xDFu || (modrm >> 6) == 3u) return FALSE;
    if (x87_writes_cwsw(op, modrm)) return FALSE;       /* §cwsw-writers — FLDCW 등 */
    *len = x87_mem_len(op, (UINT8)((modrm >> 3) & 7u), store);
    return *len != 0;
}

/* ── ★R3 `simd` — MMX/SSE mem-form 의 «길이·방향·정렬» 표 (해결자용) ────────────
 *
 * x87 의 `x87_mem_len` 옆 한 벌이다: 방출 코드가 든 즉치(pfx·op2·ModRM·imm8)에 이 표를 대고
 * 해결자(레시피 9)가 접근 길이를 읽는다.  Zydis 의 피연산자 폭을 «옵코드» 로 옮긴 것이고,
 * 집합은 `mn_is_mmx`/`mn_is_sse` 가 위임 엔진에 보내던 그것과 **같다** — 여기 없는 옵코드는
 * 번역기가 못 내고 블록 끝 → VM 으로 간다.
 * ★`align` = 16 B 접근이 정렬을 요구한다 (MOVUPS/MOVUPD 만 예외 — SDM).  #GP 는 해결자가 낸다.
 * ★MMX 시프트 imm(71–73)은 reg 폼뿐 — mem 폼은 이 표에 없다 (x87_simd 도 거절했다).
 * pfx: 0 · 0x66 · 0xF3 · 0xF2. */
BOOLEAN jit_simd_mem_form(UINT8 pfx, UINT8 op2, UINT8 modrm, UINT32 *len,
                          BOOLEAN *store, BOOLEAN *align)
{
    UINT32 l = 0; BOOLEAN st = FALSE, al = FALSE;
    if ((modrm >> 6) == 3u) return FALSE;                       /* reg 폼 — 접근 없음 */
    /* ★FXSAVE(/0)·FXRSTOR(/1) m512 — `x87ctl_fxsr` 꼴의 것 (simd 꼴이 아니다: `jit_simd_op_form`
     *   이 AE 를 거른다).  16 B 정렬 #GP.  나머지 /n (LDMXCSR·STMXCSR·CLFLUSH…) 는 표 밖. */
    if (pfx == 0u && op2 == 0xAEu) {
        UINT8 rg = (UINT8)((modrm >> 3) & 7u);
        if (rg == 7u) { *len = X87_LEN_CLFLUSH; *store = FALSE; *align = FALSE; return TRUE; }   /* §clflush — 1 B 읽기의 검사만 */
        if (rg > 3u) return FALSE;
        if (rg >= 2u) { *len = 4; *store = (rg == 3u); *align = FALSE; return TRUE; }   /* §c2-mxcsr LDMXCSR · STMXCSR m32 */
        *len = 512; *store = (rg == 0u); *align = TRUE;
        return TRUE;
    }
    if (pfx == 0u) {
        switch (op2) {
        case 0x10: l = 16; break;                               /* MOVUPS load  — 비정렬 허용 */
        case 0x11: l = 16; st = TRUE; break;                    /* MOVUPS store */
        case 0x12: case 0x16: l = 8; break;                     /* MOVLPS/MOVHPS load  */
        case 0x13: case 0x17: l = 8; st = TRUE; break;          /* MOVLPS/MOVHPS store */
        case 0x14: case 0x15: l = 16; al = TRUE; break;         /* UNPCKL/HPS */
        case 0x28: l = 16; al = TRUE; break;                    /* MOVAPS load  */
        case 0x29: l = 16; st = TRUE; al = TRUE; break;         /* MOVAPS store */
        /* ── §c2-fill (DESIGN-P4-CLASS C2) ── */
        case 0x2A: l = 8; break;                                /* CVTPI2PS xmm, mm/m64 */
        case 0x2B: l = 16; st = TRUE; al = TRUE; break;         /* MOVNTPS m128, xmm (mem 폼뿐) */
        case 0x2C: case 0x2D: l = 8; break;                     /* CVT(T)PS2PI mm, xmm/m64 */
        case 0x2E: case 0x2F: l = 4; break;                     /* (U)COMISS xmm, m32 — EFLAGS → §c2-flags (jit_simd_op_form 이 거른다) */
        case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        case 0x58: case 0x59: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            l = 16; al = TRUE; break;                           /* packed single 산술/논리 */
        case 0x5A: l = 8; break;                                /* CVTPS2PD xmm, xmm/m64 */
        case 0xC2: case 0xC6: l = 16; al = TRUE; break;         /* CMPPS/SHUFPS imm8 */
        /* ── MMX (mm/m64) ── */
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66:
        case 0x67: case 0x68: case 0x69: case 0x6A: case 0x6B:
        case 0x6F:                                              /* MOVQ mm, mm/m64 */
        case 0x74: case 0x75: case 0x76:
        case 0xD1: case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD8: case 0xD9:
        case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
        case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE: case 0xEF:
        case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6:
        case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: case 0xFE:
            l = 8; break;
        case 0x7F: l = 8; st = TRUE; break;                     /* MOVQ m64, mm */
        case 0x70: l = 8; break;                                /* PSHUFW mm, mm/m64, imm8 */
        case 0xE7: l = 8; st = TRUE; break;                     /* MOVNTQ m64, mm (mem 폼뿐) */
        default: return FALSE;
        }
    } else if (pfx == 0x66u) {
        switch (op2) {
        case 0x10: l = 16; break;                               /* MOVUPD */
        case 0x11: l = 16; st = TRUE; break;
        case 0x12: case 0x16: l = 8; break;                     /* MOVLPD/MOVHPD */
        case 0x13: case 0x17: l = 8; st = TRUE; break;
        case 0x14: case 0x15: l = 16; al = TRUE; break;
        case 0x28: l = 16; al = TRUE; break;                    /* MOVAPD */
        case 0x29: l = 16; st = TRUE; al = TRUE; break;
        /* ── §c2-fill ── */
        case 0x2A: l = 8; break;                                /* CVTPI2PD xmm, mm/m64 */
        case 0x2B: l = 16; st = TRUE; al = TRUE; break;         /* MOVNTPD m128, xmm (mem 폼뿐) */
        case 0x2C: case 0x2D: l = 16; al = TRUE; break;         /* CVT(T)PD2PI mm, xmm/m128 */
        case 0x2E: case 0x2F: l = 8; break;                     /* (U)COMISD xmm, m64 — §c2-flags */
        case 0x6E: l = 4; break;                                /* MOVD xmm, m32 (reg 폼 = GPR → §c2-gpr) */
        case 0x7E: l = 4; st = TRUE; break;                     /* MOVD m32, xmm */
        case 0x6F: l = 16; al = TRUE; break;                    /* MOVDQA xmm, m128 */
        case 0x7F: l = 16; st = TRUE; al = TRUE; break;         /* MOVDQA m128, xmm */
        case 0xC4: l = 2; break;                                /* PINSRW xmm, m16, imm8 */
        case 0xE7: l = 16; st = TRUE; al = TRUE; break;         /* MOVNTDQ m128, xmm (mem 폼뿐) */
        case 0x51: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59:
        case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            l = 16; al = TRUE; break;                           /* packed double / CVTPD2PS / CVTPS2DQ */
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66:
        case 0x67: case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D:
        case 0x70:                                              /* PSHUFD imm8 */
        case 0x74: case 0x75: case 0x76:
        case 0xC2: case 0xC6:                                   /* CMPPD/SHUFPD imm8 */
        case 0xD1: case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD8: case 0xD9:
        case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0xE6:
        case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE: case 0xEF:
        case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6:
        case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: case 0xFE:
            l = 16; al = TRUE; break;
        case 0xD6: l = 8; st = TRUE; break;                     /* MOVQ m64, xmm */
        default: return FALSE;
        }
    } else if (pfx == 0xF3u) {
        switch (op2) {
        case 0x10: l = 4; break;                                /* MOVSS load */
        case 0x11: l = 4; st = TRUE; break;
        case 0x51: case 0x52: case 0x53: case 0x58: case 0x59: case 0x5A:
        case 0x5C: case 0x5D: case 0x5E: case 0x5F: case 0xC2:
            l = 4; break;                                       /* scalar single (CVTSS2SD 도 m32) */
        case 0x5B: case 0x70: l = 16; al = TRUE; break;         /* CVTTPS2DQ · PSHUFHW */
        case 0x7E: case 0xE6: l = 8; break;                     /* MOVQ xmm, m64 · CVTDQ2PD */
        /* ── §c2-fill ── */
        case 0x6F: l = 16; break;                               /* MOVDQU xmm, m128 — 비정렬 */
        case 0x7F: l = 16; st = TRUE; break;                    /* MOVDQU m128, xmm */
        case 0x2A: l = 4; break;                                /* CVTSI2SS xmm, m32 (reg 폼 = GPR → §c2-gpr) */
        case 0x2C: case 0x2D: l = 4; break;                     /* CVT(T)SS2SI r32, m32 — GPR → §c2-gpr */
        default: return FALSE;
        }
    } else if (pfx == 0xF2u) {
        switch (op2) {
        case 0x10: l = 8; break;                                /* MOVSD load */
        case 0x11: l = 8; st = TRUE; break;
        case 0x51: case 0x58: case 0x59: case 0x5A: case 0x5C: case 0x5D: case 0x5E:
        case 0x5F: case 0xC2:
            l = 8; break;                                       /* scalar double (CVTSD2SS 도 m64) */
        case 0x70: case 0xE6: l = 16; al = TRUE; break;         /* PSHUFLW · CVTPD2DQ */
        case 0x2A: l = 4; break;                                /* CVTSI2SD xmm, m32 (§c2-fill · reg 폼 = GPR → §c2-gpr) */
        case 0x2C: case 0x2D: l = 8; break;                     /* CVT(T)SD2SI r32, m64 — GPR → §c2-gpr */
        default: return FALSE;
        }
    } else return FALSE;
    *len = l; *store = st; *align = al;
    return TRUE;
}

/* ── ★R3 ⓙ — XMM «상주» 는 방출 코드가 스스로 든다 (x87 상주는 XSAVE 성분 0 뿐이라 XMM 을 안 싣는다) ──
 *
 * SSE 꼴: 게이트 → (주소) → `jit_simd_xmm_enter` → 게스트 바이트 → `jit_simd_xmm_leave`.
 * 사이에 C 호출이 «없다» — gcc 가 낸 C 는 XMM 을 스크래치로 쓰므로 그 사이에 C 가 끼면
 * 게스트 XMM 이 깨진다 (실측: movups 여덟 뒤의 pcmpeqb 가 «지난 케이스» 의 값을 냈다).
 * XSAVE 성분 1(SSE = XMM0-15 + MXCSR)만 오간다 — x87 성분 0 의 상주와 독립이다. */
static UINT8 g_simd_hostxs[512 + 64] __attribute__((aligned(64)));
static UINT8 g_simd_gxs[512 + 64]    __attribute__((aligned(64)));
static void simd_xsave_sse(UINT8 *area)
{ __asm__ volatile("xsave %0" : "=m"(*(UINT8(*)[512 + 64])area) : "a"(2u), "d"(0u) : "memory"); }
static void simd_xrstor_sse(const UINT8 *area)
{ __asm__ volatile("xrstor %0" : : "m"(*(const UINT8(*)[512 + 64])area), "a"(2u), "d"(0u) : "memory"); }
/* ══ ★§xmm-res — 게스트 XMM 상주 (DESIGN-P4-CLASS C2 뒤 R1 · 사용자 11-28 설계) ═══════════════════════════════════════
 *
 * 게스트 XMM0-15 · MXCSR 을 SSE 명령마다 이미지 ↔ 레지스터로 옮기지 않고 «얹어 둔다».  첫 SSE 명령의 진입이 싣고
 * (`c->xmm_res` = 1), 그 뒤 SSE 명령은 진입·퇴장이 아무것도 안 한다.  내리는 자리 (= 이미지가 다시 정본):
 *   · 번역 코드가 C 로 들어가는 자리마다 가드 — asm (`je_xmm_guard`: call-stub 몸 · 장치 썽크) · C 입구 (`JIT_XMM_GUARD`: leaf_* ·
 *     드라이버 · stub2 · x87 포인터 해결 · stage commit · straddle · raise_fault · FP 가드 팔) · ★게이트·진입·퇴장은 XMM 을 안 쓰는
 *     코드라 (general-regs-only) 가드가 없다.
 *   · 블록이 C 로 돌아온 자리 (`jit_call_block` 뒤) · VM 안 #PF 처리기 입구 (ring0.c).
 * ★호스트 XMM 은 지킬 것이 없다 (§xmm-r0 — 블록 호출 계약) · 호스트 MXCSR 만 내릴 때 되돌린다.
 * 노브: `SIMD_METER=1` = 10 s 마다 싣기/내리기 수 · 내린 자리 · 사이클 · `XMM_CHECK=1` = 상주 중 퇴장 때 레지스터를 떠 두고 다음 진입에서 대어
 *   «가드 없이 XMM 을 깬 C» 를 잡는다 (다르면 멈춤). */
#define JIT_GRO __attribute__((target("general-regs-only")))
static UINT32 g_host_mxcsr = 0x1F80u;
static UINT8 *g_xmm_img;                                  /* 상주 중인 게스트의 이미지 (fpu_area — 내릴 때 C 를 안 부르려고) */
volatile UINT32 g_simd_mtr_on;
UINT8 g_xmm_check, g_xmm_nores;   /* jit_internal.h — 번역 시점에도 읽는다 (§sse-fast) */
static UINT8 g_xmm_chk_a[512] __attribute__((aligned(16))), g_xmm_chk_b[512] __attribute__((aligned(16)));
static struct {
    UINT64 n_sse, n_load, n_spill, cyc_load, cyc_spill, cyc_gate, n_gate, n_chk_bad, n_init;
    UINT64 site[16], site_n[16];                          /* 내린 자리 (반환 주소) — 앞 16 개 */
    UINT64 t_last;
} g_mtr;
static void mtr_report(void)
{
    UINT64 now = tsc_rdtsc();
    if (!g_mtr.t_last) { g_mtr.t_last = now; return; }
    if (now - g_mtr.t_last < tsc_per_us * 10000000ull) return;                /* 10 s 마다 */
    {   const UINT64 dt = now - g_mtr.t_last, us = dt / (tsc_per_us ? tsc_per_us : 1);
        const UINT64 cyc = g_mtr.cyc_load + g_mtr.cyc_spill + g_mtr.cyc_gate;
        serial_printf("[simd-meter] %d s: SSE %d 회 · 싣기 %d (%d 사이클/회) · 내리기 %d (%d 사이클/회) · 게이트 %d 사이클/회 · 몫 %d.%d %% (벽시계)\n",
            (INT64)(us / 1000000u), (INT64)g_mtr.n_sse, (INT64)g_mtr.n_load, (INT64)(g_mtr.n_load ? g_mtr.cyc_load / g_mtr.n_load : 0),
            (INT64)g_mtr.n_spill, (INT64)(g_mtr.n_spill ? g_mtr.cyc_spill / g_mtr.n_spill : 0), (INT64)(g_mtr.n_gate ? g_mtr.cyc_gate / g_mtr.n_gate : 0),
            (INT64)(cyc * 100u / (dt ? dt : 1)), (INT64)((cyc * 1000u / (dt ? dt : 1)) % 10u));
        serial_printf("[simd-meter]   내린 자리:");
        for (unsigned i = 0; i < 16u && g_mtr.site_n[i]; i++) {
            char nb[64]; serial_printf(" %a=%d", jit_xmm_site_name(g_mtr.site[i], nb, sizeof nb), (INT64)g_mtr.site_n[i]);
        }
        serial_printf("\n");
        serial_printf("[simd-meter]   내리기 중 XMM 초기 상태 (XSAVE 가 안 씀) %d\n", (INT64)g_mtr.n_init);
        if (g_xmm_check) serial_printf("[simd-meter]   XMM_CHECK: 상주 중 깨짐 %d\n", (INT64)g_mtr.n_chk_bad);
        __builtin_memset(&g_mtr, 0, sizeof g_mtr);
        g_mtr.t_last = now;
    }
}
void jit_simd_init(void)
{
    const char *v = getenv("SIMD_METER"), *k = getenv("XMM_CHECK");
    __asm__ volatile("stmxcsr %0" : "=m"(g_host_mxcsr));
    if (v && *v == '1') { g_simd_mtr_on = 1u; serial_printf("[simd-meter] 켬 (SIMD_METER=1) — 10 s 마다 보고\n"); }
    {   const char *r = getenv("XMM_RES"); if (r && *r == '0') { g_xmm_nores = 1u; serial_printf("[xmm-res] XMM_RES=0 — 상주 끔 (퇴장마다 내린다 · A/B)\n"); } }
    if (k && *k == '1') { g_xmm_check = 1u; serial_printf("[xmm-res] XMM_CHECK=1 — 상주 중 레지스터를 진입마다 대조한다\n"); }
}
static inline void xmm_fxsave(UINT8 *a) { __asm__ volatile("fxsave64 %0" : "=m"(*(UINT8(*)[512])a)); }
static void mtr_site(UINT64 site)
{
    unsigned i;
    for (i = 0; i < 16u && g_mtr.site_n[i]; i++) if (g_mtr.site[i] == site) { g_mtr.site_n[i]++; return; }
    if (i < 16u) { g_mtr.site[i] = site; g_mtr.site_n[i] = 1; }
}
/* 내리기 — 레지스터 → 이미지 · 호스트 MXCSR.  ★XMM 을 쓰기 «전» 에 xsave 가 먼저다 (이 함수는 GPR 만 · 복사는 그 뒤). */
JIT_ABI JIT_GRO void jit_xmm_spill_c(jit_cpu_t *c, UINT64 site)
{
    UINT64 t0 = 0;
    if (!c || !c->xmm_res) return;
    if (__builtin_expect(g_simd_mtr_on, 0)) t0 = tsc_rdtsc();
    g_simd_gxs[512] = 0xFFu;                             /* XSTATE_BV 를 «모름» 으로 — XSAVE 가 반드시 고쳐 쓴다 */
    simd_xsave_sse(g_simd_gxs);
    /* ★§xmm-init — 일반 XSAVE 도 init 최적화를 한다 (이 하드웨어 · 위 x87 성분 머리말과 같은 사실): SSE 성분이 초기 상태
     *   (XMM 전부 0) 면 XMM 바이트를 «안 쓰고» XSTATE_BV bit1 만 지운다 → 그 바이트는 묵은 값이다.  bit1 이 0 이면 XMM = 0.
     *   (MXCSR 은 bit1 과 무관하게 쓴다 — RFBM[1] 이면 늘 — SDM 13.7.) */
    if (!(g_simd_gxs[512] & 2u)) {
        UINT64 *z_ = (UINT64 *)(void *)(g_simd_gxs + 160);
        for (unsigned i = 0; i < 32u; i++) z_[i] = 0;
        if (__builtin_expect(g_simd_mtr_on, 0)) g_mtr.n_init++;
    }
    if (__builtin_expect(g_xmm_check, 0)) {                 /* XMM_CHECK — XSAVE 가 XMM 영역을 정말 썼나 (FXSAVE 와 대조) */
        xmm_fxsave(g_xmm_chk_b);
        if (__builtin_memcmp(g_xmm_chk_b + 160, g_simd_gxs + 160, 256) != 0 || *(UINT32 *)(void *)(g_xmm_chk_b + 24) != *(UINT32 *)(void *)(g_simd_gxs + 24))
            serial_printf("[xmm-res] ★XMM_CHECK: 내리기 XSAVE ≠ FXSAVE (XSTATE_BV=%x) site=%lx\n", (UINT64)g_simd_gxs[512], site);
    }
    __asm__ volatile("ldmxcsr %0" : : "m"(g_host_mxcsr));
    c->xmm_res = 0u;
    {   UINT32 *d = (UINT32 *)(void *)(g_xmm_img + 24); const UINT32 *s_ = (const UINT32 *)(const void *)(g_simd_gxs + 24);
        d[0] = s_[0];                                                         /* MXCSR (MASK 는 그대로) */
        {   UINT64 *d8 = (UINT64 *)(void *)(g_xmm_img + 160); const UINT64 *s8 = (const UINT64 *)(const void *)(g_simd_gxs + 160);
            for (unsigned i = 0; i < 32u; i++) d8[i] = s8[i]; } }              /* XMM0-15 */
    if (__builtin_expect(g_simd_mtr_on, 0)) { g_mtr.n_spill++; g_mtr.cyc_spill += tsc_rdtsc() - t0; mtr_site(site); }
}
/* C 입구 가드의 몸 — 지금 JIT 이 돌고 있으면 그 c 를 내린다 (ring0 #PF 처리기 등 c 를 모르는 자리). */
JIT_ABI JIT_GRO void jit_xmm_guard_active(UINT64 site)
{
    jit_cpu_t *c = g_jit_active_c;
    if (c && c->xmm_res) {
        jit_xmm_spill_c(c, site);
    }
}
JIT_ABI JIT_GRO void jit_simd_xmm_enter(jit_cpu_t *c)
{
    if (__builtin_expect(!g_xmm_guard_on, 0)) jit_strict_die_ext("§guard-sse", "SSE 없는 부품에서 XMM 을 실으려 한다 — asm 가드가 안 구워졌다");
    UINT64 t0 = 0;
    if (__builtin_expect(g_simd_mtr_on, 0)) g_mtr.n_sse++;
    if (c->xmm_res) {                                     /* 얹혀 있다 — 할 일 없음 */
        if (__builtin_expect(g_xmm_check, 0)) {
            xmm_fxsave(g_xmm_chk_b);
            /* ★정수 비교 — memcmp 는 libc 로 가서 XMM 을 쓴다 (상주한 게스트 값을 이 검사가 깬다) */
            const UINT64 *pa_ = (const UINT64 *)(const void *)(g_xmm_chk_a + 160), *pb_ = (const UINT64 *)(const void *)(g_xmm_chk_b + 160);
            UINT64 df_ = *(UINT32 *)(void *)(g_xmm_chk_a + 24) ^ *(UINT32 *)(void *)(g_xmm_chk_b + 24);
            for (unsigned i_ = 0; i_ < 32u; i_++) df_ |= pa_[i_] ^ pb_[i_];
            if (df_) {
                g_mtr.n_chk_bad++;
                serial_printf("[xmm-res] ★★XMM_CHECK: 상주 중 게스트 XMM 이 바뀌었다 (가드 없는 C?) rip=%x mxcsr %x→%x\n", (UINT64)c->rip,
                              (UINT64)*(UINT32 *)(void *)(g_xmm_chk_a + 24), (UINT64)*(UINT32 *)(void *)(g_xmm_chk_b + 24));
                for (unsigned r_ = 0; r_ < 16u; r_++) {
                    const UINT64 *pa = (const UINT64 *)(const void *)(g_xmm_chk_a + 160 + r_ * 16), *pb = (const UINT64 *)(const void *)(g_xmm_chk_b + 160 + r_ * 16);
                    if (pa[0] != pb[0] || pa[1] != pb[1])
                        serial_printf("[xmm-res]   xmm%d: %lx_%lx → %lx_%lx\n", (INT64)r_, pa[1], pa[0], pb[1], pb[0]);
                }
                jit_strict_die_ext("§xmm-res", "상주 중 게스트 XMM 이 가드 없이 깨졌다");
            }
        }
        return;
    }
    if (__builtin_expect(g_simd_mtr_on, 0)) { mtr_report(); t0 = tsc_rdtsc(); }
    g_xmm_img = c->hv->ops->fpu_area(c->hv);
    __builtin_memset(g_simd_gxs + 512, 0, 64);
    __builtin_memcpy(g_simd_gxs + 24, g_xmm_img + 24, 8);      /* MXCSR · MXCSR_MASK */
    __builtin_memcpy(g_simd_gxs + 160, g_xmm_img + 160, 256);  /* XMM0–15 */
    g_simd_gxs[512] = 2u;                                /* XSTATE_BV = SSE */
    simd_xrstor_sse(g_simd_gxs);
    c->xmm_res = 1u;
    if (__builtin_expect(g_simd_mtr_on, 0)) { g_mtr.n_load++; g_mtr.cyc_load += tsc_rdtsc() - t0; }
}
JIT_ABI JIT_GRO void jit_simd_xmm_leave(jit_cpu_t *c)
{
    if (__builtin_expect(g_x87_wb_len != 0u, 0)) {       /* 걸친 저장의 되쓰기 = C (장치까지 갈 수 있다) — 먼저 내린다 */
        jit_xmm_spill_c(c, 1u);
        (void)jit_x87_stage_commit(c);
        return;
    }
    if (__builtin_expect(g_xmm_nores, 0)) { jit_xmm_spill_c(c, 4u); return; }   /* XMM_RES=0 — A/B */
    if (__builtin_expect(g_xmm_check, 0) && c->xmm_res) xmm_fxsave(g_xmm_chk_a);
}

/* ★R3 `simd_gate` — MMX/SSE 의 게이트 (명령 머리의 겹).  `x87_simd` 의 그 갈래를 옮겼다:
 *   · ★§c1-gate 순서 (Bochs BxNoMMX/BxNoSSE · SDM): MMX — EM → #UD, 그 다음 TS → #NM.  SSE — EM 또는 ¬OSFXSR → #UD,
 *     그 다음 TS → #NM.  (예전엔 EM|TS → #NM 을 먼저 냈다 — EM=1 에서 #NM 은 틀림.)
 *   · MMX: 보류 #MF(SW.ES) → VM (bail).  CW 마스크는 안 본다 — MMX 는 x87 예외를 안 낸다
 *     (Bochs `MOVD_PqEdR` 등: `FPU_check_pending_exceptions` 뿐)
 *   · SSE: CR4.OSFXSR 없음 → #UD · MXCSR 언마스크 → VM (bail; #XM 은 안 낸다)
 * 3-상태: GO / FAULT(예약함) / BAIL.  `xmm` = SSE(XMM) 폼인가. */
static JIT_GRO UINT32 simd_gate_body(jit_cpu_t *c, UINT32 xmm);
JIT_ABI JIT_GRO UINT32 jit_helper_simd_gate(jit_cpu_t *c, UINT32 xmm)
{
    if (__builtin_expect(g_simd_mtr_on, 0)) {
        const UINT64 t0 = tsc_rdtsc(); const UINT32 r = simd_gate_body(c, xmm);
        g_mtr.cyc_gate += tsc_rdtsc() - t0; g_mtr.n_gate++;
        return r;
    }
    return simd_gate_body(c, xmm);
}
/* ★§sse-fast — 빠른 SSE 꼴의 느린 팔 (상주가 아닐 때만 · 드묾): 게이트 (xmm=1) 가 GO 면 곧 싣는다.  ★`xmm_res = 1` 은 «싣던 때
 *   게이트가 GO 였다» 를 뜻하게 된다 — CR0 · CR4 · MXCSR 는 C 에서만 바뀌고 (번역 코드에 인라인 CR 쓰기 없음 · LDMXCSR/FXRSTOR 는
 *   겹) C 입구는 모두 먼저 내리므로, 상주하는 동안 게이트 조건은 그대로다.  그래서 빠른 꼴은 명령마다 `xmm_res` 한 칸만 본다. */
JIT_ABI JIT_GRO UINT32 jit_helper_sse_gate_load(jit_cpu_t *c)
{
    const UINT32 r = jit_helper_simd_gate(c, 1u);
    if (r == JIT_X87CTL_GO) jit_simd_xmm_enter(c);
    return r;
}
static JIT_GRO UINT32 simd_gate_body(jit_cpu_t *c, UINT32 xmm)
{
    if (!c->hv->ops->fpu_area) return JIT_X87CTL_BAIL;
    if (!g_x87_probed) x87_probe_silicon();
    if (!g_x87_tramp)  return JIT_X87CTL_BAIL;
    /* ★폴트는 «예약» 만 한다 (`jit_raise_fault`) — 전달·RF 는 디스패처의 일이고 모드를 안 가린다
     *   (리얼모드 IVT 전달도 그쪽이 한다). */
    /* ★§xmm-res — 폴트·못 냄 길은 C (`jit_raise_fault`) 로 가므로 먼저 내린다 (드묾).  흔한 길은 C 를 안 부른다 (GPR 만). */
    if ((c->cr0 & 0x4ull) || (xmm && !(c->cr4 & (1ull << 9)))) { jit_xmm_spill_c(c, 2u); jit_raise_fault(6, -1); return JIT_X87CTL_FAULT; }  /* EM · (SSE) ¬OSFXSR → #UD */
    if (c->cr0 & 0x8ull) { jit_xmm_spill_c(c, 2u); jit_raise_fault(7, -1); return JIT_X87CTL_FAULT; }   /* TS → #NM */
    /* ★상주 중이면(방출 함수의 `fp_req` 가 fxrstor 를 먼저 냈다) 이미지가 낡았다 — live 를 읽는다. */
    if (!xmm) {                                    /* MMX 는 SW 만 본다 — MXCSR · FXSAVE 이미지는 안 읽는다 (MMX 명령마다 도는 길) */
        UINT16 sw;
        __asm__ __volatile__("fnstsw %0" : "=m"(sw));   /* §x87-always — x87 성분은 실리콘이 정본 */
        if (sw & 0x80u) { jit_xmm_spill_c(c, 2u); return JIT_X87CTL_BAIL; }   /* 보류 #MF: VM 이 낸다 */
    } else {
        UINT32 mxcsr;
        if (c->xmm_res) __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));      /* §xmm-res — 상주 중엔 레지스터가 정본 (C 를 안 부른다) */
        else            mxcsr = fx_r32(c->hv->ops->fpu_area(c->hv), 24);
        if ((~mxcsr) & 0x1F80u) { jit_xmm_spill_c(c, 2u); return JIT_X87CTL_BAIL; }   /* 언마스크 → #XM 은 VM */
    }
    return JIT_X87CTL_GO;
}


/* Control instructions do NOT update FIP/FDP/FOP (Bochs: the set that never
 * calls FPU_update_last_instruction) — for them the pointer shadow keeps its
 * old guest values, exactly like the internal registers.  FNOP is NOT
 * control. */
static BOOLEAN x87_is_control(UINT8 opc, UINT8 modrm)
{
    UINT8 rg = (UINT8)((modrm >> 3) & 7u);
    if (modrm < 0xC0u)
        return (opc == 0xD9 && rg >= 4)                  /* FLDENV/FLDCW/FNSTENV/FNSTCW */
            || (opc == 0xDD && (rg == 4 || rg == 6 || rg == 7)); /* FRSTOR/FNSAVE/FNSTSW */
    return (opc == 0xDB && modrm >= 0xE0 && modrm <= 0xE4)
        || (opc == 0xDF && modrm == 0xE0);
}


/* 한 op 을 돌린 «뒤» 의 포인터 그림자 (§x87-ptr).  제어 명령은 FIP/FDP/FOP 를 안
 * 건드리고(정본 Bochs: `FPU_update_last_instruction` 을 안 부르는 집합), FNINIT 만
 * 그것을 **지운다**.
 * ★★`ih_x87` 과 x87 제어 겹이 **같은 함수**를 부른다 — 규칙의 둘째 사본을 안 만든다
 *   ([[copy_the_rule_not_its_paraphrase]]).
 * ★호출처는 제어 명령(x87 제어 겹)뿐이다 — `x87_is_control` 이 참인 자리. */
static void x87_post_ptrs(jit_cpu_t *c, UINT8 opc, UINT8 modrm)
{
    (void)c;
    if (!x87_is_control(opc, modrm)) return;       /* 비제어 op 의 FIP/FDP 는 번역 코드가 적는다 */
    if (modrm >= 0xC0u && opc == 0xDB && modrm == 0xE3)      /* FNINIT clears them */
        g_x87_ptrs.fip = g_x87_ptrs.fdp = g_x87_ptrs.fcs = g_x87_ptrs.fds = g_x87_ptrs.fop_raw = 0;
}

/* ES became pending (e.g. FLDCW unmasked sticky flags): the LEGACY-mode fxsave
 * saves the recorded pointer registers when an unmasked exception is pending, and
 * the guest leg records them on every non-control op — but the 64-bit host
 * trampoline records nothing, so the image now holds stale internals.  Patch the
 * image fields from the shadow (== what the guest's recording would hold).  The
 * NEXT waiting op falls back at the pending-#MF entry gate, so the architectural
 * #MF stays on the VM. */
static void x87_patch_internals_if_es(UINT8 *gfx)
{
    if (!(fx_r16(gfx, 2) & 0x80u)) return;
    fx_w16(gfx, 6,  (UINT16)(x87_fop_of_raw(g_x87_ptrs.fop_raw) & 0x7FFu));
    fx_w32(gfx, 8,  g_x87_ptrs.fip);
    fx_w16(gfx, 12, g_x87_ptrs.fcs);
    fx_w32(gfx, 16, g_x87_ptrs.fdp);
    fx_w16(gfx, 20, g_x87_ptrs.fds);
}

/* ── ★★§x87-env — FNSTENV/FNSAVE 의 네 포맷 ─────────────────────────────────────
 *
 * env 저장 명령은 CW/SW/TW 에 더해 **FIP/FCS/FOP/FDP/FDS 를 게스트 포맷으로 조립**
 * 한다.  64비트 호스트 실리콘은 그 내부 레지스터를 기록도 `fxsave` round-trip 도
 * 안 하므로(머리말 실측) 그 자리에 우리가 든 **그림자**(§x87-ptr)가 들어간다 —
 * 즉 이 함수가 그 그림자의 «소비자» 다.
 *
 * 포맷은 넷이다 (SDM Figure 8-9..8-12): 피연산자 크기 16/32 × 리얼(V86)/보호.
 * ★리얼·V86 은 포인터를 **20비트 선형**(`(sel << 4) + off`)으로 싣고 셀렉터 칸이
 *   없다; 보호 모드는 오프셋과 셀렉터를 따로 싣는다.  FOP 는 리얼에서 IP 상위와
 *   한 워드를 나눠 쓰고, 32비트 보호에서는 CS 셀렉터와 한 더블워드를 나눠 쓴다.
 * ★**86Box 를 그대로 안 베낀다** — 86Box 의 `FSTENV` 는 FOP 칸을 아예 안 쓴다(그
 *   에뮬은 FOP 를 모델하지 않는다).  우리 오라클은 **실기**(HV 골든)라 SDM 을
 *   따르고, 그 차이가 곧 `tcpufpx` 의 env 폼이 판정하는 것이다
 *   ([[feedback_two_axes_that_share_lineage_are_one_axis]] — 계보가 다른 축이 낫다). */
static UINT32 x87_env_pack(UINT8 *out, BOOLEAN op32, BOOLEAN pm,
                           UINT16 cw, UINT16 sw, UINT16 tw)
{
    UINT32 fop = (UINT32)(x87_fop_of_raw(g_x87_ptrs.fop_raw) & 0x7FFu);
    UINT32 ip  = ((UINT32)g_x87_ptrs.fcs << 4) + g_x87_ptrs.fip;   /* 리얼/V86: 선형 */
    UINT32 dp  = ((UINT32)g_x87_ptrs.fds << 4) + g_x87_ptrs.fdp;
    if (!op32) {
        fx_w16(out, 0, cw); fx_w16(out, 2, sw); fx_w16(out, 4, tw);
        if (pm) {
            fx_w16(out, 6,  (UINT16)g_x87_ptrs.fip);
            fx_w16(out, 8,  (UINT16)((UINT32)g_x87_ptrs.fcs));
            fx_w16(out, 10, (UINT16)g_x87_ptrs.fdp);
            fx_w16(out, 12, (UINT16)((UINT32)g_x87_ptrs.fds));
        } else {
            fx_w16(out, 6,  (UINT16)ip);
            fx_w16(out, 8,  (UINT16)(((ip >> 4) & 0xF000u) | fop));
            fx_w16(out, 10, (UINT16)dp);
            fx_w16(out, 12, (UINT16)((dp >> 4) & 0xF000u));
        }
        return 14u;
    }
    /* ★★32비트 포맷은 **호스트가 뜬 28 바이트를 물려받아** 덮어쓴다 — 맨바닥에서
     *   조립하지 «않는다».  더블워드마다 상위 절반이 «예약» 인데 SDM 은 그 값을
     *   정의하지 않고, 실기는 거기에 **0xFFFF** 를 쓴다.  실측(HV 골든 vs 우리,
     *   `tcpufpx` fnstenv32): 유일한 차이가 그 절반들이었다
     *   (`7f 03 ff ff …` vs `7f 03 00 00 …`).
     *   ∴ TW 를 호스트에서 뜨는 것과 **같은 원리**다 — 실리콘이 아는 것은 실리콘에서
     *   가져오고, 우리가 아는 것(게스트 CW/SW · 포인터 그림자)만 덮는다.
     * ★그래서 리얼 갈래는 `+12`/`+20` 의 **하위 절반만** 쓴다 (상위는 예약이라
     *   물려받은 0xFFFF 가 남는다); `+16`/`+24` 는 내용이 정의된 더블워드라 통째로
     *   쓴다. */
    __builtin_memcpy(out, g_x87_stage, 28);
    fx_w16(out, 0, cw);                      /* CW 하위 — 게스트의 것 (상위는 예약) */
    fx_w16(out, 4, sw);                      /* SW 하위 — 게스트의 것            */
    (void)tw;                                /* TW(+8) 는 이미 호스트가 계산한 것  */
    if (pm) {
        fx_w32(out, 12, g_x87_ptrs.fip);
        fx_w32(out, 16, (UINT32)g_x87_ptrs.fcs | (fop << 16));   /* opcode = bits 26..16 */
        fx_w32(out, 20, g_x87_ptrs.fdp);
        fx_w16(out, 24, (UINT16)g_x87_ptrs.fds);                 /* 상위 절반은 예약   */
    } else {
        /* ★리얼 갈래에서 `+12`/`+20` 의 상위 절반은 **예약**이고 실기가 `0xFFFF` 를
         * 쓴다.  물려받을 수가 «없다» — 호스트 이미지의 그 자리는 PM 포맷의 32비트
         * 오프셋(호스트에선 0)이라 예약값이 아니다.  실측으로 그 두 자리만 남아
         * 갈렸고, 명시적으로 채운다. */
        fx_w32(out, 12, 0xFFFF0000u | (ip & 0xFFFFu));
        fx_w32(out, 16, (((ip >> 16) & 0xFFFFu) << 12) | fop);
        fx_w32(out, 20, 0xFFFF0000u | (dp & 0xFFFFu));
        fx_w32(out, 24, ((dp >> 16) & 0xFFFFu) << 12);
    }
    return 28u;
}

/* env **적재** 쪽의 되풀기 — `x87_env_pack` 의 역이다.
 *
 * ★리얼·V86 은 포인터를 **20비트 선형**으로 싣고 셀렉터 칸이 없다 → 되돌릴 길이
 *   «없다».  `fcs=0, fip=선형` 으로 둔다: 저장 쪽이 `(fcs<<4)+fip` 를 쓰므로 그 왕복이
 *   **정확**하고, 게스트가 FP op 을 하나라도 돌리면 `x87_track_ptrs` 가 진짜 CS:IP 로
 *   덮는다.
 * ★16비트 **보호** 포맷에는 FOP 칸이 «없다» → `fop` 을 **안 건드린다** (지우는 것이
 *   맞는지 실기에 물어볼 채널이 아직 없다 — PM 하니스가 없다).  적어 둔다. */
static void x87_env_unpack(const UINT8 *in, BOOLEAN op32, BOOLEAN pm,
                           UINT16 *cw, UINT16 *sw, UINT16 *tw)
{
    if (!op32) {
        *cw = fx_r16(in, 0); *sw = fx_r16(in, 2); *tw = fx_r16(in, 4);
        if (pm) {
            g_x87_ptrs.fip = fx_r16(in, 6);  g_x87_ptrs.fcs = fx_r16(in, 8);
            g_x87_ptrs.fdp = fx_r16(in, 10); g_x87_ptrs.fds = fx_r16(in, 12);
        } else {
            UINT16 hi_i = fx_r16(in, 8), hi_d = fx_r16(in, 12);
            g_x87_ptrs.fop_raw = x87_raw_of_fop((UINT16)(hi_i & 0x7FFu));
            g_x87_ptrs.fcs = 0;
            g_x87_ptrs.fip = (UINT32)fx_r16(in, 6)  | (((UINT32)hi_i & 0xF000u) << 4);
            g_x87_ptrs.fds = 0;
            g_x87_ptrs.fdp = (UINT32)fx_r16(in, 10) | (((UINT32)hi_d & 0xF000u) << 4);
        }
        return;
    }
    *cw = fx_r16(in, 0); *sw = fx_r16(in, 4); *tw = fx_r16(in, 8);
    if (pm) {
        UINT32 w16 = fx_r32(in, 16);
        g_x87_ptrs.fip = fx_r32(in, 12);
        g_x87_ptrs.fcs = (UINT16)w16;
        g_x87_ptrs.fop_raw = x87_raw_of_fop((UINT16)((w16 >> 16) & 0x7FFu));   /* opcode = bits 26..16 */
        g_x87_ptrs.fdp = fx_r32(in, 20);
        g_x87_ptrs.fds = (UINT16)fx_r32(in, 24);
    } else {
        UINT32 w16 = fx_r32(in, 16), w24 = fx_r32(in, 24);
        g_x87_ptrs.fop_raw = x87_raw_of_fop((UINT16)(w16 & 0x7FFu));
        g_x87_ptrs.fcs = 0;
        g_x87_ptrs.fip = (fx_r32(in, 12) & 0xFFFFu) | (((w16 >> 12) & 0xFFFFu) << 16);
        g_x87_ptrs.fds = 0;
        g_x87_ptrs.fdp = (fx_r32(in, 20) & 0xFFFFu) | (((w24 >> 12) & 0xFFFFu) << 16);
    }
}

/* FLDENV m14/m28 (full=FALSE) · FRSTOR m94/m108 (full=TRUE) — 저장 쪽의 거울.
 *
 * 게스트 포맷을 **호스트의 32비트 포맷**으로 옮겨 담고 실리콘에 태운다.  그러면
 * 태그워드의 «전체 → 압축» 변환과 TOP 배치를 우리가 손으로 안 한다 — FXSAVE 이미지의
 * 압축 FTW 는 empty 만 구분하고 valid/zero/special 은 내용에서 다시 유도되는데, 그
 * 유도를 실리콘이 한다(실기와 정의상 같다).
 * ★`fldenv` 는 ST 를 안 건드리므로 호스트 것도 그대로다 — 담을 것이 env 뿐이다.
 * ★§host-must-not-trap: 트램폴린의 FLDENV 가 게스트의 «진짜» CW 를 호스트에 올리지만,
 *   그 뒤 `x87_exec` 이 내는 것은 `fxsave`/`fxrstor` 둘뿐이고 **둘 다 non-waiting**
 *   이라 트랩할 자리가 없다 (네이티브 FLDCW 를 거절한 이유와 대조된다 — 그쪽은 블록
 *   안에 FP op 이 뒤따를 수 있었다). */
/* ★«규칙» 한 벌 — 게스트 포맷 버퍼 `in` 을 이미지에 들인다.  정본 핸들러(`x87_env_load`,
 * lop 로 읽는다)와 번역 코드의 겹(`jit_helper_x87_env`, 호스트 주소를 받는다)이
 * 같은 함수를 부른다.  버퍼는 호출처가 이미 게스트에서 가져왔다 — 폴트는 거기서 끝났다. */
static void x87_env_load_buf(jit_cpu_t *c, UINT8 *gfx, const UINT8 *in,
                             BOOLEAN full, BOOLEAN op32)
{
    BOOLEAN pm   = !seg_is_realmode_style(c);
    UINT32  envn = op32 ? 28u : 14u;
    UINT16  cw, sw, tw;
    UINT64  fl;
    UINT32  i;

    x87_env_unpack(in, op32, pm, &cw, &sw, &tw);

    __builtin_memset(g_x87_stage, 0, 108);
    fx_w32(g_x87_stage, 0, cw);
    fx_w32(g_x87_stage, 4, sw);
    fx_w32(g_x87_stage, 8, tw);
    if (full)
        for (i = 0; i < 80u; i++) g_x87_stage[28 + i] = in[envn + i];

    g_x87_tramp[0] = full ? 0xDDu : 0xD9u;       /* frstor / fldenv [rbx] */
    g_x87_tramp[1] = 0x23;                       /* mod=00 reg=4 rm=3 */
    g_x87_tramp[2] = 0xC3;
    fl = c->rflags;
    (void)x87_exec(gfx, &fl, X87_WROTE_CW | X87_WROTE_SW, FALSE);
}

/* FNSTENV m14/m28 (full=FALSE) · FNSAVE m94/m108 (full=TRUE).
 *
 * 위임: FNSAVE 는 ST 여덟과 **FNINIT 부작용**이 다 필요하므로 호스트 `fnsave` 를
 * 태우고, FNSTENV 는 상태를 안 바꿔야 하므로 호스트 `fnstenv` 를 태운다 (64비트
 * 호스트에서 둘 다 **32비트 포맷**을 낸다: TW@8 · ST0..7@28).
 *
 * ★**CW/SW 는 게스트 이미지에서 뜬다** — 호스트가 뜬 것이 아니다.  §host-must-not-trap
 *   이 호스트가 돌 이미지의 마스크를 강제로 켜고 ES/예외 비트를 지우기 때문이다
 *   (§cwsw-writers 와 같은 이유).  ★TW 는 반대로 **호스트가 계산한
 *   것**이 옳다 — 압축 FTW 에서 valid/zero/special 을 우리가 복원할 것이 아니다.
 * ★**FNSTENV 는 저장 «뒤» 에 모든 예외를 마스크한다** (SDM).  그것을 `x87_exec`
 *   «앞» 에 이미지에 적용하면 — 저장할 값은 이미 `pre_cw` 로 떠 뒀으므로 순서가 맞고 —
 *   토글 감지(`x87_host_mask_leave` → `jit_flush_all`)가 **공짜로 옳아진다**.
 *   ★86Box 는 이 부작용을 안 낸다; 판정은 실기(HV 골든)에 맡긴다. */
/* ★«규칙» 한 벌 — 이미지를 게스트 포맷 버퍼 `out` 으로 (실리콘의 fnsave/fnstenv 를 태워
 * TW 와 ST 를 뜨고, CW/SW 는 게스트 이미지에서).  ★쓰기 자리는 호출처가 «먼저» 확보했다
 * (probe 또는 호스트 주소) — FNSAVE 의 FNINIT 부작용이 폴트 뒤에 남으면 안 되기 때문. */
static void x87_env_store_buf(jit_cpu_t *c, UINT8 *gfx, UINT8 *out,
                              BOOLEAN full, BOOLEAN op32)
{
    BOOLEAN pm   = !seg_is_realmode_style(c);
    UINT32  envn = op32 ? 28u : 14u;
    UINT16  pre_cw, pre_sw, tw;
    UINT64  fl;
    UINT32  i;

    pre_cw = fx_r16(gfx, 0);
    pre_sw = fx_r16(gfx, 2);
    if (!full)                                   /* FNSTENV: 저장 뒤 전 예외 마스크 */
        fx_w16(gfx, 0, (UINT16)(pre_cw | X87_CW_EXC_MASKS));

    g_x87_tramp[0] = full ? 0xDDu : 0xD9u;       /* fnsave / fnstenv [rbx] */
    g_x87_tramp[1] = 0x33;                       /* mod=00 reg=6 rm=3 */
    g_x87_tramp[2] = 0xC3;
    fl = c->rflags;
    (void)x87_exec(gfx, &fl, full ? (UINT8)(X87_WROTE_CW | X87_WROTE_SW) : 0u, FALSE);

    tw = fx_r16(g_x87_stage, 8);                 /* 실리콘이 계산한 전체 태그워드 */
    x87_env_pack(out, op32, pm, pre_cw, pre_sw, tw);
    if (full)
        for (i = 0; i < 80u; i++) out[envn + i] = g_x87_stage[28 + i];
    if (full) {
        /* FNINIT 부작용(위임된 fnsave 가 이미 이미지에 적용했다)은 내부 포인터도
         * 지운다 — 그림자에 반영한다. */
        g_x87_ptrs.fip = g_x87_ptrs.fdp = 0;
        g_x87_ptrs.fcs = g_x87_ptrs.fds = g_x87_ptrs.fop_raw = 0;
    }
}

/* The no-prefix 0F page split: these op2 target XMM (SSE) — everything else
 * on the page that the engine routes targets MM (MMX). */
static BOOLEAN sse_noprefix_op(UINT8 op2)
{
    return (op2 >= 0x10 && op2 <= 0x17) || (op2 >= 0x28 && op2 <= 0x2D) ||
           (op2 >= 0x51 && op2 <= 0x5F) || op2 == 0xC2 || op2 == 0xC6 ||
           op2 == 0xAE;
}

/* ★R3 ⓙ — fused 디코더가 묻는다: 이 (pfx, op2, ModRM) 이 SIMD 꼴(`jfg_*`)의 것인가.
 *   집합 = 위임 엔진이 받던 그것 (`mn_is_mmx`/`mn_is_sse` — 옵코드로 옮겼다).  mem 폼은
 *   `jit_simd_mem_form` 표, reg 폼은 그 표의 op 들 + 시프트 imm(71–73) + EMMS(77) 에서
 *   reg 폼이 «다른 명령» 이거나 무효인 것을 뺀 것 (0F 12/16 reg = MOVHLPS/MOVLHPS 는 접두 없을 때만 받는다 · 13/17 reg 무효).
 *   `xmm` = SSE 인가 (게이트가 갈린다) · `imm8` = 즉치 한 바이트가 따른다. */
BOOLEAN jit_simd_op_form(UINT8 pfx, UINT8 op2, UINT8 modrm, BOOLEAN *xmm, BOOLEAN *imm8)
{
    BOOLEAN reg = (modrm >> 6) == 3u;
    *xmm  = (pfx != 0u) || sse_noprefix_op(op2);
    *imm8 = (op2 == 0xC2u || op2 == 0xC6u || (op2 >= 0x70u && op2 <= 0x73u) || (pfx == 0x66u && op2 == 0xC4u));
    if (op2 == 0xAEu) return FALSE;                              /* FXSAVE/FXRSTOR — x87ctl_fxsr 의 것 */
    if (op2 >= 0x71u && op2 <= 0x73u)                            /* 시프트 imm8 — reg 폼뿐 */
        return reg && (pfx == 0u || pfx == 0x66u);
    if (op2 == 0x77u) return pfx == 0u;                          /* EMMS — ModRM 없음 (호출처가 C0 을 준다) */
    if (op2 == 0xD6u && (pfx == 0xF3u || pfx == 0xF2u)) return reg; /* §c2-fill MOVQ2DQ xmm,mm · MOVDQ2Q mm,xmm — reg 폼뿐 */
    /* §c2-gpr · §c2-flags — GPR 결과 · EFLAGS 결과 폼은 «simd 꼴이 아니다» (jit_fast 꼴 47 의 simdxg 갈래가 받는다) */
    if ((op2 == 0x2Eu || op2 == 0x2Fu) && (pfx == 0u || pfx == 0x66u)) return FALSE;
    if ((op2 == 0x2Cu || op2 == 0x2Du) && (pfx == 0xF3u || pfx == 0xF2u)) return FALSE;
    if (!reg) {
        UINT32 l; BOOLEAN st, al;
        return jit_simd_mem_form(pfx, op2, modrm, &l, &st, &al);
    }
    /* reg 폼 — mem 표에 있는 op 이면 reg 폼도 있다, 예외 넷 */
    {   UINT32 l; BOOLEAN st, al;
        if (!jit_simd_mem_form(pfx, op2, 0x00u, &l, &st, &al)) return FALSE;
        /* §movlhps — 접두 없는 0F 12/16 reg 폼 = MOVHLPS/MOVLHPS (SSE · 그대로 실행된다).  예전엔 «다른 명령» 이라 통째로
         *   뺐고, XP 3차원 꽃피는 상자 (OpenGL) 의 안쪽 고리 `0f 16 c1/d1` 이 명령마다 VM 으로 가며 §fast-scream (2026-12-01).
         *   66 reg 폼 = #UD · F3/F2 = SSE3 (MOVSLDUP/MOVSHDUP/MOVDDUP) 은 그대로 밖 · 13/17 reg 폼 = #UD. */
        if (op2 == 0x12u || op2 == 0x16u) return pfx == 0u;
        if (op2 == 0x13u || op2 == 0x17u) return FALSE;
        if (pfx == 0u && op2 == 0xE7u) return FALSE;                 /* MOVNTQ — reg 폼은 #UD */
        if (op2 == 0x2Bu || (pfx == 0x66u && op2 == 0xE7u)) return FALSE;   /* MOVNTPS/PD · MOVNTDQ — reg 폼 #UD */
        if (pfx == 0x66u && (op2 == 0x6Eu || op2 == 0x7Eu || op2 == 0xC4u)) return FALSE;  /* GPR 칸 — §c2-gpr */
        if ((pfx == 0xF3u || pfx == 0xF2u) && op2 == 0x2Au) return FALSE;  /* CVTSI2SS/SD xmm, r32 — §c2-gpr */
        return TRUE;
    }
}



/* Deferred x87 error → #MF (vector 16, NO error code), raised in-jit exactly
 * like x87_nm_fault raises #NM.
 *
 * ★This is the other half of §host-must-not-trap, and it only became REACHABLE
 * because of that fix.  x87 reports an unmasked exception not at the offending
 * arithmetic but at the NEXT FP instruction or FWAIT, by way of SW.ES.  The
 * FWAIT path below has always said "SW.ES: VM raises #MF" and returned
 * STEP_FALLBACK — but on the JIT/JIT path there is no VM excursion that
 * raises it, so the fallback re-executed the same FWAIT forever.  Before, ES
 * could never be pending here (an unmasked exception trapped the HOST and killed
 * the process first), so the spin was unreachable; masking the host FPU made ES
 * a normal guest state and exposed it.  Measured: the x87unmsk scenario hung on
 * `fwait` at 2bc:48e with sw=80c1.
 *
 * CR0.NE is not modelled: a real 486+ with NE=0 reports through FERR#/IGNNE and
 * the chipset's IRQ13 instead of #MF, and we model neither pin.  #MF is what the
 * NE=1 configuration every 32-bit OS sets up does, and it is the only delivery
 * we can perform honestly — the alternative is the spin.  Real mode keeps the
 * IVT path to the VM, mirroring x87_nm_fault. */
/* ★Can a pending x87 error be reported as #MF *here*?  Protected mode only, and
 * that restriction is architectural rather than a shortcut: in real mode and V86
 * the vector-16 slot of the IVT is INT 10h — the video BIOS — so "delivering
 * #MF" there would call video services on an FPU error.  That overlap between
 * the exception vectors and the PC's BIOS interrupts is exactly why DOS runs
 * with CR0.NE clear and takes FPU errors through FERR# → the chipset's IRQ13 →
 * INT 75h, a pin pair and a wire we do not model.
 *
 * So in real/V86 the honest behaviour is to leave SW.ES standing and let the
 * instruction run: the guest's status word is architecturally correct and
 * FNSTSW-polling code (the DOS norm) reads exactly the right thing.  What we
 * must never do is spin, which is what returning STEP_FALLBACK forever did. */
static BOOLEAN x87_mf_deliverable(const jit_cpu_t *c)
{
    return (c->cr0 & 1u) && !(c->rflags & RFLAGS_VM);
}


/* One-shot notice for the real/V86 case above — the state is correct but the
 * trap is not delivered, and that is worth seeing once rather than never. */
static void x87_mf_undelivered_note(const jit_cpu_t *c)
{
    static int shown;
    if (shown) return;
    shown = 1;
    serial_printf("[x87] SW.ES pending with an unmasked exception in %a mode — "
                  "status kept, #MF NOT delivered (vector 16 is INT 10h in the "
                  "IVT; DOS expects FERR#/IRQ13, unmodelled)\n",
                  (c->rflags & RFLAGS_VM) ? "V86" : "real");
}

/* ── ★★§x87-nm-arm — 네이티브 FP 블록 진입의 CR0.EM|TS 팔 ───────────────────
 *
 * 게스트가 CR0.EM(코프로세서 에뮬) 이나 CR0.TS(게으른 FPU)를 세워 두면 x87 op 은
 * **#NM** 을 받아야 한다 (Bochs `prepareFPU`: EM||TS → #NM).  여태 프롤로그가 그냥
 * 바일했고 **VM** 이 그것을 올렸다 — 그게 남은 마지막 x87 VM 왕복이었다
 * (실측: Win95 부팅의 `[jit-gap] fld mode=pm cpl=3`, 게으른 FPU 의 첫 접촉).
 *
 * ★§x87-mf-arm 과 **같은 기구**로 해결한다: 배달하지 «않고» 예약한다.  그러면 그
 *   자리에서만 `c->rip` 이 폴트한 명령으로 와 있고(가산 전진), 디스패처가 in-jit
 *   으로 배달해 STEP_OK 로 돌아온다.  `ih_x87` 의 `x87_nm_fault` 와 같은 선택이다.
 * ★리얼 모드는 **예약하지 않는다** — IVT 의 #NM 은 VM 이 올린다 (`x87_nm_fault` 가
 *   `STEP_FALLBACK` 을 내는 그 갈래).  예약이 없으면 바일이 그대로 VM 으로 간다. */
JIT_ABI void jit_fpu_block_nm(jit_cpu_t *c)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    if (!(c->cr0 & 1u)) return;              /* 리얼 모드 → VM(IVT) */
    c->rflags |= (1ull << 16);               /* fault-class RF (pm_deliver_fault) */
    jit_raise_fault(7, -1);                  /* #NM — 오류코드 없음 */
}

/* ★§c1-simd-guard — 같은 가드의 MMX 팔 (첫 상주 조각이 게이트 없는 MMX 폼일 때 · §mmx-nogate).  Bochs BxNoMMX:
 *   EM → #UD 가 TS → #NM 보다 먼저 (실리콘 simdsem 확인).  리얼 모드도 예약한다 — 디스패처가 IVT 로 전달한다
 *   (`jit_helper_simd_gate` 와 같다). */
JIT_ABI void jit_fpu_block_mmx(jit_cpu_t *c)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    if (c->cr0 & 1u) c->rflags |= (1ull << 16);           /* fault-class RF (pm_deliver_fault) */
    jit_raise_fault((c->cr0 & 0x4ull) ? 6 : 7, -1);
}

/* ── ★★§x87-mf-arm — 네이티브 FP 블록 진입의 «ES 보류» 팔 ────────────────────
 *
 * `ih_x87` 의 입구 게이트와 **같은 판정**이다: waiting 명령인데 SW.ES 가 보류 중이면
 * 그 자리에서 #MF 가 보고돼야 한다.  언마스크 게이트가 있던 동안은 언마스크 게스트의
 * x87 이 전부 위임으로 갔으니 그 게이트가 그 일을 했고, 게이트를 없애면 **네이티브
 * 블록이 직접** 해야 한다.
 *
 * ★**네이티브 FP op 은 전부 waiting 명령이다** — no-wait 인 것들(FNSTSW/FNSTCW/
 *   FNSAVE/FNSTENV/FNCLEX/FNINIT/FSETPM)은 하나도 네이티브로 안 난다 (제어/env 폼이고,
 *   FLDCW 는 §cwsw-writers 가 거절한다).  ∴ 여기서 op 별 no-wait 구분이 필요 없다.
 * ★★**배달하지 «않고» 예약한다** (`jit_raise_fault`).  배달은 디스패처가 한다 —
 *   그 자리에서만 `c->rip` 이 **폴트한 명령**으로 와 있다 (블록의 바일 뒤
 *   `jit_advance_rip` 이 더해 준다; 그 전진은 **가산**이라 여기서 rip 을 건드리면
 *   배달된 핸들러 주소에 `cum[k]` 가 또 더해진다).  그래서 `x87_mf_fault` 를 여기서
 *   부르지 «않는다» — 같은 기구(`g_jit_fault`)를 통해 **VM 을 거치지 않고** 배달된다.
 * ★real/V86 은 배달하지 않는다 (IVT 의 벡터 16 은 INT 10h — `x87_mf_deliverable`):
 *   상태를 남기고 **그냥 돈다**, 위임 경로와 같은 선택이다.
 *
 * 돌려주는 값: TRUE = 이 블록은 돌면 안 된다 (#MF 를 예약했다).  FALSE = 진행. */
/* ★★§x87-chain — 게스트 CW/SW 의 «지금 값».  §x87-always — 창 안에서 x87 은 늘 실리콘에 얹혀 있어 이미지가
 *   낡았을 수 있다 — 실리콘이 정본이다 (`jit_helper_simd_gate` 가 먼저 세운 관용구).  둘 다 no-wait 라 보류
 *   #MF 가 있어도 트랩하지 않는다.  ★리얼/V86 의 강제 마스크(`g_x87_cw_patched`, SIGFPE ③)가 서 있으면 실리콘의 CW 는
 *   우리가 덮은 값이다 — 게스트의 CW 는 `g_x87_cw_patch` 이고, ES|B 는 브래킷 leave 와 같은 식으로 다시 세운다. */
static UINT16 x87_cur_cw(const UINT8 *gfx)
{
    UINT16 cw;
    (void)gfx;
    if (g_x87_cw_patched) return g_x87_cw_patch;
    __asm__ __volatile__("fnstcw %0" : "=m"(cw));
    return cw;
}
static UINT16 x87_cur_sw(const UINT8 *gfx)
{
    UINT16 sw;
    (void)gfx;
    __asm__ __volatile__("fnstsw %0" : "=m"(sw));
    if (g_x87_cw_patched && (sw & ~g_x87_cw_patch & X87_SW_EXC_FLAGS)) sw |= (UINT16)(X87_SW_ES | X87_SW_B);
    return sw;
}

BOOLEAN jit_fpu_block_mf(jit_cpu_t *c)
{
    UINT8 *gfx;
    if (!c->hv->ops->fpu_area) return FALSE;
    gfx = c->hv->ops->fpu_area(c->hv);
    if (!(x87_cur_sw(gfx) & X87_SW_ES)) return FALSE;     /* 보류 없음 → 진행 (★상주 중이면 실리콘의 SW) */
    if (!x87_mf_deliverable(c)) { x87_mf_undelivered_note(c); return FALSE; }
    c->rflags |= (1ull << 16);          /* fault-class RF (x87_mf_fault 와 같은 계약) */
    jit_raise_fault(16, -1);            /* #MF — 오류코드 없음 */
    x87_count_report("mf-예약", ++g_x87_mf_reserved);
    return TRUE;
}

/* ── ★★x87 «제어» 의 겹 ───────────────────────────────────────────────────────
 *
 * FNSTCW/FNSTSW 는 **호스트 FPU 를 안 건드린다**: 우리 fxsave 이미지의 워드 하나를
 * 자리로 옮기는 정수 일이다 (`ih_x87` 의 같은 갈래가 그렇게 적혀 있다 — "Status/
 * control-word stores never touch the live FPU: read the image").  그래서 x87
 * «상주» 계약도 안 지고, 방출 코드가 낼 것은 겹 호출 하나뿐이다.
 *
 * ★★이 겹이 «있어야 하는» 이유는 규칙이 아니라 **게이트**다.  CR0.EM|TS 는 블록
 *   캐시 키에 없어서 번역 시점에 못 굳힌다 — 번역 코드가 런타임에 물어야 하고, 답이
 *   셋이다 (진행 · #NM · 못 냄).  값 규칙은 여기 한 벌로 남는다.
 *
 * ★#NM 의 «벡터·오류코드» 는 `x87_nm_fault` 와 같다 (Bochs `prepareFPU`: EM||TS →
 *   #NM, 오류코드 없음) — 정본이 하나다.  전달 «기구» 만 다르다: 저쪽은 JIT
 *   안에서 직접 게이트를 태우고, 여기는 JIT 의 예약(`jit_raise_fault`)에 실어
 *   `jit_deliver_fault` 가 태운다.  ★리얼 모드에서 갈리는 것처럼 보이지만 아니다 —
 *   `x87_nm_fault` 는 리얼을 VM 의 IVT 로 넘기고 `jit_deliver_fault` 는 자기가 IVT
 *   를 태운다.  **같은 전달**이고 경유지만 다르다.
 * ★fault-class RF 도 같이 세운다 (`pm_deliver_fault` 의 계약). */
static UINT32 x87_ctl_enter(jit_cpu_t *c, UINT8 **img)
{
    if (!c->hv->ops->fpu_area) return JIT_X87CTL_BAIL;
    if (c->cr0 & 0xCull) {                      /* CR0.EM | CR0.TS → #NM */
        c->rflags |= (1ull << 16);              /* fault-class RF assert */
        jit_raise_fault(7, -1);                 /* #NM — 오류코드 없음 */
        return JIT_X87CTL_FAULT;
    }
    *img = c->hv->ops->fpu_area(c->hv);
    return JIT_X87CTL_GO;
}

/* ★no-wait 이라 **보류 #MF 를 안 본다** (`x87_is_nowait`: D9 /7 · DD /7).  그 표를
 * 여기서 다시 읽지 않는 이유는 이 겹이 그 둘 «전용» 이기 때문이다 — 사실이 호출
 * 자리(방출 함수)에 이미 굳어 있다. */
JIT_ABI UINT32 jit_helper_x87_stcw(jit_cpu_t *c)
{
    UINT8 *gfx = (UINT8 *)0;
    UINT32 r = x87_ctl_enter(c, &gfx);
    if (r != JIT_X87CTL_GO) return r;
    g_dsl_res2[0] = x87_cur_cw(gfx);            /* CW (★§x87-chain — 상주 중이면 실리콘) */
    return JIT_X87CTL_GO;
}

JIT_ABI UINT32 jit_helper_x87_stsw(jit_cpu_t *c)
{
    UINT8 *gfx = (UINT8 *)0;
    UINT32 r = x87_ctl_enter(c, &gfx);
    if (r != JIT_X87CTL_GO) return r;
    g_dsl_res2[0] = x87_cur_sw(gfx);            /* SW (★§x87-chain — 상주 중이면 실리콘) */
    return JIT_X87CTL_GO;
}

/* ── ★★`FNCLEX` · `FWAIT` — CW 를 안 쓰는 둘 ────────────────────────────────────
 *
 * ★★`FNINIT`·`FLDCW` 는 **CW 를 쓴다** → `x87_host_mask_leave` 가 언마스크 축을
 *   토글할 수 있고, 토글은 **블록 캐시를 통째로 비운다** — 블록 «중간» 에 서면
 *   토글 뒤에도 낡은 코드가 돈다.  그리고 **bail 로 못 피한다**: `je_epilogue(k)` 는
 *   이 명령을 «안 커밋» 하고 나가므로 이미 상태를 바꾼 겹이 그걸 쓰면 FNINIT 이 두
 *   번 난다.  그래서 그 둘은 아래에서 디코더가 블록을 끊는다.
 * ★이 둘은 그 축을 **못 밟는다**: `x87_writes_cwsw` 가 FNCLEX 에 SW 만 주고(그러면
 *   `cw = saved_cw` 라 `unm` 이 안 움직인다) FWAIT 은 아무것도 안 쓴다. */

/* FNCLEX (DB E2) — 예외 플래그를 지운다.  no-wait 이라 보류 #MF 를 안 본다. */
static UINT32 x87_clex_img(jit_cpu_t *c)
{
    UINT8 *gfx = (UINT8 *)0;
    UINT32 r = x87_ctl_enter(c, &gfx);
    if (r != JIT_X87CTL_GO) return r;
    if (!g_x87_probed) x87_probe_silicon();
    if (!g_x87_tramp)  return JIT_X87CTL_BAIL;
    g_x87_tramp[0] = 0xDBu; g_x87_tramp[1] = 0xE2u; g_x87_tramp[2] = 0xC3u;
    {   UINT64 fl = c->rflags;
        x87_exec(gfx, &fl, x87_writes_cwsw(0xDBu, 0xE2u), FALSE); }
    /* ★제어 명령이라 그림자를 안 건드린다 — 그 사실을 여기서 다시 «적지» 않고
     *   같은 함수에 묻는다 (`e`/`ml` 은 그래서 NULL 이어도 안전하다). */
    x87_post_ptrs(c, 0xDBu, 0xE2u);
    x87_patch_internals_if_es(gfx);
    return JIT_X87CTL_GO;
}

/* ── FSETPM (DB E4) · FENI (DB E0) · FDISI (DB E1) — 387+ 에선 **무동작**인 287/8087 제어 명령 ────
 *
 * 게이트(CR0.EM|TS → #NM)만 지나고 아무것도 안 한다.  제어 명령이라 포인터 그림자도 안 건드린다
 * (`x87_is_control` 이 DB E0~E4 를 그렇게 분류한다 — 정본 Bochs 도 `FPU_update_last_instruction` 을 안 부른다).
 * ★Duke3D 의 DOS 확장기가 V86 에서 FSETPM 을 친다 (사용자 관측 2026-09-18).  `x87ctl_nul` 꼴의 넷째~여섯째 멤버. */
JIT_ABI UINT32 jit_helper_x87_nop(jit_cpu_t *c)
{
    UINT8 *gfx = (UINT8 *)0;
    return x87_ctl_enter(c, &gfx);
}

/* ── ★★`FLDCW` · `FNINIT` — CW 를 쓰는 둘 ────────────────────────────────────────
 *
 * ★★위 둘과 갈라 둔 이유(「CW 를 쓰면 언마스크 토글 → `jit_flush_all()` → 블록
 *   중간에 서면 낡은 코드가 돈다」)는 **여기서 해소된다** — 그런데 겹이 아니라
 *   **디코더**가 해소한다: 두 옵코드의 디코드 자리가 `fx->ends_soft` 를 세워
 *   **이 명령까지 하고 블록을 끊는다**.  ∴ 토글 뒤에 도는 코드가 아예 없다.
 *   ★그것이 「블록 종결자 여부는 디코더 소관」의 귀결이다 (사용자 지침 2026-09-10):
 *     명령을 내는 것과 블록을 끊는 것은 **직교**하고, 겹은 둘 중 하나만 진다.
 * ★`x87_exec` 안의 `x87_host_mask_leave` 가 토글을 감지하고 캐시를 비운다 —
 *   그 규칙은 **여기 다시 안 적는다**.
 *
 * FLDCW 는 **대기 명령**이라 보류 #MF 게이트를 진다 (FNINIT 은 no-wait). */
JIT_ABI UINT32 jit_helper_x87_ldcw(jit_cpu_t *c, UINT64 cw)
{
    UINT8 *gfx = (UINT8 *)0;
    UINT32 r = x87_ctl_enter(c, &gfx);
    if (r != JIT_X87CTL_GO) return r;
    if (!g_x87_probed) x87_probe_silicon();
    if (!g_x87_tramp)  return JIT_X87CTL_BAIL;
    /* ★대기 명령 — 보류된 오류를 이 자리가 보고한다 (`ih_x87` 의 같은 게이트). */
    if (jit_fpu_block_mf(c)) return JIT_X87CTL_FAULT;
    /* ★★§x87-chain — 얹혀 있으면 실리콘에 바로 싣는다 (이미지를 거치지 않는다 — 내리고 올리는 왕복이 이 명령의 비용
     *   전부였다).  보류 ES 는 위에서 걸렀으므로 `fldcw`(대기 명령)가 여기서 트랩하지 않는다.  새 CW 가 선 예외를 풀면
     *   실리콘이 ES 를 세우고 다음 waiting op 이 #MF 를 낸다 — 정의 그대로다 (§x87-silicon-trap).
     * ★강제 마스크가 서 있으면(리얼/V86) 이미지 길로: 내려서(CW 가 되돌아간다) 옛 규칙으로 싣고 다시 올린다. */
    {   BOOLEAN relift = FALSE;
        {   /* §x87-always — 늘 얹혀 있다 */
            if (!g_x87_cw_patched) {
                UINT16 v_ = (UINT16)cw;
                __asm__ __volatile__("fldcw %0" : : "m"(v_));
                x87_post_ptrs(c, 0xD9u, 0x2Bu);
                return JIT_X87CTL_GO;
            }
            jit_x87_export(c->hv); relift = TRUE;
        }
        /* ★값은 «자리» 가 이미 읽어 왔다 — 겹은 그것을 트램폴린의 창에 놓는다.
         *   modrm 은 mem-form 규약대로 `[rbx]` 로 고친다: `/5` → 0x28 | 0x03. */
        fx_w16(g_x87_stage, 0, (UINT16)cw);
        g_x87_tramp[0] = 0xD9u; g_x87_tramp[1] = 0x2Bu; g_x87_tramp[2] = 0xC3u;
        {   UINT64 fl = c->rflags;
            x87_exec(gfx, &fl, x87_writes_cwsw(0xD9u, 0x2Bu), FALSE); }
        x87_post_ptrs(c, 0xD9u, 0x2Bu);
        x87_patch_internals_if_es(gfx);
        if (relift) jit_x87_import(c->hv);
    }
    return JIT_X87CTL_GO;
}

/* ── ★env 폼 넷의 겹.  `insn = op | modrm<<8 | opsz<<16`, `ptr` = 피연산자의
 * 호스트 주소 (레시피 9 가 한 페이지 안임을 이미 확인했고 쓰기면 알렸다).  규칙은 위
 * `x87_env_store_buf/load_buf` 그대로 — 정본 `ih_x87` 의 env 갈래와 같은 함수다.
 * ★FLDENV/FRSTOR 는 **대기 명령**이라 보류 #MF 게이트를 진다 (`ih_x87` 의 같은 게이트);
 *   FNSTENV/FNSAVE 는 no-wait.  ★블록은 디코더가 끊는다 (CW 를 쓴다 — FLDCW 와 같다). */
static UINT32 x87_env_img(jit_cpu_t *c, UINT64 insn, UINT64 ptr)
{
    UINT8  *gfx = (UINT8 *)0;
    UINT8   op = (UINT8)insn, modrm = (UINT8)(insn >> 8), opsz = (UINT8)(insn >> 16);
    UINT32  len = 0; BOOLEAN store = FALSE;
    UINT8   buf[108];
    UINT32  r = x87_ctl_enter(c, &gfx);
    if (r != JIT_X87CTL_GO) return r;
    if (!g_x87_probed) x87_probe_silicon();
    if (!g_x87_tramp)  return JIT_X87CTL_BAIL;
    if (!jit_x87_env_form(op, modrm, opsz, &len, &store) || !ptr) return JIT_X87CTL_BAIL;
    if (!store && jit_fpu_block_mf(c)) return JIT_X87CTL_FAULT;    /* 대기 명령의 보류 #MF */
    {   BOOLEAN full = (op == 0xDDu);
        UINT8  *p = (UINT8 *)(UINTN)ptr;
        UINT32  i;
        if (store) {
            x87_env_store_buf(c, gfx, buf, full, opsz == 4u);
            for (i = 0; i < len; i++) p[i] = buf[i];
            if (!jit_x87_stage_commit(c)) return JIT_X87CTL_BAIL;   /* §x87-stage-wb — 걸친 저장 */
        } else {
            for (i = 0; i < len; i++) buf[i] = p[i];
            x87_env_load_buf(c, gfx, buf, full, opsz == 4u);
        }
    }
    x87_patch_internals_if_es(gfx);
    return jit_selfmod_pending() ? JIT_X87CTL_BAIL : JIT_X87CTL_GO;   /* 되쓰기가 지금 블록을 덮었다 — 다 하고 k 로 (C 가 k+1) */
}

/* ★R3 ⓚ — FXSAVE/FXRSTOR m512 (`x87ctl_fxsr` 꼴의 겹).  위임 엔진(`x87_simd`)의 FXSAVE 갈래를
 * 옮겼고 FXRSTOR 는 새로 연다.  둘 다 실리콘을 거친다: 이미지 ↔ 호스트 FPU 스왑(x87_exec) 사이에
 * `fxsave [rbx]` / `fxrstor [rbx]` 를 돌린다 — 저장 바이트가 실기와 같고(FIP 계열 0), 적재는
 * XMM/MXCSR 까지 이미지에 실린다.  ★이 꼴의 계약은 FLUSHED (x87 상주가 없다) — 이미지가 정본이다.
 * ptr 는 해결자가 세운 호스트 주소(512 B, 16 정렬 검사 끝).
 * ★§c1-fxsr (DESIGN-P4-CLASS C1 · 정본 Bochs sse_move.cc FXSAVE/FXRSTOR · SDM) — 호스트 실리콘 (64 비트 · OSFXSR=1)
 *   과 게스트 부품이 다른 자리를 여기서 맞춘다:
 *   · 게이트: CR0.EM 또는 TS → #NM (둘 다 — SDM «#NM If CR0.TS = 1 or CR0.EM = 1»; 예전엔 EM → #UD 였다).
 *   · FXSAVE 는 바이트 0-159 (+ OSFXSR 이면 XMM0-7 = 160-287) 만 쓴다 — 288-511 은 32 비트 모드에서 예약이라 «안 건드린다»
 *     (Bochs «do not touch reserved fields»).  예전엔 512 B 를 통째로 써서 호스트 XMM8-15 · 묵은 staging 이 게스트 메모리에 갔다.
 *     MXCSR 은 OSFXSR 과 무관하게 적힌다 (Bochs) · MXCSR_MASK = 부품 값 (`cpuid_mxcsr_mask` — AMD 호스트는 0x2FFFF).
 *   · FXRSTOR: 이미지의 MXCSR 에 부품 마스크 밖 비트 → #GP(0) (아무것도 안 바꾸고) · OSFXSR=0 이면 XMM 을 안 싣는다
 *     (MXCSR 은 싣는다 — Bochs).  XMM8-15 (288-415) 는 32 비트 게스트에 없다 — 이미지의 것을 지킨다. */
static UINT32 x87_fxsr_img(jit_cpu_t *c, UINT64 insn, UINT64 ptr)
{
    UINT8 modrm = (UINT8)(insn >> 16), rg = (UINT8)((modrm >> 3) & 7u);
    UINT8 *gfx, *p = (UINT8 *)(UINTN)ptr;
    const BOOLEAN osfxsr = (BOOLEAN)((c->cr4 & (1ull << 9)) != 0u);
    UINT8 keep[256];
    if (!c->hv->ops->fpu_area || !p || rg > 3u) return JIT_X87CTL_BAIL;
    if (rg >= 2u) {
        /* ★§c2-mxcsr — LDMXCSR (/2) · STMXCSR (/3) m32.  SSE 게이트 (EM · ¬OSFXSR → #UD · TS → #NM — Bochs BxNoSSE) ·
         *   LDMXCSR 의 부품 마스크 밖 비트 → #GP(0) (호스트 마스크가 아니다 — AMD 는 bit 17 을 받아 준다).  MXCSR 의 정본은
         *   이미지 (XMM/MXCSR 은 상주하지 않는다 — `jit_simd_xmm_enter` 가 명령마다 싣는다). */
        if ((c->cr0 & 0x4ull) || !osfxsr) { jit_raise_fault(6, -1); return JIT_X87CTL_FAULT; }
        if (c->cr0 & 0x8ull) { jit_raise_fault(7, -1); return JIT_X87CTL_FAULT; }
        gfx = c->hv->ops->fpu_area(c->hv);
        if (rg == 2u) {
            const UINT32 v = fx_r32(p, 0);
            if (v & ~cpuid_mxcsr_mask()) { jit_raise_fault(13, 0); return JIT_X87CTL_FAULT; }
            fx_w32(gfx, 24, v);
            return JIT_X87CTL_GO;
        }
        fx_w32(p, 0, fx_r32(gfx, 24));
        if (!jit_x87_stage_commit(c)) return JIT_X87CTL_BAIL;         /* staging 이면 4 B 되쓰기 */
        return jit_selfmod_pending() ? JIT_X87CTL_BAIL : JIT_X87CTL_GO;
    }
    if (c->cr0 & 0xCull) { jit_raise_fault(7, -1); return JIT_X87CTL_FAULT; }   /* EM|TS → #NM */
    if (rg == 1u && (fx_r32(p, 24) & ~cpuid_mxcsr_mask())) { jit_raise_fault(13, 0); return JIT_X87CTL_FAULT; }  /* 예약 MXCSR → #GP(0) */
    if (!g_x87_probed) x87_probe_silicon();
    if (!g_x87_tramp)  return JIT_X87CTL_BAIL;
    gfx = c->hv->ops->fpu_area(c->hv);
    g_x87_tramp[0] = 0x0Fu; g_x87_tramp[1] = 0xAEu;
    g_x87_tramp[2] = (UINT8)(rg == 0u ? 0x03u : 0x0Bu);         /* fxsave/fxrstor [rbx] */
    g_x87_tramp[3] = 0xC3u;
    if (rg == 1u) {
        if (p != g_x87_stage) __builtin_memcpy(g_x87_stage, p, 512);
        __builtin_memcpy(keep, gfx + 160, 256);                  /* XMM0-15 — 아래에서 고를 것을 되돌린다 */
    }
    {   UINT64 fl = c->rflags;
        (void)x87_exec(gfx, &fl, 0u, FALSE); }
    if (rg == 0u) {
        const UINT32 n = osfxsr ? 288u : 160u;
        fx_w32(g_x87_stage, 28, cpuid_mxcsr_mask());
        if (p != g_x87_stage) __builtin_memcpy(p, g_x87_stage, n);   /* staging 이면 이미 제자리 */
        else if (g_x87_wb_len > n) g_x87_wb_len = n;                 /* 되쓰기는 쓴 바이트만 */
        if (!jit_x87_stage_commit(c)) return JIT_X87CTL_BAIL;         /* §x87-stage-wb — 걸친 저장 */
    } else {
        if (!osfxsr) __builtin_memcpy(gfx + 160, keep, 128);         /* OSFXSR=0: XMM0-7 은 그대로 */
        __builtin_memcpy(gfx + 288, keep + 128, 128);                /* XMM8-15 는 32 비트 게스트에 없다 */
    }
    x87_patch_internals_if_es(gfx);
    return jit_selfmod_pending() ? JIT_X87CTL_BAIL : JIT_X87CTL_GO;   /* 되쓰기가 지금 블록을 덮었다 — 다 하고 k 로 (C 가 k+1) */
}

/* FNINIT (DB E3) — 이미지를 초기값으로.  no-wait 이라 보류 #MF 를 안 본다.
 * ★포인터 그림자를 «지운다» — 그 규칙도 `x87_post_ptrs` 안에 있다. */
static UINT32 x87_init_img(jit_cpu_t *c)
{
    UINT8 *gfx = (UINT8 *)0;
    UINT32 r = x87_ctl_enter(c, &gfx);
    if (r != JIT_X87CTL_GO) return r;
    if (!g_x87_probed) x87_probe_silicon();
    if (!g_x87_tramp)  return JIT_X87CTL_BAIL;
    g_x87_tramp[0] = 0xDBu; g_x87_tramp[1] = 0xE3u; g_x87_tramp[2] = 0xC3u;
    {   UINT64 fl = c->rflags;
        x87_exec(gfx, &fl, x87_writes_cwsw(0xDBu, 0xE3u), FALSE); }
    x87_post_ptrs(c, 0xDBu, 0xE3u);
    x87_patch_internals_if_es(gfx);
    return JIT_X87CTL_GO;
}

/* FWAIT (9B) — 보류된 x87 오류를 «여기서» 보고한다.  그 밖에 하는 일이 없다
 * (트램폴린도 안 쓴다).
 * ★게이트가 다르다: FWAIT 은 **CR0.EM 과 무관**하고 `MP && TS` 일 때만 #NM 이다
 *   (SDM; 정본도 같다 — 86Box `opWAIT`: `if ((cr0 & 0xa) == 0xa) x86_int(7)`).
 * ★#MF 는 `jit_fpu_block_mf` 가 든다 — JIT 을 위해 이미 쓰인 그 규칙이고, 배달
 *   불가(리얼/V86)면 스스로 note 를 남기고 FALSE 를 준다 (= 그냥 진행). */
/* ★§xmm-r3 — FWAIT · FNCLEX 게이트는 XMM 을 안 쓰는 코드 (general-regs-only) 이고 상주 XMM 을 «흔한 길» 에서 안 내린다:
 *   FWAIT = 보류 없음 (실리콘의 SW 에 ES 없음) · FNCLEX = 상주 중 · CW 덧씌움 없음 → 호스트에서 `fnclex` 한 줄 (게스트 x87 이
 *   얹혀 있으니 같은 일이다 — 이미지 길도 트램폴린으로 같은 명령을 돈다).  그 밖 (폴트 · #MF · 이미지 길) 은 먼저 내린다.
 *   호출 스텁은 이 둘에 asm 가드를 안 붙인다 (`jit_emit_call_stub_body` 의 xg). */
JIT_ABI JIT_GRO UINT32 jit_helper_x87_wait(jit_cpu_t *c)
{
    if (!c->hv->ops->fpu_area) return JIT_X87CTL_BAIL;
    if ((c->cr0 & 0xAull) != 0xAull) {   /* §x87-always — 실리콘이 정본 */
        UINT16 sw;
        __asm__ __volatile__("fnstsw %0" : "=m"(sw));
        if (g_x87_cw_patched && (sw & ~g_x87_cw_patch & X87_SW_EXC_FLAGS)) sw |= (UINT16)(X87_SW_ES | X87_SW_B);   /* x87_cur_sw 와 같은 식 */
        if (!(sw & X87_SW_ES)) return JIT_X87CTL_GO;
    }
    jit_xmm_guard_active((UINT64)(UINTN)__builtin_return_address(0));   /* GRO 함수 — clobber 가 필요 없다 (컴파일러가 XMM 을 못 든다) */
    if ((c->cr0 & 0xAull) == 0xAull) {
        c->rflags |= (1ull << 16);              /* fault-class RF assert */
        jit_raise_fault(7, -1);                 /* #NM — 오류코드 없음 */
        return JIT_X87CTL_FAULT;
    }
    if (jit_fpu_block_mf(c)) return JIT_X87CTL_FAULT;   /* #MF 를 예약했다 */
    return JIT_X87CTL_GO;
}

/* ══ ★★이미지를 직접 읽고 쓰는 겹 넷의 입구 ══════════════════════════════════════════
 *
 * §x87-always — 창 안에서 게스트 x87 은 늘 실리콘에 얹혀 있다.  이 넷(FNCLEX · FNINIT · env 폼 · FXSAVE/FXRSTOR)은 규칙이
 * fxsave 이미지와 트램폴린(`x87_exec`) 위에 서 있으므로, 이미지로 내보내고 일한 뒤 다시 들여온다 — 방출 코드가 «내려 달라»
 * 는 계약을 지지 않는다.  폴트·못 냄으로 끝나도 들여온다: 블록이 그 뒤를 계속 돌 수도 있다. */
static BOOLEAN x87_img_begin(jit_cpu_t *c)
{
    if (!c->hv->ops->fpu_area) return FALSE;
    jit_x87_export(c->hv);
    return TRUE;
}
static void x87_img_end(jit_cpu_t *c, BOOLEAN lifted)
{
    if (lifted) jit_x87_import(c->hv);
}
JIT_ABI JIT_GRO UINT32 jit_helper_x87_clex(jit_cpu_t *c)
{
    if (c->hv->ops->fpu_area && !(c->cr0 & 0xCull) && !g_x87_cw_patched) {   /* §xmm-r3 — 흔한 길 */
        __asm__ __volatile__("fnclex" ::: "memory");
        return JIT_X87CTL_GO;
    }
    jit_xmm_guard_active((UINT64)(UINTN)__builtin_return_address(0));
    BOOLEAN l_ = x87_img_begin(c); UINT32 r_ = x87_clex_img(c); x87_img_end(c, l_); return r_;
}
JIT_ABI UINT32 jit_helper_x87_init(jit_cpu_t *c)
{ BOOLEAN l_ = x87_img_begin(c); UINT32 r_ = x87_init_img(c); x87_img_end(c, l_); return r_; }
JIT_ABI UINT32 jit_helper_x87_env(jit_cpu_t *c, UINT64 insn, UINT64 ptr)
{ BOOLEAN l_ = x87_img_begin(c); UINT32 r_ = x87_env_img(c, insn, ptr); x87_img_end(c, l_); return r_; }
JIT_ABI UINT32 jit_helper_x87_fxsr(jit_cpu_t *c, UINT64 insn, UINT64 ptr)
{ if ((((UINT8)(insn >> 16) >> 3) & 7u) == 7u) return JIT_X87CTL_GO;      /* §clflush — 검사는 포인터 해결이 끝냈다 · 할 일 없음 */
  BOOLEAN l_ = x87_img_begin(c); UINT32 r_ = x87_fxsr_img(c, insn, ptr); x87_img_end(c, l_); return r_; }
