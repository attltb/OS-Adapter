# 게스트 산술 플래그 «상시 잔류» — 명령 경계마다 호스트 EFLAGS = 게스트 플래그 (§flags-resident)

관련: [dsl/DESIGN-RESIDENCY.md](dsl/DESIGN-RESIDENCY.md)(GPR 잔류 — 이 문서는 그 플래그판이다) ·
[dsl/DESIGN-PROC.md](dsl/DESIGN-PROC.md)(§12 세 구멍) · [dsl/DESIGN-CHAIN.md](dsl/DESIGN-CHAIN.md)(블록 꼬리·엣지).

## 한 줄

GPR 이 «집» 에 상주하듯, 게스트의 산술 플래그(CF·PF·AF·ZF·SF·OF)를 **모든 명령 경계에서 호스트 EFLAGS 에
둔다**.  블록 단위 «살았나 죽었나» 추적은 없다 — 플래그를 안 건드려야 하는 호스트 코드는 **컴파일러가 플래그
중립 명령으로 고르거나** 브래킷으로 감싼다.

## 불변식

1. **명령 경계**(블록 안의 모든 명령 사이, 블록 진입·출구 포함)에서 호스트 EFLAGS 의 CF·PF·AF·ZF·SF·OF =
   게스트의 그 여섯.
2. **시스템 플래그는 파일**(`c->rflags`)에 남는다 — IF·TF·DF·IOPL·NT·RF·VM·AC·VIF·VIP·ID.
   ★DF 는 SysV ABI 가 호스트 DF = 0 을 요구하므로 **호스트에 올리지 않는다** (문자열 op 은 파일에서 읽는다).
3. 명령 «안» 에서는 자유다 — 단, 명령을 떠날 때(다음 경계·bail·겹 호출 앞) 1 이 다시 성립해야 한다.

번역 루프(`jit.c`)의 `fl_live` 는 명령 «안» 의 지역 사실이고 명령마다 1 로 시작한다.  명령 끝에서 LIVE 가
아니면 **보정하지 않고 단언으로 멈춘다** — 죽은 채 끝나는 명령은 그 명령의 방출기 버그다.  조각은 진입 LIVE
한 판만 굽는다(`jed_fl_fix` 가 조각 안 트랩 자리·코드 구멍의 잔류를 효과로 접는다).

## 경계 목록 — 누가 무엇을 하나

| 경계 | 할 일 |
|---|---|
| C → 블록 진입 (디스패처·헬퍼 뒤 재진입·폴트 전달 뒤) | **무조건 load 1 회** (`je_load_flags`: `sahf` + OF 트릭) |
| 블록 → C (에필로그·bail·side-exit·폴트) | merge (파일로) |
| 블록 → 블록 (체인 엣지·직접 링크) · 블록 안 되돌기 | **없음** |
| 명령 안 겹 호출 (proc 셸·스텁·헬퍼) | 셸이 보존 (`pushfq/popfq` 또는 merge → 호출 → load) |
| SIGFPE(x87 실리콘 트랩) 핸들러 | ucontext 의 EFLAGS 에서 여섯을 파일로 |
| 인터럽트·예외 전달 | 블록이 C 로 나간 뒤라 «블록 → C» 가 덮는다 |

★엄격한 불변식이라 진입 load 는 «필요할 때만» 으로 미룰 수 없다 — 블록이 플래그를 읽기 전에 bail 하면
C 가 호스트 플래그를 파일로 merge 하기 때문이다.

## 컴파일러(dslc) 규칙 — DEAD 로 끝나는 조각을 줄인다

DEAD(명령 안에서 플래그를 파일로 내린 상태)는 op 의 의미가 아니라 **내리기 규칙**에서 온다.  그래서 명령별이
아니라 규칙 셋을 고친다.

### 규칙 1 — 플래그를 쓰지 않는 연산: 중립으로 굽되, 못 하면 되감는다

`tools/dslc/calc.py` `CalcGen.neutral` · `neutral_lines`.  조각 판(`seg`)의 calc 본문을 먼저 중립 모드로 내리고,
못 하면 그 특수화 전체(문맥 갈래 전부)를 파일 모드(머리 비우기 → DEAD)로 다시 내린다.  되감기는 생성 단계의
일이라 런타임 비용이 없다.

| 필요 | 플래그 중립 선택 |
|---|---|
| 덧셈·상수 더하기·스케일 곱 · 자리 전진 | `lea` (`je_lea_w`, 폭 2 는 `66` — 상위 보존; 32 비트 `lea` 는 mod 2³² 감김 + 상위 0) |
| 0 확장·`& 0xFF/0xFFFF` | `movzx` |
| 이동·적재·저장 | `mov`·`movzx`·`movsx` |
| 시프트·회전 (BMI2) | `shlx`·`shrx`·`sarx` · `rorx` |
| 비교 후 분기 | `lea` 로 차이 → `jrcxz` |

