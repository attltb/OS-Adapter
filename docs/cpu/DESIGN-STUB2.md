# 스텁 판 — 블록의 메모리 접근을 스텁 호출로 (§stub2)

코드: `src/guest/cpu/x86/jit/jit_stub2.inc` (스텁 굽기 · 폴트 처리 · 바꿔 끼우기) · `emit/mem.jem` · `emit/macc.jem` (블록 자리) ·
`jit_smcguard.inc` (§stub-cap).  스텁 판은 링 0 창(DESIGN-JIT-RING0.md)이 서면 선다 (`jit_stub_on`) — 노브는 없다.
블록 자리에서 어느 길을 고르는지는 DESIGN-JIT-EMIT-C.md §3.1.

## 0. 왜

Windows 류 게스트는 한 번만 지나가는 긴 경로가 많다 (예: Win95 의 18.2 Hz V86 INT 8 반사 한 번 ≈ 1000 블록).  블록 바이트가 크면
주기마다 호스트 코드 수 MB 가 차갑고, 쉬는 IRQ 처리 시간의 대부분이 명령 가져오기 정지가 된다.  그래서 메모리 접근을 블록
안에 인라인으로 펼치지 않고 공용 스텁 호출로 만든다.  블록 바이트가 크게 준다 (DOS 최선 케이스의 작은 손해는 감수한다).

## 1. 불변

1. **스텁 몸 안의 빠른 길은 분기 0** — 판정·느린 길은 전부 «폴트» 또는 «바꿔 끼운 다른 스텁» 으로 간다.  빠른 길 =
   `call` + 예측이 맞는 `ret` (RMW 두 쌍).
2. 폴트 처리기에 필요한 정보를 빠른 길에서 «저장» 하지 않는다 — 폴트 RIP(어느 스텁) + `[rsp]`(어느 자리)로 안다.

## 3. 모양

### 3.1 자리

| 접근 | 자리 바이트 | 빠른 길 제어 이동 |
|---|---|---|
| 읽기 (alu2 `add eax,[m]`) | `lea esi,EA` · `call S_rd` · 조각(레지스터 폼 `add eax,r11d`) | call·ret |
| 쓰기 (`mov [m],eax`) | `lea esi,EA` · `call S_wr` (값은 R11) | call·ret |
| RMW (`add [m],eax`) | `lea esi,EA` · `call S_rmw_rd` · 조각 · `call S_rmw_wr` | call·ret × 2 |

- `call rel32` (아레나 상주 페이지 도달 범위).  간접 `call [rbp+d]` 는 BTB·바이트 둘 다 손해.
- 값 통로 = R11.

### 3.2 스텁 몸 (창, 분기 0)

스텁은 «ESI 가 가리키는 메모리의 읽기·쓰기» 만 한다 — 의미 동작(add 등)은 자리의 조각 바이트가 레지스터에 대해 한다 (조각을
스텁에 넣으면 imm·모드 조합으로 폭발).  느린 길은 통째로 스텁 안.  종류 넷: **읽기 · 쓰기 · RMW 앞 · RMW 뒤**.
RMW 앞은 «읽기 + 쓰기 가능 확인» 이다 — 실기 x86 처럼 쓰기 권한 폴트를 계산 «전» 에 낸다.  그래서 RMW 뒤는 게스트 의미의 폴트를
낼 수 없고, 낼 수 있는 것은 «우리 사정» 폴트뿐 → 처리기가 마치고 돌아온다.

```
S_rd32_flat:      mov r11d, gs:[rsi] ; ret
S_wr32_flat:      mov gs:[rsi], r11d ; ret
S_rmw_rd32_flat:  mov r11d, gs:[rsi] ; mov gs:[rsi], r11d ; ret   ; 쓰기 탐침 — 읽기 전용·장치·SMC 페이지를 «계산 전» 에 폴트
S_rmw_wr32_flat:  mov gs:[rsi], r11d ; ret
```
- 비평탄(세그 게이트·base·한계·16 비트 EA 접기)은 스텁 변종 몸에 있다 — 분기 0 게이트(§z0-merge).  게이트 실패는 «창 base 아래
  주소» 로 폴트.  변종 색인 = (종류 · 폭 · 세그 클래스 · 모양) — 번역 시간 사실.
