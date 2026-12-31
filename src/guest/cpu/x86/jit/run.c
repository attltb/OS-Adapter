/*
 * guest/cpu/x86/jit/run.c — the run driver of the JIT CPU (docs/cpu/DESIGN-JIT.md).
 *
 * Contents: the run-state + vm_ops vtable + public API (jit_ops_init /
 * jit_run / jit_set_*), the CPU load/store marshalling, IRQ + protected-
 * mode/V86 exception delivery, the PM segment-descriptor walk (region C), the
 * jit_run loop that DRIVES the JIT (jit/jit.c) and hands uncovered ops to the
 * VM.  Decode is Zydis; execute is the JIT (jit/handlers.c scalar leaves).
 */
#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "guest/cpu/x86/jit/jit_engine.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/cpu/x86/jit/jit_internal.h"  /* shared decode vocab + de-static'd cross-file handles */
#include "guest/cpu/x86/cpu_mode.h"          /* cpu_mode_t / cpu_mode_current — mode SSOT (DESIGN-CPU-BACKEND) */
#include "guest/cpu/x86/cpu_backend.h"        /* cpu_backend_t / g_jit_backend — JIT engine behind the roster vtable */
#include "tools/timer.h"                      /* timer_hw_jit_signal — JIT enter/leave preempt bracket */
#include "guest/command.h"
#include "guest/cpu/x86/vm/vcpu.h"      /* vcpu_handle_exit — canonical VMEXIT dispatcher (mv_hv_replay) */
#include "guest/cpuid/cpuid.h"
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "fs/meta.h"            /* meta_log_flush — bare-metal jit post-mortem */
#include "tools/debug/config.h" /* DEBUG_META_LOG */
#include "guest/pic/pic.h"
#include "guest/irq/intc.h"   /* §intc (A3) — the 8259 or the local APIC */
#include "guest/sound/sb16.h"   /* sb16_debug_snap — PMF-CENSUS audio-activity line */
#include "guest/disk/ata.h"      /* ata_debug_snap  — PMF-CENSUS CD-activity line */
#include "guest/debug/irqev.h"   /* irqev_dlv — comprehensive IRQ/PIC event ring */
#include "guest/debug/blkring.h" /* §prot-watch 채집 · 덤프 — 기록은 블록 머리 스텁 (jit.c) */
#include "guest/debug/trap.h"   /* 통합 트랩 gcount 스케줄러 (icount) — DESIGN-TRAP §5 */
#include "guest/smm.h"        /* smm_rsm — software SMM exit under jit (ih_rsm) */
#include "ui/ui.h"           /* ui_is_guest_paused — §2.8 boundary pause poll */
#include "vm.h"              /* vm_reset_pending — in-jit HLT housekeeping */
#include "host/event.h"      /* host_poll_events / host_wait_for_event — pivot host-event drain */
#include "tools/serial.h"
#include "tools/pmm.h"
#include "tools/tsc.h"
#include "guest/cpu/x86/cpu_clock.h"      /* cpu_clock · cpu_pace_cycles — §loop-self */
#include "guest/cpu/x86/timing/cpu_timing.h"   /* cpu_timing_ev_t — §pacer 사건 비용 */
#include "guest/cpu/x86/msr_emu.h"        /* msr_emu_owns — §msr-handoff */
#include "tools/debug/checkpoint.h"   /* checkpoint_break — TEST-mode gap halt */
#include "tools/debug/breakpoint.h"   /* bp_set/bp_clear — sweep fault-delivery stop */
#include "tools/debug/codepatch_bp.h" /* cpbp_* — TF/DR-free single-step for the snapshot differ */
#include "tools/snapshot.h"           /* snapshot_save_mem / snapshot_mem_equal — diff comparator */
#include "cpu.h"
#include <Zydis/Zydis.h>
#include "guest/cpu/x86/jit/jit_emit.h"  /* bounded x86-64 encoder for the JIT */
#include <stdlib.h>
#include <stddef.h>          /* offsetof — JIT register-file displacements */
#include <unistd.h>
#include "guest/debug/jitrr.h"   /* JIT_RECORD/REPLAY */


/* Set by the timer backend's preempt-signal handler (timer_timerfd.c) when a
 * timer deadline / bsp_kick fires while jit_run is executing (the signal is
 * made deliverable around jit_run via timer_hw_jit_signal).  The hot loop
 * checks this each boundary and, when set, polls the host event set — draining
 * the timerfd wheel (fills the PIC IRR) and evdev/SDL input — then vectors any
 * pending guest IRQ. */
extern volatile int g_jit_exit;



/* hw_state blob field offsets — MIRROR src/vmx.c BUF_OFF_*.  The differential's
 * field-aware masking (DR6 single-step BS artifact, RFLAGS undefined-flag
 * don't-care §5.3) is therefore VMX-layout-specific; on SVM the blob is a VMCB
 * image with a different layout and these carve-outs would land on the wrong
 * bytes.  The sweep is a dev harness exercised on the VMX (Intel KVM) host. */
#define HWBUF_OFF_DR7     0x160
#define HWBUF_OFF_DR6     0x168
#define HWBUF_OFF_RFLAGS  0x170
/* Guest fxsave appended at 0x200 (hw v5).  MXCSR_MASK (fxsave+0x1C) is a
 * read-only CPU-supplied constant, not guest state: the CPU fills it on the
 * first fxsave after reset, so an jit step (no VMRUN) vs a native step
 * (VMRUN fills it) legitimately diverges on the very first diff of a boot.
 * §5.3 don't-care — exclude it from the comparison. */
#define HWBUF_OFF_MXCSR_MASK  (0x200 + 0x1C)

#define JIT_MAX_STEP 4096u   /* safety cap on one JIT window — 디스패치 반복 수 (명령 수 계수는 갔다; 반복 ≥ 1 명령이라 상한은 그대로 상한이다) */

/* (jit_run 의 종료 사유 jit_exit_t 는 jit_engine.h — 반환값으로 vcpu 에 올라간다.)  The per-reason yield log is
 * decided AFTER the loop from g_exit_reason — FALLBACK ([jit-gap] already logged) / WINDOW_CAP (normal cap) /
 * NONE produce no log; the rest map to their yield string. */
/* HLT wake spin bound: how long the in-jit halt waits for the host timer ISR
 * to raise the wake IRQ before yielding to the VM's (robust) vmrun halt instead
 * of busy-spinning forever.  Used only by the oracle/one-shot path that cannot
 * open a host window (no host-timing); the sustained path uses a real host HLT
 * with no cap (see ih_hlt's idle loop).
 * ★**시간**으로 잰다 — 반복 수로 재면 캡이 루프 몸의 길이에 달린다.  몸이 ns 단위라
 *   반복 수 캡은 ≈0.5 ms 밖에 안 되고, tcpuirq hlt_noshad(스파크 1 ms)가 HLT «안에서»
 *   못 깨어난다. */
#define JIT_HLT_SPIN_CAP_US 10000u

static vm_exec_mode_t g_mode      = VM_EXEC_NATIVE;
static BOOLEAN        g_enter_req = FALSE;

ZydisDecoder   g_dec16, g_dec32;  /* de-static: shared with jit/decode.c (extern in jit_internal.h) */
static BOOLEAN        g_dec_ready = FALSE;
int            g_last_mnemonic = ZYDIS_MNEMONIC_INVALID;
/* Last-decoded-instruction shape, captured alongside g_last_mnemonic so the
 * [jit-gap] log can disambiguate same-mnemonic sub-cases (e.g. near vs far
 * JMP, 16- vs 32-bit operand, reg vs mem vs far-ptr operand). */
static UINT8          g_last_branch_far = 0;
static UINT8          g_last_opw        = 0;
static UINT8          g_last_op0_kind   = 0;   /* LOP_* of operand 0 */
/* Which return-FALSE branch jit_deliver_intr_pm last took, so the [jit-gap]
 * log can name WHY an INT n (or boundary IRQ) fell back to the VM.  Dev tool for
 * the Win31 gap-closing campaign — set at every FALSE site, and to IPMF_OK on the
 * two success returns.  Only meaningful when the fallback insn is INT-family. */
enum {
    IPMF_OK = 0,             /* delivered in-jit (returned TRUE) */
    IPMF_IDT_LIMIT,          /* vec*8 beyond IDTR limit → #GP(vec) */
    IPMF_IDT_PAGED,          /* IDT gate slot not mapped (paged IDT) */
    IPMF_GATE_NP,            /* gate P=0 → #NP */
    IPMF_GATE_TYPE,          /* task gate / non-gate type → VM */
    IPMF_GATE_DPL,           /* INT n, gate DPL < CPL → #GP */
    IPMF_CS_WALK,            /* target CS descriptor walk failed */
    IPMF_CS_DPL,             /* target CS DPL > CPL (less privileged) → #GP */
    IPMF_OFF_LIMIT,          /* entry offset beyond target CS limit → #GP */
    IPMF_SAME_STACK_PROBE,   /* same-priv: frame slot probe (#PF/#SS) */
    IPMF_SAME_ERR_PROBE,     /* same-priv: error-code slot probe */
    IPMF_INTERPRIV_NONZERO,  /* inter-priv target ring != 0 (only ring-0 modeled) */
    IPMF_TSS_STACK,          /* TSS SS0:ESP0 read failed / unmodeled TSS */
    IPMF_SS_WALK,            /* ring-0 SS descriptor walk failed */
    IPMF_SS_DPL,             /* ring-0 SS.DPL != new CPL */
    IPMF_SS_RPL,             /* ring-0 SS.RPL != new CPL */
    IPMF_STACK_PAGED,        /* inter-priv frame slot not mapped (paged stack) */
};
static int            g_intr_pm_reason = IPMF_OK;
static const char *const g_ipmf_name[] = {
    "ok", "idt_limit", "idt_paged", "gate_np", "gate_type", "gate_dpl",
    "cs_walk", "cs_dpl", "off_limit", "same_stack_probe", "same_err_probe",
    "interpriv_nonzero", "tss_stack", "ss_walk", "ss_dpl", "ss_rpl", "stack_paged",
};
UINT64         g_undef_flags = 0;  /* RFLAGS bits the last jit insn
                                           * leaves architecturally undefined
                                           * (don't-care in the differential) */
UINT32         g_mv_lastcnt = 0;   /* masked shift/rotate/double-shift count of the
                                           * last such jit insn — for the no-undefined
                                           * inventory's [mv-seed] count correlation (SHLD/SHRD
                                           * AF·OF are count-dependent).  -1 sentinel cleared. */
UINT32         g_mv_lastimm = 0;   /* last AAD/AAM imm8 — BCD RE: AAD AF/CF/OF source
                                           * needs the multiplier operand.  -1 sentinel. */

vm_exec_mode_t jit_mode(void) { return g_mode; }
void    jit_request_enter(void) { g_enter_req = TRUE; }
BOOLEAN jit_consume_enter_request(void)
{
    BOOLEAN r = g_enter_req;
    g_enter_req = FALSE;
    return r;
}

/* Sustained JIT mode (§5 step "sustained").  When on, vcpu_run prefers
 * jit_run every iteration and only drops to a single VM step per fallback —
 * the hot loop runs on the JIT (IOIO/MMIO storm gone) while gaps and IRQ
 * delivery go through the normal VM path.  Manual toggle for now (the §2.2
 * automatic VMEXIT-rate trigger is increment 4). */
static BOOLEAN g_sustained = FALSE;
void    jit_set_sustained(BOOLEAN on) { g_sustained = on; }
/* TEST mode (runtime-armed: chk-cmd jit-testmode / KVM_TESTCPU_*): pure JIT,
 * NO VM step ever.  jit_run loops continuously; on a coverage gap it reports
 * "[test-gap]" and returns; vcpu_run HALTS (checkpoint_break) instead of a VM step, so the
 * tester sees exactly what is unimplemented.  No HV↔jit switching. */
static BOOLEAN g_test_mode = FALSE;
void    jit_set_test_mode(BOOLEAN on)
{
    g_test_mode = on;
    jit_no_undef_refresh();
}
BOOLEAN jit_in_test_mode(void)        { return g_test_mode; }
BOOLEAN jit_in_sustained(void)        { return g_sustained; }

/* ══ §no-undef — 미정의 비트를 HV 와 같게 (methodology pillar 3) ══════════════════════════════
 *
 * markverify 는 표지 사이 전체 스냅샷을 **모든 비트** 무관용으로 비교한다.  아키텍처 미정의 비트(MUL 뒤 AF 등)와
 * 구현 정의 예약 비트(DR7 비트 11 — Bochs 는 두고 AMD 실리콘은 지운다)는 JIT 과 HV(= 호스트 실리콘 = 오라클의
 * 정답)가 정당하게 갈린다.  시험에서 가리면 파생 거짓 양성(그 비트를 쌓는 PUSHF · 옮기는 MOV …)만 는다.  그래서
 * 이 모드가 켜지면 그 비트를 HV 와 **비트 단위로 같게** 내고, 비교는 정의된 갈림(진짜 결함)만 보고한다.
 *
 * ★실행 노브다 (빌드 상수였다): 안 주면 검증이 무장된 동안만 켜고(markverify · test-mode — 검증에서 노브를
 *   빠뜨릴 수 없게), `JIT_NO_UNDEFINED=1` 이면 언제나 켜고, `=0` 이면 검증 중에도 끈다 — 평소 판(nu=0)을
 *   캠페인으로 태우는 길이다 (네이티브 판의 미정의 비트는 HV 와 같은 실리콘 값이라 거짓 실패가 없다).  실기 게스트가 이 모드에서만 옳게 돈다면 그 비트의
 *   규격 읽기가 틀린 것이니 무조건 동작으로 올린다.
 * ★번역 쪽은 이 값에 따라 갈리는 꼴을 번역 시점의 값으로
 *   고른다.  그래서 값이 바뀌면 이미 구운 번역을 버린다 (`dcache_flush` — O(1) 에포크, 실행 중에 불러도 안전). */
BOOLEAN g_jit_no_undef;
BOOLEAN g_jit_null_clears;                          /* §null-clr — jit_engine.h */
static int g_no_undef_env = -1;
void jit_no_undef_refresh(void)
{
    extern UINT8 jit_in_markverify(void);
    if (g_no_undef_env < 0) {
        const char *e = getenv("JIT_NO_UNDEFINED");
        g_no_undef_env = (e && *e) ? (*e != '0' ? 1 : 0) : 2;      /* 2 = 안 줬다 (검증 무장을 따른다) */
    }
    BOOLEAN on = (BOOLEAN)(g_no_undef_env == 2 ? (g_test_mode || jit_in_markverify()) : g_no_undef_env);
    {   extern BOOLEAN g_jit_shell_poison;          /* §novar 검증판 — 검증 무장이면 언제나 (노브와 무관) */
        g_jit_shell_poison = (BOOLEAN)(g_test_mode || jit_in_markverify()); }
    static BOOLEAN told;                         /* 첫 부름은 값이 안 바뀌어도 상태를 한 줄 남긴다 */
    BOOLEAN changed = (BOOLEAN)(on != g_jit_no_undef);
    if (!changed && told) return;
    told = TRUE;
    g_jit_no_undef = on;
    {   static int host_nscb = -1;                   /* §null-clr — 호스트 CPUID 8000_0021 EAX[6] NullSelectorClearsBase */
        if (host_nscb < 0) {
            UINT32 a = 0, b, cx, d;
            __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(cx), "=d"(d) : "a"(0x80000000u), "c"(0u));
            host_nscb = 0;
            if (a >= 0x80000021u) {
                __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(cx), "=d"(d) : "a"(0x80000021u), "c"(0u));
                host_nscb = (int)((a >> 6) & 1u);
            }
        }
        g_jit_null_clears = (BOOLEAN)(on && host_nscb); }
    if (changed) dcache_flush();
    serial_printf("[jit] §no-undef %s (JIT_NO_UNDEFINED=%s · test-mode %d · markverify %d)%s\n",
                  on ? "켜짐" : "꺼짐", g_no_undef_env == 2 ? "-" : (g_no_undef_env ? "1" : "0"),
                  (INT64)g_test_mode, (INT64)jit_in_markverify(), changed ? " — 번역을 버린다" : "");
}
BOOLEAN jit_no_undefined(void)
{ return g_jit_no_undef; }


/* Bisection harness: auto-switch from sustained JIT to full hypervisor
 * after the JIT has executed g_bisect_budget instructions.  If the run
 * then completes (screen paints), the corrupting jit instruction lies AFTER
 * the budget; if it stays stuck, AT or BEFORE.  Binary-searching the budget
 * localizes the instruction the resync oracle structurally cannot catch.
 * 0 = disabled.  JIT_BUDGET=N / chk-cmd jit-budget N (set at the pre-run break). */
UINT64 g_bisect_budget   = 0;    /* 0 = disabled (JIT_BUDGET / chk-cmd jit-budget) */
/* The budget has been reached and the handoff taken.  Only the
 * spent-budget REFUSAL keys off this (jit.c) — the budget stays armed so its
 * block-per-burst chaining discipline keeps holding.  See the handoff site. */
BOOLEAN g_bisect_done    = FALSE;
/* ★★§xcount — «정확한 게스트 명령 수» 는 브릿지 하나로만 난다 (2026-09-21, 사용자 결정).
 *
 * 체인 인라이닝(직접 엣지·블록 안 되돌기) 뒤로 C 가 세는 블록 커밋 인덱스 `n` 은 «커밋 수의
 * 합» 이지 실행 수가 아니다 — 블록 안에서 100 만 번 도는 5 명령 루프를 5 로 센다(실측: 예산 2 G 가
 * 1.39 G 로 찍혔다).  정확한 수는 명령마다 카운터를 깎는 코드가 있어야만 나오고 그건 성능 비용이라
 * **노브 없으면 0 바이트** 다.  무장은 «좌표» 가 필요한 노브만: 이분 예산(`JIT_BUDGET`) · TRAP gcount·eip 조건 · `JIT_RECORD/REPLAY` · 일반 `JIT_GCOUNT=1`.
 *
 * 기구: `jit_cpu_t.budget_left` 를 JIT 브릿지(§ibridge — jit.c `jit_build_ibridge`)가 명령마다 1 깎고 0 이면
 * 그 명령 «앞» 에서 깨끗이 나온다.  정확한 실행 수 = `g_xcount_base − budget_left`.  예산이 없으면
 * base = 2^62 (사실상 안 닿는다); 예산 N 이면 base = N 이라 0 = 정확히 N 번째 앞.  핸드오프 뒤엔 카운터를 2^62 로 다시 채우고 base 를 그만큼 올려 수가 이어진다.
 * `g_jit` 는 상주다(Stage2): 게스트 레지스터만 버스트마다 새로 실리고 budget_left 는 g_jit.cpu 에
 * 지속.  진실은 g_jit.cpu.budget_left 하나 — 홈 캐시(옛 g_budget_left) 없음.
 * 무장되면 `jit_gcount()` 가 이 값(`base − budget_left`)을 «계산해» 돌려준다 — 좌표 소비자(주입·irqev·strand)가 정확해진다.  ★jit_gcount() 캐시는 없앴다(2026-09-22): budget_left 하나가 원천. */
UINT64  g_xcount_base = 0;
BOOLEAN g_xcount_on   = FALSE;
/* ★§xcount-again — 같은 사실의 dword 판.  REP 류의 `again`(명령 머리로 되돌기)은 브릿지를
 * 안 지나므로, 무장된 판에서는 `again` 이 스스로 예산을 한 번 깎는다 (jit_fast.inc).
 * 없으면 되돌기가 «한 명령» 인지 «여러 명령» 인지를 초인종이 정한다: 초인종이 서서 조기
 * 종료하면 다시 들어올 때 브릿지가 또 센다 — 호스트 타이밍이 gcount 에 섞인다 (실측: 같은
 * 게스트 흐름이 POST 의 한 구간에서 97 ↔ 180 635 로 갈렸다). */
volatile UINT32 g_xcount_arm32 = 0;
/* §jit-resident — JIT 엔진의 상주 cpu (버스트마다 새로 만들지 않는다).  HV↔JIT
 * 핸드오프는 «게스트 레지스터만» 새로 실어 넘기고, JIT 사유 상태(budget_left 등)는
 * 여기 지속. */
static jit_vcpu_t g_jit;
jit_cpu_t *jit_main_cpu(void) { return &g_jit.cpu; }   /* §mode-g — 루프 머리에서 페이서 자리를 당긴다 */
const UINT64 *jit_fam_counts(void) { return g_jit.fam_count; }   /* §fam-count — 보고용 (jit.c 통계 타이머) */
#define XCOUNT_BIG (1ull << 62)
extern UINT32 g_jit_glue_extra;  /* jit.c §insn-bound — 브릿지 몫 */
void jit_xcount_arm(UINT64 budget)
{
    g_xcount_on      = TRUE;
    g_xcount_arm32   = 1u;
    g_xcount_base    = budget ? budget : XCOUNT_BIG;
    g_jit.cpu.budget_left = g_xcount_base;   /* 상주 엔진에 직접 (홈 없음) */
    g_jit_glue_extra = 192u;
}
/* 전환 뒤: 카운터를 다시 채우되 수는 잇는다 (base += 새 충전량 − 남은 것). */
static void xcount_refill(UINT64 *left)
{
    g_xcount_base += XCOUNT_BIG - *left;
    *left = XCOUNT_BIG;
}
static inline UINT64 xcount_exact(UINT64 left) { return g_xcount_base - left; }
void jit_set_budget(UINT64 n)
{
    g_bisect_budget = n;
    trap_gcount_set_bisect(n);            /* ★같은 gcount 큐에 이벤트로 흡수 (icount 와 병합) */
    jit_xcount_arm(trap_gcount_first());  /* min(icount 목표들, bisect) 부터 무장 */
}



#ifdef JIT_SPEEDTEST
/* Whole-system speed probe over a continuous execution window, counting BOTH
 * VM-stepped and JIT-executed instructions (jit_gcount() is bumped for both), so
 * the JIT on/off A/B is apples-to-apples.  g_spd_g0 == ~0 means "window not
 * started" (reset on any gap: re-entry after a VM step / HLT wait). */
static UINT64 g_spd_g0 = ~0ull; /* jit_gcount() at the window's start (~0 = unstarted) */
static UINT64 g_spd_t0 = 0;     /* raw TSC at the window's start                    */
static UINT64 g_spd_cn0 = 0;    /* g_jit_cyc_native at the window's start           */
static UINT64 g_spd_cx0 = 0;    /* g_jit_cyc_xlate  at the window's start           */
static UINT64 g_spd_cd0 = 0;    /* g_jit_cyc_decode at the window's start           */
static UINT64 g_spd_ce0 = 0;    /* g_jit_cyc_emit   at the window's start           */
static UINT64 g_spd_cp0 = 0;    /* g_jit_cyc_place  at the window's start           */
static UINT64 g_spd_ck0 = 0, g_spd_cr0 = 0, g_spd_ca0 = 0;   /* §speed-emit — pick / res / acc */
extern UINT64 g_jit_cyc_pick, g_jit_cyc_res, g_jit_cyc_acc;
extern UINT64 g_jit_cyc_acc_head, g_jit_cyc_acc_tail, g_jit_cyc_acc_slow, g_jit_cyc_acc_back;
static UINT64 g_spd_ch0 = 0, g_spd_ct0 = 0, g_spd_cs0 = 0, g_spd_cb0 = 0;
#endif
static int    g_exit_reason = JIT_EXIT_NONE;   /* jit_run loop exit reason */

/* Universal "break the jit flow" request (a VM_EXIT analog).  g_jit_exit
 * (timer_timerfd.c) is the async doorbell — set it and the fast loop (per-insn
 * AND JIT chain) drops to jit_service_exit_request() at its next boundary.
 * The flag carries no reason; g_jit_exit_reason is the OPTIONAL termination
 * code stamped by jit_request_exit() (0 = a soft preempt/IRQ drain that just
 * resumes).  Set the reason BEFORE the flag so a loop that observes the flag
 * always sees the matching reason.  (g_jit_exit is extern'd at the top.) */
static volatile int g_jit_exit_reason = JIT_EXIT_NONE;

/* JIT I/O side-exit signal.  An IN/OUT that runs mid-block but must hand back to
 * the jit boundary (a pending IRQ/event) commits the insn (returns done=k+1)
 * and sets this flag.  done<ninsn would otherwise classify as STEP_FALLBACK — but
 * STEP_FALLBACK means ONLY "the hypervisor must execute this instruction", which
 * is wrong here: the OUT already executed and RIP is advanced to the next insn.
 * The flag lets jit_run_one classify this as a clean early block-end (STEP_OK, not
 * chainable) so the dispatcher services g_jit_exit at its boundary and re-enters
 * the JIT — mirroring a no_chain branch terminator — instead of bouncing one
 * perfectly JIT-able instruction through the VM.  Set by JIT-emitted code; cleared
 * before each block run and read right after (single-threaded jit window). */
volatile int g_jit_side_exit = 0;

void jit_request_exit(int reason)
{
    g_jit_exit_reason = reason ? reason : JIT_EXIT_REQUESTED;
    g_jit_exit = 1;
}

/* ---- IRQ/exception causal event ring (PM IRQ freeze 진단 인프라) ----------
 * Per-event ring of the JIT's delivery / IRET / LGDT-LIDT events plus
 * the VM's exception intercepts, gcount-tagged for causal order.  One-shot
 * dump on the delivery-failure signature: a #GP whose error code has the IDT
 * bit set ((vec<<3)|2) means EVENT DELIVERY itself failed at an IDT gate
 * (SDM) — the machine state was already corrupt when the VM tried to inject.
 * The ring shows the chain that got there; the state dump shows WHICH state
 * broke (stale/garbage IDTR → migration suspect; sane IDTR → delivery or
 * guest-handler suspect).  [[feedback_event_buffer_for_race_debug]] */
#define IRQDBG_N 64u
typedef struct {
    UINT8  kind;                 /* 1=pm-dlv 2=v86-dlv 3=real-dlv 4=iret-same
                                  * 5=iret-outer 6=iretd-v86 8=vm-exc 9=lgdt/lidt */
    UINT8  vec;
    UINT16 aux;                  /* dlv: idtr.limit / vm-exc: err / dtr: limit */
    UINT32 fcs, fip, tcs, tip;   /* from/to CS:IP (dtr: tip=new base) */
    UINT64 gcount;
} irqdbg_ent_t;
BOOLEAN g_dtr_dirty = FALSE;  /* LGDT/LIDT ran jit'd: GDTR/IDTR must migrate back */
BOOLEAN g_ldttr_dirty = FALSE; /* LLDT/LTR ran jit'd: LDTR/TR must migrate back */
/* IRQ-delivery causal ring (fires a one-shot dump on a #GP-during-delivery
 * signature).  Pure diagnostic → folded into DEBUG_IRQEV: compiled out (no
 * buffer, no recording, no dump) unless armed. */
#if DEBUG_MODE >= 1 && DEBUG_IRQEV
static irqdbg_ent_t g_irqdbg[IRQDBG_N];
static UINT32 g_irqdbg_w = 0;
static UINT8  g_irqdbg_fired = 0;
void irqdbg_rec(UINT8 kind, UINT8 vec, UINT16 aux,
                       UINT32 fcs, UINT32 fip, UINT32 tcs, UINT32 tip)
{
    irqdbg_ent_t *e = &g_irqdbg[g_irqdbg_w++ & (IRQDBG_N - 1u)];
    e->kind = kind; e->vec = vec; e->aux = aux;
    e->fcs = fcs; e->fip = fip; e->tcs = tcs; e->tip = tip;
    e->gcount = jit_gcount();
}
static void irqdbg_dump(vcpu_t *v, UINT32 err)
{
    static const char *const kn[10] = { "?", "pm-dlv", "v86-dlv", "real-dlv",
        "iret-same", "iret-outer", "iretd-v86", "?", "vm-exc", "lgdt/lidt" };
    serial_printf("[irqdbg] TRIGGER #GP err=%x — IDT-referencing error code = "
                  "event delivery itself faulted; dumping causal ring + state\n",
                  (UINT64)err);
    UINT32 n = g_irqdbg_w < IRQDBG_N ? g_irqdbg_w : IRQDBG_N;
    for (UINT32 i = g_irqdbg_w - n; i != g_irqdbg_w; i++) {
        const irqdbg_ent_t *e = &g_irqdbg[i & (IRQDBG_N - 1u)];
        serial_printf("[irqdbg]  %a vec=%x aux=%x from=%x:%x to=%x:%x g=%d\n",
                      kn[e->kind < 10 ? e->kind : 0], (UINT64)e->vec,
                      (UINT64)e->aux, (UINT64)e->fcs, (UINT64)e->fip,
                      (UINT64)e->tcs, (UINT64)e->tip, e->gcount);
    }
    vm_seg_t idtr = vcpu_seg(v, VM_SEG_IDTR), gdtr = vcpu_seg(v, VM_SEG_GDTR);
    vm_seg_t tr   = vcpu_seg(v, VM_SEG_TR);
    vm_seg_t cs   = vcpu_seg(v, VM_SEG_CS),   ss   = vcpu_seg(v, VM_SEG_SS);
    serial_printf("[irqdbg] STATE idtr=%x+%x gdtr=%x+%x tr=%x@%x+%x(attr %x)\n",
                  idtr.base, (UINT64)idtr.limit, gdtr.base, (UINT64)gdtr.limit,
                  (UINT64)tr.selector, tr.base, (UINT64)tr.limit, (UINT64)tr.attrib);
    serial_printf("[irqdbg] STATE cs=%x@%x(attr %x) rip=%x ss=%x sp=%x cr0=%x "
                  "efl=%x cpl=%d\n",
                  (UINT64)cs.selector, cs.base, (UINT64)cs.attrib, vcpu_rip(v),
                  (UINT64)ss.selector, v->ops->get_rsp(v), vcpu_cr0(v),
                  vcpu_rflags(v), (UINT64)vcpu_cpl(v));
}
/* vcpu.c VM_EXIT_EXCEPTION hook: record every intercepted exception; fire the
 * one-shot dump on the delivery-failure signature. */
void jit_irqdbg_exc(vcpu_t *v, UINT8 vec, UINT32 err)
{
    vm_seg_t cs = vcpu_seg(v, VM_SEG_CS);
    irqdbg_rec(8, vec, (UINT16)err, cs.selector, (UINT32)vcpu_rip(v), 0, 0);
    if (!g_irqdbg_fired && vec == 13 && (err & 2u)) {
        g_irqdbg_fired = 1;
        irqdbg_dump(v, err);
    }
}
#else   /* DEBUG_IRQEV off — irqdbg compiled out (no buffer, no recording, no dump) */
void irqdbg_rec(UINT8 kind, UINT8 vec, UINT16 aux, UINT32 fcs, UINT32 fip, UINT32 tcs, UINT32 tip)
{ (void)kind; (void)vec; (void)aux; (void)fcs; (void)fip; (void)tcs; (void)tip; }
void jit_irqdbg_exc(vcpu_t *v, UINT8 vec, UINT32 err) { (void)v; (void)vec; (void)err; }
#endif
UINT64 jit_gcount(void) {
    if (!g_xcount_on) return 0;
    return g_xcount_base - g_jit.cpu.budget_left;   /* 상주 = 버스트 중이든 사이든 항상 정확 */
}
/* §strand 의 진행 척도 — JIT 레그의 C 진입 수 (`g_jit_blocks_run`, jit_run_one 마다 하나).  BLKRING 이 한 줄을
 * 적는 단위와 같아서 «링 안에 아직 있나» 를 이 수로 잴 수 있다.  vcpu_run 의 하트비트는 버스트(jit_run)
 * 단위라 스핀 중엔 안 오르고, 명령 수는 노브 아래(§xcount)라 상시 척도가 못 된다. */
UINT64 jit_c_entries(void) { extern UINT64 g_jit_blocks_run; return g_jit_blocks_run; }


UINT32  g_dc_maxline  = 0;     /* number of 128B lines in guest RAM */
UINT32 g_dc_gen = 1;    /* flush epoch — dcache_flush bumps it (O(1) full invalidate) */
static BOOLEAN g_dc_vmstepped = FALSE;   /* a VM step ran since last jit_run */
#ifdef JIT_MISSSTAT
static UINT64 g_dc_hits, g_miss_cold, g_miss_conflict, g_miss_stamp;  /* miss-cause stat */
static UINT64 g_flush_cr0, g_flush_cr3, g_flush_cr4, g_flush_entry, g_flush_other; /* flush-cause stat */
static UINT64 g_flush_total;   /* every dcache_flush() — catch-all for any uninstrumented caller */
#endif
UINT64  g_dc_last_cr3 = ~0ull, g_dc_last_cr0 = ~0ull, g_dc_last_cr4 = ~0ull;

/* JIT native-block cache invalidate — the JIT shares the decode cache's flush
 * epoch (g_dc_gen), so a dcache_flush() bump already
 * invalidates JIT blocks; this is only needed on the (every-~4-billion) gen wrap
 * where dcache_flush hard-clears valid bits.  Defined with the JIT section. */


/* ================================================================== */
/* Decode cache.  Zydis re-decode is ~84% of per-instruction decode-path */
/* time + fetch ~7%, and a                                                */
/* hot loop re-decodes the same bytes every iteration.  Key = (linear insn      */
/* address, mode); a hit supplies the cached Zydis decode so BOTH fetch15 and    */
/* DecodeFull are skipped (~91% of the per-insn cost).  v1: direct-mapped,       */
/* copy-on-hit (handlers unchanged).  Invalidation: flushed whenever a           */
/* VM step ran since the last jit_run (a native excursion's writes bypass the    */
/* §smc-guard ledger) or a control reg (CR3/CR0/CR4) changed — so it is sound in */
/* every mode.  In a perm-HV fill the whole loop is one jit_run with no       */
/* interleaved VM step, so it stays warm; plain sustained flushes per iteration  */
/* (correct but cold — warms once the VM step is gone in true full-JIT).   */
/* (struct dcache_ent_t + globals declared above.)                              */
/* ================================================================== */

/* vcpu_run calls this after each sustained VM step: that native excursion may
 * have written code pages without bumping our stamps, so the next jit_run
 * entry must flush. */
void jit_note_vm_step(void) { g_dc_vmstepped = TRUE; }

void jit_note_backing_change(UINT32 gpa, UINT32 len);
/* §hyb-dirty — 더티 로그가 넘긴 페이지 하나 = «그 4 KB 가 JIT 모르게 바뀌었다» */
static void jit_dirty_page_cb(UINT64 gpa, void *arg) { (void)arg; jit_note_backing_change((UINT32)gpa, 4096u); }

/* §hostw (command.h) — pages a non-vCPU thread wrote: 1 bit per 4 KB of the 4 GB physical space (128 KB) + a summary bit per
 *   64-bit word (so a fold reads 2 KB, not 128).  Producers: mark (word, then summary, then the «any» flag) → ring the JIT
 *   doorbell.  The vCPU: clear «any» first, then take summary words and their page words by exchange — a mark racing the fold
 *   either lands in what it takes or sets «any» again for the next one. */
