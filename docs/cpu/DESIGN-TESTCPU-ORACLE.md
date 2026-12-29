# DESIGN — TESTCPU 명령어 정확성 오라클 (COM 기반)

JIT 의 **명령어 구현 정확성**을 VM(네이티브 VT-x/SVM = 정본)과 비교 검증하는 재사용 인프라.  회귀 넷이며,
이것을 근거로 JIT 최적화·변경을 공격적으로 한다.  모드 축(PM16/PM32/V86/경계)은 [DESIGN-TESTCPU-MODES.md](DESIGN-TESTCPU-MODES.md).
ini 는 `experiments/ini/cpu/` 아래(클래스당 1 개).  캠페인은 `tools/testcpu-pivot-campaign.sh <class>`.

## 1. 오라클 원리

- COM 은 **self-check 안 함**(우리가 아는 expected 가 틀릴 수 있음, 특히 undefined 플래그).  대신 **결정론적 출력만** 낸다.
- 오라클 = **VM-vs-JIT 비교**: 같은 진입 지점에서 HV(=골든)와 JIT 을 돌려 출력을 diff.  VM 이 네이티브 하드웨어라 expected 를
  미리 계산하지 않는다.  두 비교 모드(상보적 — 한 COM 이 런타임 선택):
  - **① 체크섬**: checksum 모드를 **TEST 모드**(순수 JIT, VM 스텝 없음)로 완주 → `[<tag>] cksum=` 를 HV 골든과 byte-identical 대조.
    넓은 입력의 계산 정확성.
  - **② sweep**: **마커-경계 차분 (markverify)** — 명령 단위 codebuf 를 마커로 감싸 케이스마다 JIT-vs-HV 전체 상태를 바이트 비교.
    명령별 전체 상태.
- 출력 = **명령당 러닝 체크섬**(출력 GPR + defined 출력 플래그 fold).  불일치 줄이 곧 틀린 명령이다.  `TESTCPU_VERBOSE` 재빌드로
  케이스별 덤프.
- **architecturally-undefined 플래그는 체크섬에서 마스킹**(명령별 `undef` 필드).  캠페인 빌드는 `JIT_NO_UNDEFINED`(§no-undef — 미정의
  비트를 보존하는 판)로 HV 와 맞춘다.

## 2. 메커니즘

- **자기-정지 진입 포인트**: COM 진입 첫 동작 `outw(0x8A00, 0x8AE0)` (`DBG_BREAK_CMD`) → `checkpoint_break()`.  COM 은 여기서
  `chk-cmd testcpu-cfg <checksum|sweep> [count]` 가 iodebug 포트(0x8A00 read)에 세팅한 모드+카운트를 읽어 분기.  부팅은 HV 로
  빠르게, 진입 break 에서: checksum → `jit-testmode on`, sweep → `jit-markverify on` 후 resume.
- **출력 채널**: `outb(0xE9, c)` (`DBG_E9`) → host.log.
- **SMC 엔진**: `g_codebuf = [prologue | TEMPLATE | epilogue]`.  prologue 가 `g_in` 을 7 개 GPR(AX BX CX DX SI DI BP — SP 는 라이브
  스택이라 제외)+FLAGS 에 적재, TEMPLATE 이 대상 명령, epilogue 가 post-state 를 `g_out` 에 캡처.  명령마다 TEMPLATE 바이트만 교체.
- **케이스**: 명령당 경계값 라운드(0/1/-1/0x7FFF/0x8000/0xFFFF/… — 전 GPR=동일 엣지) + **PRNG 스윕(xorshift32, 고정 시드)**.  PRNG 는
  ~1/4 확률로 경계값 주입.  고정 시드라 HV·JIT 이 같은 수열.

## 3. 커버리지 두 축

### 축 A — operand/address 크기 (16/32): 명령어별, 모드 무관
CS.D 비트는 디폴트만 정하고 `0x66`/`0x67` 프리픽스로 명령마다 뒤집는다 → **real-mode COM 하나에서 16-bit 와 66-프리픽스 32-bit
변종을 둘 다 테스트**한다.

### 축 B — CPU 모드 (real/PM/V86): 일부 명령만 영향
- 레지스터 순수 연산은 모드 무관 — 한 COM 으로 충분.
- 모드가 영향 주는 명령: ① 메모리 operand 주소 계산, ② 세그먼트 로드/far 전송, ③ 특권 검사 → **이 부류만 모드별 COM**
  (DESIGN-TESTCPU-MODES.md).