- 플래그: 빠른 몸은 플래그 중립(mov 만).  느린 길이 플래그를 지킨다.

### 3.3 폴트 → 처리기

- 폴트 RIP ∈ 스텁 페이지 → 스텁 서술 표(종류·폭·세그).  자리 = `[rsp]`(반환 주소) → 블록 트레일러의 자리 표 (반환 주소 →
  명령 k · 셸 색인 · 장치 허용) 를 «폴트 때만» 이분 탐색한다 (DESIGN-JIT-EMIT-C.md §3.6).
- 처리 결과:
  - **완료**: 느린 접근(장치·SMC·페이지 걸침)을 C 에서 마치고 R11/메모리를 채운 뒤 `rsp+=8 ; rip=반환 주소`.
  - **게스트 예외**: 명령 k 의 시작 상태로 되돌려 배달 (RMW 는 탐침 덕에 읽기·쓰기 폴트 모두 «계산 전»).
  - **자리 바꿔 끼우기**: 같은 자리가 뜨겁게 장치·SMC 로 가면 `call` 대상을 비창 판정 스텁(TLB 꼬리 + 장치 직행)으로 rel32 하나
    고쳐 쓴다.  되돌리기도 rel32 하나 (§wsite-decay).

### 3.3a 장치

- **재료 → 레지스터 폼 (링크 시점)**: 재료(`add eax,[rsi]` · `add [rsi],eax` · `mov [rsi],eax`)의 `[rsi]` 를 `r11` 로 바꿔 낸다 (ModRM
  mod 00·rm 110 → mod 11·rm 011, REX.B).  못 바꾸는 재료(AH~BH + REX · R11 피연산자 · 레지스터 폼 없음)는 인라인 그대로.
- **스텁 자리**: 아레나 예약의 상주 영역 — `call rel32` 가 닿고 링 리셋이 안 덮는다.
- **느린 짝**: 창 스텁 폴트 → VM #PF 처리기가 R11 = 짐(k | proc 색인)·RDI = &항목·vcpu 칸 = 부를 기존 스텁 주소를 세우고 RIP = 짝.
  짝은 반환 주소를 vcpu 칸으로 옮긴 뒤 착지와 같은 `pushfq ; call [기존 RDSTUB/WF/WB] ; popfq` 를 돌고 값을 R11 에 담아 반환 주소로
  돌아간다 — 기존 느린 기계·셸의 bail 되감기 규약이 그대로 옳다 (스택 깊이가 착지와 같다).
- **비창 스텁**은 창 자리 판정(§win-site · §win-devx)과 같은 판정이다: RAM 적중 · 장치 태그(P|DEV) → §pte-watch 세대 → 장치 썽크
  (코드 페이지 쓰기는 §sg-fast) · 쓰기 뒤 자기 수정 이탈 · 그 밖은 느린 입구(C 가 반환 주소 → 자리 표, 이분 탐색).

### 3.3c 비평탄 게이트 스텁

- 자리 = EA(lea · 16 비트 접기 · 덧셈 레지스터) · `call 게이트 스텁` · 재료의 r11 폼.  EA 머리는 게이트 «앞» 에서 멈춘다 (`g_stub_nogate`).
- 게이트 창 스텁 = RD·WR·RF × 폭 × 세그 6 × 모양(일반·Z0·ZD) — B 판 게이트 그대로(분기 0, RSI = lin | 게이트 << 32 → 실패면 창
  밖 폴트 = 세그 실패).  RB 는 게이트 없는 스텁(앞이 남긴 RSI).  게이트 비창 스텁은 × CPL3 × novar — 게이트 비트를 보고 비창 판정 몸.
- 느린 짝은 기존 스텁 앞에서 `mov esi,esi` (게이트 비트 벗기기).  자리 표: kw 에 게이트·모양, fl 에 세그 3 비트·CPL3·PE.

### 3.3d 비평탄 스택

