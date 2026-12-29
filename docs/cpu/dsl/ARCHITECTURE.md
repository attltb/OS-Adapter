# 도안서 — DSL 코드에서 JIT 블록까지

> 언어 자체(문법·어휘·규칙)는 [`LANGUAGE.md`](LANGUAGE.md).  이 문서는 **구조**다.
> 메커니즘별 설계: [`DESIGN-PROC.md`](DESIGN-PROC.md)(proc · 메모리 느린 길 · 장치 직행) ·
> [`DESIGN-RESIDENCY.md`](DESIGN-RESIDENCY.md)(게스트 레지스터의 호스트 «집») ·
> [`DESIGN-CHAIN.md`](DESIGN-CHAIN.md)(블록 사이 — 드라이버 · 직접 엣지).
> 손으로 쓰는 방출기(번역기 C 단계)는 DSL 이 아니라 **jem** 이다 —
> [`../DESIGN-JIT-EMIT-C.md`](../DESIGN-JIT-EMIT-C.md).  dslc 와 jem 은 층이 달라 도구를 나누지 않는다.

---

## 1. 한 장

시간축이 셋이다 — 빌드(`make`) · 굽기(부팅 때 또는 처음 쓰일 때) · 실행.

```
[빌드]   src/guest/cpu/x86/jit/dsl/*.dsl ──tools/dslc.py──▶ build/dsl_<족>_emit.inc   (proc 방출 함수 + 색인 표)
                                                        ▶ build/dsl_sigvocab.inc      (그릇·필드 번호)
                                                        ▶ build/dsl_mono.checked      (§dsl-mono 게이트)
[굽기]   방출 함수(jit_emit_t *e) 를 한 번 돌려 → 스텁 페이지(RWX)에 호스트 루틴 한 벌
[실행]   번역된 블록이 `call [rbp + disp]` (셸 경유) 로 그 루틴을 부른다
```

- **dslc** = `tools/dslc/` — `parser.py` → `check.py`(검사기: 계약 유도) → `embackend.py`
  (`calc.py` 의 calc 레인 · `proc.py` 의 proc 레인 · `runshape.py`) · `mono.py`(단일화) ·
  `layout.py`(그릇 배치) · `sigvocab.py`.  검사가 실패하면 빌드가 멈춘다.
- 산출물은 C 다.  `jit.c` 가 `#include "dsl_*_emit.inc"` 로 들인다.  생성물 안의 방출 함수는
  `je_*` 인코더 호출의 나열이고, 굽는 쪽이 그것을 `jit_emit_t` 버퍼에 돌린다.
- 특수화 하나 = 방출 함수 하나.  족마다 `g_dsl_proc_<이름>[]` 표와 색인 매크로
  `DSL_PROC_<이름>_IDX(축…, pe)` · 개수 `DSL_PROC_<이름>_N` 이 나온다.  **`pe` 는 언제나 마지막 축**이다
  (문맥 특수화, §3).
- 굽는 자리:
  - 메모리 느린 길(`memslow.dsl` — `mem_get` · `mem_put_front` · `mem_put_back` · `mem_dev*`)과 셸 —
    `jit_build_procs()` 가 부팅에 전부.
  - 블록이 부르는 proc(`far_pm` · `seg_pm` · `seg_v86` …) — `jit_build_op_procs()` 가 부팅에,
    주소는 `g_jit_op_proc[DSL_OPPROC_<이름>_BASE + DSL_PROC_<이름>_IDX(…)]` → vcpu `op_proc[]`.
  - 자리 레인 proc(명령 하나의 의미 — `alu2m_p` · `stos_run_p` …) — 처음 쓰일 때 굽는다(§stkproc·
    §opproc «지연 굽기»).  노브가 낼 코드를 바꾸면 `jit_stkproc_invalidate()` 가 캐시를 비운다.

## 2. 층과 불변식

| 층 | 입력 → 출력 | 불변식 |
|---|---|---|
| **언어** | — | 호스트 레지스터·바이트·오프셋 어휘가 없다.  자원(자리)과 논리만 |
| **DSL 코드** | — | 사본이 하나.  같은 의미를 두 곳에 적지 않는다 |
| **dslc** | DSL → 방출 함수 | 축을 굽고 계약을 **본문에서 유도**한다.  호스트 레지스터를 아는 유일한 층 |
| **굽기** | 방출 함수 → 호스트 루틴 | 부팅/지연 한 번.  루틴 안에는 번역 시점 구멍이 없다 — 번역 시점 값은 굽기 열쇠(축)가 되거나 셸이 런타임 인자로 넘긴다 |
| **번역기** | 게스트 바이트 → 블록 | 디코더가 특수화를 고르고 셸 호출 자리를 낸다 (방출기는 jem 생성물) |

