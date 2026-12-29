# DESIGN-TESTCPU-MODES — CPU 검증기 모드별 커버리지

오라클 기계장치(체크섬 · 마커-차분 sweep)는 [DESIGN-TESTCPU-ORACLE.md](DESIGN-TESTCPU-ORACLE.md).  이 문서는 그 위에서
**CPU 모드(real / PM / V86) 축의 커버리지**를 다룬다.  x86 의 메모리·전달·특권 명령은 모드에 따라 별도 경로(세그멘테이션·
페이징·게이트·권한·IOPL/VME·스택 B-bit)를 밟고, Windows 류 게스트는 이 경로 위에서 돈다 — 리얼모드 스윕만으로는 그 버그가
실전에서만 드러난다.

## 1. 폴더 아키텍처 【합의됨】

```
tools/tests/
  test_lib.{c,h}   전 테스트 공용 (최상위)
  device/          장치 검증기
  cpu/
    common/        엔진 = universal machinery
                     (run_one/run_test/main, 캐시가드, PRNG, 플래그마스크, 경계값)
    shared/        모드 이식 코어 카탈로그 (mem-core 등) — 2+ 모드에서 검증
    real/ pm/ v86/ boundary/   모드 드라이버
```

**모드 드라이버** = 진입 하니스(real→모드 전이 스텁 + GDT/IDT/TSS/페이지테이블)
+ 모드별 `build_engine` + 그 모드 전용 서브케이스 테이블 + 아직 미승격 단일모드
카탈로그.

### 승격 규칙 【합의됨】
1. 엔진은 태생부터 `common/`.
2. 카탈로그는 자기 모드폴더에서 시작 → **두 번째 모드가 필요해지는 순간 `shared/`로 승격**.
   단일모드 전용(예: 현재 fpu)은 승격하지 않고 모드폴더에 잔류.
3. 모드 하니스는 절대 `shared/`로 가지 않는다(진입 스텁·모드 `build_engine`·모드전용
   서브케이스는 모드폴더 잔류). `shared/`엔 **모드 무관 폼만**.

### 축 어긋남 주석
폴더축 = **모드**(real/pm/v86), 공유 카탈로그축 = **명령 패밀리**(mem). `shared/`가 이
어긋남을 명시적으로 흡수한다("여긴 패밀리축 공유물"). 커지면 `common/{engine,catalog}`로
하위분할 — **미리 나누지 않는다**.


## 2. 설계 원칙: 공유 카탈로그+엔진 / 모드별 하니스 【합의됨】

- **완전 분리 ✗** — mem 폼 카탈로그를 모드마다 복제하면 인코딩 하나 고칠 때 나머지가
  표류. 재구성이 막으려던 바로 그 drift.
- **단일 COM에 다 몰기 ✗** — 모드는 CR0/GDT/페이지테이블/CPL 같은 **전역 CPU 상태**.
  한 스윕 안에서 real↔PM↔V86를 전환하면 마커로 감싼 차등 영역에 모드전환 코드가 섞이고
  폴트 서브케이스 격리가 지저분해진다. 모드는 **COM/드라이버 단위의 굵은 경계**.
- **하이브리드** — 검사 대상 명령 바이트는 모드 무관 → 카탈로그·엔진 공유; 진입 하니스와
  모드 폴트 서브케이스만 분리. 엔진의 `build_engine`/`g_pro`/`g_epi`/카탈로그 계약이 이미
  그 seam.
- 카탈로그 = **코어**(모드 이식 가능 폼) + 모드별 **확장**(그 모드에만 존재하는 서브케이스).
  `gen-testcpu.py` 클래스 모델에 `mem`(코어) + `mem-pm`/`mem-v86`(확장)로 자연스럽게 맞음.


## 3. 검증 스코프: JIT 이 구현하는 것만 【불변】

차등 검증은 JIT 의 구현을 HV 와 대조한다 → **JIT 이 VM 으로 위임하는 경로는 검증 대상이 아니다**(그건
"구현이 틀림"이 아니라 "구현 안 함" — TEST 모드에서는 `[test-gap]` 정지로 드러난다).

- **JIT 구현(검증 대상)**: real+PM 직접 far 전송, `retf` inter-ring 복귀, INT n 전달 (PM IDT 게이트·V86
  IOPL/VME 리다이렉션), 폴트 전달, `pm_seg_walk_data`·`xlate`.
