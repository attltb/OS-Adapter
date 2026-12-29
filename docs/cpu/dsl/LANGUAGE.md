# DSL 언어 설명서

x86 명령의 **의미론**을 적는 언어다.  소스는 `src/guest/cpu/x86/jit/dsl/*.dsl`, 컴파일러는
`tools/dslc.py`(`tools/dslc/`).  한 소스에서 특수화마다 **proc 방출 함수**(C)가 나오고, 그것을 한 번
돌려 구운 호스트 루틴을 번역된 블록이 부른다.  의미론은 DSL 소스 한 곳에만 있다.

이 문서는 **언어 자체**다.  구조는 [`ARCHITECTURE.md`](ARCHITECTURE.md), proc 의 호출 규약과 산출물은
[`DESIGN-PROC.md`](DESIGN-PROC.md).

---

## 1. 파일 하나의 모양

```
include "prelude.dsl";                    // 공유 어휘를 끌어온다
const  TLB_MASK = 4095;                   // 이름 있는 빌드 상수
axis   segx { ES | CS | SS | DS | FS | GS }   // 축 — 특수화가 «어떤 값으로» 갈라지나
type   opnd<k: opnd_kind, w: width> = { … }    // 구멍 묶음(레코드)의 시그니처
family alu_rmw_fn(d, s) { add { d = d + s; } … }   // 니모닉 묶음 — 축의 한 종류
fn     operand<k, w>(o: opnd<k, w>) -> place<w> { … }   // 인라인으로 펴지는 함수
proc   alu2m_p<w: width, f: alu_rmw_fn>(dst: mem<w>, src: arg<1, w>) -> u64 opcall { … }
leaf   leaf_slow_get(off: u32, wsw: u32) -> u64 nofile;   // proc 이 부르는 C 함수의 선언
```

최상위에 오는 것은 이것뿐이다: `include` · `const` · `place` · `type` · `carrier` · `family` ·
`axis` · `fn` · `proc` · `leaf` (`parser.py` `program`).  `place` · `type` · `carrier` 선언은 헤더
(`places.dsl` · `types.dsl`)에 있다.

---

## 2. 축과 특수화

`proc`·`fn` 의 `<…>` 안에 있는 것이 **빌드 축**이다.  컴파일러가 축의 곱을 펴서 **특수화** 하나하나를
따로 검사하고 따로 코드를 낸다.

```
proc alu2m_p<w: width, f: alu_rmw_fn>(…) -> u64 opcall { … }
axis addr_size { A16 | A32 }
```

- `width` — 피연산자 폭 1·2·4 (proc 의 폭 축은 6·8 도 받는다 — 먼 포인터·m64).  `width{2|4}` 로 **좁힐 수
  있다**.  `<축이름>{A|B}` 는 그 축의 일부만 쓴다.
- family 를 축으로 받으면(`f: alu_rmw_fn`) 멤버 하나가 특수화 하나다.
- 축 값은 본문에서 `if k is REG { … }` · `is not` 로 가른다.  빌드 상수라 특수화마다 한쪽 팔만 남는다 —
  런타임 분기가 아니다.

> **없는 경우는 축의 부재로 말한다.**  바이트 폼이 없는 명령은 방어 코드가 아니라 `w: width{2|4}` 로
> 적는다.  그 특수화가 **생기지 않고**, 「없는 경우를 만나면?」이라는 물음 자체가 사라진다.

---

## 3. 자리 (place)

**자리 = 명령이 읽거나 쓰는 어딘가.**  값이 아니라 «어디» 다.

```
place dst = operand<dk, w>(o0);   // 자리를 하나 잡는다
d = shld(d, s, n);                // 읽기·쓰기가 여기서 «유도» 된다
```

읽기·쓰기를 **선언하지 않는다. 위치가 정한다**:

| 자리가 어디 오나 | 무슨 뜻 |
|---|---|
| 값 문맥 (`f(dst)`) | **읽기** |
| 대입 대상 (`dst = …`) | **쓰기** |
| `-> place<w>` 반환 | 자리 «자체» 를 넘긴다 (읽지 않는다) |

### 3.1 자원

선언된 자원은 [`places.dsl`](../../../src/guest/cpu/x86/jit/dsl/places.dsl) 에 있다:

```
place GPR<w>[reg_slot];                              // 레지스터 파일 — 폴트 없음
place HOLE<w>[imm_val] readonly;                     // 코드 «안» 의 값 — 쓸 수 없다
place MEM<w>[seg_num : offset] faulting;             // 게스트 메모리
place FAR<w>[seg_num : offset] faulting readonly;    // 먼 포인터 피연산자
place SEG<2>[reg_slot] faulting;                     // 선택자는 언제나 16 비트
```

- `<w>` 폭을 인수로 받는다 · `<2>` 그 폭으로 **굳었다** · `[T]` 첨자의 타입 — 「이 값이 여기 꽂힐 수 있나」
- `faulting` 만지면 폴트가 날 수 있다 · `readonly` 쓸 수 없다 · `volatile` 접근 자체가 부수효과라
  병합하면 안 된다.  `faulting` 이 **순서 계약**을 낳는다 — 폴트 가능한 접근의 순서는 게스트가 관측할 수
  있으므로 백엔드가 재배열하지 않는다.
- `GPR<w>` 의 색인 공간은 `w` 에 딸린다: `GPR<1>` = AL CL DL BL AH CH DH BH.

언어에 내장된 자원도 있다 (주소가 인코딩에 없어서 자리 자신이 안다):

| 자원 | 뜻 |
|---|---|
| `STK<w>[SS : SP]` | 스택 꼭대기 |
| `STR<w>[seg : SI<a>]` · `STR<w>[ES : DI<a>]` | 문자열 명령의 «움직이는 자리» — `advance <자리> by <식>;` 으로 전진 |
| `FLAG.CF` … · `FLAGS<w>` | EFLAGS 비트 하나 · EFLAGS 워드 |
| `IPVAL<w>` | 명령 포인터.  읽으면 다음 명령 주소, 쓰면 새 rip |
| `BRANCH<w>` | 분기 결과 자리 (rip = 진입 rip + 번역 시점 델타) |
| `HOST<w>[p]` · `TLB<1>[i]` · `KEEP<w>[i]` · `CPU<w>[필드]` · `DEV<w>[필드]` · `PHYS` | proc 전용 ([`DESIGN-PROC.md`](DESIGN-PROC.md) §4) |

### 3.2 첨자가 «둘» 인 자리 — 세그먼트

자리가 세그먼트에 의존하면 그 세그먼트도 첨자로 선다 — `STK<w>[SS : SP]` · `STR<w>[seg : SI<a>]` ·
`MEM<w>[seg : ea]`.  세그먼트의 출처는 둘이고 문법이 둘 다 받는다:

| | |
|---|---|
| **이름** — `ES` · `SS` | 의미론이 못박은 세그먼트 (STOS/SCAS 의 ES) |
| **`seg_num` 값** | 디코더가 정한 것 (기본 세그먼트 + 접두사).  proc 의 `seg` 역할 인자로 받는다 |

```
fn si_place<w: width, a: addr_size>(seg: seg_num) -> place<w> {
    return STR<w>[seg : SI<a>];
}
```

★**본문이 이름으로 부르는 것은 시그니처에 있어야 한다** — `si_place` 의 본문이 `seg` 를 부르므로
`seg` 가 인수다.  없으면 그 함수는 명시된 인수만으로 컴파일될 수 없다.

### 3.3 그 불변식의 범위 — 본문이 부르는 이름만이다

