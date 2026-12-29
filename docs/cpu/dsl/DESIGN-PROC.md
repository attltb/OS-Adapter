# DESIGN-PROC — `proc`: DSL 로 쓰는 «겹»

> 구조 속 자리는 [`ARCHITECTURE.md`](ARCHITECTURE.md), 언어는 [`LANGUAGE.md`](LANGUAGE.md),
> 집·스크래치 규약은 [`DESIGN-RESIDENCY.md`](DESIGN-RESIDENCY.md).
> 컴파일러 쪽: `tools/dslc/proc.py`(proc 레인) · `embackend.py` `emit_proc_specs` · `emit_opproc_specs`.

## 0. 한 장

`proc` 은 **DSL 로 쓰고 호스트 루틴으로 구워지는 겹**이다.  축의 곱마다 한 벌이 구워지고(부팅 때 또는
처음 쓰일 때), 번역된 블록이나 다른 proc 이 **집(게스트 레지스터의 호스트 자리)을 깨지 않는 규약**으로
부른다.  C 겹과 달리 호출이 집 여덟을 파일로 내리지 않는다 — 비용은 `call/ret` 와 빌린 레지스터의 대피뿐이다.

고객:
- **메모리 접근의 느린 길** — `memslow.dsl` 의 `mem_get` · `mem_put_front` · `mem_put_back` · `mem_dev` (§5 · §12 · §14).
- **명령 하나의 의미** — 자리 레인 proc `*_p` (alu2 · unary · div · string · strio · stack · segload · frame ·
  bcd · sysflag · sysdesc · flow).
- **블록·proc 이 부르는 큰 몸** — `far_pm` · `seg_pm` · `seg_v86` (§16).

C 에 남는 것은 잎(leaf)이다 — 페이지 워크 · 장치 읽기/쓰기 · 정본 깔때기 · 폴트 기록.

## 1. 언어 — 최상위 `proc` · `leaf`

```
proc mem_get<w: width{1|2|4|6|8}, seg: segx, wr: wrx>(lin: u32) -> u64 { … }          // 값 proc
proc alu2m_p<w: width, f: alu_rmw_fn>(dst: mem<w>, src: arg<1, w>) -> u64 opcall { … } // 자리 레인 proc
leaf leaf_slow_get(off: u32, wsw: u32) -> u64 nofile;
```

- `<…>` 는 **빌드 축** — 축의 곱마다 한 벌.  문맥 `pe` 가 마지막 축으로 붙는다 (`DSL_PROC_<이름>_IDX(…, pe)`).
  proc 의 폭 축만 6·8 을 받는다 (먼 포인터 · m64).
- ★**소괄호 인자의 뜻**: proc 은 축으로 구워지면 한 벌이라 안에 번역 시점 구멍이 없다.  그래서 `(…)` 는
  **호출 규약으로 레지스터에 실려 오는 진짜 런타임 값**이고, 그 값으로 분기하는 것이 정상이다.
- **값 proc** — 인자는 값(`u32` · `u64` · `ptr` …), 반환은 값 하나 또는 없음.  속성:
  `direct`(셸 없이 부른다 — 실패·폴트·join·잎 호출 금지) · `device`(게스트 상태를 안 만진다 — `DEV<w>[…]`
  만) · `opcall`(블록/자리 레인이 셸로 부른다) · `flagsafe`(`opcall` 전용 — 부르는 쪽이 머리의 플래그
  병합을 뺄 근거).  `device` 와 `direct`, `opcall` 과 `device`/`direct` 는 함께 못 쓴다.
