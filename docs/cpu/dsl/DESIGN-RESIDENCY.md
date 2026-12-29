# 설계 — 게스트 레지스터의 호스트 잔류

> 구조 속 자리는 [`ARCHITECTURE.md`](ARCHITECTURE.md) §4-a.  블록 사이(드라이버·엣지)는
> [`DESIGN-CHAIN.md`](DESIGN-CHAIN.md), proc 의 규약은 [`DESIGN-PROC.md`](DESIGN-PROC.md) §2.

---

## 0. 한 장

게스트 GPR 여덟이 호스트 레지스터에 **고정으로** 산다 (`jit_regdisp.inc` `JIT_HOME_n` · `g_jit_reg_home`):

```
  EAX→RAX   ECX→RCX   EDX→RDX   EBX→RBX        ← 낮은 넷: 바이트 인코딩이 게스트와 «같다»
  ESP→R12   EBP→R13   ESI→R14   EDI→R15        ← 높은 넷: 바이트 레지스터가 없다 (게스트도 없다)
  JR_BASE (vcpu 의 cpu*) → RBP                 ← 레지스터 파일·칸·캐시의 base
  스크래치 → RSI · RDI · R8~R11
```

**불변량 — 균일 완전 잔류.**  게스트 GPR 은 **모든 블록 경계에서 예외 없이** 위 표의 호스트 레지스터
(«집»)에 산다.  메모리의 레지스터 파일(`c->gpr[]`)은 C 로 나갈 때 내리는 사본이다.  모든 블록이 같은
가정으로 들어오고 나가므로 블록끼리 곧장 이어질 수 있다 (DESIGN-CHAIN).  블록마다 다른 가정·레지스터별
더티 추적은 두지 않는다 — 체인이 임의 블록 중간으로 들어오면 진입 맥락을 알 방법이 없기 때문이다.

| 결정 | 값 | 절 |
|---|---|---|
| 게스트 → 호스트 | **고정 매핑** (위 표).  할당기 없음 | §1 |
| `JR_BASE` | **RBP** | §1-b |
| 스크래치 | **RSI · RDI · R8~R11** | §1-c |
| 블록 ABI | 집이 산 채로 들어와 산 채로 나간다.  적재·내리기는 블록 밖(드라이버 · C 트램펄린) | §2 |
| C 호출 | 집을 파일로 내리고(flush-8) · 부르고 · 되올린다(reload-8) — 공용 스텁 | §2-c · §12-c |
| EA | `lea` 한 방 · 항상 SIB · mod≠00 · **MEM 피연산자는 호스트 명령에 직접** | §3 |
| 상위 바이트 | 문제 없음 — AL..BH ↔ AL..BH 동일 인코딩 | §5 |

---

## 1. 고정 매핑 — 왜 «할당» 이 아닌가

x86-on-x86 이라 게스트와 호스트의 레지스터 어휘가 같다.  낮은 넷을 «같은 자리» 에 두면:

1. **바이트 레지스터가 동일 인코딩이다.**  게스트 색인 0~7(AL CL DL BL AH CH DH BH) = 호스트 색인 0~7.
   w=1 코드는 REX 없이 내고 답이 게스트 색인 그대로다.
2. **암묵 피연산자 명령이 공짜다.**  `mul/imul(1-op)/div/idiv`(RAX·RDX) · `cbw/cwd/cdq` ·
   `shl/… r/m, cl`(RCX) · `cmpxchg`(RAX) · `lahf/sahf` · `xlat`(RBX) · `loop/jcxz`(RCX) — 호스트 명령이 쓰는
   그 레지스터에 그 게스트 값이 이미 있다.
3. **할당기가 없다.**  «어느 게스트가 어느 호스트에» 가 상수라 이동·사이클 해소가 필요 없다.
4. **MEM 피연산자를 호스트 명령에 직접 싣는다** — `add ah, [rsi]` · `add [rsi], eax` (§3).

높은 넷(ESP EBP ESI EDI)은 게스트에 바이트 레지스터가 없으므로 R12~R15 에 두어도 잃는 것이 없다.

### 1-a. R12/R13/RBP 의 base 특례 — 항상 SIB · mod≠00

| 자리 | R12 (rm=100) | R13·RBP (rm=101) | 그 밖 |
|---|---|---|---|
| ModRM.reg · ModRM.rm(mod=11) · SIB.index | 균일 | 균일 | 균일 |
| ModRM.rm = 메모리 base, mod=00 | **SIB 강제** | **base 없음(disp32)** | 균일 |
| SIB.base, mod=00 | 균일 | **base 없음** | 균일 |
| SIB.base, mod=01/10 | 균일 | 균일 | 균일 |