- **플래그 불리언식 → 조건 코드**: 산술 플래그만 읽는 식의 진리표(OF·CF·ZF·SF·PF 32 조합)를 x86 조건 코드
  16 개와 맞춘다.  같으면 조건 자리는 `jcc`, 값 자리는 `setcc`(`je_setcc_rx`) 한 줄.  그 값을 담은 지역 값은
  조건 코드를 기억한다(`flagvar`).  cmov 의 `ZF | (SF ^ OF)` 가 `jle` 로 떨어진다.  AF 는 조건 코드가 없어 되감긴다.
- **문 괄호**: 그래도 깨는 **최상위 문** 은 `je_eflags_save_n`(pushfq + `lea` 패드 — `sub` 은 방금 저장한 플래그를
  깬다) … `je_eflags_restore_sahf`(`bt/adc/sahf` — popfq 없음).  인접 괄호는 합친다.
- **출구 팔** (`je_exit_arm_begin/end`): 중립 모드의 `raise`·`unmodeled` 는 괄호를 풀고 게스트 플래그를 파일에
  앉힌 뒤 나간다.  팔이 있으면 조각은 진입 RD_ALL 을 요구하고 팔은 **언제나** 앉힌다.  문맥 갈래 하나라도 RD 면
  모두 RD (진입 요구는 한 벌).
- 되감기 사유: 괄호 안의 메모리 구멍·겹 호출·모르는 호출 · 문 밖으로 가는 점프(REP 런의 `again`) · 깬 뒤의 호스트
  읽기 · 파일의 산술 비트에 닿음(부분 커밋·FLAGS 자리) · 값 자리의 AF.
- 비용표는 없다: «한 명령 치환이 있으면 중립 · 없으면 괄호 · 부분 커밋은 파일» 로 구조적으로 고른다.

**flush 판정** (`calc.drop_neutral_flushes`, 모든 조각 특수화에): flush 를 내는 자리는 «깰지도 모른다» 로 내고,
낸 줄로 정한다 — ① 나머지가 전부 중립이면 모두 뺀다 ② 첫~끝 깨뜨림을 한 괄호로 감쌀 수 있으면(같은 C 블록 ·
나가는 길 없음 · 점프 닫힘 · `*flags_live` 를 스스로 정하지 않음) 괄호로 바꾼다 ③ 아니면 그대로.  분류기는
하나(`_line_class`).

### 규칙 2 — 게스트 산술 플래그 대입: 목적지는 호스트 EFLAGS

산술 6 개 전체 커밋(`flags(a-b)`·멤버 산술)은 파일로 안 섞고 호스트 결과를 그대로 둔다(`◇host-wr`,
`*flags_live = 1`) · `FLAG.CF = 0/1/~` → `clc`/`stc`/`cmc` · 시스템 비트만 쓰는 RMW(`cld`/`std`)는 파일 그대로에
괄호.  부분 커밋(`imul`/`mul` 의 CF·OF 등)은 파일 모드로 둔다 — 호스트에서 섞으면 `pushfq` 둘 + 섞기라
merge+load 보다 싸지 않다.  ★단 호스트 명령 하나가 게스트 효과를 그대로 내면 섞을 것이 없다 — §flags-native.

### 규칙 3 — 링커의 접근 레시피는 사람이 설계한 판들

스택(push 3 · pop 4)·LEAVE(10)·LEA(5) 레시피는 머리에서 비우지 않는다(SS.D 게이트·꼬리 비교는 괄호 안).
읽기·쓰기(0·1·11)는 브래킷(A 판) 또는 BMI2 중립(B 판) — §메모리 꼬리.

레시피는 컴파일러의 비용 탐색에 맡기지 않는다.  모든 메모리 접근이 지나는 핫패스이고, 그 최선의 모양은 국소
치환이 아니라 **문제를 다시 쓴 결과**라서다(B 판이 그렇다 — 데이터 표현을 바꿔 비교를 `lea`+`jrcxz` 로 만들었다).
A/B 선택은 비용 탐색이 아니라 **명시적 축(CPUID)** 이고, 올바름은 두 판으로 같은 캠페인을 돌려 담보한다.

역할: 조각 본문(op 의미) = 컴파일러(규칙 1·2) · 접근 레시피 = 사람이 설계한 판들.

### 명령 «안» 에서 파일 모드로 도는 op

되감기 사유가 이름표로 남는다 — 비용이지 계약 위반이 아니다: 부분 커밋 연산(imul·mul·div·xadd·cmpxchg) ·
REP 런 · loop/jcxz · 겹 호출이 있는 시스템 명령·in/out·far · PM 판이 겹을 부르는 세그먼트 적재.  이 조각들은
머리에서 파일로 내리고 **조각 끝에서 되올려** LIVE 로 끝난다 — DEAD 가 명령 경계를 넘는 일은 없다.