「구멍은 시그니처에 선다」는 **본문이 이름으로 부르는 것**에 대한 규칙이지, 「그 자리를 만지는 데 필요한
모든 것」에 대한 규칙이 아니다.  `MEM<w>[o.seg : o.ea]` 접근이 실제로 무엇으로 이루어지는가 — 오프셋
산술 · 세그먼트 변환 · TLB · 느린 길 — 는 언어가 아니라 번역기의 책임이다.  언어는 「이 피연산자는
메모리 자리이고, 만지면 폴트할 수 있고, 순서가 관측된다」까지만 말한다.

---

## 4. 구멍 (hole)

**구멍 = 인코딩이 정하는 값.**  DSL 은 그 «자리» 만 적고 값은 안 적는다.  구멍은 **시그니처에 선다** —
함수를 보면 그 함수가 필요로 하는 구멍이 전부 보인다.

```
type opnd<k: opnd_kind, w: width> = {
    reg: reg_slot   if k is REG,
    imm: imm_val<w> if k is IMM,
    seg: seg_num    if k is MEM,
    ea:  offset     if k is MEM,
}
fn operand<k: opnd_kind, w: width>(o: opnd<k, w>) -> place<w> {
    if k is REG { return GPR<w>[o.reg];        }
    if k is MEM { return MEM<w>[o.seg : o.ea]; }
    if k is IMM { return HOLE<w>[o.imm];       }
}
```

- **레코드** — 구멍 묶음.  필드에 `if <가드>` 를 달면 그 특수화에만 있다.  가드는 빌드 상수만 보므로
  특수화가 정해지는 순간 구멍의 유무가 정해진다.  없는 구멍을 쓰면 그 특수화에서 거절한다.
- `_` 는 「이 피연산자는 있지만 안 만진다」 — 위치가 곧 피연산자 번호라 성긴 명령에 빈 자리를 적는다.
- proc 의 «역할 인자»(`mem<w>` · `reg<w>` · `arg<N, w>` …)는 이 레코드의 줄임이다 ([`DESIGN-PROC.md`](DESIGN-PROC.md) §1).

### 4.1 구멍 타입

[`types.dsl`](../../../src/guest/cpu/x86/jit/dsl/types.dsl) 이 전부를 선언한다:

```
type reg_slot = int;               // 자원을 «고르는» 색인
type seg_num  = int;               // 어느 세그먼트인가
type imm_val<w: width> = int<w>;   // 코드 «안» 의 값
type disp_val = int;  type shift_amt = int;
type offset;                       // ★불투명 — `=` 가 없다는 것이 곧 「안을 안 본다」
```

- `int` 는 번역 시점에 채워지는 수, `int<w>` 는 폭을 인수로 받는 수.
- **newtype 이지 별칭이 아니다.**  `reg_slot` 과 `disp_val` 은 표현이 둘 다 `int` 지만 다른 타입이라
  `GPR<w>[변위]` 가 거절된다.  `reg_slot`·`imm_val` 은 산술 피연산자도 아니다.
- `offset` 은 DSL 에게 불투명하다 — 들여다보지도, 그 값으로 분기하지도 않는다.  `MEM`/`FAR` 의 둘째
  첨자로 넘기는 데만 쓴다.  열린 연산은 «값에 달린 주소» 의 `offset + val` 하나다 (§5.2).

### 4.2 그릇 (carrier)

`carrier` 는 «이 타입이 C 쪽에 무엇으로 실려 오나» 다.  DSL 본문은 안 본다 — 컴파일러가 C 와 통신하려고
쓰는 정보이고, `dsl_sigvocab.inc` 의 번호와 배치가 여기서 나온다.

```
carrier reg_slot = u8;   carrier seg_num = u8;   carrier imm_val = u32;   …
carrier offset = { base: reg_slot? = 0xFF, index: reg_slot? = 0xFF,
                   shift: shift_amt, disp: disp_val, a32: bool };
```