- 게이트 스텁에 SP 폭 접기 축 (`ss_ash` shlx/shrx — 스텁이 RCX 를 쌓아 둔 채로).  덧셈 레지스터가 붙은 스택 접근만 인라인.
- PUSH: 스텁 판을 «확실히» 탈 때만(`jit_stub_ok`) R11 을 세우고 `wfa` 를 넘긴다.

### 3.3f 스택 SP 커밋을 스텁 안으로 (§stk-commit)

비평탄 블록의 PUSH/POP 이 게이트·SP 접기·SS·일반 모양 스텁을 타면(`g_stub_spc_req`) 자리 표 `fl` 비트 7 → 커밋 판 스텁 (창
`g_stub_gwc` · 비창 · 느린 짝 `g_stub_twinc`) 이 접근 «성공 뒤» 에 커밋한다.  폴트 bail · 자기 수정 이탈은 명령을 다시 하므로 커밋하지
않는다.  `POP ESP` 는 옛 꼴.  평탄 계열은 `lea` 5 B 라 자리에 둔다.

### 3.3g V86 블록 — 인라인 V86 게이트 · 인라인 push/pop

- V86 세그는 늘 AR F3 · 한계 0xFFFF (`load_seg_realmode`) — expand-up 이라 `segfb` 하한이 0 이다.  모드 워드의 VM 이 번역 시간 상수라
  V86 블록 (`g_xc.v86`) 의 일반 게이트 접근은 게이트 스텁 `call` 대신 **인라인 V86 게이트** (`seg_gate_zx` shape 3 = 상한 하나 + base)
  를 낸다 (`acc_rd`/`acc_wr` 의 `g` 3).  a16 바이트 접근은 오프셋이 0xFFFF 를 못 넘으니 게이트 없이 base 만.  스택 EA
  (`JEA_A32_STACK`) 는 SP 접기가 필요해 제외.  자리 표 kw 는 «일반 게이트» 그대로 — 비창으로 바뀌면 «게이트 뒤» 스텁 (§inl).
- push/pop/LEAVE 읽기 (`blk_stk` cls 4 = `JBA_V86`, 창 블록): `lea esi,[r12±w] ; movzx esi,si` (V86 SS.B = 0) → R11 을 안 깨는 같은
  게이트 → 인라인 `gs:` 접근 → 자리 → SP 커밋 `lea edi,[r12±w] ; mov r12w, di` 는 접근 «뒤» (폴트면 SP 그대로).  fl 비트 128
  (§stk-commit) 은 안 세운다 — 커밋은 자리가 한다.

### 3.3h §eu-axis — 보호 모드 «expand-up» 부류

- 모드 워드는 넓히지 않는다: FLAT · Z0 · AC 세 비트를 한 필드로 읽어 겹치던 두 조합 (Z0|AC · FLAT|Z0|AC) 을 EU32 · EU16 에 준다.
  AC 가 무장되면 Z0 · ZD · EU 는 «일반 + AC».  비트 검사는 전부 매크로 (`JIT_IS_SS32B0` · `JIT_IS_FLATBIT` · `JIT_HAS_AC` · `JIT_IS_EU32/16`).
- EU = PE ∧ ¬VM ∧ SS expand-up 쓰기 데이터 ∧ ES · DS 가 «아래로 확장 데이터» 가 아님 (널 · 읽기 전용 · 코드 포함) ∧ FLAT · Z0 · ZD 아님.
  ES · SS · DS 접근 = 인라인 «상한 하나 + base» (3.3g 의 꼴) · push/pop = EU16 은 V86 꼴 · EU32 는 `lea r12d` 커밋 (cls 5 `JBA_S32`).
  ★ES · DS 널을 EU 안에 두는 이유: Win16 은 세그 적재마다 널을 오가므로 밖에 두면 부류가 오락가락한다.
- ★빈 구간을 [1, −1] 로 — 상한만 보는 게이트도 널 · 쓰기 금지를 거절한다 (부호 있는 차이).  `jit_seg_bounds` (부호 없는 C) 에는
  [1, 0] 으로 돌려준다.  DSL 의 세 자리 (`seg_pm` 널 · 쓰기 금지 · `flow` CS 쓰기) 도 같다 (32 비트 넘는 상수는 `je_movabs`).