#define HOSTW_WORDS (1u << 14)                       /* 2^20 pages / 64 */
static UINT64 g_hostw_pg[HOSTW_WORDS];
static UINT64 g_hostw_sum[HOSTW_WORDS / 64];
volatile UINT32 g_hostw_any;
int g_hostw_force;                                   /* HOSTW_FORCE=1 (command.h) */
UINT64 g_hostw_pages;                                /* pages folded (log) */
__attribute__((constructor)) static void hostw_knob(void)
{
    const char *e = getenv("HOSTW_FORCE");
    g_hostw_force = e && e[0] == '1';
}
void hostw_note(UINT32 gpa, UINT32 size)
{
    if (!size) return;
    for (UINT32 p = gpa >> 12, e = (UINT32)(((UINT64)gpa + size - 1u) >> 12); p <= e; p++) {
        __atomic_fetch_or(&g_hostw_pg[p >> 6], 1ull << (p & 63), __ATOMIC_RELEASE);
        __atomic_fetch_or(&g_hostw_sum[p >> 12], 1ull << ((p >> 6) & 63), __ATOMIC_RELEASE);
        if (p == 0xFFFFFu) break;
    }
    __atomic_store_n(&g_hostw_any, 1u, __ATOMIC_SEQ_CST);
    timer_hw_ring_doorbell();                        /* a live JIT window folds at its boundary · else the next jit_run entry */
}
void hostw_fold(void)
{
    if (!__atomic_exchange_n(&g_hostw_any, 0u, __ATOMIC_SEQ_CST)) return;
    UINT64 n0 = g_hostw_pages;
    for (UINT32 s = 0; s < HOSTW_WORDS / 64; s++) {
        UINT64 sw = __atomic_exchange_n(&g_hostw_sum[s], 0ull, __ATOMIC_ACQUIRE);
        while (sw) {
            UINT32 w = s * 64u + (UINT32)__builtin_ctzll(sw); sw &= sw - 1;
            UINT64 pw = __atomic_exchange_n(&g_hostw_pg[w], 0ull, __ATOMIC_ACQUIRE);
            while (pw) {
                UINT32 p = w * 64u + (UINT32)__builtin_ctzll(pw); pw &= pw - 1;
                dc_note_write(p << 12, 4096u);           /* the write's own notice, a page wide — what the writer would have
                                                          *   called on the vCPU (NOT jit_note_backing_change: with no ledger
                                                          *   up that flushes everything, a C write does nothing) */
                g_hostw_pages++;
            }
        }
    }
    if (!n0 && g_hostw_pages) serial_printf("[hostw] 첫 접기 (쪽 %lu)\n", g_hostw_pages);
    else if (g_hostw_pages >> 16 != n0 >> 16) serial_printf("[hostw] 접은 쪽 %lu\n", g_hostw_pages);
}
void dcache_flush(void)
{
    /* O(1): bump the flush epoch — every entry's captured gen now mismatches, so
     * the next lookup of any of them misses (gen check) and re-fills.  No array
     * sweep (which scaled with the table size and crushed flush-heavy guests like
     * Tyrian).  codebits are NOT cleared: a stale code-bit only costs a wasted
     * stamp increment (the entry is gen-invalid anyway), harmless.  On the (every-
     * ~4-billion-flush) wrap, do one real clear so a recycled gen can't false-hit. */
#ifdef JIT_MISSSTAT
    g_flush_total++;
#endif
    pte_gen_bump();       /* §pte-watch — 같은 이유: 네이티브 쓰기는 쓰기 금지 프레임을 안 지난다 */
    { extern UINT32 g_blk_kill_ep; g_blk_kill_ep++; }   /* §gl-fast — 세대가 바뀌면 칸의 블록이 죽은 것과 같다 */
    if (++g_dc_gen == 0) {
        g_dc_gen = 1;
        jit_flush_all();   /* gen recycled: JIT blocks keyed on the old gen could false-hit */
    }
}
/* §remap-flush (vm.h) — a page's host backing was swapped under the same gpa.  To the
 * block cache that is exactly a write of new bytes to that gpa range, so it takes the
 * code-page-write rule as is (`dc_note_write` → §smc-guard ledger: only the blocks
 * translated from these bytes are compared and killed or immediate-patched).  Before
 * the ledger is up there is nothing to consult — invalidate everything instead. */
void jit_note_backing_change(UINT32 gpa, UINT32 len)
{
    if (!g_sg_rec) { dcache_flush(); return; }
    dc_note_write(gpa, len);
}

/* The software TLB does NOT flush with the decode cache: a plain VM step (the
 * sustained per-gap fallback) runs ONE instruction on the real hardware, which
 * shares the real TLB and does NOT flush it unless it is itself INVLPG/MOV-CR.
 * Flushing the jit TLB on every gap would drop the stale-but-present
 * translations HW keeps (SR/JemmEx's self-modifying page tables) and spuriously
 * #PF.  So the TLB flushes ONLY on the architectural events: a CR3/CR0/CR4
 * change (ih_mov_cr / ih_lmsw / burst-entry CR delta) and INVLPG (§TLB). */

/* 첫 jit_run 에서 한 번 — RAM 줄 수(`g_dc_maxline`)와 §pte-watch 프레임 비트맵.  못 얻으면 감시 없이 돈다. */
static void dcache_ensure(void)
{
    if (g_dc_maxline) return;
    UINT32 maxline = (UINT32)(g_guest_ram_size >> DC_LINE_SHIFT);   /* 128B lines in RAM */
    if (!maxline) return;
    UINT64 fpa = pmm_alloc_pages((((UINTN)maxline / 32 + 7) / 8 + 4095) / 4096);   /* §pte-watch — 프레임당 1 비트 */
    if (fpa) {
        UINT8 *fb = (UINT8 *)(UINTN)fpa;
        for (UINT32 i = 0; i < (maxline / 32 + 7) / 8; i++) fb[i] = 0;
        g_pte_framebits = fb;
    } else serial_printf("[jit-dc] §pte-watch 비트맵 할당 실패 (maxline=%d) — 감시 없이 돈다\n", (UINT64)maxline);
    g_dc_maxline = maxline;
}


/* Fallback-category mask (FB_* bits, jit_internal.h): force STEP_FALLBACK for
 * whole instruction classes.  Read by the transfer handlers (handlers.c FB_INTN/
 * FB_IRET) and the PM seg-load path (FB_SEGLOAD).  chk-cmd jit-fbmask <hex>. */
UINT32 g_fb_mask = 0;
void jit_set_fb_mask(UINT32 m) { g_fb_mask = m; }


/* perm-HV-on-fallback (config: DEBUG_EXEC_JIT_PERMHV).  Formal sub-mode of
 * DEBUG_EXEC_JIT: the first jit-window exit (coverage-gap fallback, HALT
 * yield, or IRQ-deliver-fail) hands the whole rest of the run to the hypervisor.
 * A stepwise harness for bringing long runs (e.g. boot) up under full
 * interpretation; converges to plain sustained mode once coverage is complete
 * (no fallback ever fires). */

/* Mode SSOT (DESIGN-CPU-BACKEND.md "name the modes").  Resolve the three real
 * execution modes from the live flags here — run.c owns the mode state — so call
 * sites name ONE value instead of re-deriving the flag combination.  The pure-
 * interpret tools (test-mode / markverify) are NOT modes and are gated ahead of
 * this in vcpu_run; cpu_mode_current() is only meaningful when none is armed.
 *   !sustained                  -> VM_ONLY        (HYPERVISOR: native VM every iter)
 *   sustained, perm-HV/budget   -> JIT_THEN_PERMHV (JIT then permanent VM handoff)
 *   sustained                   -> JIT_COVERAGE    (JIT primary, VM coverage-leaf) */
cpu_mode_t cpu_mode_current(void)
{
    if (vcpu_cpu() == VCPU_CPU_HV_ONLY) return CPU_MODE_VM_ONLY;
    if (vcpu_perm_hv() || g_bisect_budget)
        return CPU_MODE_JIT_THEN_PERMHV;
    return CPU_MODE_JIT_COVERAGE;
}

/* JIT engine in the backend roster (cpu_backend.h).  A window = one jit_run
 * burst (runs until a coverage-gap fallback / boundary).  enter/leave bracket the
 * window with the preempt-deliverable signal (pivot host-IRQ policy): the timer
 * deadline / bsp_kick is made deliverable for the span so jit_run's boundary
 * poll vectors a pending IRQ, then re-masked so it -EINTRs the fallback VM step.
 * step returns the window's exit reason in r.jit_exit (jit_exit_t) — vcpu_run decides the next engine / CPU model
 * from it.  full_coverage=FALSE: emit/handler coverage only. */
static void jit_enter(vcpu_t *v) { (void)v; timer_hw_jit_signal(TRUE);  }
static void jit_leave(vcpu_t *v)
{
    (void)v;
    timer_hw_jit_signal(FALSE);   /* re-block: the signal now -EINTRs the VM step */
    /* A preempt delivered mid-window does not leave the VM step unbounded: the
     * safety net is periodic (timer_hw_start_thread), not a one-shot. */
}
/* §ring0 (DESIGN-JIT-RING0 B1) — JIT_RING0=1 이면 창을 링 0 런타임 VM 안에서 돈다 (src/host/ring0.c).  JIT 는 바뀐 것 없음. */
extern int ring0_enabled(void);
extern uint64_t ring0_call(uint64_t (*fn)(uint64_t), uint64_t arg);   /* uint64_t: Windows' long is 32 bits */
static uint64_t jit_run_r0(uint64_t v) { return (uint64_t)jit_run((vcpu_t *)(uintptr_t)v); }
static vm_exit_result_t jit_step(vcpu_t *v)
{
    vm_exit_result_t r = { 0 };
    /* §hyb-dirty — the backend reads what the HV engine dirtied HERE, outside the ring-0 VM (Windows: a WHPX call from inside
     *   it does not come back) · KVM: nothing to do (its ioctl works from inside) */
    {   extern void kvm_backend_dirty_stage(void);
        UINT64 t0_ = tsc_rdtsc(); kvm_backend_dirty_stage();
        hyb_meter_note_dirty_stage(tsc_rdtsc() - t0_);   /* §dl-stage · §dl-split — 더티 알림 시간에 넣는다 (계측 판만 · 아니면 바로 돌아온다) */ }
    if (ring0_enabled()) r.jit_exit = (UINT32)ring0_call(jit_run_r0, (uint64_t)(uintptr_t)v);
    else
    r.jit_exit = (UINT32)jit_run(v);   /* 창을 끝낸 사유 — 다음 엔진·모델은 vcpu_run 이 정한다 */
    return r;
}
cpu_backend_t g_jit_backend = {
    .name          = "JIT",
    .step          = jit_step,
    .enter         = jit_enter,
    .leave         = jit_leave,
    .full_coverage = FALSE,
};

/* Mode -> {primary, backup} role binding (cpu_backend.h).  The two JIT modes run
 * the JIT as primary with the VM as the coverage-escape leaf; VM_ONLY
 * runs the VM as primary with no backup.  JIT_THEN_PERMHV shares the JIT binding
 * — its "permanent handoff" is jit_run flipping g_sustained off, after which
 * cpu_mode_current() resolves VM_ONLY and the next iteration rebinds to {VM,NULL}. */
cpu_binding_t cpu_mode_binding(cpu_mode_t mode)
{
    switch (mode) {
    case CPU_MODE_VM_ONLY:
        return (cpu_binding_t){ .primary = &g_vm_backend,  .backup = NULL          };
    case CPU_MODE_JIT_COVERAGE:
    case CPU_MODE_JIT_THEN_PERMHV:
    default:
        return (cpu_binding_t){ .primary = &g_jit_backend, .backup = &g_vm_backend };
    }
}


/* ---- JIT device-handler call markers (§2.8 모델 B) — 빈 인라인은 jit_internal.h ----
 * Host-interrupt policy: interpretation runs with host interrupts MASKED
 * throughout (the VMEXIT-handler context), and jit_run opens a short
 * window between instruction boundaries — mirroring VM-native semantics,
 * where every physical interrupt is a VMEXIT and host ISRs therefore run
 * ONLY at guest instruction boundaries.  Consequence: device handlers,
 * the FPU-swap window, the PIC sampling — everything inside a step — runs
 * under exactly the concurrency assumptions the VMEXIT path validated, and
 * no per-site interrupt bracketing exists to forget.  (The old model kept
 * interrupts OPEN during JIT execution and masked per device call — every
 * new engine had to remember its own bracket; the x87 FPU-swap cli was the
 * latest instance of that failure class.)
 *
 * These markers now only classify the step as device-routed (DIFF_DEVICE,
 * diff-exempt) and meter the device share of exec time. */

/* Per-fallback [jit-gap] serial log — the coverage gap-finder (dev tool,
 * default ON).  Its serial cost per fallback dwarfs all other jit overhead,
 * so a fair perf measurement toggles it off first (chk-cmd jit-gaplog off).
 * Guarded, never removed. */
BOOLEAN g_gap_log = TRUE;
void    jit_set_gap_log(BOOLEAN on)   { g_gap_log = on; }

/* Gap-log diagnostics.  The g_last_* shape globals are populated ONLY under TF
 * single-step (jit.c), so a normal-run fallback logs a stale mn=0/op0=none — the
 * op bytes are the only reliable signal.  Decode the faulting bytes FRESH at the
 * log site to name the real mnemonic + guest mode, and DEDUP a hot fallback loop
 * (same op bytes at the same CS:IP, hit over and over — an idle INT-n or a REP
 * storm) to one line + a suppressed count, so it no longer drowns the log. */
static UINT64 g_gap_sig = ~0ull;   /* last-logged (op bytes | CS:IP) signature */
static UINT32 g_gap_dup = 0;       /* consecutive duplicates suppressed        */
static const char *cpu_mode_name(const jit_cpu_t *c)
{
    if (!(c->cr0 & 0x1u))      return "real";
    if (c->rflags & RFLAGS_VM) return "v86";
    return "pm";
}

/* gap-skip (new-harness bring-up).  In test/markverify mode an uncovered op
 * normally FREEZEs — one gap at a time, forcing you to implement it before the
 * run proceeds.  With gap-skip on, SKIP it instead: log it, advance RIP past the
 * instruction WITHOUT executing it, and continue.  The form-under-test then
 * diverges from the HV golden (the op never ran), so it FAILS the checksum/sweep
 * comparison — a genuine failure, never the false-pass a VM fallback would give
 * (a VM fallback runs the op on BOTH legs, matching cksums and masking the gap).
 * The whole suite completes, surfacing EVERY gap in one pass.  Safe only for the
 * single-op-under-test catalogs whose prologue re-seeds each form (a skipped op
 * corrupts just that one already-failed form's output); NOT a production mode.
 * Off by default. */
static BOOLEAN g_gap_skip = FALSE;
void    jit_set_gap_skip(BOOLEAN on)  { g_gap_skip = on; }