### §flags-native — 호스트 명령 하나로 정확한 op 은 파일 작업 0

명령 진입의 호스트 EFLAGS = 게스트 플래그이므로, 호스트 명령이 **정의 비트를 게스트와 같게 쓰고 · 보존 비트를
안 건드리고 · 미정의 비트는 게스트도 미정의** 이면 비우기·CF 되읽기·섞기·조건부 꼬리가 하나도 필요 없다.  그
판정을 프리미티브마다 태그로 적지 않고 사실 둘에서 유도한다 (`tools/dslc/embackend.py` `native_flags`):
- 게스트 의미론 = `PRIMS` (derives · derives_when · preserves · reads_cf · flags_cond)
- 호스트 명령의 효과 = `HOST_FLAGS` (SDM 사실 — 정의 · 조건부 정의 · 미정의 · CF 읽기 · 횟수 0 불변)
- 형태가 내는 호스트 명령 = `host_insn` (emit 형태에서 유도; 게스트 명령과 같아야 한다)

두 레인이 같은 판정을 쓴다: L2(`emit_body`)는 꼬리를 안 내고, calc(BT 족)는 명령 줄에 `◇host-pwr` 를 붙인다.
**게이트**: 인라인 형태인데 호스트 명령·그 사실을 못 대면 빌드 실패(`flag_census`) — 새 형태가 조용히 파일
모드로 떨어지지 않는다.
네이티브: rol/ror/rcl/rcr(+CL) · shl/shr/sar/shld/shrd 의 CL 판 · bt/bts/btr/btc · bsf/bsr · inc/dec · sahf ·
imul/mul(평소 판 — SF/ZF/AF/PF 는 규격대로 `undef`).
★§no-undef 문맥(검증, `JIT_NO_UNDEFINED`)에서는 imul/mul 이 그 넷을 보존하는 판(0x801 마스크 커밋)으로 굽힌다 —
프리미티브의 `undef_dep` · `nu_preserves` 사실이 그 op 을 nu = 0/1 두 판으로 가른다 (`jit_internal.h` `JASM_CTX_NU`).
파일 모드로 남은 것: div(Cyrix 판별 무늬 — 규격은 여섯 다 미정의) · BCD(64 비트 호스트에 명령 없음) · 겹(C).

## 메모리 꼬리 — 두 판

잔류 접근의 앞 구멍(TLB 꼬리 — 창 자리의 물러서기도 이것이다)은 기동 시 정한 `g_mem_b` 로 두 판 중 하나다.
`[jit] §mem-b: 앞 구멍 …` 로그가 그 판을 찍는다.

### A. 브래킷 판 (모든 CPU)

`pushfq … popfq`.  BMI2(∧AVX2) 가 없는 CPU 와 노브 `JIT_MEM_NEUTRAL=0` 은 이 판으로 간다.  접근 단위로도 A 로
간다: #AC 축 블록(`JIT_MODE_AC`) · §mem-stat · 워치(§wroff/§rdoff) · 블록의 nbytes 자리가 찼을 때.

### B. 플래그 중립 판 (BMI2 + AVX2 CPU) — `jit.c` §mem-b

앞 구멍 = `push rcx` · 머리 · 세그 게이트 · 꼬리 스텐실.  빠른 길은 브래킷이 없고, 느린 길 착지에서 `pop rcx` 뒤
브래킷을 연다 (닫힌 읽기는 그 자리에서 proc · 열린 쓰기는 중간 구멍이 `ro_b` 를 보고 착지를 낸다).

- **스크래치**: RSI(lin) · RDI · R11 + RCX(게스트 ECX 의 집 — 앞 구멍 머리에서 `push`, 빠른 길 끝·느린 착지에서
  `pop`).  검사마다 가른다(`jrcxz +5 ; jmp slow`): 세그 · 태그(+128 B 걸침) · 자기 블록.  그래서 넷째 스크래치가
  필요 없고 R8~R10 의 생사를 묻지 않는다.
- **머리**: 잔류 EA `lea` 그대로 · 스택 폭은 `ss_ash`(SS.D ? 0 : 16, `segfb` 와 같은 자리에서 센다) 만큼
  `shlx`/`shrx` · a16 `movzx`.  x87 구멍은 파일(wrap 몸)에서 base/index 를 싣는다.