- 가드: 일반 블록도 «EU 가 됐으면» 나간다 (모드 바이트 = 다시 센 값).

### 3.4 정의가 큰 DSL op → proc

조각 자체가 큰 DSL op 는 그 로직을 DSL proc(= DSL 이 정의하는 스텁)으로 빼고, 조각은 proc 호출로 바꾼다.  대상은 op 별 방출 바이트를
재서 정한다.  ★**성능에 민감한 레시피 스텁(손으로 굽는 것)은 DSL 로 옮기지 않는다** — 그럴 만해서 손으로 굽는다.  §3.1~3.3 의 메모리
접근 스텁도 이 부류다.

### 3.5 스택 proc (§stkproc) — proc 안 접근은 인라인

- PUSHA·POPA = `opcall flagsafe` proc (`frame.dsl` `pusha_p`·`popa_p`).  모드 워드마다 지연 굽기 (`jit_stkproc_get`) — 창 판 · 비창 판
  두 벌 (지연 굽기 영역 `JIT_PROC_AREA`).
- **proc 은 고치지 않는다.**  그래서 proc 안 접근은 «스텁 호출» 이 아니라 **인라인** 이다: 창 판 안의 인라인 창 자리가 우리 사정으로
  폴트하면 처리기(`win_vm_fault` → `jit_stkproc_win_fault`)가 proc 을 고치는 대신 proc 을 부른 블록 자리의 `call rel32` 를 비창 판으로
  바꿔 낀다 (되돌리기는 §wsite-decay 목록).
- **k (§prc-k)** — 자리는 k 를 안 넘긴다.  proc 을 굽는 동안 k 는 표지 `JIT_K_RT` 를 즉치로 굽고, bail 이 그 표지로 나오면 C
  (`jit_bail_k_fix` — 드라이버·트램펄린이 돌아온 직후)가 블록 트레일러 끝의 «proc 호출 자리 표» (반환 주소 → k, 배치가 `call rel32`
  재배치 때 적는다)에서 진짜 k 를 찾는다.  찾는 열쇠 = 공용 출구가 RSP 를 되돌리기 «전» 에 `bail_ret` 칸에 적은 `[exit_rsp−8]` — proc
  이 몇 겹이든 블록이 부른 바깥 자리다.  §pacer 출구 사이클도 거기서 진짜 k 로 청구한다.  폴트 바꿔 끼우기도 같은 열쇠.  proc 은
  proc 을 못 부른다 (컴파일러가 거절 — 겹이 생기면 비창 판이 안쪽도 비창 판을 부르게 구워야 한다).
- **호출 규약** — 평범한 `call`/`ret` 쌍 (RSB 가 맞는다): 머리 = `lea rsp,-8` (C 정렬) · 끝 = `lea rsp,+8 ; ret`.
- **§exit-rsp — bail 은 깊이를 안 센다**: 드라이버(홉마다)·C 트램펄린이 블록 진입 RSP 를 vcpu `exit_rsp` 칸에 적고, 공용 기계(셸·느린
  스텁·stub2·op proc)와 proc 굽기에서 낸 출구(`je_exit_to_c`)가 `mov rsp,[rbp+exit_rsp]` 로 되돌린 뒤 `ret` 한다 — proc 안이든 겹
  호출 안이든.  블록의 평범한 출구는 깊이가 확실하니 그대로다.  bail 은 건너뛴 call 의 RSB 항목만큼 `ret` 예측이 몇 번 빗나간다
  (원형 버퍼라 쌓이지 않는다).  C 는 진입 앞뒤로 칸을 보존한다 (재진입).

### 3.6 op 몸의 proc 판 (§opproc)

- `op 이름<축>(…) proc { … }` — 같은 몸을 컴파일러가 «proc 판» `이름_p<축>` 으로도 굽는다 (op 정의는 한 벌).  calc 를 proc 모드로
  내리고 기록 줄을 «굽는 자리에서 푸는» 줄로 바꾼다: 접근 구멍 → `jit_proc_acc` (k 표지 · 인라인) · `done`/`again` → RSI 0/1 · SMC
  지연 bail 은 셸이.  셸 op 은 따로 쓴다: `let r = 이름_p<…>(); if r == 0 { done; } again;`.