문제는 «메모리 base 자리 + mod=00» 하나다.  게스트 레지스터가 base/index 자리에 오는 곳은 **EA `lea`
뿐**이므로 거기를 **항상 SIB + mod∈{01,10}** 으로 내면 R12~R15·RBP 가 전부 균일해진다 (`jit_emit.h` —
R12/R13/RBP 가 들어와도 길이가 안 변한다).  비용은 index 없는 폼의 SIB 1 B · disp 없는 폼의 disp8=0 1 B.

### 1-b. `JR_BASE` → RBP

RBX 가 게스트 EBX 의 집이므로 base 는 RBP 다.  REX 가 필요 없고(+0 B), 특례는 «mod=00 불가» 하나 —
레지스터 파일·칸·세그먼트 캐시 접근은 전부 `[rbp+disp8/32]`(mod=01/10)라 영향이 없다.  `[rbp]` 는
disp8=0 으로 +1 B.  RBP 는 SysV callee-saved 이고 빌드가 프레임 포인터를 쓰지 않는다.

### 1-c. 스크래치 — RSI · RDI · R8~R11

```
접근 꼬리      = RSI(lin → 호스트 포인터) · RDI(TLB 항목) · R11(임시)
calc 레인 var  = R8~R10  (넘치면 vcpu 칸 `lets[]` 스필)
```

쓰기 꼬리가 «gpa · 줄 · 표 base» 같은 값 셋을 동시에 들 수 있어야 해서 포인터 둘 외에 R11 이 하나 더
있다.  플래그 병합·적재 헬퍼(`je_flags_merge*` · `je_load_flags`)의 스크래치도 RSI·RDI 다.
RAX/RCX/RDX/RBX 는 게스트 것이라 스크래치로 쓰지 않는다.

---

## 2. 블록 ABI

블록은 프레임 없는 서브루틴이다.  집 여덟이 **산 채로 들어와 산 채로 나간다** — load-8(파일 → 집)은
블록에 들어가기 전, flush-8(집 → 파일)은 C 로 돌아온 뒤에 드라이버(`jit_driver.inc`)나 C 트램펄린이 한다.
callee-saved(RBX·RBP·R12~R15) 보존도 블록이 아니라 그 바깥 프레임이 한 번 진다.  이탈값은 EAX(집)가
아니라 **ESI** 에 싣는다 (DESIGN-CHAIN §6).

### 2-c. C 호출 — 앞뒤 괄호

C 함수는 SysV 라 caller-saved 집(RAX·RCX·RDX)을 깨고, 대부분의 헬퍼는 레지스터 파일을 읽고 쓴다.
그래서 번역 코드 안의 C 호출은 **flush-8 → call → reload-8** 로 감싼다.  이 괄호는 자리마다 내지 않고
공용 스텁(§12-c)에 한 벌 있다.  ★핫패스에 C 호출이 있으면 괄호 비용이 아니라 «호출이 거기 있는 것» 이
문제다 — 그 자리는 proc(DESIGN-PROC)이나 인라인으로 옮길 대상이다.

---

## 3. EA — `lea` 한 방 + MEM 피연산자 직접

base/index 가 이미 호스트 레지스터에 있으므로:

```
a32:  lea esi, [base + index*s + disp]           ; 항상 SIB, mod∈{01,10}
a16:  lea esi, [base + index] ; movzx esi, si    ; 16 비트 랩
```

`lea` 는 플래그를 안 건드린다.  접근 꼬리가 RSI 를 호스트 포인터로 만든 뒤, 명령 본문은 그것을 **메모리
피연산자로** 쓴다 — `op R, [rsi]` · `op [rsi], R` · `op [rsi], imm`.  값을 스크래치로 가져오는 적재와
나르는 규약이 없다.  값에 달린 주소(`ea + v`)는 `add esi, r` 한 줄이다 (a16 이면 `movzx` 다시).

### 3-a. 잔류 접근의 모양

```
[앞]   EA:  lea esi,[base+index*s+disp] (+movzx — a16)
       세그먼트 변환 (RSI/RDI)
       TLB 꼬리 (RSI·RDI·R11) → RSI = 호스트 포인터
       느린 길: 셸 → proc mem_get / mem_put_front (DESIGN-PROC §5 · §12)
op R?,[rsi] / op [rsi],R? / op [rsi],imm          ← 본문은 RSI/RDI 를 못 쓴다
[뒤]   STORE·RMW 만 — 느린 길이었으면 proc mem_put_back 이 커밋
```

