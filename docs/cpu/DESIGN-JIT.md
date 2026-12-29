# DESIGN — JIT (basic-block 네이티브 번역)

JIT 은 기본 실행 엔진이다(`g_jit_on = TRUE`, CPU 모델 `JIT_ONLY`).  이 문서는 그 구조 중 **구속력이 있는
결정**만 담는다.  방출 계층은 [DESIGN-JIT-EMIT-C.md](DESIGN-JIT-EMIT-C.md), 의미론 DSL 은 [`dsl/`](dsl/),
링 0 실행 환경은 [DESIGN-JIT-RING0.md](DESIGN-JIT-RING0.md), 플래그 계약은
[DESIGN-FLAGS-RESIDENT.md](DESIGN-FLAGS-RESIDENT.md).

## 1. 핵심 결정

### 1.1 Backend — 자체 x86-64 방출
정확한 호스트 명령을 직접 인코딩한다(`jit_emit.h` 의 바운드된 인코더 + dslc·jem 이 생성한 방출 함수).
IR 기반(MIR/GNU Lightning) 라이브러리는 플래그를 추상화해 §1.2 의 이득을 죽이므로 쓰지 않는다.  외부 의존은
디코더(Zydis 벤더링)뿐이다.

### 1.2 호스트 EFLAGS 재사용
게스트 x86 와 호스트 x86-64 의 산술 플래그(CF/PF/AF/ZF/SF/OF)는 같은 op·같은 width 면 비트 단위로 같다.
게스트 `CMP; Jcc` 를 호스트 `cmp; jcc` 로 붙여서 내면 플래그 계산 0 줄, 분기 네이티브.  이것을 명령 경계
불변식으로 굳힌 것이 상시 잔류다 (DESIGN-FLAGS-RESIDENT.md).

### 1.3 복잡 op = 핸들러 CALL, 못 덮는 명령 = VM 한-스텝
JIT 은 흔한 op 을 번역하고, 복잡 op(일부 세그먼트 적재·far·시스템 명령·x87 일부 등)은 검증된 C 핸들러
(`handlers.c` 의 `ih_*` · DSL `proc`)를 CALL 한다.  JIT 이 못 덮는 명령은 그 한 명령만 VM 으로 스텝한다
(DESIGN-CPU-BACKEND.md «coverage-gap = 한-스텝 leaf»).  별개의 스칼라 인터프리터는 없다 — `INTERP` 는 JIT
엔진의 이름이다.

### 1.4 오라클 차분 bring-up
markverify/testcpu 차분 오라클에 JIT 을 executor 로 물려 opcode 별 byte-identical 검증으로 올린다
(DESIGN-TESTCPU-ORACLE.md · DESIGN-TESTCPU-MODES.md).

### 1.5 캐시·무효화·메모리 빠른 길
- 블록 캐시: 오픈 어드레싱 단일 슬롯 표(`jit.c`), 키는 디코드 캐시와 같은 꼴(CS·EIP·모드).
- 코드 페이지 쓰기 → 블록 무효화: DESIGN-SMC-PAGE-GUARD.md.
- 메모리 접근 빠른 길: 링 0 VM 의 게스트 선형 창(DESIGN-JIT-RING0.md §win-*), 물러서기는 소프트 TLB 꼬리
  (DESIGN-FLAGS-RESIDENT.md §메모리 꼬리).

## 2. 호스트 플래그 규칙

- 명령 경계에서 호스트 EFLAGS = 게스트 산술 플래그 (상시 잔류).  인접 producer→consumer 는 호스트 플래그를
  직접 쓴다(host Jcc/SETcc/ADC).
- 시스템 플래그(IF·DF·…)는 파일(`c->rflags`)에 있다.  C 로 나가는 자리(블록 출구·bail·헬퍼 CALL 앞)에서
  산술 플래그를 파일로 merge 한다.

## 3. IRQ 경계 전달

게스트 IRQ/예외 전달 의미론은 명령 경계에서만이다.  JIT 은 네이티브 코드 중간을 임의로 끊을 수 없으므로
**블록 경계에서 전달**하고, 긴 블록·타이트 루프에는 IRQ 창(`jit_emit_irq_window`)을 박아 경계를 촘촘히
만든다.  IN/OUT·PAUSE 같은 명령은 디코더 사실 `fx.opens_window` 로 그 명령 뒤에 창을 연다.  async-IRQ 차분은
오라클의 알려진 사각이라 이 경로는 오라클 통과 후에도 보수적으로 본다.