static void ensure_decoders(void)
{
    if (g_dec_ready) return;
    ZydisDecoderInit(&g_dec16, ZYDIS_MACHINE_MODE_LEGACY_16, ZYDIS_STACK_WIDTH_16);
    ZydisDecoderInit(&g_dec32, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    g_dec_ready = TRUE;
}

/* ---- state sync (§2.1): VMCS/VMCB <-> cached jit_cpu_t ------------- */
/* ══ §msr-handoff — the JIT's own copy of the backend's MSRs ═══════════════════
 *
 * Registers, segments, CRs and the FPU are peer state: each engine holds its own
 * and they move at the handoff.  The MSRs the backend models (APIC_BASE, MTRRs,
 * SYSENTER, the perf counters, …) are the same kind of state, so they follow the
 * same contract — the JIT reads and writes its copy, and the copy moves in
 * jit_load_cpu / jit_store_cpu, one batched backend call each way (only the
 * entries the JIT changed go back).  The model's own registers (msr_emu: the P6
 * L2 block, microcode, TSC, …) are vCPU state both engines share — no copy.
 *
 * Which indices: the exchange list the snapshot carries (cpux_snap.c — sized by
 * what a real boot touches) minus msr_emu's, kept to those the backend accepts.
 * An index outside it still goes to the backend per access, as before. */
#define JMSR_MAX 64u
static struct {
    BOOLEAN built;
    UINT32  n;
    UINT32  idx[JMSR_MAX];
    UINT64  val[JMSR_MAX];
    UINT64  dirty;                      /* bit i = val[i] changed in the JIT, not yet in the backend */
} g_jmsr;
extern const UINT32 *cpux_msr_indices(UINT32 *n);

static int jmsr_slot(UINT32 index)
{
    for (UINT32 i = 0; i < g_jmsr.n; i++) if (g_jmsr.idx[i] == index) return (int)i;
    return -1;
}

static void jmsr_build(vcpu_t *v)
{
    g_jmsr.built = TRUE;
    if (!v->ops->msrs_get) return;
    UINT32 nl = 0;
    const UINT32 *list = cpux_msr_indices(&nl);
    for (UINT32 i = 0; i < nl && g_jmsr.n < JMSR_MAX; i++) {
        UINT64 x;
        if (msr_emu_owns(list[i])) continue;
        if (v->ops->msrs_get(v, &list[i], &x, 1) != 1) continue;   /* the backend has no such register */
        g_jmsr.idx[g_jmsr.n++] = list[i];
    }
}

/* backend → JIT (window entry · snapshot sync-in) */
static void jmsr_pull(vcpu_t *v)
{
    if (!g_jmsr.built) jmsr_build(v);
    if (!g_jmsr.n) return;
    UINT32 got = v->ops->msrs_get(v, g_jmsr.idx, g_jmsr.val, g_jmsr.n);
    if (got != g_jmsr.n)
        serial_printf("[msr] ★handoff read stopped at %x (%u of %u) — the JIT keeps stale values from there on\n",
                      (UINT64)g_jmsr.idx[got < g_jmsr.n ? got : 0], (UINT64)got, (UINT64)g_jmsr.n);
    g_jmsr.dirty = 0;
}

/* JIT → backend (window exit · snapshot sync-out): only what the JIT wrote */
static void jmsr_push(vcpu_t *v)
{
    if (!g_jmsr.dirty || !v->ops->msrs_set) return;
    UINT32 ix[JMSR_MAX]; UINT64 vx[JMSR_MAX]; UINT32 m = 0;
    for (UINT32 i = 0; i < g_jmsr.n; i++)
        if (g_jmsr.dirty & (1ull << i)) { ix[m] = g_jmsr.idx[i]; vx[m] = g_jmsr.val[i]; m++; }
    UINT32 put = v->ops->msrs_set(v, ix, vx, m);
    if (put != m)   /* the backend refused a value the JIT accepted — the engines now disagree; say so */
        serial_printf("[msr] ★handoff write refused at %x=%lx (%u of %u) — backend keeps its old value\n",
                      (UINT64)ix[put], vx[put], (UINT64)put, (UINT64)m);
    g_jmsr.dirty = 0;
}

/* Guest RDMSR/WRMSR inside the JIT (handlers.c).  TRUE = the index is in the copy. */
BOOLEAN jit_msr_read(UINT32 index, UINT64 *value)
{
    int s = jmsr_slot(index);
    if (s < 0) return FALSE;
    *value = g_jmsr.val[s];
    return TRUE;
}
BOOLEAN jit_msr_write(UINT32 index, UINT64 value)
{
    int s = jmsr_slot(index);
    if (s < 0) return FALSE;
    g_jmsr.val[s] = value;
    g_jmsr.dirty |= 1ull << s;
    return TRUE;
}

void jit_load_cpu(vcpu_t *v, jit_cpu_t *c)
{
    c->efl_id = (cpuid_features() & CPUF_CPUID) ? 0x200000u : 0u;   /* §cpu-part — EFLAGS.ID 쓰기 가능? */
    c->hv = v;   /* ★협조 엔진의 핸들 — `c` 를 채우는 «유일한» 자리에서 한 번 (jit_engine.h) */
    if (v->ops->sync_dr) v->ops->sync_dr(v);   /* §sync-regs — MOV DR0-3 이 그림자 `v->dr[]` 를 직접 읽는다 */
    /* The six software GPRs go through the backend accessors, NOT v->gprs
     * directly: on the KVM backend RBX/RCX/RDX/RSI/RDI/RBP live in kvm_regs
     * (v->gprs is only the SVM/VMX container — see kvm.c kvm_get_gpr), and a
     * snapshot load / VM-step fallback updates kvm_regs, leaving v->gprs stale.
     * Reading v->gprs directly resumed NeoPaint with RBP=0 (frame-pointer lost
     * → mov sp,bp wiped SP → wild jump).  Mirrors snapshot.c's accessor-routed
     * GPR marshalling. */
    c->gpr[0] = v->ops->get_rax(v);
    c->gpr[1] = v->ops->get_gpr(v, VM_GPR_RCX);
    c->gpr[2] = v->ops->get_gpr(v, VM_GPR_RDX);
    c->gpr[3] = v->ops->get_gpr(v, VM_GPR_RBX);
    c->gpr[4] = v->ops->get_rsp(v);
    c->gpr[5] = v->ops->get_gpr(v, VM_GPR_RBP);
    c->gpr[6] = v->ops->get_gpr(v, VM_GPR_RSI);
    c->gpr[7] = v->ops->get_gpr(v, VM_GPR_RDI);
    c->rip    = vcpu_rip(v);
    c->rflags = vcpu_rflags(v);
    for (int i = VM_SEG_ES; i <= VM_SEG_GS; i++)
        c->seg[i] = vcpu_seg(v, i);
    c->tr     = vcpu_seg(v, VM_SEG_TR);          /* STR + TSS SS0:ESP0; WRITTEN by LTR (store_cpu migrates) */
    c->gdtr   = vcpu_seg(v, VM_SEG_GDTR);        /* walk; WRITTEN by LGDT (store_cpu migrates) */
    c->ldtr   = vcpu_seg(v, VM_SEG_LDTR);        /* walk (TI=1) + SLDT; WRITTEN by LLDT (store_cpu migrates) */
    c->idtr   = vcpu_seg(v, VM_SEG_IDTR);        /* vectoring; WRITTEN by LIDT (store_cpu migrates) */
    c->cr0 = vcpu_cr0(v);
    if (c->rflags & RFLAGS_VM) {
        /* V86 — CPU 는 여섯 세그를 늘 AR F3 · 한계 FFFF · base = sel << 4 로 쓴다 (`load_seg_realmode`).  번역 코드의 V86 세그 적재
         *   (fe.jem `mov_sreg` md 1) 는 선택자 · base 만 쓰고 이 셋이 이미 그렇다고 믿는다 — 백엔드가 다른 값을 넘겨도 여기서 맞춘다. */
        static UINT64 n_fix;
        for (int i = VM_SEG_ES; i <= VM_SEG_GS; i++) {
            vm_seg_t *s = &c->seg[i];
            if (s->attrib != 0xF3u || s->limit != 0xFFFFu || s->base != ((UINT64)s->selector << 4)) {
                if (n_fix++ < 4u)
                    serial_printf("[jit] V86 세그 정규화: seg %u sel=%x base=%lx lim=%x attr=%x → F3/FFFF\n",
                                  (UINT64)i, (UINT64)s->selector, (UINT64)s->base, (UINT64)s->limit, (UINT64)s->attrib);
                s->base = (UINT64)s->selector << 4; s->limit = 0xFFFFu; s->attrib = 0xF3u;
            }
        }
    }
    jit_segfb_all(c);   /* §seg-bounds — 백엔드에서 온 상태 (★§seg-real: 구간이 PE 에 갈리므로 cr0 «뒤») */
    c->cr2 = vcpu_cr2(v);   /* #PF faulting address — read by a guest #PF handler */
    c->cr3 = vcpu_cr3(v);
    c->cr4 = vcpu_cr4(v);
    /* CPL derivation MIRRORS jit_store_cpu / iops_store_hw_state: real mode ⟹ 0,
     * V86 ⟹ 3 (regardless of the stale ss.dpl the backend reports for a V86 state
     * synced at a PM-CPL0 handoff), else the tracked CPL.  The load path must match
     * the store path — otherwise V86 runs at a wrong tracked CPL and the CPL-keyed
     * decisions (rdmsr/wrmsr/rdtsc #GP, #AC, paging U/S) misfire (axis-6 V86 arm). */
    c->cpl = !(c->cr0 & 0x1u)        ? 0u
           : (c->rflags & RFLAGS_VM) ? 3u
           : vcpu_cpl(v);   /* tracked CPL, not CS.RPL */
    c->jit_mode_dirty = 1u;   /* §mode-word — 백엔드에서 온 상태: 다음 디스패치가 다시 센다 */
    tlb_set_wp((c->cr0 >> 16) & 1u);   /* §tlb-tags */
    /* Inherit any STI/MOV-SS interrupt shadow the VM had on entry, so a shadow
     * straddling the mode switch still blocks the first instruction's IRQ. */
    c->int_shadow = vcpu_get_int_shadow(v) ? 1u : 0u;
    /* Migrate the backend's live FPU into the fpu_area buffer the x87/MMX/SSE
     * engine reads — same handoff as the GPRs above.  Without it the buffer is
     * stale on the KVM pivot (FPU lives in kvm_fpu), so e.g. x87_simd reads a
     * zero control word and falls back ("unmasked exceptions") → test-mode gap.
     * NULL on SVM/VMX, where fpu_area already IS the live image. */
    if (v->ops->fpu_load) v->ops->fpu_load(v);
    jit_x87_import(v);                   /* §x87-always — 창 안에서 게스트 x87 은 실리콘에 늘 얹혀 있다: 이미지가 정본인 지금 싣는다 */
    jmsr_pull(v);                        /* §msr-handoff — same handoff as the FPU */
}

void jit_store_cpu(vcpu_t *v, const jit_cpu_t *c)
{
    jit_x87_export(v);                   /* §x87-always — 실리콘의 게스트 x87 → 이미지 (아래 fpu_store · 스냅샷이 읽는다) */
    v->ops->set_rax(v, c->gpr[0]);
    v->ops->set_gpr(v, VM_GPR_RCX, c->gpr[1]);   /* accessor-routed (see jit_load_cpu): */
    v->ops->set_gpr(v, VM_GPR_RDX, c->gpr[2]);   /* land in the backend's live GPR file    */
    v->ops->set_gpr(v, VM_GPR_RBX, c->gpr[3]);   /* (kvm_regs on KVM) so a fallback VM step */
    v->ops->set_rsp(v, c->gpr[4]);               /* and snapshot save see jit's values.  */
    v->ops->set_gpr(v, VM_GPR_RBP, c->gpr[5]);
    v->ops->set_gpr(v, VM_GPR_RSI, c->gpr[6]);
    v->ops->set_gpr(v, VM_GPR_RDI, c->gpr[7]);
    vcpu_set_rip(v, c->rip);
    vcpu_set_rflags(v, c->rflags);
    for (int i = VM_SEG_ES; i <= VM_SEG_GS; i++)
        vcpu_set_seg(v, i, c->seg[i]);
    vcpu_set_cr0(v, c->cr0);
    vcpu_set_cr2(v, c->cr2);   /* in-jit #PF delivery wrote the faulting addr */
    vcpu_set_cr3(v, c->cr3);
    vcpu_set_cr4(v, c->cr4);
    /* GDTR/IDTR: read-mostly, but LGDT/LIDT runs through a handler (ih_lgdt_lidt)
     * and writes only the cache — without this write-back the guest's new table
     * is LOST at the yield and the VM's next event delivery walks the STALE
     * descriptor table.  Found via the Tyrian mouse freeze: RTM's raw real<->PM
     * switching reloads IDTR around every DOS call, a mouse IRQ12 landing after
     * a yield then injected #GP(err=IDT|vec) forever off the stale IDT.  Dirty-
     * flagged so the common (no-LGDT/LIDT) window costs nothing extra. */
    if (g_dtr_dirty) {
        vcpu_set_seg(v, VM_SEG_GDTR, c->gdtr);
        vcpu_set_seg(v, VM_SEG_IDTR, c->idtr);
        g_dtr_dirty = FALSE;
    }
    /* LDTR/TR: same migration contract as GDTR/IDTR above — LLDT/LTR execute
     * interpreted (do_lldt_ltr) and write only the cache.  Dirty-flagged. */
    if (g_ldttr_dirty) {
        vcpu_set_seg(v, VM_SEG_LDTR, c->ldtr);
        vcpu_set_seg(v, VM_SEG_TR,   c->tr);
        g_ldttr_dirty = FALSE;
    }
    /* CPL: SVM keeps it in a dedicated VMCB byte that does not re-derive from
     * CS on VMRUN, so a privilege change jit performed (e.g. V86 IRQ →
     * ring-0, where Bochs load_cs sets CPL = CS.DPL = 0) must be written back
     * explicitly or the guest runs the handler with the stale ring.  Derive
     * architecturally: real mode = 0, V86 = 3, PM = CS.RPL.  (VMX setter is a
     * no-op — CPL is implicit there.) */
    UINT8 cpl = !(c->cr0 & 0x1u)       ? 0u
              : (c->rflags & RFLAGS_VM) ? 3u
              : c->cpl;          /* tracked CPL, NOT CS.RPL (stale right after a
                                  * real→PM switch before the CS-reloading jmp) */
    vcpu_set_cpl(v, cpl);
    /* Carry the STI/MOV-SS shadow back so the VM doesn't inject an IRQ on the
     * instruction the shadow protects (e.g. burst ended right after STI). */
    vcpu_set_int_shadow(v, c->int_shadow > 0);
    /* Push the JIT's FPU result (in the fpu_area buffer) to the backend's
     * live FPU register file — the handoff mirror of fpu_load above.  Without it
     * a subsequent VMRUN / save_hw_state (KVM_GET_FPU) reads stale FPU, so the
     * markverify HV-replay snapshot of the jit leg captures zeros for x87/
     * MMX/SSE state.  NULL on SVM/VMX (fpu_area is already the live image). */
    if (v->ops->fpu_store) v->ops->fpu_store(v);
    jmsr_push(v);                        /* §msr-handoff */
}

/* ================================================================== */
/* jit as a peer vm_ops backend                                        */
/*                                                                     */
/* When the JIT is the active backend, external consumers      */
/* (device handlers / BIOS / UI) read guest registers through          */
/* v->ops — and these getters/setters resolve to the live              */
/* jit_cpu_t, so they see the JIT's register file rather    */
/* than a stale VMCB/vcpu->gprs copy.                                  */
/*                                                                     */
/* Design: jit_ops is a COPY of the underlying HW ops with only the */
/* register accessors overridden.  All non-register ops (vmrun, exit   */
/* info, host-IRQ bracket, snapshot, EPT/NPT, event injection, and the */
/* backend_id data field) are inherited from the HW backend, which is  */
/* correct because v->backend is NEVER swapped — it stays the HW       */
/* backend, so the inherited HW functions still read their own VMCB/   */
/* VMCS.  The overridden register accessors instead reach the active   */
/* jit_cpu_t through g_jit_active_c (set at swap-in), so they do  */
/* not need v->backend.                                                */
/*                                                                     */
/* Phase B: defined but not yet installed into v->ops (the swap glue   */
/* is Phase C).  jit_ops_init must be called once with the HW ops   */
/* before the first swap.                                              */
/* ================================================================== */

const vm_ops_t *g_hw_ops;         /* underlying HW backend (delegation) */
jit_cpu_t   *g_jit_active_c; /* live register file while jit active */
static vm_ops_t        jit_ops;        /* HW copy + register overrides */

/* TRUE while the JIT is the live executor (register file swapped in,
 * v->ops == jit_ops).  Lets backend-neutral device code (e.g. smm_enter)
 * tell whether an op it is dispatching is running under jit or the HW VM —
 * the SMM path needs this because a hardware SMI (KVM_SMI) would fire into the
 * idle KVM vCPU, not the JIT actually executing the APM OUT. */
BOOLEAN jit_is_executing(void) { return g_jit_active_c != (jit_cpu_t *)0; }

/* VM_GPR_* (vcpu->gprs order) -> jit_cpu_t.gpr[] x86 index (AX CX DX BX SP BP SI DI). */
static const UINT8 gpr_vm_to_x86[6] = {
    [VM_GPR_RBX] = 3, [VM_GPR_RCX] = 1, [VM_GPR_RDX] = 2,
    [VM_GPR_RSI] = 6, [VM_GPR_RDI] = 7, [VM_GPR_RBP] = 5,
};

static UINT64 iops_get_rax(vcpu_t *v)            { (void)v; return g_jit_active_c->gpr[0]; }
static void   iops_set_rax(vcpu_t *v, UINT64 x)  { (void)v; g_jit_active_c->gpr[0] = x; }
static UINT64 iops_get_rsp(vcpu_t *v)            { (void)v; return g_jit_active_c->gpr[4]; }
static void   iops_set_rsp(vcpu_t *v, UINT64 x)  { (void)v; g_jit_active_c->gpr[4] = x; }
static UINT64 iops_get_rip(vcpu_t *v)            { (void)v; return g_jit_active_c->rip; }
static void   iops_set_rip(vcpu_t *v, UINT64 x)  { (void)v; g_jit_active_c->rip = x; }
static UINT64 iops_get_rflags(vcpu_t *v)         { (void)v; return g_jit_active_c->rflags; }
static void   iops_set_rflags(vcpu_t *v, UINT64 x)
{ (void)v; UINT64 o = g_jit_active_c->rflags; g_jit_active_c->rflags = x;
  if ((o ^ x) & (1ull << 17)) g_jit_active_c->jit_mode_dirty = 1u; }   /* §mode-word — VM 이 키에 있다 (SMM 진입·RSM 이 이 길로 VM 을 바꾼다 · §smm-cpl) */

static UINT64 iops_get_gpr(vcpu_t *v, int idx)
{ (void)v; return (idx >= 0 && idx < 6) ? g_jit_active_c->gpr[gpr_vm_to_x86[idx]] : 0; }
static void   iops_set_gpr(vcpu_t *v, int idx, UINT64 x)
{ (void)v; if (idx >= 0 && idx < 6) g_jit_active_c->gpr[gpr_vm_to_x86[idx]] = x; }

static UINT64 iops_get_cr0(vcpu_t *v)            { (void)v; return g_jit_active_c->cr0; }
static void   iops_set_cr0(vcpu_t *v, UINT64 x)
{ (void)v; UINT64 o = g_jit_active_c->cr0; g_jit_active_c->cr0 = x; if ((o ^ x) & 1u) jit_segfb_all(g_jit_active_c);   /* §seg-real */
  if (o != x) g_jit_active_c->jit_mode_dirty = 1u; }   /* §mode-word — PE·AM·PG(§win0) 가 키에 있다 (SMM 진입·RSM 이 이 길로 CR0 을 바꾼다) */
static UINT64 iops_get_cr3(vcpu_t *v)            { (void)v; return g_jit_active_c->cr3; }
static void   iops_set_cr3(vcpu_t *v, UINT64 x)  { (void)v; g_jit_active_c->cr3 = x; }
static UINT64 iops_get_cr4(vcpu_t *v)            { (void)v; return g_jit_active_c->cr4; }
static void   iops_set_cr4(vcpu_t *v, UINT64 x)  { (void)v; g_jit_active_c->cr4 = x; }

/* Segment which: 0..5 = ES..GS (seg[]); 6/7/8/9 = GDTR/LDTR/IDTR/TR (separate). */
static vm_seg_t iops_get_seg(vcpu_t *v, int which)
{
    (void)v;
    jit_cpu_t *c = g_jit_active_c;
    switch (which) {
    case VM_SEG_GDTR: return c->gdtr;
    case VM_SEG_LDTR: return c->ldtr;
    case VM_SEG_IDTR: return c->idtr;
    case VM_SEG_TR:   return c->tr;
    default:          return c->seg[which];      /* ES..GS */
    }
}
static void iops_set_seg(vcpu_t *v, int which, vm_seg_t s)
{
    (void)v;
    jit_cpu_t *c = g_jit_active_c;
    /* ★§ops-dtr-dirty (12-05) — GDTR/IDTR/LDTR/TR 는 store_cpu 가 «더티일 때만» 백엔드로 옮긴다 (LGDT·LIDT·LLDT·LTR 처리기가
     *   켠다).  ops 로 쓰는 C 쪽 (소프트웨어 SMM 의 RSM · smm.c) 도 같은 계약이어야 한다 — 안 켜면 그 값은 창 안에만 살고
     *   HV 로 넘어갈 때 KVM 의 옛 값이 남는다.  XP (virtio-blk 부팅) + HYBRID 강제 전환: SeaBIOS call32 의 ENTER SMI 를 KVM 이
     *   (TR ← POST 때의 0) · RETURN SMI 를 JIT 이 (TR ← 0x28 복원 · 캐시에만) 돌고 HV 로 가자 TR = 0 → NTLDR 0xC0000005. */
    switch (which) {
    case VM_SEG_GDTR: c->gdtr = s; g_dtr_dirty   = TRUE; break;
    case VM_SEG_LDTR: c->ldtr = s; g_ldttr_dirty = TRUE; break;
    case VM_SEG_IDTR: c->idtr = s; g_dtr_dirty   = TRUE; break;
    case VM_SEG_TR:   c->tr   = s; g_ldttr_dirty = TRUE; break;
    default:          c->seg[which] = s; jit_segfb_one(c, which); break;  /* ES..GS */
    }
}

static UINT8 iops_get_cpl(vcpu_t *v)             { (void)v; return g_jit_active_c->cpl; }
static void  iops_set_cpl(vcpu_t *v, UINT8 cpl)  { (void)v; g_jit_active_c->cpl = cpl; }
static BOOLEAN iops_get_int_shadow(vcpu_t *v)    { (void)v; return g_jit_active_c->int_shadow > 0; }
static void  iops_set_int_shadow(vcpu_t *v, BOOLEAN on) { (void)v; g_jit_active_c->int_shadow = on ? 1u : 0u; }

/* Coherent serialization during a LIVE jit window.  The architectural
 * state lives in g_jit_active_c mid-window — the VMCB and v->gprs are
 * stale copies from the last window exit (a gap-free hot loop runs millions
 * of instructions without one).  Found via a torn user snapshot: ui_tick ->
 * snapshot_save runs in host-ISR context ON TOP of a live window (Tyrian
 * exit-modal save), capturing window-exit-era CPU regs against live RAM —
 * resume then popped a stale stack frame and died on #GP (RTE 216).
 *
 * Current shape (post-§2.7(b)):
 *   - SAVE: iops_save_hw_state below composes the exchange-format blob
 *     (vm.h HWST_*) directly from `c` — a pure read, no VMCB mutation.
 *     jit_snapshot_sync_out (c -> VMCB + v->gprs migration, ops-swap)
 *     remains only as the VMX fallback, where the
 *     attrib-encoding conversion for direct marshalling isn't wired.
 *   - LOAD: hw load + jit_snapshot_sync_in refreshes c (and flushes the
 *     decode cache — the load rewrote guest RAM wholesale).  The snapshot
 *     engine calls sync_in explicitly after its RAM stream (ordering is
 *     load-bearing: before its accessor-routed GPR restore). */
void jit_snapshot_sync_out(vcpu_t *v)
{
    if (!g_jit_active_c) return;
    const vm_ops_t *saved = v->ops;
    v->ops = g_hw_ops;
    jit_store_cpu(v, g_jit_active_c);   /* c -> VMCB + v->gprs */
    v->ops = saved;
}
void jit_snapshot_sync_in(vcpu_t *v)
{
    if (!g_jit_active_c) return;
    const vm_ops_t *saved = v->ops;
    v->ops = g_hw_ops;
    jit_load_cpu(v, g_jit_active_c);    /* VMCB + v->gprs -> c */
    v->ops = saved;
    dcache_flush();              /* loaded RAM invalidates every cached JIT block */
    tlb_flush_all();             /* reloaded state may carry a new CR3/page tables */
}
static void iops_save_hw_state(vcpu_t *v, void *buf)
{
    jit_cpu_t *c = g_jit_active_c;
    if (!c) {                              /* no live window: plain delegate */
        g_hw_ops->save_hw_state(v, buf);
        return;
    }
    if (!g_hw_ops->seg_attrib_is_hwst) {
        /* Backend's c->seg attribs are backend-raw and NOT in the HWST/VMCB
         * exchange encoding (e.g. VMX, where the attrib→blob conversion lives
         * inside the backend's save_hw_state) — the direct marshaller below
         * copies attribs verbatim, which only holds when the backend's
         * encoding IS the HWST one.  Fall back to the sync+copy path (correct,
         * just mutates the live backend state by observation).
         * Unreached today: JIT development runs on SVM. */
        jit_snapshot_sync_out(v);
        g_hw_ops->save_hw_state(v, buf);
        return;
    }

    /* (§2.7 (b)) Serialize the ACTIVE JIT state by composing the
     * exchange-format blob (vm.h HWST_*) directly — a pure READ of the
     * machine state, no jit_store_cpu side effect on the live VMCB.
     * The HW baseline supplies every field the JIT does not model
     * (CR2, DR6/7, EFER + MSR tail, PAT, and the fxsave image — the FPU
     * lives in the shared guest_fxsave, current at insn boundaries); the
     * jit-modeled fields are then overwritten from the live register
     * file.  On SVM c's seg attribs are already in VMCB encoding, so the
     * writes are identity (A/B-verified against the legacy path). */
    g_hw_ops->save_hw_state(v, buf);
    UINT8 *p = (UINT8 *)buf;

    /* §snap-fpu — the FPU the JIT is running lives in the fpu_area buffer, not
     * in the backend: on the KVM pivot (fpu_store != NULL) the backend's copy is
     * whatever the last handoff left there, and save_hw_state above read THAT
     * (KVM_GET_XSAVE).  Measured 2026-10-31 (Pandemonium, three saves from a
     * JIT run): the two images differed in 21 of the 160 x87 bytes once, equal
     * the other two times.  Take the image the JIT is using. */
    if (g_hw_ops->fpu_store && g_hw_ops->fpu_area) {
        jit_x87_export(v);              /* §x87-always — 이미지를 실리콘에서 새로 뽑는다 (창 안에서는 실리콘이 정본) */
        const UINT8 *fx = g_hw_ops->fpu_area(v);
        for (UINT32 i = 0; i < 512u; i++) p[HWST_FPU + i] = fx[i];
    }

    for (int i = VM_SEG_ES; i <= VM_SEG_GS; i++) {
        hwst_seg_t *s = (hwst_seg_t *)(p + HWST_SEG(i));
        s->selector = c->seg[i].selector;
        s->attrib   = c->seg[i].attrib;
        s->limit    = c->seg[i].limit;
        s->base     = c->seg[i].base;
    }
    {
        const vm_seg_t *dt[4] = { &c->gdtr, &c->ldtr, &c->idtr, &c->tr };
        for (int i = 0; i < 4; i++) {
            hwst_seg_t *s = (hwst_seg_t *)(p + HWST_SEG(VM_SEG_GDTR + i));
            s->selector = dt[i]->selector;
            s->attrib   = dt[i]->attrib;
            s->limit    = dt[i]->limit;
            s->base     = dt[i]->base;
        }
    }
    /* CPL: same architectural derivation as jit_store_cpu — real mode
     * 0, V86 3, else the tracked CPL (not CS.RPL). */
    p[HWST_CPL] = !(c->cr0 & 0x1u)        ? 0u
                : (c->rflags & RFLAGS_VM) ? 3u
                : c->cpl;
    *(UINT64 *)(p + HWST_CR0)    = c->cr0;
    *(UINT64 *)(p + HWST_CR2)    = c->cr2;
    *(UINT64 *)(p + HWST_CR3)    = c->cr3;
    *(UINT64 *)(p + HWST_CR4)    = c->cr4;
    *(UINT64 *)(p + HWST_RFLAGS) = c->rflags;
    *(UINT64 *)(p + HWST_RIP)    = c->rip;
    *(UINT64 *)(p + HWST_RSP)    = c->gpr[4];
    *(UINT64 *)(p + HWST_RAX)    = c->gpr[0];
    /* Verified 2026-06-07: A/B byte-compare against the legacy sync+copy
     * path = 0 diff bytes (in-game live-window saves) — every svm setter
     * is an identity raw-field write, so the direct composition is exact. */
}
/* §msr-handoff — external readers (snapshot CPUX, SMM) see the vCPU's live MSRs:
 * the JIT's copy while its window is open.  A write goes to the backend (it
 * validates — a refusal is the guest's #GP) and the copy follows. */
static BOOLEAN iops_read_msr(vcpu_t *v, UINT32 index, UINT64 *value)
{
    if (g_jit_active_c && jit_msr_read(index, value)) return TRUE;
    return g_hw_ops->read_msr && g_hw_ops->read_msr(v, index, value);
}
static BOOLEAN iops_write_msr(vcpu_t *v, UINT32 index, UINT64 value)
{
    if (!g_hw_ops->write_msr || !g_hw_ops->write_msr(v, index, value)) return FALSE;
    int s = jmsr_slot(index);
    if (s >= 0) { g_jmsr.val[s] = value; g_jmsr.dirty &= ~(1ull << s); }
    return TRUE;
}
static void iops_load_hw_state(vcpu_t *v, const void *buf)
{
    g_hw_ops->load_hw_state(v, buf);
    jit_snapshot_sync_in(v);
}

/* Build jit_ops once from the HW backend: inherit everything (incl. the
 * backend_id data field and all non-register function pointers), then override
 * the register accessors.  CR2 / fault_addr / DR6/DR7 are intentionally NOT
 * overridden — jit does not cache them (MOV CR2/DR falls back to the VM), so
 * the inherited HW reads return the coherent VMCB value. */
void jit_ops_init(const vm_ops_t *hw)
{
    g_hw_ops   = hw;
    jit_ops = *hw;
    jit_ops.get_rax = iops_get_rax;  jit_ops.set_rax = iops_set_rax;
    jit_ops.get_rsp = iops_get_rsp;  jit_ops.set_rsp = iops_set_rsp;
    jit_ops.get_rip = iops_get_rip;  jit_ops.set_rip = iops_set_rip;
    jit_ops.get_rflags = iops_get_rflags; jit_ops.set_rflags = iops_set_rflags;
    jit_ops.get_gpr = iops_get_gpr;  jit_ops.set_gpr = iops_set_gpr;
    jit_ops.get_cr0 = iops_get_cr0;  jit_ops.set_cr0 = iops_set_cr0;
    jit_ops.get_cr3 = iops_get_cr3;  jit_ops.set_cr3 = iops_set_cr3;
    jit_ops.get_cr4 = iops_get_cr4;  jit_ops.set_cr4 = iops_set_cr4;
    jit_ops.get_seg = iops_get_seg;  jit_ops.set_seg = iops_set_seg;
    jit_ops.get_cpl = iops_get_cpl;  jit_ops.set_cpl = iops_set_cpl;
    jit_ops.get_int_shadow = iops_get_int_shadow;
    jit_ops.set_int_shadow = iops_set_int_shadow;
    jit_ops.save_hw_state = iops_save_hw_state;   /* live-window coherent */
    jit_ops.load_hw_state = iops_load_hw_state;   /* serialization (above) */
    jit_ops.read_msr  = iops_read_msr;            /* §msr-handoff */
    jit_ops.write_msr = iops_write_msr;
}

/* ---- operand model: Zydis operand <-> cached state + guest memory -------
 * Returns FALSE for anything not yet modeled (caller falls back).  Real-mode/
 * unpaged memory only (GPA == linear); paged fetch/access deferred. */

int seg_index_from_zydis(ZydisRegister r)  /* de-static: jit/decode.c */
{
    switch (r) {
    case ZYDIS_REGISTER_ES: return VM_SEG_ES;
    case ZYDIS_REGISTER_CS: return VM_SEG_CS;
    case ZYDIS_REGISTER_SS: return VM_SEG_SS;
    case ZYDIS_REGISTER_DS: return VM_SEG_DS;
    case ZYDIS_REGISTER_FS: return VM_SEG_FS;
    case ZYDIS_REGISTER_GS: return VM_SEG_GS;
    default: return -1;
    }
}





/* ---- Real-mode JIT-side IRQ delivery (§2.5) — ENABLED 2026-05-30 ---
 *
 * The real-mode IVT push (this function); PM/paged uses jit_deliver_intr_pm
 * (IDT gate).  The boundary picks the path by mode; V86 still defers to the VM.
 * Verified end-to-end with a real-mode key-wait snapshot (kbpoll): the
 * JIT vectors IRQ1 -> INT 9 -> BIOS keyboard ISR -> buffer with zero
 * hypervisor fallback.
 *
 * The original deferral concern was determinism — asynchronous IRQ arrival
 * timing would make a differential/sweep bug hard to reproduce.  That holds
 * only for the *async arrival*; the delivery mechanism itself is deterministic,
 * and real-mode delivery is validated behaviorally (the running guest), not via
 * the differential oracle.  Wiring that makes it safe: STI/MOV-SS/POP SS set a
 * one-instruction int_shadow (decremented per step in jit_run); the §2.8
 * boundary window (the JIT runs masked; opens once per instruction
 * boundary) lets the host timer ISR fill the PIC IRR, sampled right after;
 * pic_get_pending_vector ACKs (IRR->ISR) so no IRQ is delivered twice.
 * Runtime-toggleable (g_jit_irq_enabled) — off routes all IRQ delivery
 * back through the VM step (causal/bisect harness). */
static BOOLEAN g_jit_irq_enabled = TRUE;
void jit_set_irq_enabled(BOOLEAN on) { g_jit_irq_enabled = on; }

/* Real-mode IVT delivery: push FLAGS/CS/IP, clear IF+TF, load CS:IP from
 * the vector's IVT slot at 0:vec*4.  Mirrors what a hardware IRQ (and a
 * software INT n) does to the guest.  Real mode only (caller gates on PE). */
static void deliver_irq_rm(jit_cpu_t *c, UINT8 vec);
/* ★§pacer — 전달의 사건 비용은 입구에서 (DESIGN-PACER §5.2).  하드웨어 인터럽트·예외 = INT_HW, INT n = INT_SW + INT_RM. */
void jit_deliver_irq(jit_cpu_t *c, UINT8 vec)
{
    jit_pace_ev(c, CPU_EV_INT_HW, 1);
    deliver_irq_rm(c, vec);
}
void jit_deliver_irq_sw(jit_cpu_t *c, UINT8 vec)
{
    jit_pace_ev(c, CPU_EV_INT_SW, 1); jit_pace_ev(c, CPU_EV_INT_RM, 1);
    deliver_irq_rm(c, vec);
}
static void deliver_irq_rm(jit_cpu_t *c, UINT8 vec)
{
    if (vec < 8)   /* CPU exceptions (#DE..#UD) — the suspicious deliveries */
        serial_printf("[ideliver] real-mode EXC vec=%x from %04x:%04x gc=%lu\n",
            (UINT64)vec, (UINT64)c->seg[VM_SEG_CS].selector,
            (UINT64)(c->rip & 0xffff), (UINT64)jit_gcount());
    /* ★★실모드 벡터 표는 **IDTR.base** 에서 읽는다 (리셋값 0 이지만 LIDT 로 옮길 수 있다) —
     *   Bochs `real_mode_int`: `vector*4+3 > idtr.limit` 이면 #GP(0), 아니면 `idtr.base + vector*4`.
     *   전에는 선형 0 으로 고정해 «PM 을 나온 뒤 IDTR 을 안 되돌린 프로그램» 이 실리콘(HV 골든)
     *   에선 죽는데 우리 축에선 살았다 (tcpupmf/tcpupmc 골든 DELIVERY_EV — 2026-09-13). */
    if ((UINT32)vec * 4u + 3u > (UINT32)c->idtr.limit) {
        static UINT32 s_once;
        if (s_once++ < 4)
            serial_printf("[ideliver] real-mode vec=%x beyond IDTR.limit=%x — #GP(0)\n",
                          (UINT64)vec, (UINT64)c->idtr.limit);
        if (vec != 13) { jit_deliver_irq(c, 13); return; }   /* #GP 도 밖이면 그대로 읽는다 (더블 폴트 꼴) */
    }
    vm_seg_t ss = c->seg[VM_SEG_SS];
    UINT16   flags16 = (UINT16)(c->rflags & 0xFFFFu);
    UINT16   cs_sel  = (UINT16)c->seg[VM_SEG_CS].selector;
    UINT16   ip      = (UINT16)(c->rip & 0xFFFFu);
    UINT64   sp      = c->gpr[4] & 0xFFFFu;

    sp = (sp - 2) & 0xFFFFu; mem_write16((UINT32)(ss.base + sp), flags16);
    sp = (sp - 2) & 0xFFFFu; mem_write16((UINT32)(ss.base + sp), cs_sel);
    sp = (sp - 2) & 0xFFFFu; mem_write16((UINT32)(ss.base + sp), ip);
    c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | sp;

    /* Real-mode interrupt/exception delivery clears IF, TF, AC, and RF in the live
     * FLAGS (the pushed image keeps the pre-delivery values).  Matches Bochs
     * real_mode_int() (cpu/exception.cc): clear_IF/clear_TF/clear_AC(CPU>=4)/
     * clear_RF — what a Pentium-class CPU does, independent of any test. */
    c->rflags &= ~(RFLAGS_IF | RFLAGS_TF | RFLAGS_AC | RFLAGS_RF);
    c->int_shadow = 0;            /* control transfer breaks the STI/MOV-SS shadow
                                   * (Bochs exception.cc interrupt(): inhibit_mask = 0) */

    UINT32 ivt = (UINT32)c->idtr.base + (UINT32)vec * 4u;
    UINT16 newip = mem_read16(ivt);
    UINT16 newcs = mem_read16(ivt + 2u);
    irqdbg_rec(3, vec, (UINT16)c->idtr.limit,
               (UINT32)c->seg[VM_SEG_CS].selector, (UINT32)c->rip, newcs, newip);
    irqev_dlv(IRQEV_DLV_RM, vec, (UINT16)(c->rflags & 0xFFFFu),
              (UINT16)c->seg[VM_SEG_CS].selector, (UINT32)c->rip, newcs, newip);
    c->seg[VM_SEG_CS].selector = newcs;
    c->seg[VM_SEG_CS].base     = (UINT64)newcs << 4;
    c->rip                     = newip;
}

/* PM 32-bit interrupt/trap-gate delivery — the software twin of what the CPU
 * does on VMRUN when we event-inject an IRQ (hardware reads the guest IDT,
 * walks the gate, switches stacks, pushes the frame through paging, loads
 * CS:EIP).  We reproduce only the SAME-PRIVILEGE, 32-bit, no-error-code case;
 * everything else returns FALSE (leaving c untouched) so the VM does the
 * architecturally-correct delivery.  Shared by hardware IRQ boundary delivery
 * (is_software=FALSE) and INT n (is_software=TRUE — the gate-DPL≥CPL check).
 *
 * Deliberately falls back (→ VM) for: IDT limit/#NP/non-32-bit-gate, task gate,
 * ring change (target DPL≠CPL → TSS stack switch beyond the ring-0 case),
 * 16-bit stack, and any page-not-present on IDT/GDT/stack.  The gate-DPL<CPL
 * INT n case DOES record an architectural #GP (g_pm_gate_fault_*, mirroring the
 * V86 twin) so ih_int_vec reflects it in-jit rather than round-tripping to
 * the VM — the DPMI/KRNL386 fault-reflection hot path under Windows enhanced
 * mode.  The c.rip passed in is the return EIP (caller advances past INT n
 * before calling; a boundary IRQ passes the next-instruction RIP). */
/* Gate fault recorded by the INT n pre-checks below for in-jit reflection —
 * the PM twin of g_v86_gate_fault_* (see jit_internal.h). */
UINT64 g_tlb_vmflush_n;     /* §tlb-vmflush — VM 왕복 때문에 비운 횟수 */
UINT8  g_pm_gate_fault_vec;
UINT16 g_pm_gate_fault_err;

/* JIT_PMFAULT_LOG 의 레벨 (0 = 꺼짐). */
static int jit_pmfault_level(void)
{
    static int lv = -1;
    if (lv < 0) { const char *e = getenv("JIT_PMFAULT_LOG");
                  lv = (e && *e && *e != '0') ? (int)strtoul(e, NULL, 0) : 0; }
    return lv;
}

static BOOLEAN deliver_intr_pm(vcpu_t *v, jit_cpu_t *c, UINT8 vec, BOOLEAN is_software, INT32 errcode);
/* ★§pacer — 성공한 전달만 청구한다 (실패는 VM 이 전달한다 — 그 비용은 HV 축의 것).  링이 바뀌었으면 OUTER (태스크 게이트 포함). */
/* ★§frame-batch — §frame-once 로 짚은 프레임(물리 fp · 원소 es · n 개, fv[0] 이 가장 높은 슬롯)을 «한 번에» 쓴다: 호스트 포인터로 직접
 *   쓰고 쓰기 알림(vgatr · dc_note_write)은 범위로 한 번 (`mem_write*` 가 원소마다 내던 것).  RAM 밖이면 원소마다의 길. */
static void frame_store(UINT32 fp, const UINT32 *fv, UINT32 n, UINT32 es)
{
    const UINT32 len = es * n;
    if (!gpa_in_ram(fp, len) || (fp & 0xFFFu) + len > 0x1000u) {
        for (UINT32 k = 1; k <= n; k++) { UINT32 a = fp + es*(n - k); if (es == 2u) mem_write16(a, (UINT16)fv[k-1]); else mem_write32(a, fv[k-1]); }
        return;
    }
    UINT8 *h = guest_pages[fp >> 12] + (fp & 0xFFFu);
    for (UINT32 k = 1; k <= n; k++) {
        UINT8 *a = h + es*(n - k);
        if (es == 2u) { UINT16 v16 = (UINT16)fv[k-1]; __builtin_memcpy(a, &v16, 2); } else __builtin_memcpy(a, &fv[k-1], 4);
    }
    vgatr_note_write(fp, len); dc_note_write(fp, len);
}
BOOLEAN jit_deliver_intr_pm(vcpu_t *v, jit_cpu_t *c, UINT8 vec, BOOLEAN is_software, INT32 errcode)
{
    UINT8 cpl0 = c->cpl;
    BOOLEAN ok = deliver_intr_pm(v, c, vec, is_software, errcode);
    if (ok) {
        jit_pace_ev(c, is_software ? CPU_EV_INT_SW : CPU_EV_INT_HW, 1);
        jit_pace_ev(c, c->cpl != cpl0 ? CPU_EV_INT_PM_OUTER : CPU_EV_INT_PM, 1);
    }
    return ok;
}
/* ★§gate-cache — PM 전달이 매번 하던 게스트 메모리 걷기(IDT 게이트 · CS 서술자 · TSS SS0:ESP0 · SS 서술자)를 벡터마다 한 칸에
 *   담아 둔다.  전달 C 는 초당 수십~수백 번만 돌아 늘 식은 채라(2026-10-15 실측: CS 걷기 첫 호출 1~1.9 µs · 바로 다시 0.04 µs)
 *   걷기 코드·데이터를 덜 밟는 것이 곧 비용이다.
 * 유효성 = 실기 서술자 캐시의 뜻 그대로 «다시 읽으면 같은 값» 이다: 칸은 IDTR·GDTR·TR·CR0.PG 와 지금 맥락 벌의 변환 세대
 *   (`tlb_xgen` — 그 벌의 변환이 바뀔 수 있는 사건마다 오른다 · §tlb-ctx: 칸도 맥락마다 한 벌이라 VCPI 왕복을 넘어 산다)가 같을 때만 쓰고, 적중 때 게이트·CS·SS 서술자의 원 바이트 8 개씩을 호스트 포인터로 대조한다
 *   (A 비트는 걷기가 이미 세운 뒤의 바이트라 같으면 걷기의 되쓰기도 없다).  TSS 의 SS0:ESP0 은 담지 않는다 — Win95 는 VM·스레드를
 *   바꿀 때마다 ESP0 을 고쳐 쓴다; 칸은 그 «자리» 의 물리 주소만 들고 값은 매번 읽는다.  LDT 셀렉터·걸친 서술자·RAM 밖은 안 담는다. */
typedef struct {
    UINT64   tlbgen, idt_base, gdt_base, tr_base;
    UINT32   idt_lim, gdt_lim, tr_lim;
    UINT32   gate_gpa, cs_gpa, ss_gpa, tsp_gpa, tss_gpa;   /* tsp/tss = TSS 의 ESP0·SS0 자리 */
    vm_seg_t ncs, nss;
    UINT16   ss0;
    UINT8    gate[8], csd[8], ssd[8];
    UINT8    tdpl, valid, has_ss, has_tss, tsp_w, tr_type, pg;
} gate_cache_t;
static gate_cache_t g_gc[3][256];                    /* [맥락 벌 (PGW_NCTX)][벡터] */
UINT64              g_gc_hit, g_gc_miss;
extern UINT64       tlb_xgen(void);
extern unsigned     tlb_set_idx(void);
static inline const UINT8 *gc_host(UINT32 gpa, UINT32 n)
{
    if (!gpa_in_ram(gpa, n) || (gpa & 0xFFFu) + n > 0x1000u) return (const UINT8 *)0;
    const UINT8 *pg = guest_pages[gpa >> 12];
    return pg ? pg + (gpa & 0xFFFu) : (const UINT8 *)0;
}
static gate_cache_t *gc_get(const jit_cpu_t *c, UINT8 vec)
{
    gate_cache_t *e = &g_gc[tlb_set_idx()][vec];
    const UINT8 *p;
    if (!e->valid || e->tlbgen != tlb_xgen() || e->pg != (UINT8)((c->cr0 >> 31) & 1u)
        || e->idt_base != c->idtr.base || e->idt_lim != c->idtr.limit
        || e->gdt_base != c->gdtr.base || e->gdt_lim != c->gdtr.limit) goto miss;
    if (!(p = gc_host(e->gate_gpa, 8u)) || __builtin_memcmp(p, e->gate, 8)) goto miss;
    if (!(p = gc_host(e->cs_gpa, 8u))   || __builtin_memcmp(p, e->csd, 8))  goto miss;
    if (e->has_ss && (!(p = gc_host(e->ss_gpa, 8u)) || __builtin_memcmp(p, e->ssd, 8))) goto miss;
    g_gc_hit++;
    return e;
miss:
    e->valid = 0; g_gc_miss++;
    return (gate_cache_t *)0;
}
/* TSS 의 SS0:ESP0 을 칸의 물리 자리에서 읽는다 — 같은 TR 이고 세대가 같을 때만 (아니면 FALSE → 걷기) */
static BOOLEAN gc_tss_read(const jit_cpu_t *c, const gate_cache_t *e, UINT16 *ss0, UINT32 *esp0)
{
    const UINT8 *ps, *pp;
    if (!e->has_tss || e->tr_base != c->tr.base || e->tr_lim != c->tr.limit || e->tr_type != (UINT8)(c->tr.attrib & 0x0Fu)) return FALSE;
    if (!(pp = gc_host(e->tsp_gpa, e->tsp_w)) || !(ps = gc_host(e->tss_gpa, 2u))) return FALSE;
    *esp0 = e->tsp_w == 4u ? *(const UINT32 *)pp : *(const UINT16 *)pp;
    *ss0  = *(const UINT16 *)ps;
    return TRUE;
}
/* 전달이 «걸어서» 성공한 뒤에 채운다 (걷기의 A 되쓰기 뒤의 바이트를 담는다) */
static void gc_fill(jit_cpu_t *c, UINT8 vec, UINT16 sel, const vm_seg_t *ncs, UINT8 tdpl,
                    BOOLEAN has_ss, UINT16 ss0, const vm_seg_t *nss)
{
    gate_cache_t *e = &g_gc[tlb_set_idx()][vec];
    UINT32 a; const UINT8 *p;
    e->valid = 0;
    if ((sel & 4u) || (has_ss && (ss0 & 4u))) return;
    if (!xlate(c, (UINT32)(c->idtr.base + (UINT32)vec * 8u), 8u, &a)) return;   e->gate_gpa = a;
    if (!xlate(c, (UINT32)(c->gdtr.base + (sel & 0xFFF8u)), 8u, &a)) return;   e->cs_gpa = a;
    if (has_ss && !xlate(c, (UINT32)(c->gdtr.base + (ss0 & 0xFFF8u)), 8u, &a)) return;
    if (has_ss) e->ss_gpa = a;
    if (!(p = gc_host(e->gate_gpa, 8u))) return;               __builtin_memcpy(e->gate, p, 8);
    if (!(p = gc_host(e->cs_gpa, 8u)))   return;               __builtin_memcpy(e->csd, p, 8);
    if (has_ss) { if (!(p = gc_host(e->ss_gpa, 8u))) return;   __builtin_memcpy(e->ssd, p, 8); }
    e->has_tss = 0;
    if (has_ss) {                                               /* TSS 의 ESP0·SS0 자리 (32 · 16 비트 TSS — tss_ring0_stack_any 와 같은 배치) */
        const UINT8 tt = (UINT8)(c->tr.attrib & 0x0Fu);
        UINT32 sp_off, ss_off; UINT8 w;
        if      (tt == 0x9u || tt == 0xBu) { sp_off = 4u; ss_off = 8u; w = 4u; }
        else if (tt == 0x1u || tt == 0x3u) { sp_off = 2u; ss_off = 4u; w = 2u; }
        else return;
        UINT32 ap, as;
        if (xlate(c, (UINT32)(c->tr.base + sp_off), w, &ap) && xlate(c, (UINT32)(c->tr.base + ss_off), 2u, &as)
            && gc_host(ap, w) && gc_host(as, 2u)) {
            e->tsp_gpa = ap; e->tss_gpa = as; e->tsp_w = w; e->tr_type = tt;
            e->tr_base = c->tr.base; e->tr_lim = c->tr.limit; e->has_tss = 1;
        }
        e->nss = *nss; e->ss0 = ss0;
    }
    e->ncs = *ncs; e->tdpl = tdpl; e->has_ss = (UINT8)has_ss;
    e->idt_base = c->idtr.base; e->idt_lim = c->idtr.limit; e->gdt_base = c->gdtr.base; e->gdt_lim = c->gdtr.limit;
    e->pg = (UINT8)((c->cr0 >> 31) & 1u); e->tlbgen = tlb_xgen();
    e->valid = 1;
}

static BOOLEAN deliver_intr_pm(vcpu_t *v, jit_cpu_t *c, UINT8 vec,
                                      BOOLEAN is_software, INT32 errcode)
{
    g_pm_gate_fault_vec = 0;      /* no architectural gate fault recorded yet */
    UINT32 dbg_fcs = (UINT32)c->seg[VM_SEG_CS].selector, dbg_fip = (UINT32)c->rip;
    /* §trap-fault — TRAP 의 fault 조건 (옛 §pf0-ring).  ★로그와 무관하게 여기서 — 링3·사이트 표·
     *   JIT_PMFAULT_LOG 레벨이 발화를 가리지 않는다.  벡터도 안 가린다: 쓰레기 주소로 점프한 결함은
     *   세그먼트 한계면 #GP, 페이지가 없으면 #PF 로 나오고 어느 쪽인지는 조사 전에 모른다.
     *   fetch 서명(#PF · cr2 == CS.base+EIP)은 착지 EIP 가 런마다 달라도 문다
     *   (실측 2026-08-21: 같은 결함이 5D59ED26 ×2 / CA5A365B ×1).
     * ★인수 없는 `fault` 는 «첫» 폴트라 정상 demand-paging #PF 에 one-shot 을 소진한다 — 폴트 지점을
     *   알면 `fault:<eip>`(여럿이면 스펙 여럿), 모르면 `fault:fetch` 로 좁힌다.  화면 서명(§prot-watch)
     *   으로는 이 순간을 못 잡는다: 오류 화면이 뜰 땐 링이 이미 오류 표시 코드로 덮여 있다. */
    if (!is_software && vec <= 0x1Fu) {   /* ★§gate-cache — 아래 디버그 머리는 전부 예외(하드웨어 · ≤ 1F) 갈래다: IRQ·INT n 은 안 밟는다 */
    if (!is_software && vec <= 0x1Fu && trap_fault_any()) {
        UINT32 cb_ = (UINT32)vcpu_seg_base(v, VM_SEG_CS);
        trap_hit(TRAP_FAULT, dbg_fip, (vec == 0x0Eu && (UINT32)c->cr2 == cb_ + dbg_fip) ? 1u : 0u);
    }
    /* --- Env-gated PM (non-V86) HW-fault trace (JIT_PMFAULT_LOG) ---------------
     * Win3.1 386Enh drivers run in protected mode, so a fatal driver fault vectors
     * THROUGH here.  The V86 I/O-virtualization #GP storms that EMM386/Windows
     * deliberately provoke every boot take jit_deliver_intr_v86 instead and are
     * excluded.  #PF(0x0E) excluded = demand-paging noise.  Consecutive identical
     * (vec,cs,ip) collapse with a count so intentional repeat-faults don't flood.
     * The crash fault is the LAST PM fault before the guest drops to real-mode DOS. */
    /* §pmfault-pf — `JIT_PMFAULT_LOG=2` 는 **링0 #PF 도** 포함한다.  기본(=1)이
     * 0x0E 를 통째로 빼는 이유는 demand-paging 소음인데, 그 제외 때문에 «폴트가
     * 하나도 안 찍히는» 실패 회차가 생겼다(Win95 1차 부팅 CONFIGMG).  cpl==0 으로
     * 좁히면 VxD 초기화 중의 커널 폴트만 남아 소음이 실용 범위다. */
    int pmf_en = jit_pmfault_level();
    /* §pmfault-pf-cpl3 — `JIT_PMFAULT_LOG=3` 은 **링3 #PF 도** 받는다.  단
     * demand-paging 소음이 그대로 들어오지 않도록 TRAP 의 `fault:<eip>` 로 지목된
     * EIP 에서만이다(목록이 비어 있으면 링0 만, 즉 =2 와 같다).  Win16 앱이
     * 쓰레기 주소로 점프해 죽는 종류의 결함은 CPL=3 에서 터지므로 링0 게이트
     * 로는 영영 안 잡힌다. */
    BOOLEAN pf_take = (pmf_en >= 2 && c->cpl == 0)
                   || (pmf_en >= 3 && c->cpl != 0 && trap_fault_has_eip()
                       && trap_fault_eip_selected((UINT32)c->rip));
    /* §pmfault-eip-filter — `fault:<eip>` 가 걸려 있으면 그것은 **모든 벡터에
     * 대한 필터**다.  안 그러면 사이트 표(64칸)가 평상시 #GP 로 먼저 차고, 그
     * 뒤로는 매 폴트가 [PMFAULT-OVF] 한 줄씩을 찍어 로그를 덮는다(실측
     * 2026-08-21: Win95 1차 부팅에서 cs=01cf 의 #GP 둘이 초당 수천 줄).
     * 지목한 지점을 아는 조사에서는 그 지점만 보면 된다. */
    /* §pmfault-fetch-gate — `fault:fetch` 는 EIP 목록을 대신하는 필터지
     * «필터 없음» 이 아니다.  처음엔 그냥 우회시켰다가 사이트 표(64칸)가 무해한
     * #NP 35 + #GP 22 로 먼저 차서, 정작 쫓던 #PF 가 슬롯을 못 받아 상세 블록
     * (=링 덤프)이 통째로 안 돌았다(실측 2026-08-21).  그래서 이 모드에서는
     * **#PF 만** 표에 들인다 — 서명 판정은 아래 cr2 가 있는 자리에서 하고,
     * 서명이 안 맞더라도 `[PMFAULT-PF]` 의 cr2/GPR/코드바이트는 남으므로
     * «페치였나 데이터였나» 가 그 한 줄로 갈린다. */
    BOOLEAN eip_sel = trap_fault_fetch()
                    ? (vec == 0x0Eu)
                    : trap_fault_eip_selected((UINT32)c->rip);
    if (!is_software && vec <= 0x1Fu && eip_sel
        && (vec != 0x0Eu || pf_take)) {
        if (pmf_en) {
            /* Per-SITE accounting, not consecutive-run dedupe.  The MMTASK wait is a
             * LOOP over several I/O instructions, so identical (cs,ip) never repeat
             * back to back and a run-length collapser both floods the log and never
             * arms a periodic probe.  Instead: one line per newly-seen (vec,cs,ip)
             * with its instruction bytes + regs (which port does this site hit?),
             * then a periodic census of every site's hit count together with the PIC
             * state — the loop's identity and the IRQ environment it is waiting on,
             * in one place.  Consecutive censuses' deltas say which device lines are
             * still latching while the guest spins. */
            enum { PMF_SITES = 64 };
            static struct { UINT32 cs, ip, n; UINT8 vec; } site[PMF_SITES];
            static int   nsite;
            static UINT32 pmf_tot;
            int si = -1;
            for (int i = 0; i < nsite; i++)
                if (site[i].cs == dbg_fcs && site[i].ip == dbg_fip && site[i].vec == vec) { si = i; break; }
            if (si < 0 && nsite < PMF_SITES) {
                si = nsite++;
                site[si].cs = dbg_fcs; site[si].ip = dbg_fip; site[si].vec = vec; site[si].n = 0;
                serial_printf("[PMFAULT] vec=%02x cs=%04x:%04x err=%08x cpl=%d\n",
                              (UINT64)vec, (UINT64)dbg_fcs, (UINT64)dbg_fip,
                              (UINT64)(UINT32)errcode, (UINT64)c->cpl);
                /* §pmfault-cr2 — #PF 는 «어느 주소가 없었나» 가 전부다.  err 만으로는
                 * present/write/user 비트밖에 못 읽는다.  ★cr2 == cs:eip 이면 페치
                 * 폴트다 (그 서명은 dd1ef1ad 에서 한 번 값을 했다). */
                if (vec == 0x0Eu) {
                    UINT32 cbase = (UINT32)vcpu_seg_base(v, VM_SEG_CS);
                    { extern UINT64 g_kvm_tlb_cross, g_vm_step_n, g_vm_step_unbounded_n;
                      serial_printf("[PMFAULT-PF] tlb: kvm-cross=%lu vmflush=%lu | "
                                    "leaf steps=%lu unbounded=%lu\n",
                                    g_kvm_tlb_cross, g_tlb_vmflush_n,
                                    g_vm_step_n, g_vm_step_unbounded_n); }
                    serial_printf("[PMFAULT-PF] cr2=%08x lin(cs:eip)=%08x %a\n",
                                  (UINT64)(UINT32)c->cr2, (UINT64)(cbase + dbg_fip),
                                  ((UINT32)c->cr2 == cbase + dbg_fip) ? "= FETCH FAULT" : "");
                    /* §pmfault-pf-code — «어느 레지스터가 그 야생 주소를 들고 있었나»
                     * 가 다음 질문이다.  명령 바이트 + 32비트 GPR 전부를 찍는다
                     * (#GP 쪽 PMFAULT-CODE 의 #PF 쌍둥이). */
                    extern BOOLEAN guest_lin_to_phys(vcpu_t *, UINT32, UINT32 *);
                    UINT32 lin = cbase + dbg_fip, ph;
                    serial_printf("[PMFAULT-PF] eax=%08x ecx=%08x edx=%08x ebx=%08x "
                                  "esp=%08x ebp=%08x esi=%08x edi=%08x code:",
                                  (UINT64)(c->gpr[0] & 0xFFFFFFFFu), (UINT64)(c->gpr[1] & 0xFFFFFFFFu),
                                  (UINT64)(c->gpr[2] & 0xFFFFFFFFu), (UINT64)(c->gpr[3] & 0xFFFFFFFFu),
                                  (UINT64)(c->gpr[4] & 0xFFFFFFFFu), (UINT64)(c->gpr[5] & 0xFFFFFFFFu),
                                  (UINT64)(c->gpr[6] & 0xFFFFFFFFu), (UINT64)(c->gpr[7] & 0xFFFFFFFFu));
                    for (int i = 0; i < 12; i++) {
                        if (guest_lin_to_phys(v, lin + (UINT32)i, &ph))
                            serial_printf(" %02x", (UINT64)mem_read8(ph));
                        else serial_printf(" ??");
                    }
                    serial_printf("\n");
                }
                if (vec == 0x0Du) {
                    extern BOOLEAN guest_lin_to_phys(vcpu_t *, UINT32, UINT32 *);
                    UINT32 base = (UINT32)vcpu_seg_base(v, VM_SEG_CS), lin = base + dbg_fip, p;
                    serial_printf("[PMFAULT-CODE] cs=%04x:%04x cs_base=%08x ax=%04x cx=%04x dx=%04x bx=%04x code:",
                        (UINT64)dbg_fcs, (UINT64)dbg_fip, (UINT64)base,
                        (UINT64)(vcpu_gpr(v,0)&0xFFFF), (UINT64)(vcpu_gpr(v,1)&0xFFFF),
                        (UINT64)(vcpu_gpr(v,2)&0xFFFF), (UINT64)(vcpu_gpr(v,3)&0xFFFF));
                    for (int i = 0; i < 16; i++) { if (guest_lin_to_phys(v, lin + (UINT32)i, &p)) serial_printf(" %02x", (UINT64)mem_read8(p)); else serial_printf(" ??"); }
                    serial_printf("\n");
                }
                /* One-shot wide window of the PIC-poll driver's segment: its DOS
                 * device-driver header (name at +10 identifies WHICH driver is
                 * spinning) plus the code around the poll loop, for offline
                 * disassembly — the 16-byte per-site peek is too small to show
                 * what the loop programs before it starts waiting. */
                if (dbg_fcs == 0x014fu) { static int wide = 0; if (!wide) { wide = 1;
                    extern BOOLEAN guest_lin_to_phys(vcpu_t *, UINT32, UINT32 *);
                    UINT32 base = (UINT32)vcpu_seg_base(v, VM_SEG_CS), p;
                    static const UINT32 win[][2] = { { 0x000u, 0x040u }, { 0x180u, 0x400u } };
                    for (unsigned w = 0; w < 2; w++)
                        for (UINT32 off = win[w][0]; off < win[w][1]; off += 16) {
                            serial_printf("[SEGDUMP] %04x:", (UINT64)off);
                            for (UINT32 i = 0; i < 16; i++) {
                                if (guest_lin_to_phys(v, base + off + i, &p)) serial_printf(" %02x", (UINT64)mem_read8(p));
                                else serial_printf(" ??");
                            }
                            serial_printf("\n");
                        }
                } }
            }
            if (si >= 0) {
                site[si].n++;
                /* Rare-site timeline.  The per-tick virtualization storms (timer
                 * ISR I/O, driver CLI/STI) go quiet after a few hits, while a
                 * one-off fault — the kind that ends in a UAE — prints with the
                 * shared tick stamp next to the device traces. */
                if (site[si].n <= 4u)
                    serial_printf("[PMF] t=%d vec=%02x cs=%04x:%04x err=%08x cpl=%d n=%d\n",
                                  (UINT64)pic_debug_tick(), (UINT64)vec,
                                  (UINT64)dbg_fcs, (UINT64)dbg_fip,
                                  (UINT64)(UINT32)errcode, (UINT64)c->cpl,
                                  (UINT64)site[si].n);
            }
            else { /* table full: still surface each overflow fault, rate-limited,
                    * so a one-off fatal fault can't hide behind the storm sites. */
                static UINT32 ovf; if (ovf++ < 64u)
                    serial_printf("[PMFAULT-OVF] vec=%02x cs=%04x:%04x err=%08x cpl=%d\n",
                                  (UINT64)vec, (UINT64)dbg_fcs, (UINT64)dbg_fip,
                                  (UINT64)(UINT32)errcode, (UINT64)c->cpl);
            }
            if ((++pmf_tot % 4096u) == 0u) {
                UINT8 ps[6]; UINT32 pc[16];
                pic_debug_state(ps); pic_debug_raise_counts(pc);
                serial_printf("[PMF-CENSUS] t=%d tot=%d | m IRR=%02x ISR=%02x IMR=%02x | s IRR=%02x ISR=%02x IMR=%02x\n",
                              (UINT64)pic_debug_tick(), (UINT64)pmf_tot,
                              (UINT64)ps[0], (UINT64)ps[1], (UINT64)ps[2],
                              (UINT64)ps[3], (UINT64)ps[4], (UINT64)ps[5]);
                serial_printf("[PMF-CENSUS] sites:");
                for (int i = 0; i < nsite; i++)
                    serial_printf(" %04x:%04x=%d", (UINT64)site[i].cs, (UINT64)site[i].ip, (UINT64)site[i].n);
                serial_printf("\n[PMF-CENSUS] irq-latches:");
                for (int i = 0; i < 16; i++)
                    if (pc[i]) serial_printf(" %d=%d", (UINT64)i, (UINT64)pc[i]);
                UINT32 sb[8]; sb16_debug_snap(sb);
                serial_printf("\n[PMF-CENSUS] sb16: cmd=%d dmastart=%d irq=%d ack=%d mode=%d active=%d count=%d rate=%d\n",
                              (UINT64)sb[0], (UINT64)sb[1], (UINT64)sb[2], (UINT64)sb[3],
                              (UINT64)sb[4], (UINT64)sb[5], (UINT64)sb[6], (UINT64)sb[7]);
                UINT32 at[8]; ata_debug_snap(at);
                serial_printf("[PMF-CENSUS] atapi: pkt=%d read=%d irq=%d/%d nien=%d/%d lastcmd=%02x\n",
                              (UINT64)at[0], (UINT64)at[1], (UINT64)at[2], (UINT64)at[3],
                              (UINT64)at[4], (UINT64)at[5], (UINT64)at[6]);
            }
        }
    }
    }
    /* errcode >= 0: a fault/abort that pushes an error code as the final (lowest)
     * frame element, element-sized like the rest of the frame (286 gate=word,
     * 386 gate=dword).  errcode < 0: interrupt / INT n — no error code. */
    /* 1. read the 8-byte IDT gate descriptor */
    UINT32 goff = (UINT32)vec * 8u;
    if ((UINT64)goff + 7u > (UINT64)c->idtr.limit) {
        g_intr_pm_reason = IPMF_IDT_LIMIT;
        /* A software INT n past the IDT limit is #GP with the IDT-selector error
         * code (EXT=0, IDT=1, index=vec) — the same record the gate-DPL check
         * leaves, so ih_int_vec delivers it in-jit instead of handing the INT to
         * the VM.  대항해시대Ⅳ PK runs `INT 68h` (debugger probe) from ring 3 over
         * and over under Win98, whose IDT stops short of 68h (2026-10-30 jit-gap).
         * Hardware / exception vectors past the limit stay with the VM. */
        if (is_software) { g_pm_gate_fault_vec = 13; g_pm_gate_fault_err = (UINT16)((UINT32)vec * 8u + 2u); }
        return FALSE;
    }
    UINT8 g[8];   /* ★IDT 는 8 바이트 정렬만 — 게이트가 4 KB 경계에 걸칠 수 있다 (read_desc8 이 그것을 안다) */
    gate_cache_t *gce = gc_get(c, vec);                                    /* §gate-cache */
    if (gce) __builtin_memcpy(g, gce->gate, 8);
    else if (!read_desc8(c, (UINT32)(c->idtr.base + goff), g)) { g_intr_pm_reason = IPMF_IDT_PAGED; return FALSE; }

    UINT8 gacc = g[5];
    if ((gacc & 0x80u) == 0)                         { g_intr_pm_reason = IPMF_GATE_NP; return FALSE; }  /* P=0 → #NP */
    UINT8 gtype = gacc & 0x1Fu;                       /* S=0 for gates */
    /* Gate size drives the PUSH operand size: 286 gate (0x6 int / 0x7 trap) →
     * 16-bit (word) frame; 386 gate (0xE / 0xF) → 32-bit (dword).  Even type =
     * interrupt gate (clears IF on entry); odd = trap gate (leaves IF). */
    BOOLEAN gate32;
    if      (gtype == 0x0Eu || gtype == 0x0Fu) gate32 = TRUE;
    else if (gtype == 0x06u || gtype == 0x07u) gate32 = FALSE;
    else if (gtype == 0x05u) {
        /* §tss-switch — 태스크 게이트 (Bochs interrupt() BX_TASK_GATE).  TSS 셀렉터는 게이트의
         * [2..3]; TI=1 → #GP(tss) · GDT 한도 밖 → #GP(tss) · avail TSS 아니면 #GP(tss) ·
         * P=0 → #NP(tss).  이 폴트들은 전달 자체의 폴트라 여기서는 VM 에 넘긴다(옛 동작);
         * 정상 경로만 여기서 스위치한다.  오류 코드는 새 스택에 TSS 폭으로 민다. */
        UINT16 tsel = (UINT16)((UINT32)g[2] | ((UINT32)g[3] << 8));
        if (tsel & 0x4u)                                 { g_intr_pm_reason = IPMF_GATE_TYPE; return FALSE; }
        UINT32 toff = tsel & 0xFFF8u;
        if ((UINT64)toff + 7u > (UINT64)c->gdtr.limit)   { g_intr_pm_reason = IPMF_GATE_TYPE; return FALSE; }
        UINT8 td[8];
        if (!read_desc8(c, (UINT32)(c->gdtr.base + toff), td)) { g_intr_pm_reason = IPMF_GATE_TYPE; return FALSE; }
        UINT8 tt = td[5] & 0x1Fu;
        if ((tt != 0x01u && tt != 0x09u) || (td[5] & 0x80u) == 0) { g_intr_pm_reason = IPMF_GATE_TYPE; return FALSE; }
        step_res_t r = tss_switch(c, tsel, td, 3 /* INT */, (UINT32)c->rip, errcode >= 0, (UINT32)errcode);
        if (r != STEP_OK) { g_intr_pm_reason = IPMF_GATE_TYPE; return FALSE; }
        irqdbg_rec(1, vec, (UINT16)tsel, dbg_fcs, dbg_fip, c->seg[VM_SEG_CS].selector, (UINT32)c->rip);
        return TRUE;
    }
    else                                       { g_intr_pm_reason = IPMF_GATE_TYPE; return FALSE; }  /* non-gate → VM */
    BOOLEAN int_gate = (gtype & 1u) == 0;
    UINT8   es = gate32 ? 4u : 2u;                    /* frame element size (bytes) */
    /* Tracked CPL, NOT CS.RPL: in a raw real<->PM switch window (RTM) CS still
     * holds a real-mode-style selector whose low bits are garbage as an RPL —
     * CS&3=3 while真 CPL=0 made this take the ring-CHANGE path for a ring-0
     * same-ring IRQ, switching onto the TSS SS0 stack mid-flight and clobbering
     * the live ring-0 stack (the verify-window Tyrian wedge: the next IRET
     * popped CS=0x3963 garbage → #GP).  Bochs exception.cc uses CPL throughout. */
    UINT8 cpl  = c->cpl;
    UINT8 gdpl = (gacc >> 5) & 3u;
    if (is_software && gdpl < cpl) {                  /* INT n gate DPL<CPL → #GP(vec*8+2) */
        g_intr_pm_reason = IPMF_GATE_DPL;
        /* present (passed P=0), valid gate type, DPL<CPL → the architectural fault
         * is #GP with the IDT-selector error code (EXT=0, IDT=1, index=vec). */
        g_pm_gate_fault_vec = 13;
        g_pm_gate_fault_err = (UINT16)((UINT32)vec * 8u + 2u);
        return FALSE;
    }

    UINT16 sel = (UINT16)((UINT32)g[2] | ((UINT32)g[3] << 8));
    UINT32 off = (UINT32)g[0] | ((UINT32)g[1] << 8)
               | ((UINT32)g[6] << 16) | ((UINT32)g[7] << 24);  /* 16-bit gate: g[6..7]=0 */

    /* 2. walk target CS as a code segment.  tdpl = descriptor DPL = the new CPL
     *    on a privilege change; conforming reads from the access byte (attrib
     *    low byte = raw access, bit 2 = C). */
    vm_seg_t ncs; UINT8 tdpl;
    if (gce) { ncs = gce->ncs; tdpl = gce->tdpl; }                         /* §gate-cache — 같은 서술자 바이트 = 같은 걷기 결과 */
    else if (pm_seg_walk_code(c, sel, &ncs, &tdpl) != PMSEG_OK) { g_intr_pm_reason = IPMF_CS_WALK; return FALSE; }
    BOOLEAN conforming = (ncs.attrib & 0x04u) != 0;
    if (tdpl > cpl)                                   { g_intr_pm_reason = IPMF_CS_DPL; return FALSE; } /* target less privileged → #GP → VM */
    if (off > ncs.limit)                              { g_intr_pm_reason = IPMF_OFF_LIMIT; return FALSE; } /* entry beyond CS limit → #GP → VM */

    UINT32 oflags = (UINT32)c->rflags;
    UINT16 ocs    = (UINT16)c->seg[VM_SEG_CS].selector;
    UINT32 oeip   = (UINT32)c->rip;

    if (tdpl == cpl || conforming) {
        /* ---- same-privilege entry: 3-element frame (FLAGS, CS, IP) on the
         *      current stack.  Element size = gate size; stack addressing (SP vs
         *      ESP) = current SS.B.  No error code (HW IRQ / INT n). */
        vm_seg_t ss = c->seg[VM_SEG_SS];
        BOOLEAN ss32 = vm_seg_is_32bit(ss);
        UINT32 sp = ss32 ? (UINT32)c->gpr[4] : (UINT32)(c->gpr[4] & 0xFFFFu);
        UINT32 nfr = (errcode >= 0) ? 4u : 3u;
        UINT32 o_fl = sp - es, o_cs = sp - 2u*es, o_ip = sp - 3u*es, o_err = sp - 4u*es;
        if (!ss32) { o_fl &= 0xFFFFu; o_cs &= 0xFFFFu; o_ip &= 0xFFFFu; o_err &= 0xFFFFu; }
        UINT32 fp;
        if (sp >= nfr*es && stack_frame_phys(c, sp - nfr*es, nfr*es, es, ss32 ? 0xFFFFFFFFull : 0xFFFFull, &fp)) {   /* §frame-once */
            UINT32 fv[4] = { oflags, ocs, oeip, (UINT32)errcode };      /* 높은 슬롯부터 */
            frame_store(fp, fv, nfr, es);                                /* §frame-batch */
        } else {
            if (!stack_probe_quiet(c, o_fl, es) || !stack_probe_quiet(c, o_cs, es) ||
                !stack_probe_quiet(c, o_ip, es))                { g_intr_pm_reason = IPMF_SAME_STACK_PROBE; return FALSE; }
            if (errcode >= 0 && !stack_probe_quiet(c, o_err, es)) { g_intr_pm_reason = IPMF_SAME_ERR_PROBE; return FALSE; }

            stack_write(c, o_fl, es, oflags);             /* pre-probed: cannot fail */
            stack_write(c, o_cs, es, ocs);
            stack_write(c, o_ip, es, oeip);
            if (errcode >= 0) stack_write(c, o_err, es, (UINT32)errcode);
        }
        UINT32 newsp = sp - nfr*es;
        if (ss32) c->gpr[4] = newsp;
        else      c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | (newsp & 0xFFFFu);

        /* commit: clear TF/NT/RF; clear IF for an interrupt gate.  CPL unchanged
         * → CS RPL = cpl. */
        c->rflags &= ~((UINT64)RFLAGS_TF | (1ull << 14) | (1ull << 16));   /* TF, NT, RF */
        if (int_gate) c->rflags &= ~(UINT64)RFLAGS_IF;
        c->int_shadow = 0;        /* control transfer breaks the STI/MOV-SS shadow
                                   * (Bochs exception.cc interrupt(): inhibit_mask = 0) */
        if (!gce) gc_fill(c, vec, sel, &ncs, tdpl, FALSE, 0, (const vm_seg_t *)0);   /* §gate-cache */
        ncs.selector = (UINT16)((sel & 0xFFFCu) | cpl);
        c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
        c->rip = off;
        irqdbg_rec(1, vec, (UINT16)c->idtr.limit, dbg_fcs, dbg_fip,
                   (UINT32)ncs.selector, (UINT32)c->rip);
        irqev_dlv(IRQEV_DLV_PM, vec, (UINT16)(c->rflags & 0xFFFFu),
                  (UINT16)dbg_fcs, dbg_fip, (UINT16)ncs.selector, (UINT32)c->rip);
        g_intr_pm_reason = IPMF_OK;
        return TRUE;
    }

    /* ---- inter-privilege entry (tdpl < cpl, non-conforming): ring change to a
     *      more-privileged level.  New CPL = tdpl.  Load SS:(E)SP for the new
     *      level from the TSS, push a 5-element frame (SS, oldSP, FLAGS, CS, oldIP
     *      — no error code) on that ring stack.  Element size = gate size; stack
     *      addressing = new SS.B.  Mirrors Bochs interrupt() inner-privilege path
     *      (cpu/exception.cc); PM keeps VM=0 and the data segments unchanged. */
    if (tdpl != 0)                                    { g_intr_pm_reason = IPMF_INTERPRIV_NONZERO; return FALSE; } /* only ring-0 target modeled (TSS SS0:(E)SP0) */
    UINT16 ss0; UINT32 esp0;
    if (gce && gc_tss_read(c, gce, &ss0, &esp0)) { }                       /* §gate-cache — 값은 매번 읽는다 (자리만 담았다) */
    else if (!tss_ring0_stack_any(c, &ss0, &esp0))    { g_intr_pm_reason = IPMF_TSS_STACK; return FALSE; } /* unmodeled/absent TSS → VM */
    vm_seg_t nss;
    if (gce && gce->has_ss && gce->ss0 == ss0) nss = gce->nss;            /* §gate-cache */
    else if (pm_seg_walk_data(c, ss0, &nss, /*cpl=*/tdpl) != PMSEG_OK) { g_intr_pm_reason = IPMF_SS_WALK; return FALSE; }
    if (((nss.attrib >> 5) & 3u) != tdpl)             { g_intr_pm_reason = IPMF_SS_DPL; return FALSE; } /* SS.DPL must == new CPL */
    if ((ss0 & 3u) != tdpl)                           { g_intr_pm_reason = IPMF_SS_RPL; return FALSE; } /* SS.RPL must == new CPL */
    BOOLEAN ss32 = vm_seg_is_32bit(nss);
    UINT32  sp0  = ss32 ? esp0 : (esp0 & 0xFFFFu);
    UINT16  oss  = (UINT16)c->seg[VM_SEG_SS].selector;
    UINT32  oesp = (UINT32)c->gpr[4];

    /* probe all slots (high→low: SS, SP, FLAGS, CS, IP, [ERRCODE]) before any
     * mutation.  A fault (errcode>=0) pushes the error code as the 6th, lowest
     * element. */
    UINT32 nfr = (errcode >= 0) ? 6u : 5u;
    UINT32 fval[6] = { oss, oesp, oflags, ocs, oeip, (UINT32)errcode };
    UINT32 fp;
    if (sp0 >= es*nfr && sys_span_phys(c, (UINT32)(nss.base + sp0 - es*nfr), es*nfr, &fp)) {   /* §frame-once */
        frame_store(fp, fval, nfr, es);                                  /* §frame-batch */
    } else {
        UINT32 lin[6];   /* 선형 — 슬롯이 4 KB 경계에 걸칠 수 있다 (sys_probe · sys_wr) */
        for (UINT32 k = 1; k <= nfr; k++) {
            UINT32 ptr = sp0 - es*k;
            if (!ss32) ptr &= 0xFFFFu;
            lin[k-1] = (UINT32)(nss.base + ptr);
            if (!sys_probe(c, lin[k-1], es)) { g_intr_pm_reason = IPMF_STACK_PAGED; return FALSE; }
        }
        for (UINT32 k = 0; k < nfr; k++) (void)sys_wr(c, lin[k], es, es == 2u ? (UINT16)fval[k] : fval[k]);   /* 짚었다: 못 실패한다 */
    }

    if (!gce || !gce->has_ss || gce->ss0 != ss0) gc_fill(c, vec, sel, &ncs, tdpl, TRUE, ss0, &nss);   /* §gate-cache */
    /* commit: new ring stack (RPL = new CPL), (E)SP past the frame, clear TF/NT/RF
     * (+IF on an interrupt gate), load CS at the new CPL.  Data segments unchanged. */
    nss.selector = (UINT16)((ss0 & 0xFFFCu) | tdpl);
    c->seg[VM_SEG_SS] = nss; jit_segfb_one(c, VM_SEG_SS);
    UINT32 newsp = sp0 - nfr*es;
    if (ss32) c->gpr[4] = newsp;
    else      c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | (newsp & 0xFFFFu);
    c->rflags &= ~((UINT64)RFLAGS_TF | (1ull << 14) | (1ull << 16));   /* TF, NT, RF */
    if (int_gate) c->rflags &= ~(UINT64)RFLAGS_IF;
    c->int_shadow = 0;            /* control transfer breaks the STI/MOV-SS shadow
                                   * (Bochs exception.cc interrupt(): inhibit_mask = 0) */
    ncs.selector = (UINT16)((sel & 0xFFFCu) | tdpl);
    c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
    c->cpl = tdpl;                 /* ring change → new CPL */
    c->rip = off;
    irqdbg_rec(1, vec, (UINT16)c->idtr.limit, dbg_fcs, dbg_fip,
               (UINT32)ncs.selector, (UINT32)c->rip);
    irqev_dlv(IRQEV_DLV_PM, vec, (UINT16)(c->rflags & 0xFFFFu),
              (UINT16)dbg_fcs, dbg_fip, (UINT16)ncs.selector, (UINT32)c->rip);
    g_intr_pm_reason = IPMF_OK;
    return TRUE;
}

/* Read SS0:ESP0 (ring-0 stack) from the current 32-bit TSS for a privilege-
 * change interrupt entry.  TR base/limit/type come from the VMCS hidden cache
 * (no GDT walk).  Bochs cpu/tasking.cc get_SS_ESP_from_TSS: 32-bit TSS, pl=0 ->
 * ESP0 @ base+4, SS0 @ base+8.  16-bit TSS / out-of-limit / paged-absent ->
 * FALSE (caller falls back to VM). */
BOOLEAN tss_ring0_stack32(jit_cpu_t *c, UINT16 *ss0, UINT32 *esp0)
{
    UINT8 type = (UINT8)(c->tr.attrib & 0x0Fu);
    if (type != 0x9u && type != 0xBu)               return FALSE;  /* 32-bit avail/busy TSS only */
    if (4u + 7u > c->tr.limit)                      return FALSE;  /* slot beyond TSS limit (#TS) */
    UINT32 e0, s0;   /* sys_rd — TSS 필드가 4 KB 경계에 걸칠 수 있다 */
    if (!sys_rd(c, (UINT32)(c->tr.base + 4u), 4u, &e0)) return FALSE;
    if (!sys_rd(c, (UINT32)(c->tr.base + 8u), 2u, &s0)) return FALSE;
    *esp0 = e0;
    *ss0  = (UINT16)s0;
    return TRUE;
}

/* Ring-0 SS:(E)SP0 from the current TSS, handling BOTH 16-bit (type 1/3) and
 * 32-bit (type 9/B) TSS layouts.  32-bit TSS: ESP0 @ base+4 (dword), SS0 @
 * base+8.  16-bit TSS: SP0 @ base+2 (word), SS0 @ base+4.  *esp0 is the full
 * ESP0 (32-bit TSS) or the zero-extended SP0 (16-bit TSS); the caller uses the
 * new SS.B to decide SP vs ESP addressing.  FALSE on a non-TSS type, an
 * out-of-limit, or a paged-absent slot (caller falls back to the VM). */
BOOLEAN tss_ring0_stack_any(jit_cpu_t *c, UINT16 *ss0, UINT32 *esp0)
{
    UINT8 type = (UINT8)(c->tr.attrib & 0x0Fu);
    UINT32 sp_off, ss_off; UINT8 sp_w;
    if      (type == 0x9u || type == 0xBu) { sp_off = 4u; ss_off = 8u; sp_w = 4u; }  /* 32-bit TSS */
    else if (type == 0x1u || type == 0x3u) { sp_off = 2u; ss_off = 4u; sp_w = 2u; }  /* 16-bit TSS */
    else                                   return FALSE;
    if ((UINT64)ss_off + 1u > (UINT64)c->tr.limit)  return FALSE;  /* SS0 slot beyond TSS limit (#TS) */
    UINT32 e0, s0;   /* sys_rd — 4 KB 걸침 허용 */
    if (!sys_rd(c, (UINT32)(c->tr.base + sp_off), sp_w, &e0)) return FALSE;
    if (!sys_rd(c, (UINT32)(c->tr.base + ss_off), 2u,   &s0)) return FALSE;
    *esp0 = e0;
    *ss0  = (UINT16)s0;
    return TRUE;
}

/* Axis-5 I/O permission check: does an IN/OUT/INS/OUTS to [port, port+size) at the
 * current CPL raise #GP(0)?  Protected mode consults the TSS I/O permission bitmap
 * ONLY when CPL > IOPL (CPL<=IOPL is unconditionally allowed).  Real mode (PE=0)
 * always permits I/O; V86 — which always consults the IOPB regardless of IOPL — is
 * a SEPARATE arm, left permissive here.  Denied (=> #GP(0)) when the covering
 * bitmap bit is 1, the bitmap byte lies beyond the TSS limit, or there is no 32-bit
 * TSS / no iomap-base field (Intel SDM: an absent or short I/O map disallows all
 * ports).  iomap base = the word at TSS+0x66.  Returns TRUE if the CALLER should
 * deliver #GP(0) (the caller owns the delivery: pm_fault+pm_deliver_fault in the
 * INS/OUTS handler, or the JIT IN/OUT bail).  TSS reads mirror tss_ring0_stack*. */
BOOLEAN io_port_gp(jit_cpu_t *c, UINT16 port, UINT32 size)
{
    if (!(c->cr0 & 1u))        return FALSE;       /* real mode: I/O always allowed        */
    /* Protected mode: CPL<=IOPL is unconditionally allowed (no IOPB).  V86 mode is
     * DIFFERENT — I/O ALWAYS consults the IOPB, IOPL-independently (IOPL in V86
     * gates CLI/STI/PUSHF/POPF/INT/IRET, not I/O), so it falls straight through to
     * the bitmap walk below even at IOPL=3.  (axis-5 V86 arm, tcpuv86i.) */
    if (!(c->rflags & RFLAGS_VM)) {
        UINT16 iopl = (UINT16)((c->rflags >> 12) & 3u);
        if (c->cpl <= iopl)    return FALSE;        /* PM CPL<=IOPL: allowed, no IOPB        */
    }

    UINT8 type = (UINT8)(c->tr.attrib & 0x0Fu);
    if (type != 0x9u && type != 0xBu)             return TRUE;  /* not a 32-bit TSS → denied */
    if ((UINT64)0x66u + 1u > (UINT64)c->tr.limit) return TRUE;  /* no iomap-base word → denied */
    UINT32 mapbase;   /* sys_rd — 기준 워드가 4 KB 경계에 걸쳐도 «거부» 가 아니다 */
    if (!sys_rd(c, (UINT32)(c->tr.base + 0x66u), 2u, &mapbase)) return TRUE;
    for (UINT32 pp = port; pp < (UINT32)port + size; pp++) {
        UINT32 byteoff = mapbase + (pp >> 3);
        if ((UINT64)byteoff > (UINT64)c->tr.limit)           return TRUE;  /* beyond limit → denied */
        UINT32 pb;
        if (!xlate(c, (UINT32)(c->tr.base + byteoff), 1, &pb)) return TRUE;
        if (mem_read8(pb) & (1u << (pp & 7u)))               return TRUE;  /* bitmap bit set → denied */
    }
    return FALSE;
}

/* V86-mode interrupt delivery (Bochs cpu/exception.cc interrupt() v8086 path).
 * V86 interrupts ALWAYS change privilege ring3->ring0: load SS0:ESP0 from the
 * TSS, push the 9-dword V86 frame (GS/FS/DS/ES, old SS/ESP, EFLAGS, old CS/EIP)
 * on the ring-0 stack, zero the V86 data segments, load CS:EIP + SS:ESP, clear
 * VM/IF/TF/NT/RF.  Scope: 32-bit interrupt/trap gate + 32-bit ring-0 stack +
 * ring-0 code target, VME off.  Everything else returns FALSE so the VM does
 * the architecturally-correct delivery.  is_software gates the gate-DPL==3 #GP
 * check for INT n (a hardware IRQ is exempt). */
/* Gate-fault recorded by the pre-checks below (see jit_internal.h). */
UINT8  g_v86_gate_fault_vec;
UINT16 g_v86_gate_fault_err;
/* ★V86 전달이 물러난 «이유» — [jit-gap] 줄이 찍는다 (전에는 버렸다). */
const char *g_v86_fail_why = "-";

static BOOLEAN deliver_intr_v86(vcpu_t *v, jit_cpu_t *c, UINT8 vec, BOOLEAN is_software, INT32 errcode);
/* ★§pacer — V86 에서의 전달은 언제나 링 0 모니터로 간다 = OUTER (86Box pmodeint 도 VM 이면 바깥 경로). */
BOOLEAN jit_deliver_intr_v86(vcpu_t *v, jit_cpu_t *c, UINT8 vec, BOOLEAN is_software, INT32 errcode)
{
    BOOLEAN ok = deliver_intr_v86(v, c, vec, is_software, errcode);
    if (ok) {
        jit_pace_ev(c, is_software ? CPU_EV_INT_SW : CPU_EV_INT_HW, 1);
        jit_pace_ev(c, CPU_EV_INT_PM_OUTER, 1);
    }
    return ok;
}
static BOOLEAN deliver_intr_v86(vcpu_t *v, jit_cpu_t *c, UINT8 vec,
                                       BOOLEAN is_software, INT32 errcode)
{
    g_v86_gate_fault_vec = 0;   /* no architectural gate fault recorded yet */
    UINT32 dbg_fcs = (UINT32)c->seg[VM_SEG_CS].selector, dbg_fip = (UINT32)c->rip;
    /* errcode >= 0: a fault (#GP from an IOPL-sensitive instruction, …) that
     * pushes its error code as the final (lowest) frame element after the
     * 9-dword V86 frame.  errcode < 0: hardware IRQ / INT n — no error code. */
    /* Any guard we can't model returns FALSE so the VM does the architecturally-
     * correct delivery.  The `r` reason tag is kept at each site for readability. */
    #define V86FAIL(r) do { g_v86_fail_why = (r); return FALSE; } while (0)

    /* CR4.VME only changes V86 interrupt delivery for SOFTWARE INT n (the TSS
     * redirection bitmap + VIF-as-IF push), which ih_int_vec resolves up front
     * via jit_v86_redirect_intr: a redirected INT n never reaches here, and a
     * NON-redirected one (redirection bit set) only arrives with IOPL==3, where
     * Bochs falls through to the plain protected_mode_int path — byte-identical
     * to the non-VME delivery below.  For a HARDWARE external IRQ the VME and
     * non-VME frames are likewise identical (v86_redirect_interrupt is gated on
     * BX_SOFTWARE_INTERRUPT, so an IRQ takes protected_mode_int either way; the
     * pushed EFLAGS is the raw image, no IF←VIF substitution).  So this delivery
     * is VME-agnostic — no VME bail. */

    /* IDT gate (same layout as PM).  Pre-checks follow Bochs protected_mode_int
     * ORDER: (1) IDT-limit, (2) valid/type, (3) software-INT DPL, (4) present —
     * so the RIGHT architectural fault is raised.  A fault case records
     * g_v86_gate_fault_{vec,err} (13=#GP / 11=#NP, err=vec*8+2) and V86FAILs; the
     * caller (ih_int_vec) then delivers it in-jit (RIP restored to the INT insn)
     * rather than round-tripping to the VM.  Unmodeled-but-not-a-fault edges (paged
     * IDT, 286/task gate) V86FAIL WITHOUT recording → clean VM fallback.  ((gate-P=0)
     * on an all-zero gate is NOT #NP: an empty gate is type 0 = invalid → #GP, caught
     * by the type check first — the EMM386 IVT-shadow case.) */
    #define GATE_GP()  do { g_v86_gate_fault_vec = 13; g_v86_gate_fault_err = (UINT16)((UINT32)vec*8u+2u); } while (0)
    #define GATE_NP()  do { g_v86_gate_fault_vec = 11; g_v86_gate_fault_err = (UINT16)((UINT32)vec*8u+2u); } while (0)
    UINT32 goff = (UINT32)vec * 8u;
    if ((UINT64)goff + 7u > (UINT64)c->idtr.limit) { GATE_GP(); V86FAIL("IDT-limit→#GP"); }
    UINT8 g[8];   /* 4 KB 걸침 허용 — read_desc8 */
    gate_cache_t *gce = gc_get(c, vec);                                    /* §gate-cache — PM 전달과 같은 칸 */
    if (gce) __builtin_memcpy(g, gce->gate, 8);
    else if (!read_desc8(c, (UINT32)(c->idtr.base + goff), g)) V86FAIL("IDT-xlate");  /* paged IDT → VM */
    UINT8 gacc = g[5];
    UINT8 gtype = gacc & 0x1Fu;
    /* (2) valid gate type: task(5)/286-int(6)/286-trap(7)/386-int(0xE)/386-trap(0xF).
     * Anything else (incl. the all-zero EMM386 IVT-shadow gate, type 0) → #GP. */
    if (gtype != 5u && gtype != 6u && gtype != 7u &&
        gtype != 0x0Eu && gtype != 0x0Fu)          { GATE_GP(); V86FAIL("gate-invalid→#GP"); }
    /* (3) software INT n in V86 (CPL 3): gate DPL must be >= CPL, else #GP. */
    UINT8 gdpl = (gacc >> 5) & 3u;
    if (is_software && gdpl < 3u)                   { GATE_GP(); V86FAIL("gate-DPL→#GP"); }
    /* (4) present. */
    if ((gacc & 0x80u) == 0)                        { GATE_NP(); V86FAIL("gate-P=0→#NP"); }
    /* Present, DPL-ok, valid gate — but we only MODEL 386 int/trap delivery; a
     * 286/task gate is deliverable but unmodeled → clean VM fallback (no fault). */
    if (gtype != 0x0Eu && gtype != 0x0Fu)           V86FAIL("gate-286/task→VM");
    #undef GATE_GP
    #undef GATE_NP

    UINT16 sel = (UINT16)((UINT32)g[2] | ((UINT32)g[3] << 8));
    UINT32 off = (UINT32)g[0] | ((UINT32)g[1] << 8)
               | ((UINT32)g[6] << 16) | ((UINT32)g[7] << 24);

    /* target CS: ring-0 (DPL 0) code segment */
    vm_seg_t ncs; UINT8 tdpl;
    if (gce) { ncs = gce->ncs; tdpl = gce->tdpl; }                         /* §gate-cache */
    else if (pm_seg_walk_code(c, sel, &ncs, &tdpl) != PMSEG_OK) V86FAIL("CS-walk");
    if (tdpl != 0)                                  V86FAIL("CS-dpl!=0");  /* v8086: CS.dpl must be 0 */

    /* ring-0 stack from TSS (writable data segment, B=0 or 1) */
    UINT16 ss0; UINT32 esp0;
    const UINT8 trt = (UINT8)(c->tr.attrib & 0x0Fu);   /* 칸은 16 비트 TSS 도 담는다 — V86 은 32 비트 TSS 만 (tss_ring0_stack32) */
    if (gce && (trt == 0x9u || trt == 0xBu) && c->tr.limit >= 11u && gc_tss_read(c, gce, &ss0, &esp0)) { }
    else if (!tss_ring0_stack32(c, &ss0, &esp0))    V86FAIL("tss-read");
    vm_seg_t nss;
    /* Ring 3 (V86) -> ring 0 stack switch: SS0 is checked against the NEW CPL
     * (0), not CS&3 (which is a meaningless real-mode segment value in V86). */
    if (gce && gce->has_ss && gce->ss0 == ss0) nss = gce->nss;            /* §gate-cache */
    else if (pm_seg_walk_data(c, ss0, &nss, /*cpl=*/0) != PMSEG_OK) V86FAIL("SS0-walk");
    /* SS0.B picks the stack ADDRESSING (ESP vs 16-bit-wrapped SP, Bochs
     * exception.cc inner-privilege d_b split); the PUSH element size stays the
     * gate's (32-bit gate → dwords even on a B=0 stack). */
    BOOLEAN ss0_32 = vm_seg_is_32bit(nss);
    UINT32  sp0    = ss0_32 ? esp0 : (esp0 & 0xFFFFu);

    /* push 9 dwords on the new ring-0 stack (Bochs frame order, high→low):
     * GS,FS,DS,ES, oldSS,oldESP, EFLAGS, oldCS, oldEIP [, ERRCODE].  Probe each
     * slot first (translated through paging) so a paged/absent stack falls back
     * clean. */
    UINT32 nfr = (errcode >= 0) ? 10u : 9u;
    UINT32 fval[10] = { (UINT16)c->seg[VM_SEG_GS].selector, (UINT16)c->seg[VM_SEG_FS].selector,
                        (UINT16)c->seg[VM_SEG_DS].selector, (UINT16)c->seg[VM_SEG_ES].selector,
                        (UINT16)c->seg[VM_SEG_SS].selector, (UINT32)c->gpr[4] /* old ESP */,
                        (UINT32)c->rflags /* V86 EFLAGS (incl VM) */, (UINT16)c->seg[VM_SEG_CS].selector,
                        (UINT32)c->rip /* return EIP */, (UINT32)errcode /* fault error code */ };
    UINT32 fp;
    if (sp0 >= 4u*nfr && sys_span_phys(c, (UINT32)(nss.base + sp0 - 4u*nfr), 4u*nfr, &fp)) {   /* §frame-once */
        frame_store(fp, fval, nfr, 4u);                                  /* §frame-batch */
    } else {
        UINT32 slot[10];   /* 선형 — 4 KB 걸침 허용 (sys_probe · sys_wr) */
        for (UINT32 k = 1; k <= nfr; k++) {
            UINT32 ptr = sp0 - 4u*k;
            if (!ss0_32) ptr &= 0xFFFFu;
            slot[k-1] = (UINT32)(nss.base + ptr);
            if (!sys_probe(c, slot[k-1], 4u))
                V86FAIL("stack-xlate");
        }
        for (UINT32 k = 0; k < nfr; k++) (void)sys_wr(c, slot[k], 4u, fval[k]);
    }
    if (!gce || !gce->has_ss || gce->ss0 != ss0) gc_fill(c, vec, sel, &ncs, 0, TRUE, ss0, &nss);   /* §gate-cache */

    /* commit: new SS:ESP, clear VM/TF/NT/RF + IF(int gate), load CS, zero
     * the V86 data segments (ES/DS/FS/GS), load EIP.  B=0 stack: only SP is
     * loaded (upper ESP bits keep the V86 guest's — Bochs `SP = temp_SP`). */
    nss.selector = (UINT16)(ss0 & 0xFFFCu);
    c->seg[VM_SEG_SS] = nss; jit_segfb_one(c, VM_SEG_SS);
    if (ss0_32) c->gpr[4] = sp0 - 4u*nfr;
    else        c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | ((sp0 - 4u*nfr) & 0xFFFFu);
    c->rflags &= ~((UINT64)RFLAGS_VM | (UINT64)RFLAGS_TF | (1ull << 14) | (1ull << 16));
    if (gtype == 0x0Eu) c->rflags &= ~(UINT64)RFLAGS_IF;
    c->int_shadow = 0;            /* the control transfer breaks any STI/MOV-SS shadow
                                   * (Bochs exception.cc interrupt(): inhibit_mask = 0) */
    ncs.selector = (UINT16)(sel & 0xFFFCu);
    /* CS keeps the descriptor-literal G (canonical).  pm_seg_walk_code already
     * scaled the limit to bytes when G=1, so attrib.G=1 is the true loaded
     * value.  We do NOT force G=0 to match the VM: AMD's EVENTINJ-loaded CS
     * cache merely normalizes a scaled-limit segment to G=0 — a benign
     * representation difference (G=1 + scaled-limit is exactly what every jit
     * data-seg load stores, and VMRUN accepts it).  The previous force mutated
     * jit's delivered state purely to keep the delivery oracle's byte-diff
     * quiet; that's the oracle's job (segment G is don't-care there), not the
     * delivery's. */
    c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
    c->cpl = 0;                   /* V86 interrupt → ring 0 monitor */
    /* SDM INTERRUPT-FROM-VIRTUAL-8086-MODE: ES/DS/FS/GS made NULL.  Ground-truth
     * (VM/EVENTINJ) clears only the SELECTOR + ATTRIB; the hidden base/limit are
     * left at their V86 values (base = sel<<4, limit 0xFFFF).  Clearing those too
     * diverged from the VM (oracle @8/@38/... ).  Match exactly: sel+attrib = 0. */
    for (int s = VM_SEG_ES; s <= VM_SEG_GS; s++) {
        if (s == VM_SEG_CS || s == VM_SEG_SS) continue;           /* zero ES/DS/FS/GS only */
        c->seg[s].selector = 0; c->seg[s].attrib = 0; jit_null_hidden(c, s); jit_segfb_one(c, s);   /* §null-clr */
    }
    c->rip = off;
    irqdbg_rec(2, vec, (UINT16)c->idtr.limit, dbg_fcs, dbg_fip,
               (UINT32)c->seg[VM_SEG_CS].selector, (UINT32)c->rip);
    irqev_dlv(IRQEV_DLV_V86, vec, (UINT16)(c->rflags & 0xFFFFu),
              (UINT16)dbg_fcs, dbg_fip,
              (UINT16)c->seg[VM_SEG_CS].selector, (UINT32)c->rip);
    return TRUE;
    #undef V86FAIL
}

/* VME software INT n redirection — Bochs cpu/vm8086.cc v86_redirect_interrupt,
 * reached from exception.cc interrupt() ONLY for BX_SOFTWARE_INTERRUPT (INT n,
 * not INT3/INTO/hardware) in v8086 mode with CR4.VME set.  INT n consults the
 * 32-byte interrupt-redirection bitmap that sits immediately below the TSS
 * I/O-permission bitmap:
 *   - bit CLEAR -> redirect transparently to the 8086 program's OWN handler:
 *       read CS:IP from the real-mode IVT at LINEAR vector*4, push a 16-bit
 *       FLAGS/CS/IP frame on the V86 stack, load CS:IP, stay in V86.  At IOPL<3
 *       the pushed FLAGS carries VIF in the IF slot (IOPL forced to 3), and the
 *       LIVE VIF (not IF) is cleared — the guest monitor never sees the INT.  At
 *       IOPL==3 it is a plain real-mode-style frame and the live IF is cleared.
 *   - bit SET   -> not redirected: IOPL==3 -> ordinary IDT delivery to the
 *       ring-0 monitor (V86RED_TO_MONITOR, handled by jit_deliver_intr_v86);
 *       IOPL<3 -> #GP(0).
 * The caller has already advanced RIP to the return IP (= the old_IP this frame
 * pushes).  Any paged-absent / page-spanning TSS/IVT/stack access returns
 * V86RED_FALLBACK so the VM does the architecturally-correct delivery. */
v86red_res_t jit_v86_redirect_intr(vcpu_t *v, jit_cpu_t *c, UINT8 vec)
{
    (void)v;
    UINT32 iopl = (UINT32)((c->rflags >> 12) & 3u);

    /* TSS must hold at least the I/O-map base word @ TSS+102 (Bochs: limit<103 #GP). */
    if (c->tr.limit < 103u) return V86RED_GP;

    UINT32 p;
    if (!xlate(c, (UINT32)(c->tr.base + 102u), 2, &p)) return V86RED_FALLBACK;
    UINT32 io_base = mem_read16(p);
    UINT32 offset  = io_base - 32u + (UINT32)(vec >> 3);   /* bitmap byte for this vector */
    if (offset > c->tr.limit)                          return V86RED_GP;  /* beyond TSS */
    if (!xlate(c, (UINT32)(c->tr.base + offset), 1, &p)) return V86RED_FALLBACK;
    UINT8 bitmap = mem_read8(p);

    if (!(bitmap & (1u << (vec & 7u)))) {
        /* --- redirect: transparent 8086-handler delivery (stays in V86) --- */
        UINT16 temp_flags = (UINT16)(c->rflags & 0xFFFFu);

        /* CS:IP from the real-mode IVT at LINEAR vector*4 (through paging). */
        UINT32 iv;
        if (!xlate(c, (UINT32)vec * 4u,      2, &iv)) return V86RED_FALLBACK;
        UINT16 new_ip = mem_read16(iv);
        if (!xlate(c, (UINT32)vec * 4u + 2u, 2, &iv)) return V86RED_FALLBACK;
        UINT16 new_cs = mem_read16(iv);

        if (iopl < 3u) {
            temp_flags |= (UINT16)RFLAGS_IOPL_MASK;          /* pushed IOPL forced to 3 */
            if (c->rflags & RFLAGS_VIF) temp_flags |=  (UINT16)RFLAGS_IF;  /* VIF -> IF slot */
            else                        temp_flags &= ~(UINT16)RFLAGS_IF;
        }

        UINT16 old_cs = (UINT16)c->seg[VM_SEG_CS].selector;
        UINT16 old_ip = (UINT16)(c->rip & 0xFFFFu);

        /* Probe all three 16-bit pushes on the V86 stack FIRST (translated through
         * paging) so a paged-absent / page-split stack falls back clean; commit after. */
        vm_seg_t ss = c->seg[VM_SEG_SS];
        UINT16   sp = (UINT16)(c->gpr[4] & 0xFFFFu);
        UINT32   ph[3]; UINT16 sp_final = sp;
        for (int k = 0; k < 3; k++) {
            sp = (UINT16)(sp - 2u);
            if (!xlate(c, (UINT32)(ss.base + sp), 2, &ph[k])) return V86RED_FALLBACK;
            sp_final = sp;
        }
        mem_write16(ph[0], temp_flags);
        mem_write16(ph[1], old_cs);
        mem_write16(ph[2], old_ip);
        c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | sp_final;

        c->seg[VM_SEG_CS].selector = new_cs;
        c->seg[VM_SEG_CS].base     = (UINT64)new_cs << 4;   /* V86: base = sel<<4 */
        c->rip                     = new_ip;

        c->rflags &= ~(RFLAGS_TF | RFLAGS_RF);
        if (iopl == 3u) c->rflags &= ~RFLAGS_IF;            /* IOPL=3: clear real IF   */
        else            c->rflags &= ~RFLAGS_VIF;           /* IOPL<3: clear VIF only  */
        c->int_shadow = 0;         /* control transfer breaks a STI/MOV-SS shadow */

        irqev_dlv(IRQEV_DLV_RM, vec, (UINT16)(c->rflags & 0xFFFFu),
                  old_cs, old_ip, new_cs, new_ip);
        return V86RED_DONE;
    }

    /* bit set -> not redirected */
    if (iopl < 3u) return V86RED_GP;
    return V86RED_TO_MONITOR;
}

/* Boundary eligibility (§2.5) — CHEAP, NO LOCK.  TRUE when the guest could
 * take an IRQ here in a mode whose vectoring we model: IF set, no interrupt
 * shadow, real mode (IVT) or PM non-V86 (IDT).  V86 stays deferred (IOPL/VME
 * gates go to the VM).  Whether an IRQ is actually PENDING is a separate,
 * locked check (pic_get_pending_vector) the caller makes only when it is both
 * eligible AND the cheap dirty flag says a raise/EOI/unmask happened — so the
 * per-instruction hot path never touches the PIC lock (catastrophic under
 * nested virt).  The PM delivery may still find an unmodelable gate and fall
 * back; the caller then restores the ACKed IRQ via pic_unget_vector. */
static BOOLEAN jit_irq_eligible(const jit_cpu_t *c)
{
    if (!(c->rflags & RFLAGS_IF))   return FALSE;  /* guest interrupts off */
    if (c->int_shadow)              return FALSE;  /* STI/MOV-SS shadow */
    /* V86 is now eligible (HW IRQ -> ring-0 via jit_deliver_intr_v86); the
     * delivery itself falls back on VME (virtual IF) and other edges. */
    return TRUE;
}

/* ══ §irq-doorbell — 초인종을 «배달할 수 있을 때만» 소비한다 ═══════════════
 *
 * `__pic_irq_dirty` 는 raise/EOI/unmask 가 울리는 lock-free 초인종이고, **JIT 이
 * 낸 코드가 인라인으로 읽는 유일한 IRQ 신호**다 (IN/OUT 의 조건부 side-exit, 그리고
 * 그림자 뒤에 박는 창).  그런데 전에는 «배달 가능 여부와 무관하게» 소비했다:
 *
 *     if (dirty) if (pic_consume_irq_dirty()) *armed = TRUE;      ← IF=0 여도 소비
 *
 * 그러면 「아직 배달 안 된 IRQ 가 있다」는 사실이 초인종에서 **사라지고** 런 루프의
 * 끈적한 지역 플래그에만 남는다.  낸 코드는 그 지역 변수를 볼 수 없으므로, CLI 아래
 * 에서 올라온 IRQ 는 그림자가 걷힌 뒤에도 창에 안 보인다 — 실측으로 `tcpuirq`
 * cli_hold 가 3 명령 늦게 착지했다 (`SVC dirty=0 armed=1`).
 *
 * ∴ 적격일 때만 소비한다.  못 배달하면 초인종을 **그대로 둔다** — 그러면 그 신호가
 * 「미배달 IRQ 가 있다」는 참말이 되고, 다음 적격 지점(=우리가 여는 창)이 본다.
 * ★핫패스 비용은 그대로다: 플래그 테스트 + 적격 검사(IF·그림자).
 * ★「더러운데 실제로는 대기 없음」은 종전대로 적격 시점에 `intc_get_pending_vector()`
 *   가 <0 을 내면서 소비·disarm 으로 정리된다. */
/* 라이브 IRQ 를 배달하나 — JIT_REPLAY 동안은 아니다: 기록된 IRQ 만 그 gcount 에 간다
 * (jit_rr_poll).  라이브 요청은 PIC 에 쌓여 있다가 재생이 끝나면 배달된다. */
static inline BOOLEAN jit_live_irq(void) { return g_jit_irq_enabled && g_jrr_mode != JRR_REPLAY; }

static void irq_doorbell_fold(const jit_cpu_t *c, BOOLEAN *armed)
{
    if (!__atomic_load_n(&__pic_irq_dirty, __ATOMIC_RELAXED)) return;
    /* 재생 중엔 라이브 요청을 배달하지 않는다 — 초인종을 세워 두면 창마다 헛되이 나간다. */
    if (g_jrr_mode == JRR_REPLAY) { pic_consume_irq_dirty(); return; }
    if (!jit_live_irq() || !jit_irq_eligible(c)) return;   /* 못 배달 — 남겨 둔다 */
    if (pic_consume_irq_dirty()) *armed = TRUE;
}

/* 외부 인터럽트 한 벌 배달 — 모드별 길(실모드 IVT · PM IDT · V86)을 고르고, 성공하면
 * JIT_RECORD 에 «이 gcount · 이 벡터 · 이 CS:IP» 를 적는다.  JIT 의 배달 자리는 전부
 * 이것을 부른다 (재생의 강제 배달도).  FALSE = 모델 못 하는 게이트 — 호출자가 VM 으로. */
/* JIT_RECORD/REPLAY — IRQ 배달 직전(명령 경계)의 게스트 상태 지문.  기록과 재생이 같은 IRQ 에서 이것을 대조하므로,
 *   기록 밖 입력으로 상태가 갈리면 «다음 장치 읽기 순서가 틀어질 때» 가 아니라 다음 IRQ 에서 멈춘다. */
static UINT32 jrr_state_hash(const jit_cpu_t *c)
{
    UINT32 h = 2166136261u;
#define JRR_MIX(x) do { UINT32 x_ = (UINT32)(x); for (int b_ = 0; b_ < 4; b_++) { h ^= (x_ >> (8 * b_)) & 0xFFu; h *= 16777619u; } } while (0)
    for (int i = 0; i < 8; i++) JRR_MIX(c->gpr[i]);
    JRR_MIX(c->rflags & 0xFD5u);                                    /* CF PF AF ZF SF TF IF DF OF */
    for (int s = 0; s < 6; s++) JRR_MIX(c->seg[s].selector);
    JRR_MIX(c->rip);
#undef JRR_MIX
    return h;
}

static BOOLEAN jit_deliver_extint(vcpu_t *v, jit_cpu_t *c, UINT8 vec)
{
    UINT32 lin = (UINT32)(c->seg[VM_SEG_CS].base + c->rip);
    UINT32 st = (g_jrr_mode == JRR_RECORD) ? jrr_state_hash(c) : 0u;
    BOOLEAN ok;
    if (!(c->cr0 & 0x1u)) { jit_deliver_irq(c, vec); ok = TRUE; }        /* real mode: never fails */
    else ok = (c->rflags & RFLAGS_VM) ? jit_deliver_intr_v86(v, c, vec, FALSE, -1)
                                      : jit_deliver_intr_pm (v, c, vec, FALSE, -1);
    if (g_jrr_mode == JRR_RECORD) {
        if (ok) jrr_rec_irq(jit_gcount(), vec, lin, st);
        else    jrr_note_unreplayable("IRQ 배달 실패 → VM");
    }
    return ok;
}

/* Reason dispatch when the fast loop (per-instruction OR JIT chain) sees the
 * universal g_jit_exit doorbell set — set by the host preempt signal, a
 * matured virtual-IRQ spark, or jit_request_exit() (external / mode-switch).
 * The flag carries no reason: we LEVEL-CHECK the live conditions here so nothing
 * is lost whoever rang it.  Always: drain host events.  When deliver_irq (the
 * JIT chain, which skips the per-instruction §2.5 bottom): fold the PIC dirty
 * edge into the armed latch and deliver one pending guest IRQ + surface a
 * UI-pause exit — the per-instruction loop passes FALSE because its own §2.5
 * block runs unconditionally right after this.  Finally honor an explicit
 * jit_request_exit() termination code (both paths).  The g_irq_verify oracle
 * branch is omitted (JIT/this path are off in verify modes; the per-instruction
 * §2.5 still has it). */
void jit_service_exit_request(vcpu_t *v, jit_cpu_t *c,
                                        BOOLEAN *irq_armed, BOOLEAN intr_win,
                                        BOOLEAN deliver_irq)
{
    /* consume the doorbell — ★장벽 있는 교환이어야 한다 (§notify): 생산자는 «사건을 놓고 초인종» 순서다.
     * 평범한 저장이면 아래 사건 읽기가 저장보다 앞당겨져, 초인종은 지우고 사건은 못 보는 경우가 생긴다. */
    __atomic_store_n(&g_jit_exit, 0, __ATOMIC_SEQ_CST);
    if (__builtin_expect(g_hostw_any != 0, 0)) hostw_fold();   /* §hostw — another thread wrote guest RAM in this window */
    if (intr_win) {
        extern void ring0_report_flush(void);
        timer_bsp_drain();                     /* §notify — 타이머 스레드가 초인종만 울린 BSP 큐 (poll 없이) */
        host_poll_events_if_pending(); ring0_report_flush();
    }  /* §host-ev-pending — 호스트가 넣었을 때만 (JIT 자신의 초인종은 IRQ 재평가뿐) */

    if (deliver_irq) {
        irq_doorbell_fold(c, irq_armed);

        if (jit_live_irq() && *irq_armed && jit_irq_eligible(c)) {
            if (g_hw_ops) g_hw_ops->clear_irq_window(v);   /* mirror IRQ_WINDOW exit (see §2.5) */
            int vec = intc_get_pending_vector();
            if (vec < 0) {
                *irq_armed = FALSE;               /* nothing pending → disarm */
            } else if (!jit_deliver_extint(v, c, (UINT8)vec)) {
                g_exit_reason = JIT_EXIT_IRQ_DELIVERFAIL; intc_unget_vector(vec); return;
            }
        }

        if (ui_is_guest_paused()) { g_exit_reason = JIT_EXIT_UI_PAUSE; return; }
    }

    /* Explicit termination request (jit_request_exit) — e.g. jit→KVM. */
    if (g_jit_exit_reason) {
        g_exit_reason = g_jit_exit_reason;
        g_jit_exit_reason = JIT_EXIT_NONE;
    }
}

/* ---- PM segment-descriptor walk (§ PM seg load plumbing) -------------- */



/* Walk the GDT/LDT for `sel` and produce the hidden-cache vm_seg_t the CPU
 * would load for a DATA-segment read (DS/ES/FS/GS via MOV Sreg / POP Sreg /
 * LDS/LES).  Architectural faults are CLASSIFIED (PMSEG_FAULT + g_pmflt_*,
 * Bochs load_seg_reg order) so a load site can deliver them in-jit:
 *   - LDT-relative with no usable LDTR             → #GP(sel)
 *   - index beyond the table limit                 → #GP(sel)
 *   - system descriptor (S=0) / execute-only code  → #GP(sel)
 *   - privilege: non-conforming, max(CPL,RPL) > DPL → #GP(sel)
 *   - not-present (P=0, checked after type+priv)   → #NP(sel)
 * PMSEG_FALLBACK remains for what we don't model — the VM does the load:
 *   - null selector (→ unusable cache; the data-load callers special-case it)
 *   - descriptor fetch through a non-present page
 * A=0 is NOT a fault: the walk mirrors the CPU's touch_segment side effect
 * (set A, write it back to the descriptor) since every caller is a load site.
 * vm_seg_t.attrib is the BACKEND's raw access-rights word — SVM packs the
 * descriptor flag nibble (G/DB/L/AVL) at bit 8, VMX at bit 12 — so the shift is
 * vendor-dependent. */
/* `cpl` is the privilege level the load is checked against.  In true PM that is
 * the current CPL (CS.selector & 3); for a ring-changing interrupt loading the
 * ring-0 stack (SS0) the relevant level is the NEW CPL (0), NOT CS&3 — and in
 * V86 CS.selector is a real-mode segment, so CS&3 there is meaningless garbage.
 * The caller passes the correct value rather than us guessing from CS. */
pmseg_res_t pm_seg_walk_data(jit_cpu_t *c, UINT16 sel, vm_seg_t *out, UINT8 cpl)
{
    /* Reject/fault classification + ORDER mirror Bochs load_seg_reg's
     * DS/ES/FS/GS branch (segment_ctrl_pro.cc): descriptor fetch (#GP) → type
     * (#GP) → privilege (#GP) → present (#NP).  The order is architectural —
     * e.g. an exec-only code segment that is also not-present #GPs (type check
     * first), it does not #NP. */
    if ((sel & 0xFFFCu) == 0)                       return PMSEG_FALLBACK;
    BOOLEAN ti = (sel >> 2) & 1u;
    UINT64  tbl_base;
    UINT32  tbl_limit;
    if (ti) {
        if ((c->ldtr.attrib & 0x80u) == 0)          /* LDTR unusable (fetch_raw_descriptor) */
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));
        tbl_base = c->ldtr.base; tbl_limit = c->ldtr.limit;
    } else {
        tbl_base = c->gdtr.base; tbl_limit = c->gdtr.limit;
    }
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)tbl_limit)       /* index beyond table limit */
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    UINT32 dlin = (UINT32)(tbl_base + off);
    UINT8 d[8];
    if (!read_desc8(c, dlin, d)) return PMSEG_FALLBACK;

    UINT8 access = d[5], flags = d[6];
    if ((access & 0x10u) == 0)                      /* S=0 system → #GP */
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    UINT8   type = access & 0x0Fu;
    BOOLEAN is_code = (type & 0x8u) != 0;
    if (is_code && (type & 0x2u) == 0)              /* exec-only code → #GP */
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    BOOLEAN conforming = is_code && (type & 0x4u);
    if (!conforming) {
        UINT8 dpl = (access >> 5) & 3u;
        UINT8 rpl = sel & 3u;
        UINT8 eff = (rpl > cpl) ? rpl : cpl;
        if (eff > dpl)                              /* privilege → #GP */
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    }
    if ((access & 0x80u) == 0)                      /* P=0 → #NP (after type+priv) */
        return pm_fault(11, (UINT16)(sel & 0xFFFCu));
    /* Accessed bit: a real load of an A=0 descriptor SETS A and writes it back
     * (Bochs touch_segment) — mirror the side effect instead of falling back;
     * every pm_seg_walk caller is a genuine segment LOAD site (MOV/POP Sreg,
     * gate-target CS, IRET CS/SS, far transfers, SS0).  The hidden cache
     * carries A=1, matching what the CPU caches after the load. */
    if ((access & 0x01u) == 0) {
        access |= 0x01u;
        write_desc_byte(c, dlin, 5u, access);
    }
    UINT32 base  = (UINT32)d[2] | ((UINT32)d[3] << 8) | ((UINT32)d[4] << 16) | ((UINT32)d[7] << 24);
    UINT32 limit = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
    if (flags & 0x80u) limit = (limit << 12) | 0xFFFu;        /* G=1: page granular */
    UINT32 fsh = seg_attrib_flag_shift();
    out->selector = sel;
    out->base     = base;
    out->limit    = limit;
    out->attrib   = (UINT16)access | (UINT16)((UINT32)(flags >> 4) << fsh);
    return PMSEG_OK;
}