## 3. 시점 — 무엇이 «언제» 정해지나

| 시점 | 무엇 | 누가 |
|---|---|---|
| **빌드** | 축 — 폭 `w` · family 멤버 `f` · 피연산자 종류 · 주소 크기 · 세그먼트(굽기 열쇠) … | dslc 가 축의 곱을 펴서 특수화마다 방출 함수 하나 |
| **문맥** | `pe` (CR0.PE) — 블록 캐시 키의 모드 워드에 있는 것 | 특수화의 마지막 축.  본문의 `pe()` 가 빌드 상수로 접힌다 |
| **번역** | 즉치 · EA 오프셋 · 레지스터 번호 · 다음 명령 주소 | 셸 호출 자리가 런타임 인자(RSI · vcpu `parg[]`)로 넘기거나, 굽기 열쇠면 표 칸을 고른다 |
| **실행** | 게스트 레지스터·메모리 값 · CPL · IOPL · … | 루틴이 읽는다 (집 레지스터 · `[rbp+disp]`) |

★축은 «값을 바꾸면 명령열이 바뀌는 것» 이다.  축의 곱이 특수화 수이므로 축 하나를 더하면
그 족의 루틴 수가 곱으로 는다 — 축은 `mono.py` 가 단일화한 뒤 열거되며(`§dsl-mono` — 트리 전체에서
`<>` 가 남지 않는가), 그 게이트를 통과하면 백엔드는 «컴파일 인자» 를 몰라도 된다.

## 4. 계약 = 본문에서 유도된다

검사기가 본문에서 계약을 유도하고 백엔드가 그것을 읽는다 — 손으로 적는 절이 아니다.

| 유도되는 것 | 뜻 |
|---|---|
| `reads` · `writes` · 접근 R/W/RW | 자리가 값 문맥이냐 대입 대상이냐 (LANGUAGE §3) |
| `may_fault` · `raises` 의 **순서** | `faulting` 자리 · `raise` — 백엔드가 재배열·제거하면 안 된다 |
| 플래그 — 유도 · 보존 · `undef` | 연산자/프리미티브 표(`check.py` `PRIMS`)에서 |
| rip 의 끝 — `advances_rip` · `sets_rip` · `repeats` | `done` / `IPVAL`·`BRANCH` 쓰기 / `again` (LANGUAGE §5.4) |

★타입 어휘로 못 적는 효과는 떨어뜨리지 않고 **거절**한다 (`unmodeled(tag)`).

## 4-a. 호스트 레지스터 규약

계약(타입)에는 «어느 호스트 레지스터에 냈나» 가 없다.  그래서 그 자리는 루틴마다 달라서는 안 되고
전역으로 한 번 정해진다.  정본 = [`DESIGN-RESIDENCY.md`](DESIGN-RESIDENCY.md) §0 · `jit_regdisp.inc`
(`g_jit_reg_home`).

| 역할 | 레지스터 | 비고 |
|---|---|---|
| vcpu 포인터 (`JR_BASE`) | **RBP** | 콜리-세이브라 C 호출을 건넌다.  vcpu 칸은 전부 `[rbp + disp]` |
| **게스트의 집** | `RAX` `RCX` `RDX` `RBX` · `R12` `R13` `R14` `R15` | EAX ECX EDX EBX · ESP EBP ESI EDI.  명령 경계에서 게스트 GPR 은 언제나 여기 산다.  집은 스크래치가 아니다 — 깨는 코드(proc 의 빌림 · C 호출 괄호)가 대피·복구를 진다 |
| calc 레인 값 / 임시 | `RSI` / `RDI` `R11` | `calc.py` `RES_VAL`·`RES_TMP` |
| calc 레인 지역 (`var`) | `R8`–`R10` | `RES_VARS`.  넘치면 vcpu 칸 `lets[]`(`JIT_LET_DISP(i)`, `JIT_LET_N`)로 스필 |
| 접근 꼬리 | `RSI`(lin → 호스트 포인터) · `RDI`(TLB 항목) · `R11` | DESIGN-RESIDENCY §1-c |
| proc | 값 `RDI` · 임시 `R11` `R8` · 지역 `R9` `R10` → 빌린 집 | DESIGN-PROC §2 |
| **값에 달린 주소**의 덧셈 | 지역 변수 레지스터 하나 | `MEM<w>[seg : ea + v]` 의 `v` (LANGUAGE §5.2).  구멍의 상수 바인딩이 그 «번호» 를 든다 |
| C 함수 호출 | SysV (`RDI`=c, `RSI` `RDX` `RCX` `R8` `R9`, 결과 `RAX`) | 번역 코드 안의 C 호출은 공용 스텁(`jit_stubs.inc`, DESIGN-RESIDENCY §12-c)을 거친다 |