- `?` 는 「없을 수 있다」이고 센티넬을 함께 적는다 (레지스터 0 은 EAX 라 0 을 «없음» 으로 못 쓴다).
- 배치는 **빽빽하다**(정렬 없음) — 오프셋이 선언에서 산술로 나오고, 읽는 쪽은 `memcpy`.  크기 표는
  `layout.py` `PRIM_SIZE` 한 곳뿐이다.  `_` 인수는 0 바이트를 차지하되 번호는 민다.

---

## 5. 계산과 플래그

`family` 가 니모닉 묶음이다.  멤버 하나가 한 니모닉이고, 본문이 그 의미다.  멤버는 **자리**를 받는다 —
값이 아니라.

```
family alu_rmw_fn(d, s) {
    add  { d = d + s; }
    adc  { d = addc(d, s, FLAG.CF); }
    and  { d = d & s;   FLAG.AF = undef(0); }
}
```

플래그는 **연산에서 유도된다** — `add` 가 CF 를 낸다고 따로 안 적는다 (`check.py` `PRIMS` 표).
유도되지 않는 것만 적는다.  `undef` 는 「아키텍처가 정의하지 않는다」는 1급 어휘이고, `undef(v)` 는 우리가
내는 값(실리콘과 같은 값)을 함께 적는다 — 대입과 오라클 마스크가 같은 텍스트에서 나온다.
값은 안 남기고 플래그만 내는 것은 `flags(d - s)` 다.

## 5.1 지역 값 · 산술 · 분기

- **`let` 은 한 번 정해지는 값, `var` 는 흐르는 값**이다.  둘 다 자리가 아니라 스크래치다.
- **`if` 의 조건이 빌드 상수면 분기가 «풀린다»** — 안 taken 인 팔은 그 특수화에 아예 없다.
  상수가 아니면 런타임 분기(`jcc`)가 된다.
- 조건 합성은 낱말 `and` / `or` 로 쓴다.  `&&`/`||` 는 없다 — 비트 연산(`&`/`|`)과 글자가 달라야 «비트를
  섞는 것» 과 «조건을 잇는 것» 이 갈린다.  `and`/`or` 는 키워드가 아니라 이항 연산자 자리에서만 그렇게
  읽는 **문맥 키워드**다 (둘 다 x86 니모닉이라 family 멤버 이름과 부딪힌다).
- 비교(`==` `<=` …)는 조건 자리에서만 쓴다.
- **멤버 본문의 산술은 프리미티브다** — family 멤버 안의 `d = d + s` 는 ADD 그 자체라 플래그를 낸다.
  proc 몸의 `fl = (fl & ~m) | …` 는 값 계산일 뿐이라 플래그가 없다.  플래그의 폭은 자리의 폭이다.
- `var v = <자리>;` 의 `v` 는 그 자리의 폭을 물려받는다.  좁은 자리를 읽은 값은 산술 폭(32)으로 0 확장된다.

### 모드를 «묻는다»

| 그 모드가 | 누가 처리하나 |
|---|---|
| **블록 캐시 키에 있다** (CR0.PE) | 문맥 축 `pe` 로 굽는다 — 본문의 `pe()` 가 빌드 상수로 접힌다 |
| **키에 없다** (CPL · IOPL · CR4.VME …) | 한 블록 안에서도 변하므로 본문이 직접 묻는다 — `cpl()` · `iopl()` · `vme()` |

필드 읽기 프리미티브(`seg_base()` · `seg_limit()` · `seg_attr()` · `cr0()` · `rflags()` · `a20()` …)는
C 호출이 아니라 `[rbp + 상수]` 읽기로 인라인된다.

### 이름 있는 비트 — `const`

`const CF = 0x000001;` — 빌드 상수다.  `flagbits.dsl` 이 EFLAGS 비트 이름을 이 꼴로 들고 있다.

---

## 5.2 의미론 — 무엇이 «효과» 인가