/* Walk the GDT/LDT for a CODE-segment selector loaded into CS by an interrupt
 * gate (or popped by IRET) and produce the hidden-cache vm_seg_t.  Same
 * descriptor packing as pm_seg_walk_data so vm_seg_is_32bit() works on the
 * result; *dpl_out receives the descriptor DPL (the new CPL on entry).
 * Conservative — PMSEG_FALLBACK for anything we don't model so the VM does the
 * real load (and any #GP/#NP):
 *   - null selector, LDT-relative with no LDTR, index beyond limit
 *   - descriptor straddling a page / non-present page
 *   - non-code (S=0 system or data) or non-present (P=0)
 * A=0 sets + writes back the accessed bit (touch_segment), as in the data walk. */
pmseg_res_t pm_seg_walk_code(jit_cpu_t *c, UINT16 sel, vm_seg_t *out, UINT8 *dpl_out)
{
    if ((sel & 0xFFFCu) == 0)                       return PMSEG_FALLBACK;
    BOOLEAN ti = (sel >> 2) & 1u;
    UINT64  tbl_base;
    UINT32  tbl_limit;
    if (ti) {
        if ((c->ldtr.attrib & 0x80u) == 0)          return PMSEG_FALLBACK;
        tbl_base = c->ldtr.base; tbl_limit = c->ldtr.limit;
    } else {
        tbl_base = c->gdtr.base; tbl_limit = c->gdtr.limit;
    }
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)tbl_limit)       return PMSEG_FALLBACK;
    UINT32 dlin = (UINT32)(tbl_base + off);
    UINT8 d[8];
    if (!read_desc8(c, dlin, d)) return PMSEG_FALLBACK;

    UINT8 access = d[5], flags = d[6];
    if ((access & 0x10u) == 0)                      return PMSEG_FALLBACK; /* S=0 system */
    if ((access & 0x80u) == 0)                      return PMSEG_FALLBACK; /* P=0 → #NP */
    if ((access & 0x08u) == 0)                      return PMSEG_FALLBACK; /* not code */
    /* A=0: set + write back (touch_segment) — see pm_seg_walk_data. */
    if ((access & 0x01u) == 0) {
        access |= 0x01u;
        write_desc_byte(c, dlin, 5u, access);
    }

    UINT32 base  = (UINT32)d[2] | ((UINT32)d[3] << 8) | ((UINT32)d[4] << 16) | ((UINT32)d[7] << 24);
    UINT32 limit = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
    if (flags & 0x80u) limit = (limit << 12) | 0xFFFu;        /* G=1: page granular */
    UINT32 fsh = seg_attrib_flag_shift();
    out->selector = sel;
    out->base     = base;
    out->limit    = limit;
    out->attrib   = (UINT16)access | (UINT16)((UINT32)(flags >> 4) << fsh);
    if (dpl_out) *dpl_out = (access >> 5) & 3u;
    return PMSEG_OK;
}