- **VM 위임(스코프 외)**: JMP 의 call gate 경유·paged-descriptor 타겟.
- 하드웨어 태스크 스위치 (`tss_switch`, handlers.c §tss-switch —
  JMP/CALL → TSS·태스크 게이트 · IRET NT 복귀 · INT n/예외 → IDT 태스크 게이트).  오라클 =
  **`tcputss`**(pm/, 13 케이스: 386/286 TSS · 게이트 · 중첩 · 오류코드 · CPL3→DPL3 · 폴트 가장자리).
  ★KVM 골든의 한계 하나: TSS **한도 < 0x67 의 #TS** 는 하드웨어가 exit 전에 검사하지 않고
  KVM 에뮬레이터가 pre-check 로 내는데 KVM 은 그 예외를 주입하지 않는다(jmp 가 NOP 이 된다).
  정본(Bochs·86Box)은 #TS 이고 JIT 도 그렇다 — 그 케이스(`jmp_lim`)만 실행하되 폴드·스윕에서
  뺀다.  오라클 셋이 갈린 자리 셋은 **86Box(정본)+KVM 쪽**을 택했다: 286 TSS 의 GPR 상위 워드
  0 확장(Bochs 0xFFFF) · 286 TSS 로 갈 때 FS/GS 불변(Bochs null) · 태스크 게이트로 전달되는
  폴트의 TSS 저장 EFLAGS 에 RF 없음(Bochs 만 세움; QEMU 도 안 세움).


## 4. 모드 의존 축 카탈로그 (스펙 전수조사)

JIT 이 구현한 명령을 스펙상 모드 의존성의 축에 매핑한다.  COM 이름은 `tcpu<이름>` (예: memp = `tcpumemp`).

