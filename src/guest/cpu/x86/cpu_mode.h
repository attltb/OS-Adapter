#ifndef GUEST_CPU_X86_CPU_MODE_H
#define GUEST_CPU_X86_CPU_MODE_H

/* CPU execution mode — the backend-neutral selector for HOW the guest runs
 * (DESIGN-CPU-BACKEND.md).  A mode names a {primary, backup} engine binding; the
 * run driver instantiates it.  This header is the single source of truth for the
 * mode set so the scattered mode flags (jit_in_sustained / perm-HV / budget)
 * resolve to ONE named value instead of being re-derived ad hoc per call site.
 *
 * Step 1 of the unification ("name the modes", the mode-side twin of d7deeaf's
 * "name the seam"): the descriptor + resolver land first; the backend roster
 * (enter/step/leave) and the agnostic driver that reads mode.binding follow.
 *
 * NOTE: the pure-JIT verification TOOLS (test-mode / markverify, the
 * differential sweep oracle) are NOT modes — they are an engine-coupled tool
 * gated AHEAD of the mode in vcpu_run.  cpu_mode_current() is only meaningful
 * when no such tool is armed.
 *
 * WHAT A MODE IS NOT: a mode turns PERFORMANCE-driven engine switching off; it
 * does not forbid the other engine.  "VM_ONLY" means "do not leave the VM to go
 * faster", not "the JIT must never run", so a CORRECTNESS fallback is
 * legitimate in any mode (the open case: A20, whose masking exists only in the
 * JIT's address translation and has no KVM equivalent — DESIGN-A20.md).
 * The JIT-primary modes carry one extra meaning the VM-primary one does not:
 * whether the build still runs where no hardware virtualization exists.  That is
 * about the VM being ABSENT, and is likewise not a prohibition.
 *
 * Nor does the current default name a product decision.  DEBUG_EXEC_MODE lives in
 * tools/debug/config.h and selects how THIS BUILD runs; the plan (DESIGN-JIT.md
 * §1) is the hybrid as the mainline with the execution mode exposed to the user
 * later (Setup), and it explicitly rejects reading either engine as "just the
 * fallback for the other". */
typedef enum {
    CPU_MODE_VM_ONLY,          /* primary=VM, no backup: native VM every iter (DEBUG_EXEC_HYPERVISOR) */
    CPU_MODE_JIT_COVERAGE,     /* primary=JIT, backup=VM coverage-leaf: sustained JIT           */
    CPU_MODE_JIT_THEN_PERMHV,  /* primary=JIT until a fallback/budget cap, then permanent VM (debug)  */
} cpu_mode_t;

/* ★vcpu 의 CPU 모델 — 가상 CPU 가 주인이고 JIT·HV 는 실행을 위임받는 «엔진» 이다.  CPU 모델은 «어느 엔진에 어떻게
 * 맡기나» 의 정책이다: HV_ONLY = 전부 HV 엔진(KVM) · JIT_ONLY = JIT 엔진 (못 덮는 명령은 오늘 1 명령 VM 스텝).
 * HYBRID 는 이 둘 위의 층이다 — hyb_meter.c 가 판정대로 HV_ONLY ↔ JIT_ONLY 를 바꾼다 (DESIGN-HYBRID).  상태는 vcpu.c 가 소유한다 (`vcpu_cpu_select` 가 부팅에 정하고,
 * 모델을 바꾸는 사건 — JIT_BUDGET 도달·perm-HV — 은 JIT 창의 종료 사유를 보고 vcpu_run 이 `vcpu_cpu_set` 한다).
 *   기본값 = config.h `DEBUG_EXEC_MODE` · 실행 노브 `CPU=HV_ONLY|JIT_ONLY|HYBRID` (재빌드 없이) · `TEST_ENGINE` 레그가 요구하면 그것. */
typedef enum { VCPU_CPU_HV_ONLY = 0, VCPU_CPU_JIT_ONLY = 1 } vcpu_cpu_t;
vcpu_cpu_t  vcpu_cpu(void);
vcpu_cpu_t  vcpu_cpu_decide(const char **src);
BOOLEAN     vcpu_hybrid_boot(void);              /* §hybrid — CPU=HYBRID 또는 Setup Engine = Hybrid (부작용 없음) */   /* 우선순위 한 벌 (부작용 없음) — 부팅 전 초기화가 모델을 미리 묻는다 */
void        vcpu_cpu_set(vcpu_cpu_t cpu);
const char *vcpu_cpu_name(vcpu_cpu_t cpu);     /* 실행 모드 이름 HV_ONLY · JIT_ONLY */
const char *vcpu_engine_name(vcpu_cpu_t cpu);  /* 엔진 이름 HV · JIT (HYBRID 안에서 오가는 것) */
const char *vcpu_mode_name(void);              /* 지금 실행 모드 — HYBRID · HV_ONLY · JIT_ONLY */
/* perm-HV (config.h `DEBUG_EXEC_JIT_PERMHV`) — JIT_ONLY 의 첫 JIT 창이 «어떤 사유로든» 돌아오면 HV_ONLY 로 (allowlist-bisect). */
BOOLEAN     vcpu_perm_hv(void);
/* §engine-live — 실행 중 모델 바꾸기 (Setup ▶ Execution Engine · 콘솔 `engine`).  요청만 하고 vCPU 가 루프 머리에서 적용한다.
 *   반환 -1 = 막힘 — 까닭은 vcpu_cpu_switch_block() (NULL 이면 바꿀 수 있다). */
int         vcpu_cpu_request(vcpu_cpu_t cpu);
const char *vcpu_cpu_switch_block(void);

/* The current execution mode — derived from the vcpu's CPU model (+ the JIT_ONLY model's debug sub-modes perm-HV /
 * budget). */
cpu_mode_t cpu_mode_current(void);

#endif /* GUEST_CPU_X86_CPU_MODE_H */