## 4. 명령 CLASS 별 커버리지 전략

1. **레지스터-compute** (`testcpu` — int): 16-bit + `66`-32-bit 변종.  시프트/회전은 count=1 (D1) · CL (D3) · imm8 (C1) 폼마다 OF 정의가
   달라 전부.  입력 플래그도 스윕(ADC/RCR 류).
2. **메모리-operand** (`tcpumem` — mem): 스크래치 메모리 영역 + 전 addressing 모드 enum (16-bit ModRM · 32-bit ModRM/SIB).  EA 계산 +
   연산 동시 검증.  문자열 op 은 `tcpustr`.
3. **제어흐름** (`tcpuctl`): SMC 단일실행 불가 → **구조화 스니펫**.  분기 결정이 관측 결과에 반영되고, 타겟이 틀리면 derail →
   출력이 깨진다.  JMP 는 모든 폼 enum (§5).
4. **세그먼트/far/특권**: 모드별 COM (DESIGN-TESTCPU-MODES.md).

## 5. ★사각 없는 커버리지 불변식

여러 분기/폼을 가진 명령은 COM 이 **JIT 이 구현한 모든 폼을 빠짐없이** 태워야 한다 — 사각(미테스트 폼)에 버그가 있으면 체크섬이
통과해도 못 잡는다.  감사 = `tools/testcpu-audit.py`: Zydis 의 시대 ISA 집합(분모) · 생성기 카탈로그(`tools/gen-testcpu.py`, 시험됨) ·
JIT 이 디스패치하는 니모닉(구현됨)을 대조해 «구현됨 ∧ 시험 안 됨» = BLIND SPOT 을 보고한다.

## 6. 워크플로

```
1. tools/tests/cpu/<…>/<com>.c (testcpu_engine.h 공유) → make build/tests/<com>.com (Watcom tiny)
2. tools/build-testcpu-fixture.sh <com> → real-mode auto-run fixture
3. HV(--bp)로 부팅 → 진입 BREAK 정지.  "[BRK] ready" 대기.
4. ① 체크섬: chk-cmd testcpu-cfg checksum → HV 골든은 그냥 resume / JIT 은 jit-testmode on 후 resume
              → host.log [<tag>] cksum= 를 byte-identical 대조
   ② sweep:   chk-cmd testcpu-cfg sweep → jit-markverify on → resume → [testcpu] end + MISMATCH 0
5. 불일치/갭 → TEST 모드는 [test-gap] 로 갭 지목, sweep 은 [markverify] MISMATCH 로 버그 지목.
```
보통은 위를 `tools/testcpu-pivot-campaign.sh` 가 레그별로 돈다 (판정 = CKSUM gap=0 + SWEEP-PASS).

## 7. 카탈로그 생성

폼은 `tools/gen-testcpu.py` 의 카탈로그(`Form(mnemonic, class, encoding, asm=|raw=, expect=, undef=)`)에서 생성한다.  `asm` + `expect`
= 단일 명령 바이트 단언, `asm` 만 = 스니펫(제어흐름처럼 오프셋이 nasm 계산).

## 8. 파일

- `tools/tests/cpu/common/testcpu_engine.h` — 공유 실행기 (run_one/run_one_diff/run_test/run_test_sweep/main, cfg-모드 분기).
- `tools/tests/cpu/common/testcpu_common.h` — test_t, PRNG, fold, 경계값, undef 마스크.
- `tools/tests/cpu/{real,pm,v86,boundary,shared}/` — 클래스별 COM.  PM 진입 프롤로그는 `pm/pm_entry.h` 로 모은다.
- 골든 체크섬은 케이스/시드/엔진 변경 시 바뀌므로 문서에 박지 않는다 — HV 골든을 매 실행 재생성해 JIT 과 대조.  고정 골든은
  `tools/tests/cpu/real/golden/`.

## 9. 한계 (의도된 분리)

명령 **정확성**만 본다.  delivery/handoff/async(IRQ 전달, ring-전환 예외, device IO 타이밍)는 이 오라클로 못 잡는다 —
behavioral/live 검증으로 따로.  async-IRQ 차분은 알려진 사각이다.