- **자리 레인 proc** — 이름이 `_p` 로 끝나고 `-> u64 opcall`.  역할 인자나 `place` 를 쓰는 proc 은 반드시
  이 꼴이다 (`parser.py` `place_proc`).  역할 인자가 셸과의 규약을 적는다:

  | 역할 | 뜻 |
  |---|---|
  | `mem<w>` | 메모리 피연산자 — 셸이 EA **오프셋**을 RSI 로, 세그먼트는 굽기 열쇠 |
  | `reg<w>` | 레지스터 — 쓰기는 «결과» 칸(vcpu `pres`)으로 나가고 셸이 받아 쓴다.  `mem` 과 함께면 번호가 굽기 열쇠 |
  | `arg<N, w>` | 값 인자 칸 `parg[N]` (즉치 · N = 인자 순번) |
  | `farptr<w>` | 먼 포인터 메모리 열쇠 |
  | `sreg<2>` · `seg` | 세그먼트 레지스터 / 세그먼트 굽기 열쇠 |
  | `nextip<w>` | `IPVAL<w>` — 읽으면 다음 명령 주소(`parg[2]`) · 쓰면 새 rip(결과) |

  굽기 열쇠는 하나까지다.
- 본문 어휘 = calc 레인 그대로 (`let` · `var` · `if` · 산술 · `raise` · `return`) + §4 의 프리미티브 +
  `fail;`(잎이 이미 폴트를 적었다 — 실패로 돌아간다) + `join <포인터>;`(§12) + `lanes i < w { … next; }`
  (바이트 반복).  자리 레인 proc 은 `done;` · `again;` 으로 끝난다.
- **게스트 레지스터 쓰기** = 집에 쓰는 것이다 (`GPR<4>[4] = …` 는 `mov r12d, …`).  지킬 것 둘:
  ① **폴트 정밀성** — proc 이 실패하면 부른 자리가 k 로 bail 하고 명령은 «실행 안 됨» 이어야 하므로 게스트
  쓰기는 마지막 실패 가능 지점 뒤에만 온다 ② **잎 순서** — C 잎은 caller-saved(RAX·RCX·RDX = 게스트 EAX·ECX·EDX)를
  깨므로 그 셋에 대한 쓰기는 마지막 잎 호출 뒤에 온다.
- `raise #V(e)` 의 뜻 = **폴트를 기록하고 실패(상태 ≥2)로 돌아간다**.  부른 자리가 k 로 bail 하고 C 가 전달한다.
- **잎** 선언에는 계약이 있어야 한다 — 없으면 거절:

  | 계약 | 뜻 |
  |---|---|
  | `nofile` | 레지스터 파일을 읽지도 쓰지도 않는다 → 괄호는 caller-saved 집 + 산 지역값만 |
  | `file` | 파일을 읽고 쓴다 → proc 이 그 갈래에서 집 여덟을 내리고(flush-8) 부르고 되올린다 (§16 ③) |
  | `device` | 평범한 SysV 장치 C 함수 (vcpu 인자 없음).  `device` proc 만 부른다 |

## 2. 호출 규약 — 집은 «게스트 레지스터» 다

정본은 `tools/dslc/proc.py` 머리와 `jit_engine.h` 의 `jit_vcpu_t` 칸.

| | 규약 |
|---|---|
| 진입 | RSI = 첫 인자 · 둘째~넷째는 vcpu `parg[]` · RSP ≡ 0 (mod 16) (셸의 `call r11`) · 집 여덟이 산 채로 |
| 나감 | **RSI** = 값 · **EDI** = 상태: 0 정상 · 1 join(RSI = 호스트 포인터, §12) · ≥2 실패(폴트는 이미 적었다) |
| 레지스터 | RDI(값 규약) · R11 · R8(임시) · 지역값 풀 R9 R10 → 모자라면 **빌린 집**(몸이 `GPR<w>[n]` 으로 안 부르는 집, RAX RCX RDX → RBX R12~R15 순) |
| R8~R10 | proc 안에서는 스크래치다.  부르는 쪽의 var 를 지키는 것은 «부르는 쪽» — 셸이 `psave[0..2]` 에 대피·복구 (자리 뒤에 var 가 안 읽히면 `JIT_MEMF_NOVAR` 로 대피 없는 셸) · `direct` proc 은 축 `vars`(LIVE\|DEAD)로 프롤로그가 대신 |
| 빌린 집 | 프롤로그가 `psave[3+n]` 에 대피, 에필로그가 복구.  C 를 부르는 갈래(잎 · raise)는 빌리지 «않은» caller-saved 집(RAX RCX RDX)만 괄호로 |
| 스필 칸 | `pscr[]` (`JIT_PSCR_DISP(i)`) — `lets[]` 와 다른 구간이라 부르는 쪽의 let 이 산다 |
| 안 만지는 것 | RBP(base) · RSP |
| 잎 | `return leaf(args…)` 꼴.  SysV: RDI = c, RSI RDX RCX R8 R9 = 인자.  반환 `leaf_ret_t {v, st}` = RAX:RDX (st 0 정상 · 1 join · 2 실패) |