- **세그 게이트**: 미리 센 구간 `segfb[s]` = [lo_r, hi_r, lo_w, hi_w] (§seg-bounds — `seg_access_vec` 그대로: P=0
  빈 구간 · 쓰기는 데이터+W · expand-down [limit+1, D?4G−1:FFFF]).  지표 = hi32(off − lo) + hi32(hi − (off+w−1))
  (64 비트 `not`+`lea`).  읽기 가능한 코드 세그먼트도 빠른 길이다.  리얼은 게이트 없이 `+ base` 만.
  ★구간은 C 의 세그먼트 쓰기 자리마다 `jit_segfb_one` 으로 다시 센다.  C→JIT 진입마다 대조(낡으면 알리고 다시 셈)와 부팅 자가검사가 있다.
- **태그**: P = (lin+w−1) & ~FFF (`shrx`/`shlx` 12), RCX = P − tag (32 비트, 0 ⇔ 같다).  TLB 항목의 표현도
  NONE(홀수)도 A 와 같다.
- **128 B 걸침**: `rorx 7` 로 lin[6:0] 을 [31:25] 에 올리고 64 비트 `lea +((w−1)<<25)` 의 자리올림(비트 32)이 지표.
- **자기 블록**: gpa = frame + (lin & FFF) · d = gpa − blk_gpa (`mov imm`·`not`·`lea`, 32 비트) · 지표 =
  hi32(~d + nbytes).  구멍 둘(blk_gpa · +nbytes, §blk-const)은 A 와 같은 값·같은 레시피.  B 의 자리표시자는
  «전부 느린 길» 이 아니므로 nbytes 자리를 못 적을 때는 그 접근을 A 로 낸다.
  ★`lea r, [r − (blk_gpa + nbytes)]` 하나로 합치면 안 된다 — 64 비트에서는 블록 아래 주소 쓰기도 음수가 되어
  전부 느린 길로 간다.
- **줄 범위·스탬프**: 둘째 `jrcxz`(hi32(line − maxline)) · 스탬프 `mov`/`lea +1`/`mov`.
- **x87 mem 폼**(레시피 9, env·SIMD 아님): 구멍이 «keep» — 플래그를 산 채로 돌려준다.  B 는 위 머리·꼬리, 느린
  길만 merge → 스텁 → 되올리기.  A 는 끝에 되올리기.  걸친 저장 흘리기(`stage_commit`) 겹은 `g_x87_wb_len` 이 0 이
  아닐 때만 부른다.
- **스택 SP 커밋**(push/pop): lo = ((esp+dsp) << ash) >> ash · hi = (esp >> (32−ash)) << (32−ash) (64 비트) ·
  esp = hi + lo.
- **§insn-bound**: B 꼬리 스텐실 길이와 B 머리 실측 최대(`jit_mem_b_head_measure`)가 상한에 든다.

### 판 선택 — 기동 시 CPUID (`jit_mem_b_init`)

**BMI2 «그리고» AVX2** 가 있을 때만 B, 아니면 A.

- ★BMI2 비트만 보면 안 된다 — **Intel 정오표 SKD002**: Skylake Pentium/Celeron(AVX 없는 모델)에서
  `CPUID.(EAX=7,ECX=0):EBX` 의 BMI1·BMI2 가 켜져 나오지만 실행하면 `#UD` 다.  AVX2 를 함께 요구하면(x86-64-v3
  묶음처럼) 이 칩들이 걸러진다.
- `pdep`/`pext` 는 Zen 3 이전 AMD 에서 마이크로코드(≈18 사이클)다 — 쓰지 않는다.

| 있음 (B 판) | 없음 (A 판) — 모두 VT-x/AMD-V 는 있다 |
|---|---|
| Intel Core·Xeon Haswell(2013)~ | Intel Pentium/Celeron Haswell ~ Comet Lake (2013–2020) |
| AMD Excavator(2015)~, Ryzen 전부 | Intel Atom Goldmont·Goldmont Plus·Tremont (Celeron J4125·N4020·N5105, Pentium Silver) |
| Intel Pentium Gold/Celeron Tiger Lake~ | AMD Excavator 이전 (FX·Kaveri·Jaguar/Puma) |
| Intel Alder Lake-N (N100·N200·i3-N305) | 가상 머신 안(하이퍼바이저가 가리면) |

★A 판 계층(저가 미니 PC·2020 년 이전 Pentium/Celeron)은 «구형 OS 를 돌리는 작은 기계» 로 쓰이기 쉽다 — 대체
경로를 버리지 않는다.

## 열린 것

- 아직 브래킷/파일로 가는 접근: SIMD·env(FSTENV 류) mem 폼 · #AC 축 블록 · 디버그 축(§mem-stat·워치).
- A/B 비용의 다른 호스트(Intel) 실측 — `popfq` 하나와 B 판의 추가 명령 중 어느 쪽이 싼지는 호스트마다 다를 수 있다.
- 게스트 플래그를 쓰지만 호스트 한 명령으로 안 나오는 op 의 목록과 그 materialize 비용.