★**값에 달린 주소의 성립 조건** — 덧셈 레지스터는 calc 레인이 만들고 주소를 세우는 쪽이 쓴다.
그래서 만든 시점부터 `add` 까지 살아 있어야 한다: ① 덧셈 레지스터는 `R8`–`R11` 중 하나 ② EA 머리는
C 호출을 안 낸다 ③ EA 머리·접근 꼬리가 `R8`–`R11` 을 안 건드린다(RSI/RDI 만 쓴다).  ②가 유일한 약한
고리다 — EA 머리에 C 호출이 생기면 덧셈 레지스터가 조용히 날아가고 «세그먼트 경계 근처에서만 주소가
틀리다» 로 나타난다.  접근의 느린 길은 주소가 만들어진 «뒤» 라 무관하다.

## 5. 메모리 접근 — 빠른 길과 느린 길은 «쌍» 이다

```
접근 = 빠른 길( EA 머리 → 세그먼트 → TLB 꼬리 → [rsi] )  ‖  느린 길( proc mem_get / mem_put_* )
```

두 갈래가 같은 결과를 낸다.  빠른 길의 어느 판정이 실패해도 같은 느린 길로 간다.  쌍은 접근 경계에만
있고 **DSL 표면에 안 올라온다** — `alu2m_p` 가 보는 것은 «폭 `w` 의 `mem` 자리, 폴트할 수 있다» 뿐이다.
느린 길과 장치 직행은 [`DESIGN-PROC.md`](DESIGN-PROC.md) §5 · §12 · §14 · §15.

## 6. 모드는 블록 키다

블록 키 = (gpa · 모드 워드 · 진입 rip).  모드가 바뀌면 블록이 버려지는 게 아니라 다른 엔트리에 미스해
실모드 블록과 PM 블록이 공존한다.  그래서 키에 있는 모드는 번역 시점 상수이고 축이 된다 — proc 의
`pe` 축이 그것이다.  키에 없는 것(CPL · IOPL · CR4.VME …)은 한 블록 안에서도 변하므로
본문이 런타임에 묻는다 (`cpl()` · `iopl()` · `vme()` …).

## 7. 어휘집

| 말 | 뜻 |
|---|---|
| **축** | 꺾쇠 `<…>` 의 빌드 인자.  값을 바꾸면 명령열이 바뀐다 |
| **특수화** | 축 값 한 조합.  방출 함수 하나 = 구워진 루틴 하나 |
| **proc** | DSL 로 쓰고 호스트 루틴으로 구워지는 «겹».  [`DESIGN-PROC.md`](DESIGN-PROC.md) |
| **자리 레인 proc** | `proc 이름_p<…>(역할 인자) -> u64 opcall` — 명령 하나의 의미.  몸이 자리(place)를 쓴다 |
| **셸** | 블록과 proc 사이의 공용 루틴 — k 적기 · 부르는 쪽 var 대피 · 상태 판정 · bail |
| **잎 (leaf)** | proc 이 부르는 C 함수.  계약(`nofile` · `file` · `device`)을 선언해야 부를 수 있다 |
| **집** | 게스트 GPR 이 사는 호스트 레지스터 (§4-a) |
| **굽기 열쇠** | 번역 시점 값인데 셸이 넘기지 않고 표 칸 선택으로 쓰는 것 (세그먼트 · 레지스터 번호) |
| **그릇 (carrier)** | 소괄호 인자가 C 쪽에 실려 오는 모양 — `types.dsl` 의 `carrier` (LANGUAGE §4.2) |