/* Far-transfer CS load (far JMP/CALL/RETF): fetch the descriptor and apply
 * Bochs check_cs (ctrl_xfer_pro.cc) verbatim — type → privilege → present —
 * classifying every architectural fault for in-jit delivery:
 *   - null selector                                   → #GP(0)
 *   - LDTR unusable / index beyond table limit        → #GP(sel)
 *   - S=1 but not code (a data segment)               → #GP(sel)
 *   - non-conforming: DPL != check_cpl                → #GP(sel)
 *   - non-conforming: check_rpl > check_cpl           → #GP(sel)
 *   - conforming: DPL > check_cpl                     → #GP(sel)
 *   - not-present (after type+privilege)              → #NP(sel)
 * check_rpl/check_cpl follow Bochs: JMP/CALL pass (selector RPL, CPL); RETF
 * passes (0, return RPL).  S=0 system: a live gate/TSS target (avail TSS,
 * task gate, call gate) transfers through mechanics the VM owns → FALLBACK;
 * every other system type (LDT, busy TSS, IDT-only gates, type 0) #GPs like
 * hardware (jump_protected's switch default).  PMSEG_FALLBACK otherwise only
 * for a descriptor fetch through a non-present page.  On OK the accessed bit
 * is set + written back (touch_segment inside load_cs — i.e. only after every
 * check passed); the caller still owns the EIP-limit check (#GP(0), Bochs
 * branch_far) and the CS.RPL=CPL commit. */
pmseg_res_t pm_check_cs(jit_cpu_t *c, UINT16 sel, UINT8 check_rpl,
                               UINT8 check_cpl, vm_seg_t *out, UINT8 *dpl_out)
{
    if ((sel & 0xFFFCu) == 0)                       return pm_fault(13, 0);
    BOOLEAN ti = (sel >> 2) & 1u;
    UINT64  tbl_base;
    UINT32  tbl_limit;
    if (ti) {
        if ((c->ldtr.attrib & 0x80u) == 0)
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));
        tbl_base = c->ldtr.base; tbl_limit = c->ldtr.limit;
    } else {
        tbl_base = c->gdtr.base; tbl_limit = c->gdtr.limit;
    }
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)tbl_limit)
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    UINT32 dlin = (UINT32)(tbl_base + off);
    UINT8 d[8];
    if (!read_desc8(c, dlin, d)) return PMSEG_FALLBACK;

    UINT8 access = d[5], flags = d[6];
    if ((access & 0x10u) == 0) {                    /* S=0: gate/TSS or dead type */
        UINT8 t = access & 0x0Fu;
        if (t == 0x1u || t == 0x9u ||               /* avail 286/386 TSS  */
            t == 0x5u ||                            /* task gate          */
            t == 0x4u || t == 0xCu)                 /* 286/386 call gate  */
            return PMSEG_FALLBACK;                  /* transfer mechanics → VM */
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    }
    if ((access & 0x08u) == 0)                      /* data segment as CS → #GP */
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    UINT8 dpl = (access >> 5) & 3u;
    if (access & 0x04u) {                           /* conforming */
        if (dpl > check_cpl)
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    } else {                                        /* non-conforming */
        if (dpl != check_cpl)
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));
        if (check_rpl > check_cpl)
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    }
    if ((access & 0x80u) == 0)                      /* P=0 → #NP (last) */
        return pm_fault(11, (UINT16)(sel & 0xFFFCu));
    if ((access & 0x01u) == 0) {                    /* touch_segment, post-checks */
        access |= 0x01u;
        write_desc_byte(c, dlin, 5u, access);
    }
    UINT32 base  = (UINT32)d[2] | ((UINT32)d[3] << 8) | ((UINT32)d[4] << 16) | ((UINT32)d[7] << 24);
    UINT32 limit = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
    if (flags & 0x80u) limit = (limit << 12) | 0xFFFu;        /* G=1: page granular */
    UINT32 fsh = seg_attrib_flag_shift();
    out->selector = sel;
    out->base     = base;
    out->limit    = limit;
    out->attrib   = (UINT16)access | (UINT16)((UINT32)(flags >> 4) << fsh);
    if (dpl_out) *dpl_out = dpl;
    return PMSEG_OK;
}

/* Load a DS/ES/FS/GS data segment in true PM via the walk.  Tri-state:
 *   PMSEG_OK       — loaded; the hidden cache equals what a native load produces.
 *   PMSEG_FAULT    — the load architecturally #GP/#NPs (g_pmflt_* classified by
 *                    the walk); the caller delivers via pm_deliver_fault with
 *                    nothing committed (fault = restart semantics).
 *   PMSEG_FALLBACK — CS/SS-with-divergent-fault-rules, FB_SEGLOAD, or an
 *                    unmodeled walk reject → the VM does the load.
 * No SP/stack coupling: callers that pop the selector validate before commit. */
/* Validate an SS selector for a stack-segment load, classified in Bochs
 * load_seg_reg(SS) order (segment_ctrl_pro.cc), WITHOUT committing the register.
 * The stack-segment rules differ from the data walk (pm_seg_walk_data): SS wants
 * DPL == effcpl EXACT (not max(RPL,CPL)<=DPL), must be a WRITABLE DATA segment,
 * and P=0 → #SS not #NP:
 *   null → #GP(0); RPL != effcpl → #GP(sel); descriptor fetch (LDTR unusable /
 *   index beyond table limit) → #GP(sel); not a WRITABLE DATA segment → #GP(sel);
 *   DPL != effcpl → #GP(sel); P=0 → #SS(sel).
 * effcpl is the privilege the SS must match: the tracked c->cpl for MOV/POP SS
 * (CS.RPL is stale in raw-switch windows — a115208), or the return CS.RPL (= the
 * new, less-privileged CPL) for an outer IRET/RETF.  Sets the accessed bit on a
 * successful load (touch_segment memory side effect).  On PMSEG_OK *out holds the
 * parsed descriptor; the caller commits it into c->seg[SS].  A descriptor in a
 * non-present page returns PMSEG_FALLBACK (VM re-raises architecturally). */