> **함수는 «계산» 한다.  코드는 «자리에 대입할 때» 난다.**

| | | |
|---|---|---|
| ① | **자리 읽기** (`place` → `val`) | **효과다.**  그 줄에서 일어나고 순서가 있다 |
| ② | **`val` 산술** (`val` ⊗ `val` → `val`) | **순수하다** |
| ③ | **자리 쓰기** (`val` → `place`) | **효과다.**  이때 ②가 풀려 코드가 된다 |

- ①이 효과인 이유: 읽기를 순수로 두면 읽기가 쓰기를 넘어 떠다닐 수 있다.  `XADD [BX+d],BH` 처럼 원천
  쓰기가 목적지 EA 의 base 레지스터를 바꾸는 명령에서, 목적지를 «나중에 다시 읽으면» 다른 주소로 쓴다.
  ∴ `val` 은 자기가 읽은 자리의 «그 시점 값» 이다.
- `let` = **실물화 지점** — 이름이 붙은 것은 한 번만 계산된다.  이름 없는 식은 대입 지점(③)에서 풀린다.
  자동 CSE 는 하지 않는다: 코드가 어디서 나는지는 저자가 `let` 으로 정한다.
- `faulting` 자리의 읽기는 지연 대상이 아니다 — 폴트가 언제 나느냐가 관측 가능하다.
- `val` 의 «모양» 은 축의 함수다.  런타임인 것은 «값» 뿐이다.

### 값에 달린 주소 — `MEM<w>[seg : ea + v]`

주소가 다른 피연산자의 **런타임 값**에 달린 명령(BT 계열의 `mem, reg` 폼 · XLAT)을 위한 표기다.
`offset + val` 의 결과는 다시 `offset` 이라 꽂힐 수 있는 자리가 `MEM`/`FAR` 의 둘째 첨자 그대로다.

```
let bd = …;                               // 런타임 값
place tgt = MEM<w>[o.seg : o.ea + bd];    // val 이 «자리의 주소» 에 들어간다
```

- 받는 덧셈은 **둘째 첨자의 맨 바깥 `+` 하나**이고 더하는 쪽은 **이름**이어야 한다 — 그 값이 사는
  레지스터를 구멍의 상수 바인딩이 든다.  `-` · 비트 연산 · `offset + offset` · `offset + <빌드 상수>`
  (빌드 상수는 `disp` 칸에 접힌다) · 세그먼트 자리의 덧셈은 거절한다 (`check.py` · `embackend.py`).
- 덧셈 레지스터의 생존 조건은 [`ARCHITECTURE.md`](ARCHITECTURE.md) §4-a.

### `let` 이 사는 곳

지역 값은 호스트 레지스터에 앉고, 넘치면 **vcpu 로컬 칸**이 받는다 — `jit_vcpu_t.lets[JIT_LET_N]`
(`jit_engine.h`), 짚는 법 `JIT_LET_DISP(i)` = `[rbp + 음수 disp8]`.  칸이 `cpu` 구조체 «앞» 에 있어 변위가
disp8 로 닿고 재배치가 없다.  상한은 `JIT_LET_N` 하나가 정본이다.  무엇을 칸으로 보내는가는 언어 규칙이
아니라 컴파일러의 배정이다.

---

## 5.3 `trace(…)` — 디버깅 문

```
trace(n, i);
```

**아키텍처 효과가 없는 로그 줄**이다.  생성물에 C 호출 `jit_dsl_trace` 가 심긴다.

- 인수는 값(`val`)·빌드 상수만, 셋까지 (규약 레지스터 RCX·R8·R9).  자리는 못 준다 — 자리 읽기는 계약을
  바꾼다.  `let` 으로 먼저 읽어 값을 준다.
- 호스트 플래그와 caller-saved 전부를 대피·복원한다 — trace 를 넣었다고 동작이 바뀌면 안 된다.
- 런타임 스위치는 `JIT_DSL_TRACE=<파일>` 하나 — 없으면 아무것도 안 적는다.  소스에 줄이 있는 것 자체가
  스위치다: 넣고, 잡으면 뺀다.