- 소괄호 인수: 범위가 작고 «낼 코드» 를 고르는 값(세그먼트)은 **굽기 열쇠** — proc 판을 값마다 굽고(색인 = …·6 + seg), 셸의 `call
  rel32` 자리에 표지를 두어 놓기가 인수 풀에서 더한다.  레지스터 자리는 셸이 싣고 받는다.  색인 기준은 `DSL_OPPROC_*_BASE`
  (`jit_engine.h`).
- 문자열 op (REP STOS·MOVS·LODS·CMPS·SCAS 와 단일 원소 폼) 등이 proc 판이다.  REP 의 되돌기·초인종·예산·조기 종료(`again`)도 proc 판
  안이다 — 조기 종료는 표지 k 로 공용 출구 (§prc-k).
- 노브: proc 은 «굽는 순간» 의 노브를 박는다 — 기동에 정해지는 노브(JIT_PACE · JIT_STATS …)는 축이 필요 없다.  실행 중에 바뀌면서
  낼 코드를 바꾸는 것(§store-native · §load-native — 디버그 기록기 무장)은 바뀔 때 proc 캐시를 비운다 (`jit_stkproc_invalidate`).
- 발화 자리의 확인 색인은 스텐실이 고르는 그것(pe = `jin.ctx` 비트 0)이어야 한다 — 모드 PE 비트로 세면 V86 에서 확인한 proc 과 놓는
  proc 이 갈린다.

### 3.7 스텁 판의 블록 캡 (§stub-cap)

SMC 로 죽는 페이지 64 B (환경값 `JIT_SMC_BLKCAP` 이 앞선다) · 그 밖의 블록 4096 B (`JIT_STUB_BLKCAP`).  둘 다 «부드러운» 상한 — 넘으면
그 명령까지 내고 끝, 첫 명령은 늘 간다 (§smc-blkcap, DESIGN-SMC-PAGE-GUARD.md).  창 없이 서는 블록도 proc 판(비창 판)을 곧장 부른다
(`jit_stkproc_target`).

## 4. A 판 (§stub-a) — BMI2 없는 호스트

- 창 스텁·느린 입구/짝·§inl 은 BMI2 무관이라 그대로.  비창 스텁만 A 판 꼬리(`pushfq … popfq` 괄호 안 보통 시프트 · 출구마다 popfq ·
  쓰기 값은 `STRWVAL`).  굽는 동안 `g_je_no_bmi2` — BMI2 명령이 섞이면 strict.
- A 판 비평탄 자리: 머리가 게이트까지 RSI 상위로 합치고 (앞뒤 RCX 대피) 접근은 §inl 인라인 — 창 폴트면 «게이트 뒤 비창 스텁» A 판
  (게이트 비트는 칸에서 읽는다 · 꼬리는 괄호)으로 바꿔 낀다.  RMW·스택·인라인 꺼짐·값이 머리 앞 R11 인 쓰기는 A 판 인라인 꼴.
- 검증: `JIT_MEM_NEUTRAL=0` 으로 같은 게이트를 돌린다.

## 5. 전제

**5-2. RMW 쓰기 탐침(같은 값 되쓰기)의 전제 = «게스트 RAM 을 쓰는 스레드는 vCPU(BSP) 하나»**.  ISA DMA 의 메모리 쓰기(`write_cb`)는 FDC
   하나 · BSP 타이머 · SB16 은 읽기 콜백만 · IDE 버스 마스터·ATA·ATAPI·FDC 의 비동기 I/O 작업자(`disk_io_main`)는 스테이징 버퍼에만
   쓰고 게스트 RAM 복사는 BSP 타이머 · 오디오 작업자는 RAM 을 읽기만.  ★이 전제를 깨는 장치(호스트 스레드가 게스트 RAM 에 직접
   쓰기)를 들이면 탐침을 다시 본다.