pmseg_res_t pm_check_ss(jit_cpu_t *c, UINT16 sel, UINT8 effcpl, vm_seg_t *out)
{
    if ((sel & 0xFFFCu) == 0)          return pm_fault(13, 0);                      /* null SS → #GP(0) */
    if ((sel & 3u) != effcpl)          return pm_fault(13, (UINT16)(sel & 0xFFFCu));/* RPL != effcpl */
    BOOLEAN ti = (sel >> 2) & 1u;
    UINT64  tbl_base;
    UINT32  tbl_limit;
    if (ti) {
        if ((c->ldtr.attrib & 0x80u) == 0)
            return pm_fault(13, (UINT16)(sel & 0xFFFCu));                           /* LDTR unusable */
        tbl_base = c->ldtr.base; tbl_limit = c->ldtr.limit;
    } else {
        tbl_base = c->gdtr.base; tbl_limit = c->gdtr.limit;
    }
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)tbl_limit)
        return pm_fault(13, (UINT16)(sel & 0xFFFCu));                               /* beyond table limit */
    UINT32 dlin = (UINT32)(tbl_base + off);
    UINT8 d[8];
    if (!read_desc8(c, dlin, d)) return PMSEG_FALLBACK;                             /* paged descriptor → VM */
    UINT8 access = d[5], flags = d[6];
    if ((access & 0x18u) != 0x10u)     return pm_fault(13, (UINT16)(sel & 0xFFFCu));/* not data (S=0 / code) */
    if ((access & 0x02u) == 0)         return pm_fault(13, (UINT16)(sel & 0xFFFCu));/* read-only data */
    if (((access >> 5) & 3u) != effcpl) return pm_fault(13, (UINT16)(sel & 0xFFFCu));/* DPL != effcpl */
    if ((access & 0x80u) == 0)         return pm_fault(12, (UINT16)(sel & 0xFFFCu));/* P=0 → #SS(sel) */
    if ((access & 0x01u) == 0) {                            /* touch_segment (accessed bit) */
        access |= 0x01u;
        write_desc_byte(c, dlin, 5u, access);
    }
    UINT32 base  = (UINT32)d[2] | ((UINT32)d[3] << 8) | ((UINT32)d[4] << 16) | ((UINT32)d[7] << 24);
    UINT32 limit = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
    if (flags & 0x80u) limit = (limit << 12) | 0xFFFu;      /* G=1: page granular */
    UINT32 fsh = seg_attrib_flag_shift();
    out->selector = sel;
    out->base     = base;
    out->limit    = limit;
    out->attrib   = (UINT16)access | (UINT16)((UINT32)(flags >> 4) << fsh);
    return PMSEG_OK;
}

pmseg_res_t load_seg_protected_ex(jit_cpu_t *c, int s, UINT16 sel)
{
    if (g_fb_mask & FB_SEGLOAD) return PMSEG_FALLBACK;
    if (s == VM_SEG_SS) {
        /* MOV SS / POP SS in true PM — validate at the tracked CPL, then commit.
         * Loading SS arms the 1-instruction interrupt shadow so a MOV SS / MOV
         * (E)SP stack-switch pair can't be interrupted mid-update. */
        vm_seg_t ns;
        pmseg_res_t r = pm_check_ss(c, sel, c->cpl, &ns);
        if (r != PMSEG_OK) return r;
        c->seg[VM_SEG_SS] = ns; jit_segfb_one(c, VM_SEG_SS);
        /* ★그림자는 여기서 «안» 켠다 — 명령이 낸다 (mmu.c 의 그 주석 · DESIGN-JIT §3.1). */
        { if (s == VM_SEG_ES || s == VM_SEG_SS || s == VM_SEG_DS) c->jit_mode_dirty = 1u; return PMSEG_OK; }   /* §flat-axis */
    }
    if (s != VM_SEG_DS && s != VM_SEG_ES && s != VM_SEG_FS && s != VM_SEG_GS)
        return PMSEG_FALLBACK;
    /* NULL selector (index 0, any RPL) is a LEGAL data-segment load in PM — it
     * marks the segment unusable without faulting; only a later memory reference
     * through it #GPs (APM "loading a null selector into DS/ES/FS/GS").  The
     * hidden cache: ONLY the attributes are invalidated (SVM access-rights 0 =
     * unusable); base/limit RETAIN their previous (stale) values — real AMD
     * hardware observably keeps them in the VMCB segment cache across a null
     * load (pmf sweep), and Bochs load_null_selector likewise only clears
     * cache.valid.  pm_seg_walk_data declines null, so a common `mov fs,0`
     * ISR idiom would otherwise fall back to the VM. */
    if ((sel & 0xFFFCu) == 0) {
        vm_seg_t ns = c->seg[s];   /* stale base/limit retained (hardware-true) */
        ns.selector = sel;
        ns.attrib   = 0;           /* unusable */
        c->seg[s] = ns; jit_null_hidden(c, s); jit_segfb_one(c, s);   /* §null-clr — 검증 판만 실리콘대로 (jit_engine.h) */
        { if (s == VM_SEG_ES || s == VM_SEG_SS || s == VM_SEG_DS) c->jit_mode_dirty = 1u; return PMSEG_OK; }   /* §flat-axis */
    }
    vm_seg_t ns;
    /* CPL is the tracked c->cpl, NOT CS.RPL (completes a115208, which fixed the
     * SS branch above).  CS.RPL is stale whenever CS hasn't been re-loaded in
     * PM — e.g. the MOV-CR0 unreal window, where CS still holds the real-mode
     * PSP-style selector whose low bits are arbitrary.  Bochs
     * segment_ctrl_pro.cc load_seg_reg checks the tracked CPL (and the
     * selector's own RPL, inside pm_seg_walk_data) against descriptor DPL. */
    pmseg_res_t r = pm_seg_walk_data(c, sel, &ns, c->cpl);
    if (r != PMSEG_OK) return r;       /* FAULT passes through (g_pmflt_* set) */
    c->seg[s] = ns; jit_segfb_one(c, s);
    { if (s == VM_SEG_ES || s == VM_SEG_SS || s == VM_SEG_DS) c->jit_mode_dirty = 1u; return PMSEG_OK; }   /* §flat-axis */
}

/* Log every JIT→VM/HV yield that is NOT a STEP_FALLBACK gap (those get
 * their own [jit-gap] line) — HLT hand-offs, IRQ-deliver failures, EVENTINJ
 * hand-offs, window/budget caps — so no silent escape to the hypervisor goes
 * unrecorded.  Gated by the same gap-log toggle. */
static void jit_yield_log(const jit_cpu_t *c, const char *why)
{
    if (g_gap_log)
        serial_printf("[jit-yield] %a @ %x:%x [gcount=%d]\n",
                      why, (UINT64)c->seg[VM_SEG_CS].selector, c->rip,
                      (UINT64)jit_gcount());
}


/* ================================================================== */
/* §rate — 「게스트를 초당 몇 명령 돌리고 있나」를 터미널에서 그냥 읽게
 *
 * 이 수치는 오라클 없이 성립하는 절대 지표다: 어플라이언스가 흉내내는 기계는
 * 당대 최상급 PC 고, 그 클럭을 못 지탱하면 그건 제품 결함이다
 * ([[feedback_absolute_ground_truth_beats_oracle_diff]]).
 *
 * 여태 gcount 를 보려면 콘솔을 열어 게스트를 «멈춰야» 했다(ui-pause 줄).  구간
 * 속도를 재려면 양끝에서 두 번 멈추고 시간은 손으로 재야 했는데, 그건 인터랙티브
 * 경로(make new)에서 쓰기 어렵다.
 *
 * ★BSP 타이머로 찍는다.  첫 판은 jit_run() 프롤로그에 뒀다가 실패했다 —
 * sustained 모드(CPU_MODE_JIT_COVERAGE)는 jit_run() 에 **한 번 들어가 계속
 * 돌기** 때문에 프롤로그가 부팅 때 딱 한 번만 실행됐다.  진입 지점에 거는 계량은
 * 「진입이 잦다」는 가정을 숨기고 있고, 이 엔진에서는 그게 거짓이다.
 *
 * 기본은 꺼짐 — JIT_RATE_MS=<주기ms> 로 켠다. */
static UINT64 g_rate_last_tsc, g_rate_last_gc, g_rate_last_hlt;

/* §rate-hlt — 「우리가 느린 것」과 「게스트가 노는 것」을 가르는 표.
 *
 * instr/s 만으로는 둘을 구분할 수 없다.  게스트가 GUI 대화상자에서 클릭을
 * 기다리며 HLT 루프를 돌면 gcount 가 안 늘고, 그게 «5배 느려졌다» 로 찍힌다 —
 * 실측 2026-08-24, Win98 설치 GUI 진입 직후 31 M/s → 6.6 M/s 로 «급락» 한 것이
 * 정확히 이 착시였다(회복 없이 평평했고, ATA 트래픽이 끊기고 i8042 폴링만 남은
 * 것이 유휴의 서명이었다 — 그때 나는 VGA 를 범인으로 지목했다).  그래서 HLT
 * 횟수를 같이 싣는다: busy 국면은 0 에 가깝고, 유휴 메시지 루프는 크다. */
static UINT64 g_hlt_n, g_hlt_wall;
void   jit_note_hlt(void)  { g_hlt_n++; }
/* §pacer 보고 — HLT 로 잔 벽시계 (tsc_now 눈금, 깨어난 대기만).  `[pace]` 의 속도·부하가 이것을 뺀다. */
UINT64 jit_hlt_wall(void)  { return g_hlt_wall; }

/* ══ ③ HLT 의 겹 — «기다리는 일» 이 겹 안에 있다 (사용자 결정, 2026-09-17) ═══════════
 *
 * HLT 는 IRET/RETF 와 같은
 * 「겹이 새 rip 을 값으로 내는 종결자」다 (`flow.dsl` 의 얼굴 계약).
 *
 *   sync-in   c->rip = F4.  ★호스트 인프라로 나가는 모든 이탈(셋업 UI·모달·디버그 콘솔·
 *             EXECUTION STATE·MEMORY VIEW)은 vcpu 가 «최신» 이어야 하고 RIP 도 예외가
 *             아니다 (사용자).  블록 모델에서 rip 은 진입 주소에 머무르므로 잠들기 전에
 *             여기서 앉힌다 — 겹 앞의 flush-8 이 GP 8 을, calc 머리의 flush 가 플래그를
 *             이미 파일에 내렸다.  (`flow.dsl` 겹들의 sync-in 과 같은 자리.)
 *   깨어남    게스트 IRQ 가 섰다 → 얼굴 = next(F4 다음), TRUE.  번역 코드가 `IPVAL` 에 쓰니
 *             블록이 끝나고(`SETS`) 디코더의 `no_chain` 이 `g_jit_exit` 을 울린다.
 *             ★`g_jit_side_exit` 도 세운다 — 디스패처가 «이 경계에서» §2.5 를 태워 그
 *             IRQ 를 민다.  안 세우면 `continue` 로 다음 블록을 먼저 돌려 `sti; hlt; cli`
 *             관용구에서 cli 가 먼저 돈다 (옛 파킹의 `irq_armed = TRUE` 가 이것이다).
 *             STI 1 명령 그림자는 여기서 끝난다 (`int_shadow = 0`) — 그림자 명령이 HLT
 *             자신이고 HLT 안에서 인터럽트가 인식된다.
 *   물러남    IF=0/배달 off(VM 이 멈춘다) · UI 정지 · 리셋 · 시험 판의 스핀 캡 — 아무것도
 *             안 바꾼 채(rip 은 진입점으로 되돌린다, `flow_done` 과 같은 이유) FALSE.
 *             이유는 `jit_request_exit(JIT_EXIT_HLT_*)` 로 — 경계 서비스가
 *             `g_exit_reason` 으로 옮기고 루프 발이 끊는다.  side-exit 표지를 같이 세워
 *             «깨끗한 조기 종료»(STEP_OK, 갭 로그 없음)로 분류되게 한다.
 * ★기다리는 몸은 옛 파킹 그대로다 — `pic_consume_irq_dirty` 를 «먼저» 하고
 *   `pic_has_pending` 을 매 바퀴 무조건 본다(키보드 기아 사고) · `timer_bsp_drain` ·
 *   `host_wait_for_event`.  시험/markverify 판은 호스트 창을 안 열고 dirty 를 스핀한다. */
/* ══ §loop-self — `loop $`(E2 FE) 를 모델 CPU 속도로 접는다 ══════════════════
 *
 * 몸통이 LOOP 하나뿐인 루프의 효과는 「카운터 → 0 · 그만큼 시간이 흐른다」 뿐이다.  카운터는 먼저 줄이므로 0 이면
 * 한 바퀴 전체(2^16 / 2^32).  반복 하나 = 모델 사이클(§pace 표) ÷ cpu_mhz 이고, 그 시간을 호스트 틱(`tsc_now` —
 * 게스트 TSC 와 같은 비율, 일시정지 반영)으로 소비한다.  초인종이 울리면(호스트 사건 `g_jit_exit`, 또는 IF=1 인데
 * 미배달 IRQ) 남은 카운터를 돌려준다 — 번역 코드가 `again` 으로 나가 IRQ 가 배달되고 같은 명령으로 돌아온다.  도중에
 * 나와도 적어도 한 번은 돈 것으로 친다 (LOOP 는 줄이고 나서 본다).  게스트 시간이 얼어 있으면(`tsc_paused`) 즉시 끝난다.
 * ★모델 속도가 «뜻» 이다: Win95 IOS 는 `loop $` 의 틱당 반복 수로 지연 계수를 정한다 (KB 234259 — 빠르면 넘친다). */
/* ★§xcount — 정확 계수가 무장된 판에서는 «돈 바퀴 수» 를 센다 (LOOP 한 바퀴 = 명령 하나).  이 명령의 첫 바퀴는
 *   이미 셌다 — 진입의 브릿지 또는 `again` 이 한 번 깎고 들어온다.  그래서 여기서 돈 바퀴 `it` 중 나머지
 *   `it − 1` 을 깎고, 한 번에 도는 바퀴는 `budget_left + 1` 로 묶는다: 예산이 다 되면 남은 카운터를 돌려주고
 *   `again` 이 «예산 0 → 이 명령 앞에서 나간다» 로 빠진다.  안 그러면 바퀴를 몇 번에 나눠 도나(= 벽시계·초인종)가
 *   gcount 를 정해, 같은 `mov ecx,N ; loop $` 가 판마다 다른 수로 세어지고 JIT_REPLAY 의 IRQ 가 다른 명령에 떨어진다
 *   (Win95 부팅의 SB16 DSP 리셋 `loop $` — 재생이 매 판 다른 자리에서 DESYNC). */
/* ★§pacer §5.3 — 장치 버스 시간 (mmio.c 가 접근마다 부른다).  상주 엔진 하나라 그 예산에서 뺀다. */
/*   ★예산이 바닥나면 초인종 — 장치로 가는 REP 의 원소 경로(`again`)는 초인종만 본다.  안 그러면 VGA BIOS 의
 *   원소 단위 장치 채우기가 마감을 ~1 ms 넘긴다 (실측 2026-10-10: 초과 12~36 만 사이클 전부 mmio, rep 0). */
void jit_pace_mmio_hook(UINT32 cycles)
{
    g_jit.cpu.cyc_left -= (INT64)cycles; g_pace_cat[0] += cycles;
    if (g_jit.cpu.cyc_left <= 0) jit_pace_rep_end(&g_jit.cpu);
}

/* ★§pacer §5.5 — `loop $` 한 바퀴의 사이클 = 타이밍 모듈이 그 명령을 «한 블록» 으로 잰 값 (86Box 가 셀 모양).  §pace 표
 *   (`cpu_pace_cycles`)는 페이서가 꺼진 판의 기다리기 속도로만 남는다 — 장부는 모듈 하나에서. */
static UINT32 loop_self_cycles(void)
{
    static UINT32 v;
    if (!v) {
        static const UINT8 ib[15] = { 0xE2, 0xFE };
        cpu_tdesc_t d;
        cpu_timing_block_start();
        cpu_timing_desc(ib, 0u, FALSE, &d);
        v = cpu_timing_run(&d) + cpu_timing_exit_extra();
        if (!v) v = 1u;
    }
    return v;
}
static inline UINT64 spin_loop_ret(jit_cpu_t *c, UINT64 n, UINT64 it)
{
    if (jit_pace_mode()) { extern UINT64 g_pace_spin_cyc; UINT64 v_ = it * loop_self_cycles(); c->cyc_left -= (INT64)v_; g_pace_spin_cyc += v_; }   /* 장부 — 기다리기는 아래 그대로 (JIT_PACE=1 = 장부만) */
    if (g_xcount_on) c->budget_left -= it - 1u;
    return n - it;
}
JIT_ABI UINT64 jit_helper_spin_loop(jit_cpu_t *c, UINT64 cx, UINT32 w)
{
    UINT64 mask = (w == 4u) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64 n    = cx & mask;
    if (n == 0) n = mask + 1u;
    UINT64 cap  = (g_xcount_on && c->budget_left + 1u < n) ? c->budget_left + 1u : n;
    if (jit_pace_paced()) {
        /* ★§pacer — 기다리지 않는다: 장부의 한도까지(한 바퀴 넘겨) 돌고 나머지를 돌려준다 → `again` 이 나가고 C 의 페이서가
         *   벽시계를 기다린 뒤(그 사이 IRQ 가 배달된다) 같은 명령으로 돌아온다.  반복 수로 시간을 재는 게스트(Win95 IOS)는 틱
         *   사이의 «모델 속도» 반복 수를 본다. */
        UINT64 per = loop_self_cycles();
        UINT64 avail = (c->cyc_left > 0) ? (UINT64)c->cyc_left / per : 0u;
        UINT64 it = avail + 1u;
        if (tsc_paused || it > cap) it = cap;
        return spin_loop_ret(c, n, it);
    }
    UINT64 den  = (UINT64)cpu_pace_cycles(CPU_PACE_LOOP) * tsc_per_us;   /* 반복 하나 = den / mhz 호스트 틱 */
    UINT64 mhz  = cpu_clock()->mhz;
    UINT64 t0   = guest_now();
    for (;;) {
        UINT64 it = den ? ((guest_now() - t0) * mhz) / den : cap;
        if (it >= cap)
            return spin_loop_ret(c, n, cap);
        if (g_jit_exit || ((c->rflags & RFLAGS_IF) && __atomic_load_n(&__pic_irq_dirty, __ATOMIC_RELAXED)))
            return spin_loop_ret(c, n, it ? it : 1u);
        /* ★게스트 시간이 얼어 있고(`tsc_pause` — 시험 하니스의 결정적 구간 등) 나갈 이유도 없으면 시간이
         *   흐르지 않는 세계다 — 루프는 즉시 끝난다.  (UI 정지는 위의 초인종으로 먼저 나간다.) */
        if (tsc_paused)
            return spin_loop_ret(c, n, cap);
        __builtin_ia32_pause();
    }
}

JIT_ABI BOOLEAN jit_helper_hlt(jit_cpu_t *c, UINT64 next, UINT32 w)
{
    extern UINT64 g_dsl_res2[2];
    UINT64 rip0 = c->rip;
    BOOLEAN intr_win = g_sustained && !g_test_mode && !g_markverify;
    (void)w;
    jit_note_hlt();
#ifdef JIT_SPEEDTEST
    g_spd_g0 = ~0ull;                    /* HLT wait would inflate the window — discard it */
#endif
    c->rip = next - 1u;                  /* sync-in: F4 — 잠든 동안 호스트가 보는 rip */
    if (!g_jit_irq_enabled || !(c->rflags & RFLAGS_IF)) {
        c->rip = rip0;
        g_jit_side_exit = 1u;
        jit_request_exit(JIT_EXIT_HLT_IF0);          /* IF=0 / delivery off → VM does the halt */
        return FALSE;
    }
    c->int_shadow = 0;                   /* STI 1-insn shadow expires at the halt */
    /* JIT_REPLAY — 기다리지 않는다: 기록에서 이 HLT 를 깨운 IRQ 는 바로 이 gcount 에 있다.
     * 경계로 나가면 루프 머리(jit_rr_poll)가 배달한다.  기록이 여기서 끝났으면 라이브로. */
    if (g_jrr_mode == JRR_REPLAY) {
        if (jrr_irq_due_at(jit_gcount())) {
            g_jit_side_exit = 1u;
            g_dsl_res2[0] = next;
            return TRUE;
        }
        if (jrr_next_gc()) jrr_desync("HLT 를 깨울 IRQ 가 이 gcount 에 없다", jrr_next_gc(), jit_gcount());
        jrr_end_replay("HLT — 남은 IRQ 없음");
    }
    UINT64 hw0 = tsc_now();
    if (intr_win) {
        /* §notify — 여기서 막히므로 초인종은 안 보인다: 알리는 쪽이 신호·eventfd 로 깨우게 한다.
         * 이 쓰기(+장벽) «뒤» 의 검사들이 그 전에 초인종만 남긴 사건을 본다. */
        bsp_doorbell_live(FALSE);
#ifdef _WIN32
        { extern void osa_wheel_unwatch(void); osa_wheel_unwatch(); }   /* §wheel-vcpu — asleep: the wheel times itself */
#endif
        /* SUSTAINED idle, FULLY JIT-owned: block on the host event poll set
         * and wait HERE for the guest's own wake — no VM fallback.  Each wake:
         *  - intc_has_pending(): a grantable *guest* IRQ — the wake we want.
         *  - ui_is_guest_paused() / vm_reset_pending(): leave to vcpu_run.
         * A genuine never-wake halt (all guest IRQs masked) simply keeps sleeping and
         * re-checking — exactly what real hardware does. */
        for (;;) {
            /* Authoritative wake test — check the PIC EVERY iteration, NOT gated on
             * __pic_irq_dirty (the hint can be consumed while a lower-priority line —
             * the keyboard under a re-arming PIT — is already grantable). */
            pic_consume_irq_dirty();
            if (intc_has_pending()) break;
            if (ui_is_guest_paused() || snapshot_deferred_pending())   /* §snap-progress — a Quick Save/Load waits at the loop top */
                                                 { bsp_doorbell_live(TRUE); c->rip = rip0; g_jit_side_exit = 1u; jit_request_exit(JIT_EXIT_HLT_UI_PAUSE); return FALSE; }
            if (vm_reset_pending() != VM_RESET_NONE) { bsp_doorbell_live(TRUE); c->rip = rip0; g_jit_side_exit = 1u; jit_request_exit(JIT_EXIT_HLT_RESET);    return FALSE; }
            /* ★막기 전에 타이머 큐를 비운다 — 휠은 다른 스레드에 있고 lazy 콜백(i8042
             * pacer 등)은 vCPU 를 깨우지 않는다.  비운 뒤 PIC 을 재검사한다. */
            timer_bsp_drain();           /* (지연 spark 는 휠의 엣지가 익힌다 — PIC 이 더러워지면 아래가 본다) */
            if (intc_has_pending()) break;
            if (jit_pace_g_ledger()) { /* §pacer 2 안 — 게스트 마감은 vCPU 가 쥔다: G 를 다음 마감(≤ W)으로 옮겨 발화하고, 아니면 그때까지 잔다 */
                UINT64 ns = jit_gtime_idle(c);
                pic_consume_irq_dirty();
                if (intc_has_pending()) break;
                UINT64 hm_t0_ = g_hyb_meter ? tsc_rdtsc() : 0;      /* §hyb-meter */
                if (ns) host_wait_for_event_ns(ns);
                if (hm_t0_) hyb_meter_add_halt(tsc_rdtsc() - hm_t0_);
                continue;
            }
            UINT64 hm_t1_ = g_hyb_meter ? tsc_rdtsc() : 0;          /* §hyb-meter */
            host_wait_for_event();       /* timerfd 휠(PIC IRR) · 입력 · USB 핫플러그 */
            if (hm_t1_) hyb_meter_add_halt(tsc_rdtsc() - hm_t1_);
        }
        bsp_doorbell_live(TRUE);
    } else {
        /* Oracle/one-shot/test/markverify: no host window, no host-timing dependence —
         * bounded busy-spin on the lock-free dirty flag, then yield to the VM's halt. */
        UINT64  spins = 0, t0 = tsc_rdtsc(), cap = (UINT64)JIT_HLT_SPIN_CAP_US * tsc_per_us;
        BOOLEAN woke  = FALSE;
        for (;;) {
            /* (tcpuirq hlt_wake 의 지연 spark 는 휠의 엣지(타이머 스레드)가 PIC 을 더럽힌다) */
            if (__atomic_load_n(&__pic_irq_dirty, __ATOMIC_RELAXED)) {
                pic_consume_irq_dirty();
                if (intc_has_pending()) { woke = TRUE; break; }
            } else {
                __builtin_ia32_pause();
            }
            if ((++spins & 255u) == 0u && jit_pace_g_ledger()) (void)jit_gtime_idle(c);   /* §pacer 2 안 — 마감은 vCPU 가 발화한다 */
            if ((spins & 255u) == 0u && tsc_rdtsc() - t0 > cap) break;   /* 시간 캡 — rdtsc 는 256 바퀴에 한 번 */
        }
        if (!woke) { c->rip = rip0; g_jit_side_exit = 1u; jit_request_exit(JIT_EXIT_HLT_SPINCAP); return FALSE; }
    }
    /* ★dirty 를 되세운다 — 대기 루프가 소비했는데 IRQ 는 아직 PIC 에 «미배달» 이다.  레벨
     *   신호(§irq-doorbell)가 서 있어야 어느 경계의 fold 든 무장한다; 없으면 이 경계의 배달
     *   하나에 모든 것이 걸린다 (돌연변이 실측: side-exit 을 빼자 폼이 붉게 끝나는 대신 «걸렸다»). */
    g_hlt_wall += tsc_now() - hw0;
    pic_mark_irq_dirty();
    g_jit_side_exit = 1u;                /* «이 경계에서» 배달 — 디스패처가 §2.5 로 떨어진다 (tcpuirq hlt_noshad 가 문다) */
    g_dsl_res2[0] = next;                /* 얼굴: F4 다음 */
    return TRUE;
}
UINT64 jit_hlt_count(void) { return g_hlt_n; }

/* §jit-prof 는 제 타이머로 돈다 — JIT_RATE_MS 와 무관하게 JIT_PROF 단독으로 켜진다. */
static void prof_timer_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    extern void jit_prof_tick(UINT64); jit_prof_tick(tsc_to_us(tsc_now()));
}

static void rate_timer_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    UINT64 now = tsc_now();
    UINT64 dg  = jit_gcount() - g_rate_last_gc;
    UINT64 dh  = g_hlt_n  - g_rate_last_hlt;
    UINT64 dus = (now - g_rate_last_tsc) / (tsc_per_us ? tsc_per_us : 1);
    g_rate_last_tsc = now;
    g_rate_last_gc  = jit_gcount();
    g_rate_last_hlt = g_hlt_n;
    if (!dus)
        return;
    /* ★HLT 수를 반드시 같이 읽어라 — §rate-hlt.  없으면 유휴가 «느림» 으로 읽힌다. */
    { extern UINT64 g_store_native_hits; static UINT64 p_sn;
      if (g_store_native_hits) {          /* §store-native-stat — 발화가 있을 때만 */
          serial_printf("[store-native] +%lu (누적 %lu)\n",
                        g_store_native_hits - p_sn, g_store_native_hits);
          p_sn = g_store_native_hits; } }
    serial_printf("[rate] gcount=%lu  +%lu insn / %lu ms  =  %lu.%02lu M instr/s  (HLT %lu)\n",
                  jit_gcount(), dg, dus / 1000, dg / dus, (dg * 100 / dus) % 100, dh);
}

static void rate_tick(void)
{
    static int armed = -1;
    if (armed >= 0)
        return;
    armed = 0;
    { const char *p = getenv("JIT_PROF");
      if (p && *p) {
          extern void jit_prof_tick(UINT64); jit_prof_tick(tsc_to_us(tsc_now()));   /* 무장 + 보정 */
          timer_register_bsp(prof_timer_fire, NULL, 1000000ull);                    /* 1 s 마다 기한을 본다 */
      } }
    const char *e = getenv("JIT_RATE_MS");
    UINT64 ms = (e && *e) ? (UINT64)strtoull(e, NULL, 0) : 0;
    if (!ms)
        return;
    armed = 1;
    /* ★명령 수는 §xcount 브릿지에서만 난다 — 속도계가 켜지면 브릿지도 켠다 (그 비용 ~20~35 % 가
     *   절대치를 깎지만 A/B 는 양쪽이 같은 부담이라 유효; 정확한 절대치는 BENCH 틱으로). */
    if (!g_xcount_on) { jit_xcount_arm(0);
        serial_printf("[rate] JIT_RATE_MS 는 §xcount 브릿지를 무장한다 (명령 수 계수가 그것뿐이다)\n"); }
    g_rate_last_tsc = tsc_now();
    g_rate_last_gc  = jit_gcount();
    g_rate_last_hlt = g_hlt_n;
    timer_register_bsp(rate_timer_fire, NULL, ms * 1000ull);
    serial_printf("[rate] JIT_RATE_MS=%lu — %lu ms 마다 게스트 명령/초를 찍는다\n", ms, ms);
}

/* §trap-gcount — budget=0 처리 (DESIGN-TRAP §5).  트랩 스케줄러가 예산을 소유하면
 * 우선: 현재 gcount 의 due icount 이벤트를 발화하고 다음 갭으로 재장전한다.  snap/dump 는
 * 인라인 발화 후 계속(§snap-at-block 처럼 디스패치 중 스냅은 안전), con/halt 는 JIT_EXIT_TRAP
 * 으로 버스트를 끊어 vcpu_run 이 파킹/콘솔·freeze 를 처리(행동은 trap_do 가 이미 발화).
 * 스케줄러 미무장이면 기존 bisect 예산-캡.  반환 = 이 버스트를 끊나. */
/* eip 브릿지가 타깃 명령 «직전» 에 여기 자기 g_traps[] 인덱스를 적고 side-exit 한다
 * (jit.c §ibridge 스텁).  −1 = 없음.  JIT 방출 코드가 절대주소로 쓴다. */
int g_trap_eip_idx = -1;

/* §sched — 예산 목표는 «큐 둘의 min» 이다: 트랩 큐(icount·bisect)의 다음과 재생 큐(JIT_REPLAY
 * 의 IRQ·DMA)의 다음.  재생 큐는 수십만 개라 트랩 큐에 넣지 않고 따로 두고, 여기서 합친다.
 * 둘 다 비면 자유 계수.  목표가 «지금» 이면 예산 0 그대로 — 브릿지가 명령을 못 지나게 한다. */
static void sched_retarget(jit_cpu_t *c, UINT64 cur)
{
    UINT64 next = trap_gcount_armed() ? trap_gcount_pending() : 0;
    if (next && next < cur) next = 0;        /* 지난 트랩 목표는 다시 못 겨눈다 (예산 0 에 갇히지 않게) */
    UINT64 rn   = jrr_next_gc();
    if (rn && (!next || rn < next)) next = rn;
    if (!next)            { g_xcount_base = cur + XCOUNT_BIG; c->budget_left = XCOUNT_BIG; }
    else if (next > cur)  { g_xcount_base = next;             c->budget_left = next - cur; }
    else                  { g_xcount_base = cur;              c->budget_left = 0; }
}
/* JIT 설정(jit.c)이 부른다 — 기록/재생은 정확 계수를 요구하고, 재생은 첫 사건부터 겨눈다. */
void jit_sched_arm(void)
{
    if (!g_xcount_on) jit_xcount_arm(0);
    sched_retarget(&g_jit.cpu, jit_gcount());
}

static BOOLEAN jit_budget_hit(jit_cpu_t *c)
{
    /* eip: ip 브릿지가 나왔다 (rip = 타깃, 명령 미실행).  행동 발화·one-shot 해제. */
    if (g_trap_eip_idx >= 0) {
        int idx = g_trap_eip_idx; g_trap_eip_idx = -1;
        BOOLEAN stop = trap_eip_fire(idx);
        if (stop) { g_exit_reason = JIT_EXIT_TRAP; return TRUE; }
        return FALSE;                        /* snap/dump: 계속 (arm 은 fire 가 껐다) */
    }
    if (c->budget_left != 0) return FALSE;
    UINT64 cur = g_xcount_base;              /* budget=0 ⟺ gcount = base − 0 = base */
    /* 재생 사건이 이 경계에 남았다 — 배달은 루프 머리(jit_rr_poll)가 한다.  예산 0 그대로 두면
     * 그 사이 어떤 블록도 명령을 못 지난다; 머리가 소비한 뒤 여기로 다시 와 재장전한다. */
    { UINT64 rn = jrr_next_gc(); if (rn && rn <= cur) return FALSE; }
    BOOLEAN stop = FALSE, bisect_due = FALSE;
    if (trap_gcount_armed()) {               /* icount + bisect 가 «한 큐» — min 부터 순서 발화 */
        (void)trap_gcount_fire_due(cur, &stop, &bisect_due);
        /* ★bisect 흡수: bisect 이벤트가 걸리면 재장전 안 하고 budget_left=0 그대로 둔 채 끊는다
         * — 꼬리(§jit-budget)가 `budget_left==0 && g_bisect_budget` 으로 착지를 보고 JIT_EXIT_BUDGET 을 돌려준다
         * (HV_ONLY 전환은 vcpu_run). */
        if (bisect_due) { g_exit_reason = JIT_EXIT_TRAP; return TRUE; }
    }
    sched_retarget(c, cur);                  /* 두 큐의 다음 — 없으면 자유 계수 */
    if (stop) { g_exit_reason = JIT_EXIT_TRAP; return TRUE; }
    return FALSE;                            /* snap/dump: 재장전하고 계속 */
}

/* §irq-replay — JIT_REPLAY 의 배달 자리.  루프 머리(명령 사이)에서 «지금 gcount» 의 사건을
 * 소비한다: DMA 는 RAM 에 쓰고, IRQ 는 기록이 배달한 그 경계에서 같은 길로 민다 (PIC 은 INTA 와
 * 같은 IRR→ISR — pic_ack_vector).  기록이 배달한 자리이므로 여기서도 IF=1·그림자 없음이어야 한다. */
static void jit_rr_poll(vcpu_t *v)
{
    jit_cpu_t *c = &g_jit.cpu;
    UINT8 vec;
    UINT64 now = jit_gcount();
    BOOLEAN due = jrr_take_due(now, (UINT32)(c->seg[VM_SEG_CS].base + c->rip), jrr_state_hash(c), &vec);
    if (due) {
        if (!jit_irq_eligible(c)) jrr_desync("IRQ 배달 자리에서 IF=0 또는 그림자", c->rflags, c->int_shadow);
        if (g_hw_ops) g_hw_ops->clear_irq_window(v);
        intc_ack_vector(vec);
        if (!jit_deliver_extint(v, c, vec)) jrr_desync("재생 IRQ 배달 실패", vec, 0);
    }
    if (g_jrr_mode == JRR_REPLAY) sched_retarget(c, now);
}