★**규약 = proc 이 돌아올 때 게스트 레지스터 여덟은 «proc 의 정의가 말하는 값» 이다** — 정의가 안 바꾸는
것은 진입값, 바꾸는 것은 그 값.  «빌리면 대피·복구» 는 규약이 아니라 컴파일러의 배정 선택이다.
`check_homes` 가 «몸이 짚는 집 ⊆ 빌린 집 ∪ 이름으로 부른 집» 을 컴파일에서 강제한다 — 어기면 빌드가 선다.

**셸** — 블록과 proc 사이 (`jit.c`):
- 메모리 셸 `proc_shell[4]` — 첨자 `JIT_SHELL_IX(flags_live, novar)`.  자리는 `call [rbp + JIT_PROCSHELL_DISP(i)]`.
  상태 0 이면 값을 스크래치로 돌린다(RSI = &스크래치).
- op 셸 `op_shell` (`jit_emit_op_shell_body`) — k 를 `pk` 에 적고 · R8~R10 대피 · `call r11` · 복구 ·
  상태 ≥2 면 bail(k), 아니면 `ret`(RSI = 결과 그대로).

## 3. 산출물과 굽기

- dslc 가 특수화마다 방출 함수 `int fn(jit_emit_t *e)` 를 내고(`build/dsl_<족>_emit.inc`), 족마다 표
  `g_dsl_proc_<이름>[]` · `DSL_PROC_<이름>_IDX(축…, pe)` · `DSL_PROC_<이름>_N`.
- 굽기 = 방출 함수를 스텁 페이지(RWX, 아레나 밖) 위의 `jit_emit_t` 에 한 번 돌리는 것.  구멍이 없다 —
  잎의 주소만 `movabs` 로 박힌다.
  - `jit_build_procs()` — 메모리 느린 길 proc 전부 + 셸 (부팅).
  - `jit_build_op_procs()` — `far_pm` · `seg_pm` · `seg_v86` (부팅).  주소는
    `g_jit_op_proc[DSL_OPPROC_<이름>_BASE + DSL_PROC_<이름>_IDX(…)]` → vcpu `op_proc[]` · 세그먼트 번호로 짚는
    `seg_proc[12]`.
  - 자리 레인 proc — 지연 굽기 (§stkproc · §opproc, `g_jit_op_proc_bake[]`).  실행 중 노브가 낼 코드를 바꾸면
    `jit_stkproc_invalidate()` 가 캐시를 비운다.
- 블록은 위치 무관이라 표는 vcpu 칸이고 자리는 `call [rbp + disp]` 간접이다.

## 4. proc 전용 자리 · 프리미티브