### 3.1 인터럽트 그림자 — 무장은 **명령이 정한다** (86Box 축)

STI · MOV SS · POP SS 는 1명령 인터럽트 그림자를 세운다.  **무장 여부가 런타임 값에 안 달렸다** — 그 명령이
실행되면 «무조건» 켠다.  갈리는 것은 「실행이 안 되는」 경우뿐이다 (`if_writable()` #GP · PM 의 `pm_check_ss`
실패 · V86+VME 폴백).

★**STI 에서 정본 둘이 갈린다.  사용자 결정: 86Box 를 따른다.**

| | STI 의 그림자 |
|---|---|
| **우리** `jit.c` `fx->sets_shadow` + `§shadow-arm` | **무조건** |
| **86Box** `src/cpu/x86_ops_flag.h:opSTI` | **무조건** — `cpu_end_block_after_ins = 2;` 가 if/else **밖**에 있다 |
| Bochs `cpu/flag_ctrl.cc:145` | **조건부** — `if (!get_IF()) { assert_IF(); inhibit_interrupts(…); }` |

MOV SS / POP SS 는 세 축이 다 무조건이다 (Bochs `data_xfer16.cc:129` · `stack16.cc:65`).

★★**이 결정이 지고 있는 것**: 「그림자 무장은 번역 시점에 정해진다」.  Bochs 쪽이면 STI 의 조건이 `IF` 인데,
`IF` 는 블록 캐시 키에 없고 한 블록 안에서도 변한다 — 그러면 번역 시점 판정이 못 된다
(키에 없는 것은 실행 때 직접 물어야 한다).  그림자
판정을 디코더로 모으는 설계는 이 결정 위에 선다.

☐ **미확인**: 우리와 86Box 의 일치는 계보가 겹치면 독립 증거가 아니다.  셋째 축(QEMU · 실기)은 아직 안 댔다.

### 3.2 그림자 판정의 «생산자» — 명령이 낸다, 적재기가 아니라

판정의 생산자는 디코더다.  세그먼트 적재기(`load_seg_realmode` · `load_seg_protected_ex`)는 **자원**이라 어느
명령이 부르는지 모르므로 그림자를 세우지 않는다.  그래서:

- **LSS** 는 그림자를 세우지 않는다(정본) — 되돌릴 것이 없다.
- **IRETD→V86** 등 원거리 전이는 SS 를 적재해도 그림자를 켜지 않는다 (IRET 은 그림자를 안 세운다).
- 제어이동의 `c->int_shadow = 0` 자리들(`run.c`)은 「제어이동이 그림자를 깬다」는 독립 규칙이다.
- 못박힌 세그먼트(LDS/LES/LFS/LGS)는 SS 일 수가 없어 그림자를 안 낸다.

### 3.3 생산자 표 — DSL 은 그림자를 모른다

블록 종결자 여부와 그림자 여부는 **디코더 소관**이다.  DSL 은 조각을 생성할 뿐이고 조각을 «쓰는» 것은
디코더다 — 언어(`intshadow` 같은 프리미티브)·컴파일러에 그림자 개념이 없다.

| 축 | 생산자 |
|---|---|
| **선언** (「이 명령이 그림자를 세우나」) | `jit.c` `fx->sets_shadow` — STI(0xFB) · MOV SS(8E) · POP SS(17) |
| **번역 시점 기구** (무장 · 창 · 정산) | 번역 루프 — `§shadow-arm` · `§shadow-settle` · `jit_emit_irq_window` |

- `§shadow-arm`: `fx.sets_shadow` 인 명령의 코드 «뒤» 에서 `int_shadow = 2` 를 낸다.  세 니모닉·모든 레인
  공통의 한 곳이다.  설정자가 bail 하면 거기 못 닿는데 **그것이 옳다** (그 명령을 다시 실행한다).
- `§shadow-settle`: 그림자 명령이 블록 «안에서» 끝나면 다음 명령 뒤에서 정산하고 창을 연다.  설정자가 블록의
  마지막이 되면 런타임 `int_shadow` 로 다음 블록에 넘긴다 (모든 그림자가 공유하는 일반 기구).
- 세그먼트를 **쓰는** 폼은 `MOV Sreg`(8E)·`POP Sreg` 뿐이고, 일반 경로보다 먼저 가로채 전용 경로로 보낸다.
  `RK_SEG` 쓰기는 `lreg_write_s` 가 FALSE 로 거절한다 — 조용히 통과시키지 않는다.