- 느린 길의 값은 스크래치 칸에 받고 본문이 **거기에** 돈다(RSI = &스크래치).  STORE 는 읽기 없이 변환만,
  RMW 는 읽어 둔다, LOAD 는 읽는다.  읽기 판정은 «STORE 이고 RMW 가 아니면 쓰기 전용, 나머지는 읽는다» —
  `memf` 의 LOAD/STORE/ALURM/CMPTST 는 카테고리이지 «읽는가» 가 아니다 (`add r,[m]` · `cmp r,[m]` 도 읽는다).
- 명령 머리의 플래그 프롤로그(CF 프라임 · 플래그 올리기)는 언제나 앞 구멍보다 앞이다 — `je_load_flags`
  가 RSI 를 스크래치로 쓰므로 그 뒤에 포인터를 세워야 한다.
- **LEA 는 접근이 아니다** — 목적지 집에 `lea home,[homeB+homeI*s+disp]` 를 곧장 낸다.  플래그 무관.
- 블록 안에서 커밋 순서가 문제 되는 명령(`xchg es:[bx+81h], bh` — BH 가 EA 의 BX 일부)을 위해 느린 길은
  오프셋을 **한 번만** 센다.  쓰기 쪽이 파일에서 EA 를 다시 세면 다른 주소로 간다.

---

## 4. 레지스터 구멍과 REX 규칙

게스트 레지스터를 피연산자로 쓰는 코드는 «어느 호스트 레지스터냐» 를 구멍으로 두고 상수 매핑으로 답한다
(레시피 `JLINK_RCP_REG` · 필드 REG/RM/BASE/INDEX/OPREG).  답이 상수라 길이가 변하면 안 된다:

| 폭 | 내기 | 답의 정의역 | 이유 |
|---|---|---|---|
| **w=1** | **REX 없음** | 0~7 (AL..BH = 게스트 색인 그대로) | REX 가 있으면 4..7 이 SPL..DIL 이 된다 |
| **w=2/4** | **항상 REX**(0x40 포함) | 0~3 · 12~15 | 낮은 넷도 높은 넷도 같은 길이.  RSP(4)·RBP(5)는 답이 아니다 |

자리표시자는 w=1 이면 낮은 바이트, w≥2 면 R12~R15 다 (RBP 는 절대 자리표시자가 아니다).  패처는 REX 바이트를
통째로 다시 쓴다.

PUSHAD 류는 여덟이 전부 레지스터에 있으므로 그냥 여덟 push 다.

## 5. 상위 바이트 — 문제가 없다

AH/CH/DH/BH 는 호스트 AH/CH/DH/BH 다 (REX 없는 w=1 인코딩).  단 바이트 «쓰기» 를 REX 가 붙는 레지스터
(R8+)에서 하면 AH..BH 를 못 짚으므로 그 경로는 칸을 거친다.

---

## 12. 집의 상태 — `homes_live` · 이탈 · 스텁

집이 «사는 곳» 이 바뀌는 자리는 다섯이다:

1. **진입** — 집이 산 채로 들어온다 (load-8 은 드라이버/트램펄린).
2. **이탈** — 블록을 떠나는 모든 자리는 꼬리 프리미티브 넷(`je_epilogue` · `je_bail_if_fail` ·
   `je_bail_if_fail_flags` · `je_bail_if_selfmod`)으로 수렴하고, 넷 다 `je_exit_to_c` 로 끝난다.  집이 죽어
   있으면 reload-8 을 먼저 낸다 — flush-8 은 호출자가 한 번 한다.
3. **C 호출 괄호** — flush-8 → call → reload-8 (§2-c · §12-c).
4. **종결자** — 게스트 레지스터 쓰기(loop → ECX 집 · ret → ESP 집)는 집에, rip 계산은 스크래치에.
   집을 블록 경계 너머로 살려 둔다.
5. **SIGFPE** — 아래.

**`homes_live` — 굽기 시점의 비트 하나** (`jit_emit_t.homes_live`).  «지금 게스트 레지스터가 집(호스트
레지스터)에 사나, 파일에 사나».  블록 진입에서 참.  C 호출 괄호가 flush-8 뒤 거짓, reload-8 뒤 참.  이탈
프리미티브(`je_exit_to_c(e, homes_live)`)가 이 비트를 읽는다 — 블록은 집이 «산 채로» 나가야 하므로, 집이
죽어 있는 자리(C 호출 직후의 bail)에서 나가면 reload-8 을 먼저 낸다.  레지스터별 더티가 아니라 비트 하나라
블록 경계엔 언제나 같은 가정이 선다.