jit_exit_t jit_run(vcpu_t *v)
{
    rate_tick();             /* §rate — JIT 진입마다 한 번 */
    g_mode = VM_EXEC_JIT;
    ensure_decoders();       /* one-time Zydis init (miss-path fallback) — off the per-step path */

    /* ★★블록·핸들러가 받는 `c` 는 «반드시» 이 래퍼 안의 것이다 —
     *   DSL 지역 값이 `JR_BASE` 의 음수 변위로 `g_jit.lets[]` 를 짚는다
     *   (`jit_engine.h` §jit_vcpu_t).  여기가 그 유일한 출처다. */
    jit_load_cpu(v, &g_jit.cpu);
    if (!g_xcount_on) g_jit.cpu.budget_left = XCOUNT_BIG;   /* 무장 시 budget_left 는 g_jit 에 지속(카운트 이어짐) */
    UINTN steps = 0;                                  /* 창 상한(JIT_MAX_STEP)용 디스패치 반복 수 */

    /* Decode cache: lazily allocate, then flush if it could now be stale.  A VM
     * step since the last window may have written code pages natively (not
     * stamp-tracked), and a CR3/CR0/CR4 change alters address translation /
     * paging — either invalidates cached decodes.  Mode is in the key, so mode
     * transitions need no flush. */
    dcache_ensure();
    jit_ensure();   /* one-time: seed the runtime gate from env + allocate arena */
    jit_vcpu_bind_stubs(&g_jit);   /* §res-slow-stub — 자리의 `call [rbp+d]` 가 짚는 표 (jit_ensure 가 스텁을 구운 뒤) */
    {
        /* The JIT block cache is physical-keyed on the SAME flush epoch (g_dc_gen) as the
         * retired decode cache.  A CR0/CR3/CR4 remap doesn't stale physical decodes (only the
         * soft TLB).  A VM excursion's NATIVE writes bypass the §smc-guard ledger, though, so a
         * VM step bumps the flush epoch — invalidating every cached JIT block. */
        BOOLEAN tlb_stale = (g_jit.cpu.cr3 != g_dc_last_cr3 || g_jit.cpu.cr4 != g_dc_last_cr4 ||
                             g_jit.cpu.cr0 != g_dc_last_cr0);
        if (__builtin_expect(g_hostw_any != 0, 0)) hostw_fold();   /* §hostw — pages another thread wrote since the last window */
        if (g_dc_vmstepped) {
#ifdef JIT_MISSSTAT
            g_flush_entry++;
#endif
            extern BOOLEAN kvm_backend_dirty_log_on(void);
            extern UINT64  kvm_backend_dirty_collect(void (*cb)(UINT64, void *), void *arg);
            if (kvm_backend_dirty_log_on()) {
                /* ★§hyb-dirty — 더티 로그가 켜진 판 (CPU=HYBRID): «HV 가 쓴 페이지» 만 «그 범위가 바뀌었다» 로 알린다 —
                 *   §smc-guard (그 페이지의 블록만 죽거나 §imm-patch) · §ptw · §pte-watch 가 C 쓰기와 같은 규칙으로 본다.
                 *   세대를 올려 모든 블록을 버리지 않는다. */
                extern BOOLEAN g_sg_bulk_note;
                UINT64 t0_ = tsc_rdtsc();
                g_sg_bulk_note = TRUE;                 /* 자기 수정이 아니다 — §smc-blkcap 의 «뜨거운 페이지» 로 안 찍는다 */
                UINT64 n_ = kvm_backend_dirty_collect(jit_dirty_page_cb, NULL);
                g_sg_bulk_note = FALSE;
                hyb_meter_note_dirty(n_, tsc_rdtsc() - t0_);
            } else {
                dcache_flush();
                ptw_untrust_vm();                      /* §ptw — 네이티브 쓰기는 감시가 못 봤다 */
            }
        }
        /* TLB: flush on a CR change — and, since 2026-08-19, on a VM excursion too.
         *
         * ★The old rule ("NOT on a plain VM step, whose single hardware instruction
         * shares and does not flush the real TLB") was wrong; 3cd9acbc recorded that
         * on 2026-08-05 without changing anything, because no failure had been seen
         * from it yet.  One has now — see §tlb-vmflush below.
         *
         * A VM step is not one instruction.  vm_backup_step is one KVM_RUN, which
         * runs until the next VMEXIT; nothing bounds it (immediate_exit is only used
         * to flush a pending IO completion).  So a native excursion can contain
         * architectural TLB-flush events we never see:
         *   - INVLPG — changes no control register and causes no exit.
         *   - MOV CR3, <same value> — the classic full-flush idiom; tlb_stale
         *     compares VALUES, so an identical reload reads as "no change".
         * Either one leaves our soft TLB serving a translation the guest has
         * architecturally discarded.
         *
         * Scope: RAM frames only.  177e88c5 (EMM386 EMS-window remap) made
         * DEVICE-backed frames re-verify the PTE on every serve, so those are
         * covered; RAM translations deliberately keep the stale-serving behaviour
         * (86Box addreadlookup/addwritelookup caches only RAM the same way), and
         * that is sound WITHIN one engine but not across an excursion by another.
         * Latent in the hybrid mainline (our devices trap often, so excursions stay
         * short) and maximal at a perm-HV handoff, where one excursion is millions
         * of instructions.
         *
         * (jit_internal.h's tlb_ent_t comment always listed the events as "burst
         * boundary / CR3 / INVLPG"; with the flush below the code finally matches
         * it.) */
        /* §tlb-vmflush → §leaf-bounded 로 대체 (2026-08-19).
         *
         * VM 왕복은 한 명령이 아니라 «다음 VMEXIT 까지» 다.  그 안에 INVLPG 나
         * 동값 MOV CR3 가 들어 있으면 게스트는 변환을 버렸는데 이 소프트 TLB 는
         * 그대로 들고 있다가 낡은 프레임을 내준다.  Win95 1차 부팅의 확률적
         * 보호 오류가 정확히 이것이었다: CONFIGMG 의 devnode 워커가 노드
         * `c10db1f8` 의 자식/형제 필드를 **이미 회수된 프레임 0x416000** 에서
         * 읽어(정답 0x45a000) 쓰레기 포인터를 따라가다 링0 #PF 로 죽었다.
         * 값이 결정적인데 실패율이 20 % 인 이유가 이것이다 — 재배치가 VM 버스트
         * «안» 에 떨어지느냐가 확률이다.  `KVM_X87_VM=1`(왕복을 늘린다)로 25 →
         * 50 % 가 되던 것도 같은 설명이다.
         *
         * ★그동안 소프트 TLB 가 무죄로 보였던 이유: `JIT_NOTLB=1` 은 C 쪽
         * tlb_lookup() 만 막는데, JIT 이 **생성한 네이티브 로드 경로**는
         * `g_tlb[]` 를 직접 인덱싱한다(jit.c §load-tail).  즉 그 스위치로는
         * 소프트 TLB 가 꺼지지 않았다.
         *
         * ★처음 판은 «왕복 경계에서 무조건 비우기» 였는데 그건 야매였다: 그 경계는
         * «JIT 이 그 명령을 구현 안 했다» 는 우리 사정이지 게스트에게는 아무 의미도
         * 없는 자리라, 거기서 정당한 항목을 버리면 낡은 항목에 기대는 게스트가
         * 깨진다.  그래서 «버리기» 대신 «숨을 수 없게 만들기» 로 바꿨다 — 리프를
         * 한 명령으로 묶고(kvm.c §leaf-singlestep), 묶였는지 사후에 확인해서
         * 확인될 때는 **아무것도 버리지 않는다**. */
        /* §leaf-bounded 기반 정책.  왕복이 «정확히 한 명령» 이었다고 확인되면
         * 무효화가 숨을 데가 없으므로 아무것도 버리지 않는다 — 게스트가 일부러
         * 남긴 낡은 항목이 그대로 산다.  확인이 안 되면(폴트로 묶임이 풀림·선점·
         * IO 중간 종료·리프가 아닌 모드) 그때만 보수적으로 비운다.
         *   IO 중간 종료·리프가 아닌 모드) 그때만 보수적으로 비운다. */
        extern BOOLEAN kvm_last_step_bounded(void);
        BOOLEAN need = g_dc_vmstepped ? !kvm_last_step_bounded() : FALSE;
        if (need && !tlb_stale) g_tlb_vmflush_n++;   /* CR 변화 없이 추가된 것만 센다 */
        /* ★§hyb-tlb (11-30) — 더티 로그가 켜진 판의 HV 구간 뒤: HV 가 쓴 페이지는 바로 위 알림이 C 쓰기와 같은 길로 §ptw 대기에
         *   적었다.  못 본 것은 «변환 버리기 사건» (INVLPG · MOV CR3) 뿐 — 바뀐 PTE 의 항목만 죽이면 그 사건들과 구별되지 않는다
         *   (바뀌지 않은 PTE 로 다시 걸으면 같은 변환).  그래서 JIT 의 MOV CR3 와 같은 규칙: 값이 같으면 대기만 (`tlb_cr3_reload`) ·
         *   달라졌으면 맥락 바꿔 끼우기 (`tlb_cr3_switch` — 대기를 먼저 치른다).  §ptw 를 못 믿으면 두 함수가 스스로 통째로 비운다.
         *   CR0 · CR4 가 바뀌었으면 예전처럼 통째.  `HYB_TLB_FULL=1` = 예전 (대조축). */
        static int tlb_full_knob = -1;
        if (tlb_full_knob < 0) { const char *e = getenv("HYB_TLB_FULL"); tlb_full_knob = (e && e[0] == '1') ? 1 : 0; }
        extern BOOLEAN kvm_backend_dirty_log_on(void);
        BOOLEAN lazy = g_dc_vmstepped && need && kvm_backend_dirty_log_on() && !tlb_full_knob
                       && g_jit.cpu.cr0 == g_dc_last_cr0 && g_jit.cpu.cr4 == g_dc_last_cr4;
        if (lazy) {
            if ((UINT32)g_jit.cpu.cr3 == (UINT32)g_dc_last_cr3) tlb_cr3_reload();
            else tlb_cr3_switch((UINT32)g_dc_last_cr3, (UINT32)g_jit.cpu.cr3);
        } else if (tlb_stale || need) tlb_flush_xlate();   /* §win0 — CR 변화·왕복 경계: 변환만 */
        g_dc_vmstepped = FALSE;
        g_dc_last_cr3 = g_jit.cpu.cr3; g_dc_last_cr0 = g_jit.cpu.cr0; g_dc_last_cr4 = g_jit.cpu.cr4;
        mmu_note_mode(&g_jit.cpu);                                    /* §pae-jit — the mode may have changed in the VM */
    }

    /* Drain a pending VM-injected event (VMCB EVENTINJ) before interpreting.
     * EVENTINJ is the event the hardware would inject on the next VMRUN — it is
     * committed, not conditional on IF.  jit bypasses VMRUN, so if we leave
     * it set it survives the JIT window and is then injected at a later
     * VM step into the wrong guest context (confirmed root cause of the V86
     * JemmEx #GP: a stale EXTINT vec=9 left by jit delivery, re-injected on
     * the next fallback VM step).  Deliver it ourselves through the same
     * software path a boundary IRQ uses, then clear EVENTINJ so the VM never
     * re-injects it.  Non-EXTINT (exception/NMI/SWINT) or an ungate-able PM
     * vector: leave it and yield — vcpu_run's VM step consumes it. */
    {
        vm_event_t evt;
        v->ops->get_event(v, &evt);
        if (evt.valid) {
            if (evt.kind == VM_EVENT_KIND_EXTINT) {
                UINT8 ev = evt.vector;
                BOOLEAN ok = jit_deliver_extint(v, &g_jit.cpu, ev);
                if (ok) {
                    /* Deferred-ACK contract (pic.c pic_peek_pending_vector — the
                     * keyboard-IRQ1 wedge fix, 1dbc386): try_irq_dispatch armed this
                     * EXTINT by PEEKING the PIC (IRR set, ISR still clear), deferring
                     * the IRR->ISR ACK to confirmed delivery.  On a VM step the ACK
                     * fires in vm_backup_step (irq_delivered_vector -> pic_ack_vector);
                     * here the JIT is the one that confirmed delivery, so it
                     * must perform the same deferred ACK.  Without it the line stays in
                     * IRR (never moves to ISR), the guest's EOI then clears an unrelated
                     * in-service bit, and a lower-priority line permanently strands —
                     * exactly the wedge the deferred-ACK machinery exists to prevent
                     * (observed: PoP freeze, master ISR=IRQ1 stranded blocking SB16
                     * IRQ5).  Gated on defers_irq_ack: a synchronous backend armed via
                     * pic_get_pending_vector (already ACKed), so re-ACKing would double. */
                    if (v->ops->defers_irq_ack) intc_ack_vector(ev);
                    vm_event_t none; for (UINTN i=0;i<sizeof none;i++) ((UINT8*)&none)[i]=0;
                    v->ops->set_event(v, &none);     /* consume EVENTINJ */
                    /* fall through: continue interpreting from the handler */
                } else {
                    jit_yield_log(&g_jit.cpu, "eventinj-extint-undeliverable");
                    jit_store_cpu(v, &g_jit.cpu);         /* commit (delivery left c clean) */
                    if (g_test_mode) {
                        serial_printf("[test-gap] undeliverable EXTINT vec=%x @ %x:%x — "
                                      "jit cannot deliver this event; halting for tester\n",
                                      (UINT64)evt.vector, (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip);
                    }
                    return JIT_EXIT_EVENTINJ;        /* yield -> VM step injects it (test 모드면 vcpu 가 세운다) */
                }
            } else {
                if (g_gap_log)
                    serial_printf("[jit-yield] eventinj-nonextint kind=%d vec=%x "
                                  "err=%x(%d) @ %x:%x [gcount=%d]\n",
                                  (UINT64)evt.kind, (UINT64)evt.vector,
                                  (UINT64)evt.error_code, (UINT64)evt.error_code_valid,
                                  (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip,
                                  (UINT64)jit_gcount());
                if (g_test_mode) {
                    jit_store_cpu(v, &g_jit.cpu);
                    serial_printf("[test-gap] undeliverable event kind=%d vec=%x err=%x @ %x:%x — "
                                  "jit cannot deliver this event; halting for tester\n",
                                  (UINT64)evt.kind, (UINT64)evt.vector, (UINT64)evt.error_code,
                                  (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip);
                }
                return JIT_EXIT_EVENTINJ;            /* exc/NMI/SWINT -> VM step (test 모드면 vcpu 가 세운다) */
            }
        }
    }

    /* §2.8 intr_win — «this window drains host events and delivers guest IRQs
     * at its boundaries».  Sustained/continuous modes only: the one-shot /
     * test / markverify oracle contexts rely on no async mutation inside a
     * compared region, so they get no drain and no delivery.  (The bare-metal
     * host-IF save/window/restore that used to hang off this flag is gone —
     * the pivot has no host ISRs; host events arrive through the poll set at
     * the boundary, rung by the preempt signal / bsp_kick.) */
    BOOLEAN intr_win = g_sustained && !g_test_mode && !g_markverify;

    /* IRQ-delivery arming (cheap per-instruction gate — see jit_irq_eligible).
     * `irq_armed` is a sticky local fed by the lock-free PIC dirty flag: a
     * raise/EOI/unmask sets the global flag, we fold that edge in here, and
     * keep it armed across IF=0 boundaries so an IRQ that arrived while
     * interrupts were masked is delivered the moment STI/POPF reopens IF.
     * Seeded TRUE so any IRQ already pending on entry is evaluated once. */
    BOOLEAN irq_armed = TRUE;
    /* WINDOW-ENTRY IRQ delivery latch (one per jit_run window).  §2.5 below delivers
     * at the loop BOTTOM (after an instruction runs), so a pending+eligible IRQ at the
     * boundary the window STARTS on — restored from a snapshot, or raised during the
     * preceding gap VM-step — would be delivered ONE INSTRUCTION LATE, shifting the
     * delivery boundary vs the VM (which injects at VM entry, before the first insn).
     * Deliver it at the loop TOP on the first iteration to match the VM. */
    BOOLEAN entry_irq = TRUE;

    /* Install the JIT as the active backend for this live window:
     * external register access
     * (device handlers via the GET_ and vcpu_ accessors, BIOS) now resolves to the live
     * jit_cpu_t `c` instead of a stale VMCB/vcpu->gprs.  v->backend is NOT
     * touched — jit_ops inherits every non-register op (host-IRQ bracket,
     * EPT, snapshot, event injection) and backend_id from the HW backend, which
     * still reads its own VMCB/VMCS through the unchanged v->backend.
     *
     * (jit_load_cpu/jit_store_cpu, the HW<->c migration, read v->ops directly
     * and run only OUTSIDE this region — the entry load_cpu above, the exit
     * store_cpu below the uninstall — so the migration always talks to the HW
     * backend.) */
    BOOLEAN backend_swapped = TRUE;
    if (!g_hw_ops) jit_ops_init(v->ops);   /* one-time: capture HW ops */
    g_jit_active_c = &g_jit.cpu;
    v->ops = &jit_ops;

    /* perm-HV AND sustained both target PERMANENT/continuous interpretation, so
     * the 4096 cap is disabled for them.  The cap would force a periodic
     * mid-window VM step even with NO real fallback — baking a VM-step rhythm
     * (and a structural VM-dependence) into the design.  That is unnecessary:
     * the JIT delivers IRQs/exceptions at the instruction boundary
     * itself (§2.5), so it can run continuously and yield ONLY on a genuine exit
     * — an unimplemented-instruction fallback, HALT, or an IRQ/exception
     * delivery jit cannot yet model (which is a gap to FILL, not a reason for
     * a periodic step).  The cap remains only for the one-shot debug window
     * (chk-cmd jit, neither perm-HV nor sustained) so it returns. */
    /* Single loop-exit channel: every exit path sets g_exit_reason (JIT_EXIT_*)
     * and the bottom check breaks on it; the for() is an unconditional for(;;).  The
     * per-reason yield log is decided after the loop.  WINDOW_CAP (the old for-cond:
     * 4096 clean insns → one structural VM step, NOT a silent escape) and FALLBACK
     * (already logged [jit-gap]) produce no log. */
    g_exit_reason = JIT_EXIT_NONE;
#ifdef JIT_SPEEDTEST
    g_spd_g0 = ~0ull;   /* re-entry follows a gap (VM step / wait) — start a fresh window */
#endif
    for (;;) {
#ifdef JIT_SPEEDTEST
        /* System-throughput window (jit + JIT).  Sampled at the loop top so it
         * counts every iteration regardless of which executor handled it. */
        if (g_spd_g0 == ~0ull) { g_spd_g0 = jit_gcount(); g_spd_t0 = tsc_rdtsc();
                                 g_spd_cn0 = g_jit_cyc_native; g_spd_cx0 = g_jit_cyc_xlate;
                                 g_spd_cd0 = g_jit_cyc_decode; g_spd_ce0 = g_jit_cyc_emit;
                                 g_spd_cp0 = g_jit_cyc_place; g_spd_ck0 = g_jit_cyc_pick; g_spd_cr0 = g_jit_cyc_res; g_spd_ca0 = g_jit_cyc_acc; g_spd_ch0 = g_jit_cyc_acc_head; g_spd_ct0 = g_jit_cyc_acc_tail; g_spd_cs0 = g_jit_cyc_acc_slow; g_spd_cb0 = g_jit_cyc_acc_back;
        } else {
            UINT64 _dg = jit_gcount() - g_spd_g0;
            if (_dg >= 200000) {
                UINT64 _d = tsc_rdtsc() - g_spd_t0;
                UINT64 _jp = 100, _np = 0, _xp = 0, _dp = 0, _ep = 0, _pp = 0;   /* jit 몫 = 전부 (명령 수 계수는 갔다) */
                if (_d) { _np = (g_jit_cyc_native - g_spd_cn0) * 100 / _d;   /* % cyc in native blocks */
                          _xp = (g_jit_cyc_xlate  - g_spd_cx0) * 100 / _d;   /* % cyc in (re)translate */
                          _dp = (g_jit_cyc_decode - g_spd_cd0) * 100 / _d;   /* xlate: decode portion  */
                          _ep = (g_jit_cyc_emit   - g_spd_ce0) * 100 / _d;   /* xlate: emit portion    */
                          _pp = (g_jit_cyc_place  - g_spd_cp0) * 100 / _d; } /* xlate: place portion   */
                UINT64 _kp = 0, _rp = 0, _ap = 0;
                if (_d) { _kp = (g_jit_cyc_pick - g_spd_ck0) * 1000 / _d; _rp = (g_jit_cyc_res - g_spd_cr0) * 1000 / _d;
                          _ap = (g_jit_cyc_acc  - g_spd_ca0) * 1000 / _d; }   /* ‰ — 작은 몫도 보이게 */
                UINT64 _hp = 0, _tp2 = 0, _sp = 0;
                if (_d) { _hp = (g_jit_cyc_acc_head - g_spd_ch0) * 1000 / _d; _tp2 = (g_jit_cyc_acc_tail - g_spd_ct0) * 1000 / _d;
                          _sp = (g_jit_cyc_acc_slow - g_spd_cs0) * 1000 / _d; }
                UINT64 _bp = _d ? (g_jit_cyc_acc_back - g_spd_cb0) * 1000 / _d : 0;   /* 뒤 구멍 (res 안, acc 밖) */
                serial_printf("[jit-speed] %d cyc/insn  (%d insns, jit=%d%% | native=%d%% xlate=%d%% other=%d%% | xlate: decode=%d%% emit=%d%% place=%d%% | emit‰: pick=%d res=%d (acc=%d: head=%d tail=%d slow=%d) back=%d)\n",
                              _d / _dg, _dg, _jp, _np, _xp, 100 - _np - _xp, _dp, _ep, _pp, _kp, _rp, _ap, _hp, _tp2, _sp, _bp);
                g_spd_g0 = jit_gcount(); g_spd_t0 = tsc_rdtsc();
                g_spd_cn0 = g_jit_cyc_native; g_spd_cx0 = g_jit_cyc_xlate;
                g_spd_cd0 = g_jit_cyc_decode; g_spd_ce0 = g_jit_cyc_emit;
                g_spd_cp0 = g_jit_cyc_place; g_spd_ck0 = g_jit_cyc_pick; g_spd_cr0 = g_jit_cyc_res; g_spd_ca0 = g_jit_cyc_acc; g_spd_ch0 = g_jit_cyc_acc_head; g_spd_ct0 = g_jit_cyc_acc_tail; g_spd_cs0 = g_jit_cyc_acc_slow; g_spd_cb0 = g_jit_cyc_acc_back;
            }
        }
#endif
#ifdef JIT_TSC_PROBE
        UINT64 _tsc_now = tsc_rdtsc();   /* per-iteration probe — single read at loop top */
        (void)_tsc_now;                  /* part 2 (top-to-top accumulate / report) — TODO */
#endif
        /* (§pae-hv — the JIT used to stop at CR4.PAE with paging and let the VM run it; it walks PAE itself now · §pae-jit
         *  in mmu.c · 12-02.  Stated once per run, for the log.) */
        if (__builtin_expect((g_jit.cpu.cr4 & 0x20u) && (g_jit.cpu.cr0 >> 31), 0)) {
            static BOOLEAN said;
            if (!said) { said = TRUE;
                serial_printf("[jit] §pae-jit: CR4.PAE with paging @ %x:%x — the JIT walks the PAE tables (§ptw-pae: PT watch · shadow PT on · JIT_PTW_PAE=0 = off)\n",
                              (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip); }
        }
        /* #PF on a not-present instruction fetch.  Real HW vectors to the guest's
         * #PF handler; jit's fetch path (fetch15 → bare xlate, fault-blind)
         * otherwise reads 0 and executes garbage (00 00 = ADD [eax],al → runaway).
         * Found via Second Reality / JemmEx: the PM stack physically overlaps its
         * own page table (linear f8002xxx → phys 0x116000 = the code page's PT0),
         * so a normal PUSH grows onto PTE[0x110], unmapping the code page; the
         * next fetch must #PF so JemmEx (a memory manager) remaps it.  Cheap path:
         * the present-bit xlate runs anyway; only on its failure do we classify
         * via xlate_data (P/U/W error code) and vector through the guest IDT.
         * Covers both block-cache hit (cached block on a now-unmapped page) and miss.
         *
         * ★§straddle (2026-08-15) — the first byte is no longer the whole story.
         * An instruction that STARTS on a present page and runs INTO an absent one
         * used to sail past this check and get its tail zero-filled, and the decoder
         * cannot tell zero-fill from code: Win95's KERNEL32 has `0F B7 ...` (MOVZX,
         * ≥3 bytes) at 0137:BFF95FFE with only 2 bytes left in the page, which
         * decoded as `movzx eax,[eax]` and read through a garbage EAX — the guest's
         * own "fatal exception 0E at 0137:BFF95FFE", at that exact address, on our
         * axis only (86Box boots the same disk).  So when the 15-byte window crosses
         * a page we decode first and ask whether the instruction actually NEEDS the
         * bytes we could not fetch; if it does, the #PF belongs at the first
         * unfetchable linear address, exactly as the CPU raises it.
         *
         * The gate is two compares on the hot path (only an instruction within 14
         * bytes of a page end pays the fetch+decode), and an undecodable window is
         * left alone — it ends the block and the VM re-runs the instruction, which
         * raises the same fault architecturally. */
        /* ★§xcount — 예산 0(이 gcount 에 재생 IRQ·트랩이 걸렸다)이면 페치 폴트를 여기서 내지 않는다: 외부 인터럽트는
         *   명령 경계에서 다음 페치의 폴트보다 먼저다 — 아래 `jit_rr_poll`/`jit_budget_hit` 가 먼저 받고, 폴트는 그 뒤
         *   경계에서 난다 (jit.c `jit_run_one` 머리의 같은 가드). */
        if (!(g_xcount_on && g_jit.cpu.budget_left == 0))
        {
            vm_seg_t pf_cs = g_jit.cpu.seg[VM_SEG_CS];
            UINT32 pf_off = (UINT32)(vm_seg_is_32bit(pf_cs)
                                ? (g_jit.cpu.rip & 0xFFFFFFFFu) : (g_jit.cpu.rip & 0xFFFFu));
            /*
             * §cs-limit — 페치 오프셋이 CS 한계 밖이면 #GP(0).
             *
             * ★세그먼트 검사는 **페이징보다 먼저**다.  그래서 아래 #PF 게이트 앞에
             * 선다 — 순서가 곧 벡터를 정한다.
             *
             * 이게 없던 동안: 한계 밖 EIP 가 검사 없이 `base + EIP` 로 접혀
             * (32비트 랩) 엉뚱한 선형주소를 페치했다.  그 자리가 매핑돼 있으면
             * **남의 코드를 실행**하고, 없으면 #GP 대신 #PF 가 나간다.  실측
             * 2026-08-21: Win95 1차 부팅 DIBENG 결함이 EIP=ffff2a7d(한계 0xdeff)
             * 였는데 게스트에겐 「잘못된 페이지 오류」로 보였다 — cr2 는 의도
             * 주소보다 정확히 0x10000 낮았다.  결함을 고친 지금도 검사 자체는
             * 없었으므로 넣는다([[project_jit_indirect_near_branch_stale_high]]).
             *
             * 코드 세그먼트는 expand-down 이 될 수 없으니(ED 는 데이터 전용)
             * 유효 범위는 0..limit 하나뿐이라 비교 한 번이면 된다.  limit 은
             * 바이트 단위다(G=1 이면 이미 스케일된 값이 실려 있다).
             *
             * 실모드/V86 에서는 오프셋이 16비트로 마스크되고 한계는 최소 0xFFFF
             * 라 발화하지 않는다.  그래도 «발화했는데 전달 못 하는» 경우를 위해
             * 보호모드가 아니면 VM 에 넘긴다 — 실모드 #GP 전달 경로를 여기서
             * 새로 만들지 않는다.
             *
             * ★남은 것: **한계에 걸친 명령**(시작은 안, 끝이 밖)은 아직 안 잡는다.
             * 그건 블록 «진입» 이 아니라 명령 단위 게이트가 필요하고, 블록 빌더만
             * 한계에서 끊으면 그 명령을 아무도 못 실행해 진행이 멎는다.
             * 86Box 는 `exec386_2386`(286/386 실행기)에서만 페치마다 재고
             * (`CHECK_READ_CS`, 386.c:215), 우리 섀시가 쓰는 Pentium 경로
             * (`exec386`/dynarec)에는 그 검사가 아예 없다 — 즉 오라클로는 이
             * 갭이 안 잡힌다.  기준은 SDM 이다.
             */
            if (__builtin_expect(pf_off > pf_cs.limit, 0)) {
                if ((g_jit.cpu.cr0 & 1u) && !(g_jit.cpu.rflags & RFLAGS_VM)) {
                    pm_fault(13, 0);
                    step_res_t gr = pm_deliver_fault(v, &g_jit.cpu);
                    if (gr == STEP_OK) continue;      /* #GP(0) delivered; run handler next */
                }
                g_exit_reason = JIT_EXIT_FETCH_CS_LIMIT;   /* unmodeled → VM raises it */
                break;
            }
            /* ★§cs-limit-straddle — 시작은 한계 안인데 **끝이 밖**인 명령도 #GP(0) 다.
             * 한계 검사는 명령이 실제로 읽는 바이트 전부를 본다(86Box 의
             * `CHECK_READ_CS(MIN(ol,4))` 도 그 모양).  위 게이트가 «시작» 만 봤다.
             *
             * 게이트는 «한계까지 15바이트 미만 남았을 때» 만 디코드한다 — 페이지
             * 끝 §straddle 게이트와 같은 비용 구조이고, 정상 실행에서는 세그먼트
             * 끝 15바이트에 걸친 명령에만 값이 든다.  위에서 pf_off <= limit 이
             * 보장되므로 `limit - pf_off` 는 음수가 안 되고 오버플로도 없다.
             *
             * JIT 블록 쪽 짝은 jit.c §cs-limit-straddle 이다(그 명령을 아예 굽지
             * 않고 블록을 닫는다 → 디스패처가 여기로 재진입 → 이 게이트가 낸다). */
            if (__builtin_expect((pf_cs.limit - pf_off) < 15u, 0)) {
                UINT8 sb[15]; idec_t sd;
                fetch15(v, &g_jit.cpu, sb);
                UINT8 smode = (UINT8)((vm_seg_is_32bit(pf_cs) ? 1u : 0u)
                                    | ((g_jit.cpu.cr0 & 1u) ? 2u : 0u)
                                    | ((g_jit.cpu.rflags & RFLAGS_VM) ? 4u : 0u));
                if (jit_decode(sb, smode, &sd) && sd.ilen
                    && (UINT32)sd.ilen > (pf_cs.limit - pf_off) + 1u) {
                    if ((g_jit.cpu.cr0 & 1u) && !(g_jit.cpu.rflags & RFLAGS_VM)) {
                        pm_fault(13, 0);
                        step_res_t gr = pm_deliver_fault(v, &g_jit.cpu);
                        if (gr == STEP_OK) continue;  /* #GP(0) delivered */
                    }
                    g_exit_reason = JIT_EXIT_FETCH_CS_LIMIT;
                    break;
                }
            }
            UINT32 pf_lin = (UINT32)(pf_cs.base + pf_off);
            UINT32 pf_phys;
            /* Separate flag, not `pf_bad != 0`: linear 0 is a legal faulting
             * address, so it can never double as "no fault". */
            UINT32  pf_bad = 0;
            BOOLEAN pf_hit = FALSE;
            if (__builtin_expect((g_jit.cpu.cr0 & (1ull << 31)) && !xlate(&g_jit.cpu, pf_lin, 1, &pf_phys), 0)) {
                pf_bad = pf_lin; pf_hit = TRUE;                         /* first byte absent */
            } else if (__builtin_expect((g_jit.cpu.cr0 & (1ull << 31))
                                        && (pf_lin & 0xFFFu) > 0x1000u - 15u, 0)) {
                UINT8 pf_ib[15]; idec_t pf_d;
                fetch15(v, &g_jit.cpu, pf_ib);
                UINT8 pf_mode = (UINT8)((vm_seg_is_32bit(pf_cs) ? 1u : 0u)
                                      | ((g_jit.cpu.cr0 & 1u) ? 2u : 0u)
                                      | ((g_jit.cpu.rflags & RFLAGS_VM) ? 4u : 0u));
                if (g_fetch_valid < 15 && jit_decode(pf_ib, pf_mode, &pf_d)
                    && pf_d.ilen > g_fetch_valid) {
                    pf_bad = g_fetch_badlin; pf_hit = TRUE;
                }
            }
            if (__builtin_expect(pf_hit, 0)) {
                fetch_pf_t pfr = jit_fetch_pf(v, &g_jit.cpu, pf_bad);   /* §fetch-pf */
                if (pfr == FETCH_PF_DELIVERED) continue;               /* #PF delivered; run handler next */
                if (pfr == FETCH_PF_UNDELIVERED) {
                    g_exit_reason = JIT_EXIT_FETCH_PF_DELIVERFAIL;     /* unmodeled gate → VM */
                    break;
                }
            }
        }
        /* WINDOW-ENTRY IRQ delivery (see entry_irq decl): on the FIRST iteration only,
         * deliver a pending+eligible IRQ BEFORE the first instruction — mirroring the VM's
         * VM-entry injection — so snapshot resume / gap re-entry lands the IRQ on the exact
         * boundary the VM would, not one instruction late.  Same logic as the §2.5 block
         * below.  Delivering changes CS:IP to the handler, which the tf_armed/instruction
         * below then runs.  A not-eligible / empty PIC is a harmless no-op. */
        if (entry_irq) {
            entry_irq = FALSE;
            irq_doorbell_fold(&g_jit.cpu, &irq_armed);
            if (jit_live_irq() && irq_armed && jit_irq_eligible(&g_jit.cpu)) {
                if (g_hw_ops) g_hw_ops->clear_irq_window(v);
                int evec = intc_get_pending_vector();
                if (evec < 0) {
                    irq_armed = FALSE;
                } else if (!jit_deliver_extint(v, &g_jit.cpu, (UINT8)evec)) {
                    g_exit_reason = JIT_EXIT_IRQ_DELIVERFAIL; intc_unget_vector(evec); break;
                }
            }
        }
        /* Loop-top hooks — placed AFTER the window-entry IRQ vector and #PF redirect
         * above.  (링 기록은 블록 머리의 스텁이 한다 — §blkring-stub.) */
        {
            blkring_prot_poll();                             /* §prot-watch */
            /* §deferred-snap — 여기서도 받는다.  요청은 장치 핸들러 안에서 걸리는데,
             * 기존 taker 는 jit «창 꼬리» 라 sustained JIT 에서는 좀처럼 안
             * 온다: 실측으로 이상현상 캡처의 전체 스냅샷 요청이 그대로 유실됐다.
             * 블록 경계는 정의된 자리이고 CPU 상태도 설치돼 있다. */
            snapshot_take_pending();
        }
        if (g_jrr_mode == JRR_REPLAY) jit_rr_poll(v);   /* 기록된 IRQ·DMA — 이 경계의 것 (§sched 가 여기 세운다) */

        /* Single-step #DB arming: latch EFLAGS.TF as it was at the START of this
         * instruction.  An instruction that itself SETS TF (POPF/IRET loading
         * TF=1) had TF clear at entry, so it does NOT trap — the NEXT one does;
         * capturing pre-execution TF gets this right. */
        BOOLEAN tf_armed = (g_jit.cpu.rflags & RFLAGS_TF) != 0;
        /* §budget-bridge — 예산이 다 떨어진 경계: JIT 브릿지가 이 명령 «앞» 에서 나왔거나(side-exit),
         *   전환/핸드오프 뒤 처음 도는 버스트다.  여기서 버스트를 끝낸다 (이분 착지면 꼬리가 JIT_EXIT_BUDGET 을 돌려준다). */
        if (jit_budget_hit(&g_jit.cpu)) break;   /* §trap-gcount / §budget-bridge */
        /* The JIT is the run-loop executor for EVERY mode now — production AND the
         * markverify oracle: the block leg (multi-insn) or the cap=1 single-step
         * (TF / STI-MOV-SS shadow).  A miss freezes at the gap (below), surfacing it as
         * a coverage hole to fill.  (g_jit_on==FALSE — JIT cache alloc failed — hands
         * the guest to the VM instead.) */
        step_res_t sr     = STEP_OK;
        BOOLEAN    sr_set = FALSE;   /* the JIT block leg already produced the final sr */
        BOOLEAN    blk_ran = FALSE;  /* §shadow-once — the block leg ran: it settled the shadow itself */
        /* JIT block leg (multi-insn native chain).  Runs in production AND markverify
         * (which caps blocks to 1 insn so the diff compares the REAL engine against HV
         * per-instruction); skipped while single-stepping (TF / STI-MOV-SS shadow —
         * those need the exact per-instruction boundary, handled below) and in verify
         * / stream-meas. */
        if (g_jit_on && !tf_armed) {                         /* ★§shadow-entry — 그림자는 블록이 안고 들어간다 (1 명령 경로는 TF 만) */
            /* The chain services its own async boundaries (g_jit_exit →
             * jit_service_exit_request); it may deliver an IRQ or request an
             * exit, so re-check g_exit_reason before continuing. */
            UINTN jn = 0;
            sr = jit_run_block(v, &g_jit.cpu, &irq_armed, intr_win, &jn);
            blk_ran = TRUE;
            if (jn) {
                /* Expire the STI/MOV-SS shadow for the block's terminator the same
                 * way the per-instruction path does at the bottom of the loop.  A block
                 * that ran an instruction left int_shadow non-zero only if a shadow-setting
                 * terminator (STI / MOV SS, a §7 handler-CALL terminator) armed it as its
                 * LAST instruction — a block entered WITH the shadow (§shadow-entry) settles
                 * it after its first instruction; the `continue`
                 * below skips the bottom-of-loop decrement, so without this the shadow
                 * lasts one instruction too long and an IRQ lands one insn late (the
                 * exact-landing tcpuirq forms — sti_shadow — catch it). */
                if (g_jit.cpu.int_shadow) g_jit.cpu.int_shadow--;
                /* markverify: the block just ran may have been a region marker (E6E9 OUT / 8A00 VERIFY_*).
                 * Block is capped to 1 instruction in markverify, so markers are block boundaries. */
                if (g_markverify && g_verify_marker)
                    g_exit_reason = JIT_EXIT_MARKER;   /* 창을 끝내 vcpu 의 markverify 에 알린다 */
            }
            /* ★A termination request is honoured whether or not this call retired
             * an instruction: an in-block backward loop that leaves on the
             * doorbell at its head reports done == 0 (done is the commit INDEX,
             * not a count), so jn == 0 — gating on `if (jn)` would skip the
             * request (e.g. JIT_EXIT_UI_PAUSE from the boundary service) and the
             * dispatcher would `continue` straight back without the vCPU parking. */
            if (g_exit_reason) break;
            /* §budget-bridge — 브릿지가 예산 0 으로 side-exit 했다: 아래 경계 작업(IRQ 배달) 없이
             *   버스트를 끝내 꼬리가 «정확히 이 명령 앞» 에서 HV 로 넘긴다. */
            if (jit_budget_hit(&g_jit.cpu)) break;   /* §trap-gcount / §budget-bridge */
            if (sr == STEP_OK) {
                /* A block that ENTERED non-single-stepping (gate above requires
                 * !tf_armed) but LEFT with TF=1 just RETURNED INTO a single-stepping
                 * context — the V86/PM monitor's #DB or IRQ handler IRETing back to
                 * the TF=1 guest, or the monitor's IRET that ENTERS a TF=1 V86 guest
                 * with an IRQ already pending.  Real HW services a pending INTR at
                 * exactly this boundary (priority 6, AFTER the trap/IRET handler
                 * returns, BEFORE the next single-stepped instruction).  The shared
                 * §2.5 below IS that boundary — but it is otherwise unreachable once
                 * single-stepping, since every per-instruction step delivers its #DB
                 * and `continue`s past it.  Without servicing here a pending async IRQ
                 * is starved for the ENTIRE single-step run (the jit single-steps
                 * straight to the next software vector while the silicon interleaves
                 * the IRQ — the V86 tf_pushpop markverify case: jit lands on INT3,
                 * HV on the IRQ).  Force a fresh pending re-check (jit_run_block may
                 * have consumed the dirty edge into its own latch) and FALL THROUGH
                 * to §2.8/§2.5; §2.5's eligibility gate (IF / int_shadow) and the
                 * pic ACK stay authoritative, so a not-yet-eligible or empty PIC is a
                 * harmless no-op.  The #DB block at 2195 needs tf_armed (FALSE here),
                 * so no spurious trap.  Non-TF blocks keep the fast `continue` — they
                 * already serviced their own async boundaries in the chain. */
                /* ★★깨끗한 side-exit 은 예외다.  `jit_run_block` 은 그것을
                 * 만나면 **서비스 없이** 즉시 반환한다
                 * (`if (g_jit_side_exit && done < b->ninsn) return STEP_OK;`).
                 * 그러니 위 주석의 「이미 체인 안에서 서비스했다」는 그 경우에
                 * **거짓**이고, 여기서 `continue` 하면 §2.5(배달하는 자리)를 건너뛴다.
                 * side-exit 은 「지금 이 경계에서 봐 달라」는 요청이므로 —
                 * IN/OUT 의 장치 IRQ 든, 그림자 뒤의 예약이든 — 떨어뜨려서
                 * 아래 경계 작업을 태운다.
                 * ★실측: 이것 없이는 그림자 창이 0x1342 에서 제대로 열려도 배달이
                 *   다음 블록(3 명령 뒤)으로 밀렸다 (`tcpuirq` cli_hold). */
                if (!(g_jit.cpu.rflags & RFLAGS_TF) && !g_jit_side_exit) continue;
                irq_armed = TRUE;
                /* fall through to the per-instruction boundary work below */
            }
            /* sr == STEP_FALLBACK (mem / coverage bail): RIP sits on that instruction,
             * any committed prefix already added to n.  Route to the shared freeze
             * handler below — in BOTH production and markverify (the block leg never
             * runs under meas).  No JIT fallback: a JIT miss is a coverage gap
             * to surface, not to mask by stepping it in an JIT (which would
             * validate jit, not the JIT).  ★HLT 는 더는 여기 안 온다 (③) — 겹이
             * 기다리고 rip 을 값으로 낸다 (`jit_helper_hlt`). */
            sr_set = TRUE;
        }
        if (!sr_set) {
            /* Single-step regime — STI/MOV-SS shadow or TF — needs the EXACT
             * per-instruction boundary (a multi-insn block would run past it and
             * mis-decide the IRQ / #DB landing).  In production try the JIT as a cap=1
             * single-step: on commit (sdone>0, STEP_OK) the shared §2.8 bottom-of-loop
             * below expires the shadow and delivers a pending IRQ / TF #DB at this exact
             * boundary; jit_step_one surfaces g_last_mnemonic under TF so the #DB
             * insn_vectored gate (INT/INT3/INTO suppress the trap) is correct.  A JIT
             * miss returns STEP_FALLBACK → the VM handler below.  Outside
             * production — and for the non-single-step path when JIT is off or under the
             * oracle modes — the JIT is the executor (its exact reference). */
            UINT32 sdone = 0;
            if (g_jit_on && (g_jit.cpu.int_shadow || tf_armed)) {
                sr = jit_step_one(v, &g_jit.cpu, tf_armed, &sdone);
                if (sdone) { sr = STEP_OK; }
            } else
            {
                /* The JIT execution path is retired; the JIT is the sole
                 * software executor.  This arm is reached only in the degenerate
                 * g_jit_on==FALSE case (the JIT block cache failed to allocate) — hand
                 * the guest to the VM rather than freezing on the uncovered instruction. */
                g_exit_reason = JIT_EXIT_FALLBACK;
                break;
            }
        }
        if (sr != STEP_OK) {
            /* Instruction-shape disambiguation (same mnemonic, different sub-case):
             * far/near, operand width, operand-0 kind, and the raw opcode bytes
             * (re-fetched — RIP is unchanged at a fallback).  Lets a "jmp" gap be
             * read as e.g. far ptr16:16 32-bit vs near-indirect mem. */
            UINT8 gb[15]; fetch15(v, &g_jit.cpu, gb);
            static const char *const lopk[7] =
                { "none","reg","imm","mem","raw","farptr","creg" };
            const char *k0 = (g_last_op0_kind < 7) ? lopk[g_last_op0_kind] : "?";
            if (!g_sustained) {
                /* Per-fallback log: one-shot diagnosis. */
                serial_printf("[jit] fell back @ CS:RIP %x:%x mnemonic=%d "
                              "far=%d opw=%d op0=%a op=%02x %02x %02x -> VM\n",
                              (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip,
                              (UINT64)g_last_mnemonic, (UINT64)g_last_branch_far,
                              (UINT64)g_last_opw, k0,
                              (UINT64)gb[0], (UINT64)gb[1], (UINT64)gb[2]);
            } else if (g_gap_log) {
                /* Sustained: log EVERY fallback (§5).  A fallback in interpret
                 * mode is a coverage gap to fill, not normal operation — the
                 * goal is a fallback-free run.  Per-occurrence so the most
                 * frequent gap dominates the log (= implement-priority order),
                 * and quiet output is the signal that the hot path is clean.
                 * `sort -u` the host.log to recover the distinct gap set.  This
                 * is the gap-finder driving coverage — high dev value, kept on
                 * by default.  The serial cost (per fallback) dwarfs everything
                 * else, so a fair PERF measurement must first toggle it off
                 * (chk-cmd jit-gaplog off); the log is a guarded dev tool,
                 * NOT removed. */
                UINT8  dmode = vm_seg_is_32bit(g_jit.cpu.seg[VM_SEG_CS]) ? 1u : 0u;
                idec_t gd; UINT16 gmn = 0;
                if (jit_decode(gb, dmode, &gd)) gmn = gd.mnemonic;
                UINT16 gcs = g_jit.cpu.seg[VM_SEG_CS].selector;
                UINT64 sig = (UINT64)gb[0] | ((UINT64)gb[1] << 8) | ((UINT64)gb[2] << 16)
                           | ((UINT64)gcs << 24) | (((UINT64)g_jit.cpu.rip & 0xFFFFFFu) << 40);
                if (sig == g_gap_sig) {
                    g_gap_dup++;                 /* same op@CS:IP — suppress the storm */
                    g_x87_ptr_why = X87WHY_NONE; /* §x87-ptr-why — 안 찍은 이유도 «소비» 한다 */
                } else {
                    if (g_gap_dup)
                        serial_printf("[jit-gap]   ... x%d more (same op@CS:IP)\n", (UINT64)g_gap_dup);
                    g_gap_dup = 0; g_gap_sig = sig;
                    serial_printf("[jit-gap] %a mode=%a cpl=%d op=%02x %02x %02x @ %x:%x [gcount=%d]\n",
                                  ZydisMnemonicGetString((ZydisMnemonic)gmn), cpu_mode_name(&g_jit.cpu),
                                  (UINT64)g_jit.cpu.cpl,
                                  (UINT64)gb[0], (UINT64)gb[1], (UINT64)gb[2],
                                  (UINT64)gcs, g_jit.cpu.rip, (UINT64)jit_gcount());
                    /* INT-family gap: name WHICH jit_deliver_intr_pm branch bailed
                     * (the reason global is fresh — ih_int_vec calls it immediately
                     * before returning STEP_FALLBACK). */
                    if (g_jit.cpu.rflags & RFLAGS_VM)
                        serial_printf("[jit-gap]   v86 deliver bail: %a  cr4=%x rflags=%x sr=%d\n", (UINT64)(UINTN)g_v86_fail_why,
                                      (UINT64)(UINT32)g_jit.cpu.cr4, (UINT64)(UINT32)g_jit.cpu.rflags, (UINT64)sr);
                    if (gmn == ZYDIS_MNEMONIC_INT || gmn == ZYDIS_MNEMONIC_INT3
                     || gmn == ZYDIS_MNEMONIC_INTO) {
                        int r = g_intr_pm_reason;
                        serial_printf("[jit-gap]   intr_pm bail: %a (%d)\n",
                                      g_ipmf_name[(r >= 0 && r <= IPMF_STACK_PAGED) ? r : 0],
                                      (UINT64)r);
                    }
                    /* far-CALL gap: name which ih_callf / callf_via_gate branch
                     * bailed + the target selector & descriptor type (the far-CALL
                     * twin of the intr_pm bail line above). */
                    /* x87 env-op 갭(FNSAVE/FRSTOR/FNSTENV/FLDENV): 이 명령이 무엇을
                     * 쓰는지는 fpu_area 이미지와 CR0.{EM,TS} 가 정한다.  실패/정상
                     * 로그가 이 갭까지 완전히 같으므로(실측) 갈림을 보려면 여기에
                     * 값이 필요하다. */
                    if (gmn == ZYDIS_MNEMONIC_FNSAVE  || gmn == ZYDIS_MNEMONIC_FRSTOR
                     || gmn == ZYDIS_MNEMONIC_FNSTENV || gmn == ZYDIS_MNEMONIC_FLDENV) {
                        const UINT8 *fx = v->ops->fpu_area ? v->ops->fpu_area(v) : 0;
                        serial_printf("[jit-gap]   x87env: cr0=%x cr4=%x cw=%x sw=%x "
                                      "tw=%x esi=%x edi=%x\n",
                                      (UINT64)g_jit.cpu.cr0, (UINT64)g_jit.cpu.cr4,
                                      fx ? (UINT64)(fx[0] | ((UINT32)fx[1] << 8)) : 0xFFFF,
                                      fx ? (UINT64)(fx[2] | ((UINT32)fx[3] << 8)) : 0xFFFF,
                                      fx ? (UINT64)fx[4] : 0xFF,
                                      (UINT64)(g_jit.cpu.gpr[6] & 0xFFFFFFFFu),
                                      (UINT64)(g_jit.cpu.gpr[7] & 0xFFFFFFFFu));
                    }
                    /* ★★§x87-ptr-why — x87 mem-form 갭: 「호스트 주소를 왜 못 줬나」.
                     * 이 갭들은 저장 하나당 한 줄이라 링(128KB)을 몇 초에 감는다 —
                     * 그래서 원인을 «앞줄» 이 아니라 **이 줄**이 든다.  겹이 바일
                     * 직전에 적고 여기서 읽고 비운다 (`fpu.c` §x87-ptr-why).
                     * ★`w=1` 이면 저장 전용 갈래(store-native-off·codeline)다 —
                     *   「fst/fstp 만 갭이 난다」의 답이 바로 그 자리다. */
                    if (mn_is_x87(gmn) && g_x87_ptr_why) {
                        /* ★`lin` 은 게스트가 쓰려던 자리(세그먼트 베이스+EA)이고, `gpa` 는
                         * **판정이 실제로 본 값**이다 (페이징·A20 에서 갈린다).  번역 전에
                         * 끊긴 갈래엔 gpa 가 없으므로 `-` 로 말한다 — 0 으로 뭉개지 않는다. */
                        if (g_x87_ptr_why_gpa_ok)
                            serial_printf("[jit-gap]   x87ptr: %a (%d) w=%d lin=%x gpa=%x\n",
                                          g_x87_why_name[g_x87_ptr_why], (UINT64)g_x87_ptr_why,
                                          (UINT64)g_x87_ptr_why_w, (UINT64)g_x87_ptr_why_lin,
                                          (UINT64)g_x87_ptr_why_gpa);
                        else
                            serial_printf("[jit-gap]   x87ptr: %a (%d) w=%d lin=%x gpa=-\n",
                                          g_x87_why_name[g_x87_ptr_why], (UINT64)g_x87_ptr_why,
                                          (UINT64)g_x87_ptr_why_w, (UINT64)g_x87_ptr_why_lin);
                        g_x87_ptr_why = X87WHY_NONE;
                    }
                    if (gmn == ZYDIS_MNEMONIC_CALL && gd.branch_far) {
                        extern int g_callf_reason; extern UINT16 g_callf_newcs;
                        extern UINT8 g_callf_gtype; extern const char *const g_callf_name[];
                        int cr = g_callf_reason;
                        serial_printf("[jit-gap]   callf bail: %a (%d) newcs=%x gtype=%x\n",
                                      g_callf_name[(cr >= 0 && cr <= 19) ? cr : 0], (UINT64)cr,
                                      (UINT64)g_callf_newcs, (UINT64)g_callf_gtype);
                    }
                }
                (void)k0;
            }
            /* JIT miss.  In the ORACLE (test mode / markverify) this is a coverage gap
             * to FILL within the JIT's jit-equivalent scope, so FREEZE on it (RIP
             * unchanged) — surfacing exactly the gaps the old JIT used to mask,
             * one at a time.  In PRODUCTION it is a genuinely-uncovered op (RDTSC, FXSAVE,
             * privileged …) that the old JIT ALSO delegated to the VM — the JIT
             * target is "cover what jit covered", NOT all of Zydis — so hand it to the
             * VM, exactly as before.  ([jit-gap] above already named it.) */
            if (g_test_mode || jit_in_markverify()) {
                if (g_gap_skip) {
                    /* gap-skip: advance RIP past the uncovered instruction (Zydis gives
                     * its length from the already-fetched bytes) and continue, WITHOUT
                     * executing it — the form's result diverges → a genuine FAIL, not a
                     * false-pass.  Undecodable (shouldn't happen; the JIT decoded it to
                     * classify the miss) → fall through to FREEZE, the only safe option. */
                    ZydisDecodedInstruction zi_; ZydisDecodedOperand zo_[ZYDIS_MAX_OPERAND_COUNT];
                    BOOLEAN is32_ = vm_seg_is_32bit(g_jit.cpu.seg[VM_SEG_CS]);
                    if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(is32_ ? &g_dec32 : &g_dec16,
                                                            gb, 15, &zi_, zo_))) {
                        serial_printf("[jit-gap] SKIP uncovered op @ %x:%x len=%d (gap-skip; "
                                      "form fails)\n",
                                      (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip, (UINT64)zi_.length);
                        g_jit.cpu.rip += zi_.length;
                        continue;
                    }
                }
                serial_printf("[jit-gap] FREEZE on uncovered op @ %x:%x (oracle gap) — "
                              "target it, rebuild, rerun\n",
                              (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip);
                for (;;) checkpoint_break();
            }
            /* §leaf-bp — 이 갭을 «그 한 명령» 으로 묶을 수 있는지 **지금** 판정한다.
             *
             * 리프(VM 왕복)는 다음 VMEXIT 까지 도는데, 그 안에 INVLPG·동값 MOV CR3 가
             * 숨으면 소프트 TLB 가 낡은 변환을 계속 내준다(kvm.c §leaf-bound).  그래서
             * «다음 명령 주소» 에 DR 실행 BP 를 걸어 그 한 명령만 돌게 한다.  주소를
             * 미리 알아야 하므로 **흘러내리는 명령만** 묶을 수 있고, 그 판정에 필요한
             * 디코드는 여기서 공짜다 — 이미 «JIT 이 못 한다» 를 판정한 그 명령이다.
             * 못 묶으면 lin=0 을 주고, 그때는 왕복 뒤 소프트 TLB 를 보수적으로 비운다.
             * (갭은 실사용에서 회차당 20여 번뿐이라 이 디코드 비용은 무시할 수 있다.) */
            {
                void kvm_leaf_bound_at(UINT64, UINT64);
                ZydisDecodedInstruction zg; ZydisDecodedOperand zog[ZYDIS_MAX_OPERAND_COUNT];
                BOOLEAN is32g = vm_seg_is_32bit(g_jit.cpu.seg[VM_SEG_CS]);
                UINT64 blin = 0, brip = 0;
                if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(is32g ? &g_dec32 : &g_dec16,
                                                        gb, 15, &zg, zog))
                    && zg.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE
                    && zg.mnemonic != ZYDIS_MNEMONIC_INT  && zg.mnemonic != ZYDIS_MNEMONIC_INT3
                    && zg.mnemonic != ZYDIS_MNEMONIC_INTO && zg.mnemonic != ZYDIS_MNEMONIC_IRET
                    && zg.mnemonic != ZYDIS_MNEMONIC_IRETD && zg.mnemonic != ZYDIS_MNEMONIC_HLT
                    && zg.mnemonic != ZYDIS_MNEMONIC_SYSENTER && zg.mnemonic != ZYDIS_MNEMONIC_SYSEXIT
                    && zg.mnemonic != ZYDIS_MNEMONIC_UD2) {
                    brip = is32g ? (g_jit.cpu.rip + zg.length)
                                 : ((g_jit.cpu.rip & ~0xFFFFull) | ((g_jit.cpu.rip + zg.length) & 0xFFFFu));
                    blin = (UINT64)g_jit.cpu.seg[VM_SEG_CS].base + brip;
                }
                kvm_leaf_bound_at(blin, brip);
            }
            g_exit_reason = JIT_EXIT_FALLBACK;   /* production: → VM (kept fallback) */
            break;
        }
        /* Marker-bounded verify: the step just executed may have been a VERIFY OUT.  No-op unless g_markverify is on. */
        if (g_markverify && g_verify_marker)
            g_exit_reason = JIT_EXIT_MARKER;           /* 창을 끝내 vcpu 의 markverify 에 알린다 */

        /* (pivot: host USB/input is drained by the host event poll set, not a
         * self-xHCI event-ring poll; the bare-metal periodic drain is gone.)
         * [jit-speed] is sampled at the loop top (JIT-aware) — see there. */

        /* Bisection cap: stop this burst right AT the budget so the boundary lands
         * on a precise jit-instruction count.
         *
         * ★Needed by BOTH bisections, and this is the site that makes the count
         * exact: the two caps in jit.c only bound a JIT *block*, so instructions the
         * JIT steps here would still run past N without this.  Leaving it
         *
         * The `executed < budget` term keeps it a ONE-TIME boundary: without it the
         * condition stays true forever after N and would chop every later burst —
         * harmless for the HV bisection (it stops interpreting at the handoff) but
         * ruinous for the chaining one, which keeps running. */
        if (jit_budget_hit(&g_jit.cpu)) break;   /* §trap-gcount / §budget-bridge — 단일 스텝 블록 */

        /* Expire the STI / MOV-SS interrupt shadow one instruction at a time.
         * STI/MOV-SS set it to 2, so it blocks delivery on their own iteration
         * (decrement to 1) and the next instruction (decrement to 0), matching
         * the architectural one-instruction window.
         * ★§shadow-once — only for the single-step leg.  A block leg that falls
         * through here (clean side-exit, TF) already expired its terminator's
         * shadow above (or retired nothing, jn == 0, and must not expire it):
         * decrementing again opened the window one instruction early — an IRQ
         * landed between `mov ss,dx` and `mov sp,si` in the Win98 KERNEL32 16-bit
         * thunks (SS:old-SP frame), seen as a JIT_REPLAY desync (§rr-shadow). */
        if (!blk_ran && g_jit.cpu.int_shadow) g_jit.cpu.int_shadow--;

        /* Single-step debug trap (#DB, vector 1).  Real HW: if EFLAGS.TF was set
         * when an instruction began, a debug exception is delivered AS A TRAP
         * after it retires — the pushed return CS:EIP is the NEXT instruction
         * (g_jit.cpu.rip has already advanced).  The deliverers push the pre-trap FLAGS
         * (TF still set, so IRET resumes single-stepping) and clear TF on handler
         * entry — exactly real_mode_int / the V86 INT-from-8086 path (Bochs
         * cpu/exception.cc).  Priority above a maskable IRQ and NOT IF-gated; the
         * only inhibitor is the MOV SS/POP SS shadow.  We gate on int_shadow,
         * which (post-decrement) blocks the one boundary after a MOV-SS exactly;
         * it also blocks one boundary after STI — an accepted over-approximation
         * (SDM/Bochs arm the debug-inhibit on MOV/POP-SS only, but STI+TF is
         * vanishingly rare).  Self-decrypting / anti-debug code drives control
         * flow from this handler (Second Reality), so omitting it diverges the
         * guest.  Delivered only after a fully-retired insn (STEP_OK); a coverage
         * gap (fallback/HALT) yields to the VM, which delivers TF correctly. */
        /* INT n / INT3 / INTO vector through a gate and CLEAR TF as part of the
         * delivery, so they do NOT leave a pending single-step trap — the silicon
         * (HV) generates no #DB after them, and the handler runs with TF=0.  The
         * "trap uses the TF at instruction START" rule (tf_armed) is right for a
         * POPF/IRET that loads TF, but wrong for these: they ENTERED with TF=1 yet
         * must not self-step.  (Verified on the SR V86 div-anchor: jit was pushing
         * a spurious 3-dword #DB frame ON TOP of the correct 9-dword V86 INT frame —
         * RSP 12 B off — which corrupted the JemmEx monitor stack ~155 iters later.) */
        BOOLEAN insn_vectored = (g_last_mnemonic == ZYDIS_MNEMONIC_INT
                              || g_last_mnemonic == ZYDIS_MNEMONIC_INT3
                              || g_last_mnemonic == ZYDIS_MNEMONIC_INTO);
        if (tf_armed && sr == STEP_OK && !g_jit.cpu.int_shadow && !insn_vectored) {
            BOOLEAN dbg_ok = TRUE;
            /* ★DR6.BS — 단일 스텝 트랩은 실리콘이 DR6 의 BS(비트 14)를 «세운다» (소프트웨어가
             *   지운다).  KVM 백엔드가 DR6 를 실제로 나르게 된 2026-09-12 에 드러났다
             *   (tcpuv86 tf_pushpop 스윕: HV 0x4f vs 우리 0x0f).  다른 비트(B0-3·BD·BT)는
             *   그 원인이 우리에게 없으니 안 건드린다 — 예약 비트는 dr_write 의 마스크가 세운다. */
            vcpu_set_dr6(v, vcpu_dr6(v) | 0x4000ull);
            if (!(g_jit.cpu.cr0 & 0x1u))           jit_deliver_irq(&g_jit.cpu, 1);          /* real mode: never fails */
            else if (g_jit.cpu.rflags & RFLAGS_VM) dbg_ok = jit_deliver_intr_v86(v, &g_jit.cpu, 1, FALSE, -1);
            else                           dbg_ok = jit_deliver_intr_pm (v, &g_jit.cpu, 1, FALSE, -1);
            if (!dbg_ok) { g_exit_reason = JIT_EXIT_DB_DELIVERFAIL; break; }   /* unmodelable gate → VM delivers */
            continue;   /* run the #DB handler next; a pending IRQ waits for its own boundary */
        }

        /* Pivot host-event drain.  The preempt signal (timer deadline / bsp_kick)
         * sets g_jit_exit while this window runs; on the next boundary we
         * drain the host event set: the timerfd wheel fills the PIC IRR (PIT/
         * RTC tick), evdev/SDL raise input IRQs.  The §2.5 delivery below then
         * vectors any pending guest IRQ.  Per-step cost is one relaxed flag
         * load; the poll() syscall runs only when a deadline actually elapsed
         * (~once per wheel period), never per instruction. */
        if (g_jit_exit)              /* universal doorbell: preempt drain + honor an */
            jit_service_exit_request(v, &g_jit.cpu, &irq_armed, intr_win, FALSE);
            /* (FALSE: the §2.5 block below delivers IRQs for the per-instruction path;
             *  a termination request lands in g_exit_reason, caught at the loop foot.) */

        /* (지연 스파크(포트 0x8A03)는 휠의 엣지가 익힌다 — 매 명령 폴링은 없다; 세워진 선은
         *  아래 더티 플래그 + 적격 배달로 흐른다 — 착지점은 «임의의 경계» 그대로다.) */

        /* §2.5 boundary IRQ delivery.  CHEAP per-instruction path: a relaxed
         * load of the lock-free dirty flag (no PIC lock); only fold the edge
         * into irq_armed when actually set.  The locked PIC access
         * (pic_get_pending_vector ACKs IRR->ISR) happens ONLY when armed AND
         * eligible — a clean hot loop (no raise/EOI/unmask, or IF=0) never
         * touches the lock.  PM gate unmodelable → restore the ACK and break so
         * the VM step delivers promptly. */
        irq_doorbell_fold(&g_jit.cpu, &irq_armed);

        if (jit_live_irq() && irq_armed && jit_irq_eligible(&g_jit.cpu)) {
            /* Guest just became interruptible (IF=1, no shadow) — the exact
             * condition that, on a VM-native run, takes the IRQ_WINDOW VMEXIT.
             * Mirror that handler (vcpu.c VM_EXIT_IRQ_WINDOW): clear any pending
             * window request (V_IRQ) so a staged virtual interrupt doesn't survive
             * the JIT window.  request_irq_window() set it while IF was 0
             * (PIC IRR left intact); with IF=1 the window is no longer needed —
             * we deliver the pending PIC IRQ directly below.  Without this the
             * stale V_IRQ reads back as a phantom pending_vintr (diverging from the
             * VM leg, which consumes it on VMRUN — e.g. the v86 STI@IOPL3 markverify
             * case) and forces a spurious IRQ_WINDOW exit on the next VM step.
             * Cleared through the HW backend: the VMCB owns VINTR, but v->ops is the
             * JIT shim here, so its setter wouldn't reach the real control area. */
            if (g_hw_ops) g_hw_ops->clear_irq_window(v);
            int vec = intc_get_pending_vector();
            if (vec < 0) {
                irq_armed = FALSE;                                /* nothing pending → disarm */
            } else if (!jit_deliver_extint(v, &g_jit.cpu, (UINT8)vec)) {
                g_exit_reason = JIT_EXIT_IRQ_DELIVERFAIL; intc_unget_vector(vec); break;  /* unmodelable gate → VM */
            }
        }

        /* The only exit without its own mid-body break: the one-shot window cap
         * (old for-condition).  Fold it into g_exit_reason, then the single check. */
        if (!vcpu_perm_hv() && !g_sustained && !g_test_mode && ++steps >= JIT_MAX_STEP)
            g_exit_reason = JIT_EXIT_WINDOW_CAP;
        if (g_exit_reason) break;
    }
    /* Per-reason yield log, decided from g_exit_reason after the loop (NONE /
     * FALLBACK / WINDOW_CAP produce no log). */
    {
        const char *yr;
        switch (g_exit_reason) {
        case JIT_EXIT_FETCH_PF_DELIVERFAIL: yr = "fetch-pf-deliverfail"; break;
        case JIT_EXIT_FETCH_CS_LIMIT:       yr = "fetch-cs-limit"; break;
        case JIT_EXIT_HLT_IF0:              yr = "hlt-IF0-or-deliveryoff"; break;
        case JIT_EXIT_HLT_UI_PAUSE:         yr = "hlt-ui-pause"; break;
        case JIT_EXIT_HLT_RESET:            yr = "hlt-reset"; break;
        case JIT_EXIT_HLT_SPINCAP:          yr = "hlt-spincap"; break;
        case JIT_EXIT_TRAP:                 yr = "trap"; break;
        case JIT_EXIT_DB_DELIVERFAIL:       yr = "db-deliverfail"; break;
        case JIT_EXIT_UI_PAUSE:             yr = "ui-pause"; break;
        case JIT_EXIT_IRQ_DELIVERFAIL:      yr = "irq-deliverfail"; break;
        default:                               yr = (const char *)0; break;
        }
        if (yr) jit_yield_log(&g_jit.cpu, yr);
    }
    /* Uninstall the JIT backend before the migration store_cpu below
     * (which must write through the HW ops) — all loop exits are `break`, so
     * this single point covers them.  The EVENTINJ-yield early return above is
     * before the install, so it needs no uninstall. */
    if (backend_swapped) { v->ops = g_hw_ops; g_jit_active_c = (jit_cpu_t *)0; }

    jit_store_cpu(v, &g_jit.cpu);
    g_mode = VM_EXEC_NATIVE;

    /* §deferred-snap (tools/snapshot.h) — a device event asked for a snapshot from
     * inside an MMIO/PCI write, where CPU state was still in `c`.  HERE it is in
     * the VMCB, which is the same consistency the deferred snapshot below
     * rely on, so this is the boundary the save belongs on.  No-op (one predicted
     * branch) when nothing requested. */
    snapshot_take_pending();

    /* TEST mode: a loop exit means jit could not continue (coverage gap, halt-
     * yield, or an undeliverable event) — there is NO VM step.  Report exactly
     * what is missing; the HALT for the tester is vcpu_run's (it stops on any return in test mode).
     * State is already stored above, so qctl gregs/gmem see the gap.  On resume
     * the same gap recurs (still unimplemented) — implement it and re-run.  The
     * goal is a gap-free run, at which point jit_run never exits early (the COM
     * returns to DOS) and the cksums verify correctness. */
    if (g_test_mode && g_exit_reason != JIT_EXIT_MARKER) {   /* 마커는 틈이 아니다 */
        UINT8 gb[15]; fetch15(v, &g_jit.cpu, gb);
        serial_printf("[test-gap] %a @ %x:%x mn=%d far=%d opw=%d op=%02x %02x %02x — "
                      "jit gap; halting for tester\n",
                      ZydisMnemonicGetString((ZydisMnemonic)g_last_mnemonic),
                      (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, g_jit.cpu.rip,
                      (UINT64)g_last_mnemonic, (UINT64)g_last_branch_far, (UINT64)g_last_opw,
                      (UINT64)gb[0], (UINT64)gb[1], (UINT64)gb[2]);
        return (jit_exit_t)g_exit_reason;
    }

    /* Bisection: once the JIT has run g_bisect_budget instructions, report JIT_EXIT_BUDGET — vcpu_run drops the
     * CPU model to HV_ONLY for the remainder of the run. */
    if (g_bisect_budget) {
        /* ★Advance for BOTH modes.  This used to be guarded by the HV-mode budget
         * alone, so the chaining bisection borrowed a counter that never moved and
         * its boundary was measured per-BURST instead of cumulatively. */
        /* ★§budget-replay (12-18) — budget 0 is also a REPLAY event's boundary (jit_budget_hit leaves it 0 for the loop head to
         *   deliver): without the gcount check a JIT_REPLAY + JIT_BUDGET run handed off there (XP: N=7.7 G → at 123 M). */
        if (!g_bisect_done && g_jit.cpu.budget_left == 0 && g_sustained && xcount_exact(0) >= g_bisect_budget) {
            g_exit_reason = JIT_EXIT_BUDGET;   /* 루프는 TRAP 으로 끊었다 — 사유를 «예산 도달» 로 (모델 전환은 vcpu) */
            UINT64 xn = xcount_exact(g_jit.cpu.budget_left);   /* = 정확히 N */
            xcount_refill(&g_jit.cpu.budget_left);             /* §xcount — 폴백 창의 브릿지는 세기만 한다 */
            /* determinism harness: hand real hardware IRQ + guest time back to HV.
             * tsc_pause_end() balances the tsc_pause_begin() taken when PIC_FREEZE
             * armed — releasing it HERE (not earlier) means the whole frozen JIT
             * region ran on frozen guest time, so no backlog of missed timer ticks
             * dumps into the HV phase at handoff. */
            serial_printf("[jit-budget] %d guest insns reached — switching to hypervisor\n", xn);
            jrr_end_replay("JIT_BUDGET 핸드오프");   /* HV 축엔 정확 계수가 없다 — 여기부터 라이브 */
            {   /* the FIRST hypervisor instruction = the corruptor at the success-boundary
                 * budget (runs on HV at N=P, on the JIT at N=P+1) — decode it. */
                UINT8 ib[15]; fetch15(v, &g_jit.cpu, ib);
                UINT64 b0 = 0; for (int i = 0; i < 8; i++) b0 |= ((UINT64)ib[i]) << (i * 8);
                serial_printf("[jit-budget]   first-HV CS:IP=%x:%x lin=%x code=%lx\n",
                              (UINT64)g_jit.cpu.seg[VM_SEG_CS].selector, (UINT64)(g_jit.cpu.rip & 0xFFFFu),
                              (UINT64)(UINT32)(g_jit.cpu.seg[VM_SEG_CS].base + (g_jit.cpu.rip & 0xFFFFu)), b0);
            }
            /* The bisection has LANDED.  "Switch permanently to the hypervisor"
             * names the execution MODE the rest of the run uses, and that mode is
             * DEBUG_EXEC_HYPERVISOR: the VM is the default engine, but a fallback
             * to another engine for CORRECTNESS is still allowed (today the A20
             * pin — the gate's masking exists only in JIT address
             * translation and KVM has no equivalent).  Without this flag a spent
             * budget makes jit_translate refuse (return NULL), so every pinned
             * window ran nothing and A20 went unenforced.
             *
             * ★Flag, NOT `g_bisect_budget = 0`.  The budget arms TWO things: the
             * spent-budget refusal above, and — jit.c's chain loop — "one block
             * per burst, service between blocks", which is the verified shape of
             * this tool.  Zeroing it turned the second one off as well, so a
             * post-handoff JIT window chained without bound and never
             * reached the host-event drain: a total VMM freeze (host hotkeys dead,
             * 100% CPU, serial silent) at a location that moved run to run.  Which
             * is precisely what the note at jit.c's chain break already warned
             * about, reached by a different route. */
            g_bisect_done = TRUE;
        }
    }
    return (jit_exit_t)g_exit_reason;
}