| 이름 | 뜻 |
|---|---|
| `TLB<1>[i]` | TLB 항목.  `t.field` 는 `tlb_ent_t` 의 이름 그대로(`valid` · `tag` · `large` · `accessed` · `dirty` · `us` · `rw` · `hostpg` · `region` · `fast` …).  변위는 C 의 `offsetof` 가 센다 |
| `HOST<w>[p]` | 호스트 포인터 역참조 — RAM 읽기/쓰기 |
| `KEEP<w>[i]` | 앞 proc → 뒤 proc 인계 칸 (vcpu `pkeep[4]`, `pscr` 와 다른 구간) — §12 |
| `CPU<w>[필드]` | CPU 구조체 필드 읽기·쓰기 (`proc.py` `CPU_PLACE` 표 — 이름 → C 오프셋 식 · 폭) |
| `DEV<w>[필드]` | 장치 상태 (`device` proc 전용, `DEV_PLACE`) |
| 필드 읽기 | `seg_base()` · `seg_limit()` · `seg_attr()` · `seg_upper()` · `segnum()`(축 → VM_SEG 번호, 접힌다) · `cr0()` · `cpl()` · `rflags()` · `a20()` · `load_native_off()` · `store_native_off()` — 전부 `[rbp+상수]` 또는 전역 한 번 읽기 |

워크와 A/D 갱신은 잎(C)이 한다 — 폴트 순서·PSE·A/D RMW 가 얽혀 있어 정본 C 를 그대로 쓰는 것이 옳다.
proc 이 가져가는 것은 워크 «앞» 의 판정과 «뒤» 의 분기다.

## 5. `mem_get` — 읽기 느린 길

`proc mem_get<w: width{1|2|4|6|8}, seg: segx, wr: wrx>(lin: u32) -> u64` (`memslow.dsl`).  `seg` 는 축이라
`seg_base()` 류가 `[rbp + 상수]` 한 방이다.  검사 순서는 정본 `lmem_get_core` 와 **같다**:

0. 읽기 워치 무장(`load_native_off()`) · 폭 6/8 → 정본 잎 `leaf_slow_get` 으로 통째로.
1. **세그먼트** (`pe()` 판: P → 쓰기면 W → 한계, expand-down 포함 · 리얼 판: 한계·방향만) → `#GP`/`#SS`.
2. **페이지** — 걸침 · 항목 미스 · 대형 · (PG 면) A/D 미완 · U/S · R/W(WP) 는 잎이 정본대로 판정한다 (`#PF` 포함).
3. **#AC** — 페이지가 확정된 «뒤», 성공 직전.
4. **RAM** — `HOST<w>[t.hostpg + (lin & 0xFFF)]`.
5. **장치** — 항목의 영역으로 `leaf_dev_get` 한 번 (PG 면 PTE 되읽기는 잎 안에서).  영역이 없으면 정본 잎.

검증: markverify sweep(블록을 1 명령으로 자르지만 접근은 느린 길을 밟는다) + `tcpumemp` · `tcpupf` ·
`tcpusegp/segs/segu` · `tcpumemu`.

## 6. TLB 항목에 «영역» 을 든다

`tlb_ent_t.region` — 채움(`tlb_set_fast`)이 hostpg 없는 프레임에 영역을 **한 번** 조회해 넣는다.  그러면 느린
길에서 `region_for` 는 0 회다.  무효화는 있는 규약이 덮는다: `mmio_register/unregister` →
`tlb_flush_gpa_range` · perm 이 바뀐 프레임 → `tlb_flush_gpa` · 리맵 · A20 토글 → `tlb_flush_all`.

## 12. 쓰기 — «본문 두 벌» 과 앞·뒤 proc (§res-dup)

`d = f(d, s)` 에서 d 가 MEM 이면 **컴파일러가 f 의 본문을 빠른 길과 느린 길에 한 벌씩** 굽는다:

```
[앞 (열림)]  EA 머리(세그 게이트 → slow_seg) · AC 게이트 · 열린 꼬리(느린 분기 → slow)
본문 A       f 본문 — 진짜 RAM 위에서.  빠른 길은 여기까지 (점프 0)
[중간]       jmp done ; slow_seg: add esi,[rbp+base] ; slow: 셸 → mem_put_front
             join(상태 1, RSI = 호스트 포인터) → 본문 A 로 ; 아니면 ↓
본문 B       같은 바이트 — 스크래치 위에서
[뒤]         값 ← 스크래치 · 셸 → mem_put_back ; done:
```