- **SIGFPE**: 트랩 순간 집은 호스트 레지스터(ucontext)에 산다 — 핸들러가 고정 매핑대로 여덟 greg 를
  `c->gpr[]` 로 옮긴 뒤 #MF 를 배달한다.
- **wrap** — 빠른 길 자체가 C 호출인 몸(문자열 런 벌크 · x87 mem 폼 · SIMD)은 몸 전체를 flush-8 / reload-8
  로 감싸고, 안에서는 파일이 정본이다 (`homes_live` = 0).
- 블록 코드는 `JIT_BLOCK_CODE_MAX` 에서 꼬리 몫을 남기고 쓴다.  명령이 넘쳐 되감으면 `e.overflow` 도
  되감는다.

### 12-b. 느린 길은 블록 밖 한 벌

메모리 접근의 느린 길은 블록마다 내지 않고 proc(`memslow.dsl`)으로 스텁 페이지에 한 벌 있다 — 자리는 셸
호출 한 줄이다 ([`DESIGN-PROC.md`](DESIGN-PROC.md) §5 · §12).  자리가 부르는 표는 vcpu 칸이고
`call [rbp + disp32]` **간접**이다: 블록은 위치 무관(청크가 서로 다른 mmap · 자유 빈 · memcpy)이라
`call rel32` 는 재배치 기구가 필요하다.

### 12-c. §call-stub — 블록 안 C 호출도 공용 스텁

목록 = `jit_stubs.inc` 의 X-매크로 (헬퍼 × ret).  방출기가 `JSTUB_<헬퍼>_<RET>` 이름을 쓰고 표가 그 이름을
내므로, ret 이 어긋나거나 줄이 빠지면 **컴파일이 깨진다**.  축 하나 더 = **homes**(진입 때 집이 살아
있나 — 살아 있으면 flush/reload, 죽어 있으면 파일이 이미 정본).  표는 `jit_vcpu_t.call_stub[]`.

```
자리:  [인자 → RSI · R11 · R10 · R8 · R9]    ; 집(RAX/RCX/RDX)이 아닌 스크래치만
       mov  edi, k                             ; bail 때의 부분 커밋 수 (VALUE 는 없다)
       call [rbp + JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_<헬퍼>_<RET>, homes))]
몸:    정렬 pad · [homes] flush-8 · rdi = c · rdx = r11 · rcx = r10 · call 헬퍼
       VALUE: 결과를 RSI 로 (reload-8 이 RAX 를 덮기 전)
       BAIL/GATE/FAULT: 판정 → 실패면 되감고 k 로 C 에 · 성공이면 [homes] reload-8 · ret
```

| ret | 판정 |
|---|---|
| VALUE | 없음 — 결과가 RSI |
| BAIL | `test al,al ; jnz` |
| GATE | `test eax,eax ; je` (3-상태) |
| FAULT | BAIL 모양 + 폴트 무장 |
| RAW | 인자·결과 손대지 않음, k 없음, flush/reload 없음 — wrap 몸(집 죽음) 전용 |
| SEGLOAD | 선택자는 스택으로(스크래치가 모자란다), 세그먼트 번호 RSI |
| INOUT | 포트 · 폭/방향 · 다음 명령 델타를 받아 «#GP 검사 → rip 전진 → I/O → rip 복원» 을 통째로 |

- RDX/RCX 는 **무조건** R11/R10 에서 채운다 — 스텁이 헬퍼마다 인자 수를 알 필요가 없다.
- INOUT 의 포트는 집이 살아 있으면 **집 RDX** 에서 읽는다 — 파일은 스텁의 flush «뒤» 에야 최신이다.

### 12-d. §x87-slow-stub — x87/SIMD 포인터의 느린 팔

`slow_stub[JIT_SLOWSTUB_X87 + wflags*2 + homes]` 16 벌 (`JIT_SLOWSTUB_N`).  자리 = `movabs rsi,jea ;
mov edi,k ; mov r11d,len ; call [rbp+…]`.  빠른 길(잔류 꼬리)과 느린 길(스텁)이 둘 다 **RSI = 포인터**로
끝나 한 자리에서 합류한다.