---

## 5.4 종결자 둘 — `done;` 과 `again;`

자리 레인 proc 몸의 한 경로는 둘 중 하나로 끝난다:

| | 뜻 |
|---|---|
| `done;` | 이 명령이 **끝났다** — 번역기가 rip 을 다음 명령으로 올린다 |
| `again;` | 이 명령은 **아직 안 끝났다** — 상태는 정합하고 rip 은 그대로.  같은 명령을 다시 |

`again` 은 REP 를 위해 있다.  실기는 REP 를 「원소 하나(또는 한 묶음) · CX 감산 · rip 그대로」의 되풀이로
돌고 그 사이에 인터럽트·#DB 를 받는다.  `again` 의 되돌기는 초인종(`g_interp_exit` · `__pic_irq_dirty`)이나
TF 를 보고, 울렸으면 깨끗하게 블록을 나가 경계가 IRQ·#DB 를 배달한 뒤 같은 rip 으로 돌아온다.  VM 폴백이
아니다.

```
proc stos_run_p<w: width, a: addr_size, f: move_fn>() -> u64 opcall {
    place dst = di_place<w, a>();
    place src = fixed<w>(0);
    place cx  = fixed_a<a>(1);                 // CX / ECX — 폭이 주소 크기다
    if cx == 0 { done; }
    var n = 0;
    if !FLAG.DF and !FLAG.TF {
        if cx > SHORT_REP_BYTES / w {          // §short-rep — 긴 런만 C 벌크
            token t = elems((dst), cx);        // 런의 «핸들»
            n = bulk_run(f, t, w);             // 실제로 접은 수 — 0 일 수 있다
            advance dst by n * w;
        }
    }
    if n == 0 {                                // 못 접었다 · 짧다 · 뒤로 간다 · 단일 스텝 → 원소 하나
        f(dst, src);
        pace_rep(EV_REP_STOS);                 // 원소 하나의 페이서 청구
        if FLAG.DF { advance dst by -w; } else { advance dst by w; }
        n = 1;
    }
    cx = cx - n;
    if cx == 0 { done; } else { again; }
}
```

- `token t = elems((자리, …), 요청)` 은 런의 핸들이고 `n = bulk_run(f, t, ±w[, cont])` 가 측정과 실행을
  함께 한다.  결과는 **실제로 접은 수**이고 요청보다 짧거나 0 일 수 있다 (페이지 끝 · MMIO · 쓰기 감시 ·
  정렬 · 주소 크기 랩).  경계·랩을 토큰 쪽이 소유하므로 본문은 n ≥ 0 이면 무엇이든 옳아야 한다.
- REPE/REPNE(CMPS/SCAS)는 넷째 인수 `cont`(1 = ZF 인 동안 · 0 = ZF 가 아닌 동안)를 준다.  REP 종류는
  인코딩의 사실이라 **축** `rep_kind { RE | RNE }` 이다.
- `fixed_a<a>(r)` 는 `fixed<w>(r)` 의 짝 — 폭이 데이터 폭이 아니라 주소 크기다.
- **§short-rep** (2026-12-15) — REP 런 다섯(MOVS · STOS · LODS · CMPS · SCAS)은 `cx > SHORT_REP_BYTES / w` 일 때만 `bulk_run`(C 겹)을 부른다.
  짧은 런은 펼친 원소가 proc 안에서 끝까지 간다 (CMPS/SCAS 는 단마다 ZF 끝 조건): 원소 접근은 인라인 창 접근이고 `again` 은 proc 안의 몸 머리로
  되돈다 (블록은 `call rel32` 하나 그대로 · GPR 만 쓴다).  긴 런은 예전대로 C 벌크가 호스트 memcpy 로 간다.