- 쓰기 꼬리의 느린 분기는 **전부 RSI = lin** 으로 나간다 (gpa·줄 번호는 R11 에서만 세운다).
- `mem_put_front<w, seg, rmw: STORE|RMW>(lin)` — mem_get 과 같은 판정 순서.  결과 셋:
  폴트(`raise`) · **join**(RAM — `leaf_ram_put` 이 저장 전 의무(SMC 판정 등)를 치르고 호스트 포인터를 돌린다) ·
  일반(상태 0 — `KEEP<4>[0]` = lin, 장치면 `KEEP<8>[1]` = 항목; RMW 면 읽은 값을 낸다, 순수 저장은 안 읽는다 —
  장치 읽기는 부작용이다).  네이티브 저장이 꺼져 있으면(`store_native_off()` — 워치포인트·기록기) 언제나 일반 —
  관측이 정본 깔때기에 산다.
- `mem_put_back<w, seg, df: NOW|DEFER>(val)` — 검사 없음.  `KEEP<8>[1] == 0` 이면 `leaf_slow_put`
  (`lmem_put_core` + 자기 블록 SMC 판정), 장치면 `leaf_dev_put`.
- 둘 사이에 아무것도 못 끼어드니(인터럽트 창 없음) 두 번째 풀이가 같다.

## 14. §mmio-first — 느린 착지의 첫 줄 = 장치 검사

- **장치 태그** (`tlb_tags_refresh`): 장치 프레임(호스트 포인터 없음 · 영역 있음)이면 파생 태그에
  `페이지 | TLB_TAG_DEV` 를 넣는다 — 판정(valid · 4K · A/D · us/rw/WP)은 RAM 과 같다.  빠른 비교는 하위 12 비트가
  0 이라 절대 안 맞으므로 빠른 길의 바이트는 그대로다.
- **착지**: 꼬리의 «태그 불일치» 출구 **하나만** 장치 태그를 다시 비교한다.  세그 게이트 · #AC · 자기 블록 ·
  줄 걸침 출구는 일반 착지 그대로다 (그 판정은 장치 태그가 대신 못 한다).
- 맞으면 일반 느린 길을 건너뛴다: 읽기·RMW 앞 = `mem_dev<w, seg, wr>`(판정 없음, `leaf_dev_get` 한 번) ·
  순수 저장은 proc 없이 KEEP 칸만 인라인으로 적고 본문 B 로.
- 관측(§wroff · §rdoff)이 무장된 번역에는 이 착지가 아예 안 선다.

## 15. §pte-watch · §dev-direct — 장치 직행

- **§pte-watch** — 장치 항목을 채울 때 PTE 가 사는 프레임을 쓰기 감시하고(`g_pte_framebits` — 그 프레임의
  쓰기는 전부 느린 길의 `dc_note_write` 를 지난다) 그때의 `g_pte_gen` 을 항목 `wgen` 에 둔다.  같으면 채운 뒤로
  PTE 에 쓰기가 없었다 = 매 접근 PTE 되읽기와 같은 답.  0 = 감시 불가(언제나 일반 길).  어긋나면 일반 길이
  되읽어 같으면 `tlb_dev_rewatch`, 다르면 항목을 죽이고 정본.
- **§dev-direct** — 착지가 태그(§14)와 감시 세대로 항목을 확정하면 proc 이 아니라 부팅에 구운 **썽크**
  (`jit_emit_dev_thunk`)를 부른다: 내부 주소 = 항목의 `ipage`(채울 때 센 (frame & A20) + 영역 delta) +
  (lin & 0xFFF), 영역의 C 콜백을 SysV 로 한 번.  `KEEP<8>[2]` = 직행 표식(항목 포인터 — RMW·순수 저장 착지가
  세우고 뒤 구멍이 소비) · `KEEP<4>[0]` = lin.  일반 `mem_put_front` 는 `KEEP<8>[2]` 에 0 을 적으므로 뒤 구멍은
  언제나 «이 접근» 의 길을 본다.