| # | 축 (모드 의존 원천) | 스펙 차이 real / PM / V86 | 오라클 COM |
|---|---|---|---|
| 1 | 메모리 오퍼랜드 접근(세그+페이징) | 한계/타입/권한 체크, 페이징 워크 | real(mem)·PM CPL0(memp)·CPL3(memu)·V86(v86m) |
| 2 | 세그먼트 레지스터 로드 | 디스크립터 페치 vs base=sel<<4 | DS-군 CPL0(pmf)·CPL3(segu)·SS 로드(segs/ssu)·POP(pop)·outer SS-pop 폴트(seto) |
| 3 | 게이트된 전송·이벤트 전달 | 게이트/권한/스택전환 vs IVT | pmi·pm32 (3a 동기) · irq/irqp/irqv (IRQ) · csf·iret·retf·reto·retv (3b 복귀) · tss |
| 4 | 플래그 이미지(IF/IOPL/VM/VME) | 쓰기가능 비트·#GP 게이트 | V86(v86)·VME(vme)·PM CPL3(flag) |
| 5 | I/O(IOPL/IOPB) | IOPL·I/O 비트맵 체크 | PM CPL3(iopl)·V86(v86i) |
| 6 | 특권 CPL0 시스템 | CPL>0 → #GP | 없음(real만) |
| 7 | PM 필수(real/V86 #UD) | #UD vs 동작 | PM(pm16)·V86 #UD(v86u) |
| 8 | 스택/주소/오퍼랜드 크기(B-bit) | SP vs ESP, 16/32 | s32 (SS.B=1 스택 helper) · a32 (EA 폭) |


**축별 표면 · 해당 명령**:

- **축 1 — 메모리 접근.** 논리→선형: real/V86 base=sel<<4·한계 64K; PM 디스크립터 limit(expand-down 포함)·type(RO write #GP)·
  권한 → #GP/#SS.  선형→물리: PG=1 일 때만 워크 (P/RW/US/A/D/PSE/WP, #PF errcode, A/D 라이트백, 페이지-스팬) + #AC 정렬
  (mem-operand · push/pop · string 모두).  해당: 메모리 폼을 갖는 전부.
- **축 2 — 세그먼트 로드.** real/V86 selector+base=sel<<4, 캐시 AR/limit 보존; PM 디스크립터 페치·null 규칙·type/DPL/RPL/present
  (#GP(sel)/#NP/#SS).  SS 로드 = #SS + 인터럽트 섀도우.  해당: `mov_sreg`·`pop_seg`·`lds`·`les`·`lfs`·`lgs`·`lss`.
- **축 3 — 게이트된 전송·전달.** §5.  해당: `callf`·`jmpf`·`retf`·`iret(d)`·`int`·`int3`·`into` + 하드웨어 IRQ.
- **축 4 — 플래그 이미지.** POPF/IRET 쓰기가능 비트가 CPL/IOPL/mode 종속; CLI/STI real 항상 / PM CPL≤IOPL / V86 IOPL==3(또는 VME
  VIF).  PM CPL>IOPL · V86 IOPL<3 의 CLI/STI 는 JIT 안에서 #GP(0).  해당: `pushf(d)`·`popf(d)`·`cli`·`sti`·`iret`.
- **축 5 — I/O IOPL.** real 무조건 / PM 은 CPL>IOPL 이면 TSS I/O 비트맵 / **V86 은 IOPL 무관 IOPB 항상 참조** (IOPL 은 V86 서
  CLI/STI/PUSHF/POPF/INT/IRET 만 게이트).  해당: `ins*`·`outs*`·IN/OUT.
- **축 6 — 특권 CPL0.** PM/V86 CPL≠0 → #GP; real 허용.  해당: `mov_cr`·`mov_dr`·`clts`·`lgdt`·`lidt`·`lmsw`·`hlt`·`wbinvd`·`invlpg`·
  `rdmsr`·`wrmsr`·`rsm`·`rdtsc`(CR4.TSD).
- **축 7 — PM 필수(real/V86 #UD).** 해당: `lar`·`lsl`·`verr`·`verw`·`sldt`·`str`·`arpl`·`lldt`·`ltr` (SGDT/SIDT/SMSW 는 전 모드 유효).
- **축 8 — 스택/크기 B-bit.** SS.B=0(SP)/=1(ESP), a32 EA 폭.  모든 프레임 push/pop 과 스택 op 에 곱해지는 직교 차원.

**모드 무관 대량**(축 1/폴트로만 관여): 순수 레지스터 ALU/shift/rotate/mul/div-결과/bsf·bsr/bswap/cmov·setcc/BCD/movsx·zx(reg)/
xchg/cmpxchg(reg)/lahf·sahf/nop/cpuid/x87·MMX·SSE 레지스터-레지스터.

## 5. 게이트된 이벤트 전달 엔진 (프레이밍) 【합의됨】

PM/V86 인터럽트 전달 + far-전송 핸들러는 **하나의 전달 엔진**이고 트리거만 다르다:
자발 far(CALL/JMP/RET), 소프트 INT, 예외/폴트, 하드웨어 IRQ. **잎 하나를 exact 검증하면
엔진이 검증되어 나머지 잎을 de-risk한다.** 모드별 프레임 요지:

- **real**: IVT 6바이트(FLAGS/CS/IP), IF/TF clear.
- **PM**: IDT 게이트(interrupt vs trap → IF clear 여부), DPL/present(#GP/#NP), 16/32비트,
  same-ring vs inter-ring(TSS의 SS0:ESP0 전환 + SS/ESP 추가 push), 폴트는 error-code push.
  **INT n은 게이트 DPL vs CPL 체크, 하드웨어 IRQ는 SKIP** — 둘은 별개.
- **V86**: ring-0 monitor로 9-dword 프레임(GS/FS/DS/ES/oldSS/oldESP/EFLAGS/CS/EIP), VM clear,
  DS/ES/FS/GS 제로화; VME 소프트-INT 리다이렉션 비트맵(하드웨어 IRQ는 여전히 monitor).



## 6. 검증 깊이: 불변식 → exact 전체 프레임

동기 트리거(INT/폴트/far)는 결정적 → markverify 전체 RAM+상태 바이트 대조를 프레임 전부에 적용한다 (push 순서·플래그 비트·
스택 델타·CS:IP·PIC ISR/IRR·TSS 읽기·디스크립터 A-bit 까지 전체-RAM diff 로 포착).  비동기 IRQ 는 아래 제약 때문에 불변식 축이다.

### 6.1 sweep 은 async IRQ 에 원리적으로 부적용 — IRQ COM 은 checksum(불변식)-only

1. **JIT 은 IRQ 를 블록 경계에서 전달한다 — 명령 경계가 아니다.**  IRQ 는 코드에 대해 비동기로 착지하므로 전달 후 raw 상태(IF
   비트·착지 IP·scratch 레지스터)가 블록-granular JIT 레그와 명령-granular HV-replay 레그 사이에서 발산한다.  STI-게이팅으로 JIT
   경계를 못박아도 HV-replay 가 자기 경계로 전달하면 raw diff 가 깨진다.  ⇒ **모든 IRQ 폼은 sweep_skip**.
2. **V86 async IRQ 는 유효한 HV 골든이 없다.**  KVM 은 V86 로의 async IRQ 주입에서 #GP 를 낸다 (SDM 정답 = ring-0 monitor 중첩 전달).

그래서 검증은 **checksum(불변식 fold)** 하나이고, 갈래는 «유효 HV 골든 유무»:
- **real·PM** (`tcpuirq` · `tcpuirqp`): checksum golden==JIT 가 불변식(전달 횟수·서비스 순서·pushed-FLAGS IF 술어·IP-window·
  nesting·STI-shadow exact)을 검증.
- **V86** (`tcpuirqv`): COM 이 불변식을 **SDM 기대값과 직접 대조**하는 known-answer 자체검사 (JIT 레그만).

불변식 fold 가 블록-granularity 착지 latitude 를 유효-경계 window 술어로 흡수하는 것이 핵심이다 (pushed-IP 를 window 로만 검사,
exact 는 STI-shadow 1 개).  결정론 명령-정확성 스위트(`tcpuv86` 등)에는 async 주입을 섞지 않는다 — sweep 을 false-fail 시킨다.

★V86 IRQ 하니스 세 가지: (a) V86 OUT 은 IOPL 무관 TSS IOPB 로 #GP → 스파크는 **CPL0 프롤로그**에서 무장; (b) PIC 마스터 base 를
**0x50** 으로 리맵 — 0x0B~0x0D(#NP/#SS/#GP)와 겹치면 ring0 경로 #GP 가 IRQ ISR 로 무한재귀; (c) ISR 은 **PUSHAD/POPAD 필수** —
async IRQ 가 착지할 때 게스트 GPR 이 스위트 루프 상태를 담고 있다.

## 7. 축별 오라클 현황

전달 엔진이 가장 중요·버그 밀집이며 IRQ·INT·예외·IRET 가 그 잎이다.

1. **축 3a — 동기 INT/예외 전달.**  게이트 매트릭스(타입×DPL×RPL×CPL×present×16/32×링전환×errcode) — 16-bit 스택 `tcpupmi`
   (conforming 타겟 포함) + 32-bit 스택 SS.B=1 `tcpupm32` (32-bit TSS).
2. **축 3b — IRET/RETF 복귀.**  CS-로드 프리미티브 `pm_check_cs`(far CALL/JMP/RET 공유)를 `tcpucsf`(직접 far JMP 격리)로 먼저
   검증 → same-level `tcpuiret`(IRET16+IRETD32 — EFLAGS 복원 마스크 · SP 델타) · `tcpuretf`(RETF16+RETF32) → outer 복귀 `tcpureto`
   (IRETD→ring3, null-링 `validate_seg_regs`) · outer SS-로드 폴트 `tcpuseto` → IRETD→V86 `tcpuretv` (동기 왕복이라 HV 골든 성립).
   ★하니스: (a) faulting IRET/RETF 는 프레임을 소비하지 않는다(CS-체크가 SP-commit 전) → 폴트 resume 경로에서 `add sp,frame`;
   (b) CPL0 에서 복귀 CS RPL>0 은 outer 경로라 same-level 오라클은 RPL0 만; (c) TI=1 셀렉터는 상속된 LDTR 로 임의 메모리를 읽으므로
   CS-로드 오라클은 TI=0(GDT)만.
3. **IRQ 비동기.**  checksum-only 전용 COM (§6.1) + PIC 장치 매트릭스(캐스케이드/슬레이브·스퓨리어스·EOI 모드·ELCR) + 모드별
   (`tcpuirq` real / `tcpuirqp` PM / `tcpuirqv` V86).  IRQ 는 포트-프로그램·블록경계 전달로 성격이 근본히 달라 결정론 스위트와
   묶지 않는다.
4. **축 1 — 메모리 접근.**  폴트 서브케이스는 3a 엔진 재사용.
5. **축 2 — 세그먼트 로드.**  DS-군 (`tcpupmf` CPL0 · `tcpusegu` CPL3) · SS (`tcpusegs` · `tcpussu`) · POP Sreg (`tcpupop`).  revert-프로브
   (판정 항을 일부러 틀리게)로 오라클이 그 항을 실제로 밟는지(non-vacuous) 확인한다.
6. **축 8 — B-bit.**  위 축들의 한 차원 (`tcpus32` — flat SS.base=0 이라 16-bit SP 착각이면 <64K 선형으로 빗나가 fold 가 발산한다).

## 8. 열린 것

- 각 IRQ COM 카탈로그 심화 (real: PIC priority·EOI·nesting / PM: CPL3 스택전환·errcode / V86: CPL3 inter-ring·VME redirect).
- `shared/` 승격 첫 대상(mem-core 예상)과 코어/확장 경계 · `boundary/` 를 모드별 폴더로 옮길지.
- PM 진입 하니스(GDT/IDT/TSS/페이지테이블 스캐폴드)를 `cpu/pm/` 의 공유 스텁 하나(`pm_entry.h`)로 수렴.
