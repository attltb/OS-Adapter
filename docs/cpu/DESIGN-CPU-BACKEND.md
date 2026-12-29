# DESIGN — CPU backend 계약 (모델 · 모드 · backend · binding)

코드: `src/guest/cpu/x86/cpu_mode.h` · `cpu_backend.h` · `vm/vcpu.c` (`vcpu_run`, `g_vm_backend`) ·
`jit/run.c` (`g_jit_backend`, `cpu_mode_binding`).  이 문서는 그 계약이 **왜 그 모양인가**를 담는다.

## 층 셋

| 층 | 무엇 | 코드 |
|---|---|---|
| **CPU 모델** | 가상 CPU 가 어느 엔진에 실행을 맡기나 — `HV_ONLY` · `JIT_ONLY` · `HYBRID` (실행 모드 — 그 안에서 엔진 HV ↔ JIT 를 판정대로 오간다 · `src/tools/hyb_meter.c` · [DESIGN-HYBRID.md](DESIGN-HYBRID.md)) | `vcpu_cpu_t` · `vcpu_cpu()` / `vcpu_cpu_set()` |
| **모드** | 모델(+ JIT_ONLY 의 디버그 하위 모드 perm-HV · budget)에서 유도된 실행 모드 | `cpu_mode_t` · `cpu_mode_current()` |
| **binding** | 모드 → `{primary, backup}` backend 쌍 | `cpu_binding_t` · `cpu_mode_binding()` |

- 모델 기본값 = `src/tools/debug/config.h` `DEBUG_EXEC_MODE`, 실행 노브 `CPU=HV_ONLY|JIT_ONLY|HYBRID`
  (또는 Setup ▶ Execution Engine), testcpu 레그는 `TEST_ENGINE`.  우선순위는 `vcpu_cpu_decide()` 한 벌.
- 모드: `CPU_MODE_VM_ONLY` (= {VM, 없음}) · `CPU_MODE_JIT_COVERAGE` · `CPU_MODE_JIT_THEN_PERMHV`
  (둘 다 = {JIT, VM}).  모델을 바꾸는 사건(JIT_BUDGET 도달 · perm-HV)은 JIT 창의 종료 사유를 보고
  `vcpu_run` 이 `vcpu_cpu_set(HV_ONLY)` 한다 — JIT 은 사유만 알린다.  `vcpu_run` 은 매 반복 binding 을
  다시 푼다(모드가 실행 중 뒤집힐 수 있다).
- **test 모드 · markverify 는 모드가 아니다** — 엔진에 묶인 검증 도구라 `vcpu_run` 에서 모드보다 앞서
  갈린다(VM 스텝 없음).

## 불변

### 원칙 0 — 엔진 통일 ≠ 모드 통일
드라이버/메커니즘은 통일하되 **CPU 모드의 다중성은 닫지 않는다.**  모드 추가 = 표의 한 줄이지
코드경로 추가가 아니어야 한다.  근거: «너무 빠른 CPU» 에서 깨지는 고전 프로그램 → 의도적
느린/정확 모드의 필요.

### 모드는 «성능 때문에 엔진을 바꾸지 않는다» 이지 금지가 아니다
`VM_ONLY` 는 «빨라지려고 VM 을 떠나지 않는다» 이지 «JIT 이 절대 안 돈다» 가 아니다 — **정확성
fallback 은 어느 모드에서도 정당하다** (예: A20 마스킹은 JIT 주소 변환에만 있다 — DESIGN-A20.md).