- `leaf_dev_put` 은 «이 페이지의 장치 항목인가» 를 확인한다 — 낡은 장치 항목을 읽기 잎이 죽인 뒤 같은 칸이
  RAM 으로 다시 채워질 수 있다.
- 시험: `tcpudevw` (PM16+페이징 — 장치 항목을 데운 뒤 INVLPG 없이 PTE 를 RAM 으로 바꾸고 읽기·쓰기·RMW,
  정답 = 새 PTE 의 RAM).

## 16. proc → proc 직접 호출 · proc 의 자리 쓰기 (§op-proc)

**① 호출.**  자리 레인 proc(또는 proc) 몸의 값 자리에서 `let r = NAME<축>(인자);` — NAME 이 proc 이면 proc
호출이다 (`flow.dsl`: `let r = far_pm<RET, w>(nip, sel, nx, ci);`).  인자는 실행 시간 값이고 RSI · `parg[]` 로
실린다.  `<축>` 은 굳은 벌을 고르고, 부르는 쪽의 문맥(`pe`)도 같은 축으로 넘어간다.  내림 = 인자 →
`mov edi,k` → `mov r11,[rbp + op_proc 칸]` → `call [rbp + op_shell]` → RSI = 결과.  호출 뒤 죽는 것은 RSI·RDI·R11
셋뿐이다 (proc 은 집을 깨지 않는다).

**② 쓰기.**  proc 몸은 자리 레인과 같은 언어다 — 다른 것은 호출 규약뿐.  게스트 레지스터 = 집,
세그먼트 숨은 캐시 필드 = `CPU<w>[…]`.  메모리는 접근 꼬리를 못 쓰므로 TLB · HOST 로 직접 걷거나 잎으로 간다.
`seg_pm` 은 기술자 캐시 없이 기술자를 인라인으로 걷는다 (§desc-nocache).

**③ 드문 경우** (폴트 분류 · 게이트/TSS · 바깥 특권 복귀 · A 비트 기록 · TLB 미스 · 페이지 걸침): proc 이 그
자리에서 정본 C 헬퍼를 **`file` 잎**으로 부른다 — 집 여덟을 파일로 내리고 · `call` · 되올린다.  proc 은 부팅에
한 벌이라 괄호를 몸에 펴도 되고, 비용은 그 갈래를 탈 때만이다.  부르는 쪽에는 `if 느린 길 { 겹 }` 이 없다.
proc 이 스택을 스스로 읽는다 — 부르는 쪽이 먼저 팝하면 헬퍼로 넘길 때 되돌려야 한다.

## 17. 장치 proc

장치 핸들러는 **C 로 통일**돼 있다 — 장치 직행은 영역의 C 콜백을 썽크가 SysV 로 한 번 부른다(§15).  지금
`device` proc 고객은 없다.

언어 기구는 남아 있다:
- `proc NAME<w: width{1|2|4}>(…) [-> u32] device { … }` — 게스트 상태(`CPU` · `GPR` · `TLB` · `KEEP` · 집 쓰기 ·
  게스트 폴트)를 거절한다.
- `DEV<w>[필드]` = 장치 구조체 필드 (dslc 표: 이름 → C 오프셋 식 · 폭).  호스트 버퍼는 `HOST<w>[DEV<8>[memory] + i]`.
- 바이트 반복은 `lanes i < w { … next; }` — `return` 은 언제나 proc 의 끝.
- 장치 C 함수는 `leaf … device;` 로 부른다.

영역 쪽: `mmio_region_t` 가 `delta = ibase − base` 를 들고 입구가 내부 주소를 한 번 센다 — 콜백은 장치 «내부
주소» 만 본다.  같은 내부 공간을 가리키는 창들은 같은 ibase 로 등록해 한 콜백을 나눈다.