- `pace_rep(ev);` — 원소 하나의 REP 비용을 페이서 예산(`cyc_left`)에서 뺀다.  `ev` = 빌드 상수
  (`CPU_EV_REP_INS` 부터의 순번 — MOVS 2 · STOS 3 · LODS 4 · CMPS 5 · SCAS 6).  값은 런타임 칸 `g_pace_rep_neg[ev]` 에서 읽고
  (페이서 꺼짐 = 0) `lea` 라 호스트 플래그를 안 깬다.  C 벌크의 `rep_paced` 와 같은 값이다.

**rip 의 끝 셋** — 계약이 proc 마다 낸다: `advances_rip` = `done` 에 닿았고 rip 자리에 안 썼다 ·
`sets_rip` = `BRANCH`/`IPVAL` 에 썼다 · `repeats` = `again` 이 있다.  셋 다 거짓이면 끝까지 못 가는 proc
이다(모든 경로가 `raise`).  JIT 은 이 셋에서 «블록이 여기서 끝나나» 를 유도한다.

---

## 6. `include`

헤더의 «어휘» 를 끌어온다 — `axis` · `type` · `place` · `const` · `fn` · `family` · `carrier`.

- **문자열 붙이기가 아니다.**  포함된 파일을 따로 파싱해 AST 를 합치므로 에러가 제 파일·줄을 가리킨다.
- 같은 파일을 두 번 포함해도 한 번만 합친다.  순환은 거절한다.
- **자리 레인 proc 은 헤더에 못 온다** — 두 파일이 같은 proc 을 내면 어느 산출물의 것인지 흐려진다.

| 파일 | 무엇 |
|---|---|
| `types.dsl` | 구멍 타입과 그릇 전부 |
| `places.dsl` | 선언된 자원 (`types.dsl` · `flagbits.dsl` 을 끌어온다) |
| `flagbits.dsl` | EFLAGS 비트 이름 (`const`) |
| `prelude.dsl` | 피연산자 어휘 — `opnd_kind` 축 · `opnd` 레코드 · `operand` (`places.dsl` 을 끌어온다) |

시그니처 어휘(`dsl_sigvocab.inc`)의 소유자는 `types.dsl` + `prelude.dsl` 둘이다 — 족마다 include 가 달라
족별로 번호를 매기면 같은 이름이 다른 번호가 된다.

---

## 7. 왜 이렇게 생겼나 — 붙잡고 있는 규칙 넷

**① 뜻이 다르면 표기도 다르다.**  `let` 은 한 번 정해지는 값, `var` 는 흐르는 값.  `is not` 은 축 값
판별이지 불리언 부정이 아니라서 `!` 를 안 쓴다.

**② 같은 사실을 두 곳에 적지 않는다.**  두 출처는 언젠가 갈리고, 갈려도 대개 조용하다.

**③ 거절이 침묵보다 낫다.**  모르는 것을 만나면 멈춘다 — 계약 없는 `leaf`, 타입 어휘로 못 적는 효과
(`unmodeled`), 없는 구멍.

**④ 규칙은 «자리» 에 붙이고 사람이 다시 적지 않는다.**  읽기·쓰기가 위치에서, 플래그가 연산에서, 폴트
순서가 `faulting` 에서 나오는 것이 전부 같은 규칙이다.

---

## 8. 산출물

족마다 `build/dsl_<족>_emit.inc` 하나 (Makefile `DSL_*_EMIT`):

- 특수화마다 방출 함수 `int fn(jit_emit_t *e)` — `je_*` 인코더 호출의 나열.
- 족마다 표 `g_dsl_proc_<이름>[]` · 색인 `DSL_PROC_<이름>_IDX(축…, pe)` · 개수 `DSL_PROC_<이름>_N`.
- 굽기와 호출 규약은 [`DESIGN-PROC.md`](DESIGN-PROC.md) §3.