### backend = enter / step / leave
```c
typedef struct cpu_backend {
    const char       *name;
    vm_exit_result_t (*step )(vcpu_t *v);   /* 정확히 한 창 */
    void             (*enter)(vcpu_t *v);   /* 상태 pull + 실행환경 확립 (NULL 가능) */
    void             (*leave)(vcpu_t *v);   /* 상태 publish + 경계 의무 (NULL 가능) */
    BOOLEAN           full_coverage;        /* 모든 명령을 실행할 수 있나 — VM TRUE · JIT FALSE */
} cpu_backend_t;
```
역할 전환은 predicate 가 아니라 **상태 핸드오프 경계**라 인터페이스가 3동작이다.  `step` 은 한 창만
돌고 경계 너머 내부 루프를 돌지 않는다.
- JIT: `enter` 가 선점 신호(타이머 기한 · `bsp_kick`)를 배달 가능으로 풀어 JIT 초인종(`g_jit_exit`)을
  울리게 하고 `leave` 가 다시 막는다.  JIT 창은 반드시 `jit_window()`(vcpu.c) 를 지난다 — 맨손
  `jit_run` 은 신호가 막힌 채라 블록 안 폴링 루프가 안 깬다.  `JIT_RING0=1`(기본) 이면 `step` 이
  링 0 런타임 VM 안에서 돈다 (DESIGN-JIT-RING0.md).
- VM: `enter`/`leave` 없음 — VM 실행 중엔 VMCB 가 권위이고 반복마다의 준비(IRQ 디스패치)는
  `vcpu_run` 공용 몸통에 있다.  `step` 꼬리에서 KVM 이 확정 배달한 벡터만 PIC 에 ACK 한다.

### 권위 = baton (항상-동기 아님)
VM 상태와 JIT 작업 구조체를 **항상 동기화하지 않는다**(그게 회피 대상 비용).  활성 backend 가
진실의 소유자이고, 핸드오프 때만 넘긴다.  자연 중립형은 JIT 구조체라 VM 쪽이 마샬링 비용을
진다(비대칭).  VM 스텝 뒤에는 `jit_note_vm_step()` 으로 다음 JIT 창의 디코드 캐시를 비운다.

### IRQ·예외는 JIT 엔진의 일
JIT 이 실모드 IVT · PM/V86 게이트로 IRQ 를 직접 배달하고 게스트 예외도 엔진 안에서 처리한다.
그래서 VM backup 이 받는 건 coverage-gap(못 덮는 명령, 게이트 walk 의 미구현 경로 포함)뿐이다.
VM 이 primary(`VM_ONLY`)일 때만 `vcpu_run` 이 KVM 주입을 무장한다.

### coverage-gap = 한-스텝 leaf (역할전환 아님)
두 엔진의 실패는 상보적이다: JIT 실패 = coverage, VM 실패 = 성능.  VM 은 모든 x86 를 디코드하므로
JIT 이 못 푸는 명령을 늘 풀 수 있다.  그래서 JIT 의 gap 은 binding 의 backup(VM)으로 **정확히 한
명령** 스텝한 뒤 JIT 을 재개한다.  VM 에는 coverage 실패가 없으니 이 leaf 는 **terminal**(재귀 없음,
RIP 전진 보장).  backup 이 없는 경로(test/markverify)에선 gap = `[test-gap]` = 정지 — 의도된 오라클 신호.
하이퍼바이저가 없는 판(§soft — `src/host/vcpu_soft.c` · 윈도우 · `OSA_NO_HV=1`)도 backup 이 없다: gap = `[soft] ★★JIT 틈` = 정지.

### 가드레일
1. 드라이버에 임계값/정책 상수를 두지 않는다 — 모드 데이터로.
2. backend 는 **역할로 식별**한다(`bind.primary == &g_jit_backend` 같은 역할 판정), 엔진 정체로 분기를
   늘리지 않는다.
3. pacing 은 엔진 선택과 직교한다 — «엔진을 바꾼다» 와 «느리게 한다» 를 한 레버로 묶지 않는다
   (페이서는 DESIGN-PACER.md).

## 미구현

- 통합 종료형(`RAN/FALLBACK/HALT/POLL/RESET/FATAL`)과 binding 만 읽는 무지(agnostic) 드라이버:
  지금 `vcpu_run` 은 binding 으로 primary 를 고르지만 loop-tail(fatal/HALT park/poll/reset)은 아직
  공용 몸통에 직접 있다.
