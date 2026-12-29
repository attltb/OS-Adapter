# 설계 — 블록 사이: 드라이버 · 직접 엣지 · 블록 안 점프

> 블록 «안» 의 집 규약은 [`DESIGN-RESIDENCY.md`](DESIGN-RESIDENCY.md).  블록 경계의 플래그 계약은
> [`../DESIGN-FLAGS-RESIDENT.md`](../DESIGN-FLAGS-RESIDENT.md), SMC 무효화는
> [`../DESIGN-SMC-PAGE-GUARD.md`](../DESIGN-SMC-PAGE-GUARD.md).
> 코드: `jit_driver.inc`(드라이버 · §abs32 · §gl) · `jit.c`(엣지 링크·되돌리기 · 번역 꼬리) · `jit_block.inc`(이탈값 · 키).

---

## 0. 한 장

집 여덟이 모든 블록 경계에서 같은 자리에 살므로(균일 잔류) 블록끼리 C 를 거치지 않고 이어질 수 있다.
층이 셋이다:

```
C (jit_run_block)
  └─ 드라이버 (RWX 페이지의 루틴 — 집 load-8 · 블록 호출 루프 · 조회 · flush-8)
        ├─ 블록 A ──(직접 엣지: jmp rel32 로 패치된 둘째 자리)──▶ 블록 B
        │            (§gl: 출구 칸의 «직전 목적지» 대조 후 jmp)
        └─ 엣지로 못 잇는 출구 → 드라이버 홉(조회) → 다음 블록
```

| 무엇 | 값 | 절 |
|---|---|---|
| 종결자 부류 | **E**(rip 이 번역 시간 상수) · **D**(rip 이 값) · **C**(겹이 낸 값 · `no_chain`) | §1 |
| 블록 키 | (gpa · 모드 워드 · **진입 rip**) | §2-b |
| E 의 길 | 같은 **물리** 4K 페이지면 직접 엣지(`jmp rel32` 패치) | §2 |
| 그 밖의 출구 | 드라이버 홉 · §gl | §3 |
| 홉에 남는 검사 | 초인종(`g_interp_exit`) — 뒤로 가는 엣지 · 블록 안 뒤로 점프 · 드라이버 홉에만 | §4-a |
| C 로 나가는 규약 | **ESI = 이탈값** (done · 종류 · 출구 사이클) · «나온 블록» = vcpu `cur` | §6 |
| 노브 | `JIT_LINK=0` → 드라이버 없음(C 루프) · `JIT_EDGE=0` → 엣지 없음(드라이버만) · `JIT_GL=0` → §gl 없음 · `JIT_LINK_AUDIT=1` → 감사 | §7 |

---

## 1. 종결자 세 부류 — 디코더의 사실에서 «유도» 한다

「블록을 끊나 · 그림자를 세우나」는 디코더의 사실이고, 엣지의 «종류» 도 그 자리에서 유도한다 — jit.c 에
옵코드 목록을 다시 적지 않는다.  가르는 사실은 **rip 을 어디에 쓰나**다:

| 부류 | 자원 | 무엇 | 길 |
|---|---|---|---|
| **E** | `BRANCH` 쓰기 (jcc · jmp rel · call rel · loop* · jcxz) | rip = 진입 rip + 번역 시간 델타 | 직접 엣지 (같은 페이지) / 드라이버 |
| **D** | `IPVAL` 쓰기, 겹 없음 (ret · retn imm · jmp/call r/m) | rip = **값** | 드라이버 · §gl |
| **C** | 겹이 rip 을 낸다 (far · int · iret · HLT) · `no_chain` · 그림자를 연 채 끝남 · `ends_soft` | 모드·IF·CS 가 바뀔 수 있다 | C 홉 |

- Jcc 는 엣지 둘(폴스루 · taken), 나머지는 하나.  **엣지 번호 = 팔 번호**(0 폴스루 · 1 taken; 단일 팔은 0).
- STI/MOV SS 로 끝나 그림자가 열린 블록은 엣지를 안 낸다 — C 루프의 `int_shadow` 검사를 번역 시간에 한다.
- IN/OUT 은 종결자가 아니다 — 창(`opens_window`)만 열고 블록을 잇는다.

---

## 2. 직접 엣지 — «같은 페이지» 와 rip 의 정체성

### 2-a. 같은 물리 4K 페이지만

블록 키는 gpa 다.  E 종결자가 아는 것은 rip 델타이므로, rip 델타 → gpa 델타가 불변이려면 두 자리가 같은
매핑 단위 안이어야 한다.  판정은 **gpa 의 페이지 오프셋**으로 한다:
`(dc_gpa & 0xFFF) + (tgt − 진입 rip) ∈ [0, 0x1000)` — 번역 시간 상수.  rip 페이지로 판정하면 안 된다:
리얼/V86 의 CS.base(seg<<4)는 4K 정렬이 아니라 rip 페이지와 선형 페이지가 어긋난다.  16 비트 CS 의 랩으로
목표가 감기면 다른 페이지라 엣지가 아니다.

### 2-b. rip 을 블록 정체성에 넣는다

키 = (gpa · 모드 · **rip**) — `jit_block_t.rip`.  같은 gpa 를 다른 CS:IP 로 밟으면 다른 블록이다.  그래서
«이 블록의 목표 rip» 이 번역 시간 상수이고, 블록 코드의 rip 계산이 전부 즉치(`mov r32, imm32`)다 — IPVAL 읽기
(CALL 의 복귀 주소 · 다음 명령 주소) · BRANCH 쓰기 · cond-rip.  16 비트 감김은 소비자(`je_commit_rip` 의
movzx)가 한다.  C 의 전진도 절대값(`b->rip + cum[done]`)이다.  QEMU · 86Box 도 가상 pc 를 키에 든다.

### 2-c. 엣지의 바이트 — 종결자의 둘째 자리

조건 `BRANCH` 의 하강은 **진짜 분기**(`jcc rel32`)다.  꼬리는 팔마다 낸다:

```
        jcc rel32 → TK                 ; 조건 분기 하나
FT:     [플래그 병합] [x87 내림] [rip ← ft_imm] [그림자 정산·IRQ 창]
        [뒤로 가는 팔이면 초인종]  jmp rel32 → STUB_FT     ; ★패치 자리 (링크되면 B 의 입구)
TK:     … 같은 모양 …               jmp rel32 → STUB_TK
STUB_i: mov esi, 이탈값(n | EDGE_i) ; [reload-8] ; ret
```

- 병합(and/or)이 호스트 플래그를 깨므로 분기 «앞» 에 둘 수 없다 — 팔마다 중복이다.
- E 종결자가 번역 시간 rip 둘을 `jit_edge_note` 로 적고, 번역 꼬리가 그것으로 엣지를 낸다.  분기 자리가 있는데
  엣지 노트가 없으면 strict 로 죽는다.
- 패치·되돌리기는 **C 에서만** 일어난다 — 실행 중인 코드를 딴 스레드가 고치는 일이 없다.

---

## 3. 엣지로 못 잇는 출구 — 드라이버 홉과 §gl

D 부류 · 다른 페이지 E · 첫 통과는 드라이버로 돌아가 조회한다 (CS 한계 · 페치 변환 · 해시 · 키 비교).

**§gl (guarded link)** — 출구마다 칸 하나(`jit_gl_cell_t`, 64 B)에 «지난번 이 출구 다음에 돈 블록» 의 열쇠
(rip · CS.base · TLB 항목 · 프레임 · 슬롯 · gpa · …)를 두고, 출구는 `mov edi, 칸 ; call [GLCHK] ; jmp [r8 + fn]`
만 낸다.  GLCHK(드라이버 페이지의 공용 루틴)가 드라이버 조회가 볼 것을 칸과 대조해 맞으면 곧장 뛰고, 안 맞으면
드라이버로 돌아가 조회가 맞은 뒤 칸을 채운다.  칸은 코드를 안 고치므로 되돌리기가 없다 — 목표가 죽으면 슬롯
열쇠 대조에서 빗나갈 뿐이다.  칸은 작은 풀(`GL_POOL_N`)에서 번역 순서대로 돌려쓴다 (블록마다 칸을 두면 출구가
수만 개인 장면에서 dTLB 를 흩어 오히려 느리다).

---

## 4. 홉에 «남는» 일

| C 홉의 일 | 엣지 뒤 |
|---|---|
| CS 한계 · 페치 변환 · 해시·비교 | 직접 엣지: 번역 시간에 끝났다 (같은 페이지) · 그 밖: 드라이버 / §gl |
| «지금 블록» publish | vcpu `cur` 칸 (§4-d) |
| RF 지우기 · 모드 재계산 | C 에만 (세터가 C 자리) |
| `g_interp_exit` | 뒤로 가는 엣지 · 블록 안 뒤로 점프 · 드라이버 홉 (§4-a) |
| 명령 수 계수 | 드라이버 홉이 센다 — 링크된 엣지는 안 센다.  실행 의미가 있는 소비자는 없다 (디버그 도구는 `JIT_EDGE=0` 축에서) |

### 4-a. 초인종 — 뒤로 가는 엣지에만

엣지 그래프의 순환은 **뒤로 가는 직접 엣지 · 드라이버 홉 · C 홉** 중 하나를 반드시 지난다 (앞으로만 가는
엣지로는 주소가 단조 증가라 순환이 없다).  그래서 초인종 물음은 그 셋에만 두고 직선 코드의 홉은 공짜다.
플래그가 죽어 있으면 `cmp dword [g_interp_exit], 0 ; jne`, 살아 있으면 플래그를 안 깨는 판(jrcxz).  울리면
스텁으로 나가 C 가 서비스한다.  ★생존이 초인종 하나에 걸린다 — `g_interp_exit` 을 세우는 출처(타이머 ·
`interp_request_exit` · 장치 스레드 · 지연 스파크의 타이머 휠 엣지 콜백)는 닫힌 집합이어야 한다.  폴링으로
깨우는 자리를 vcpu 루프에 두지 않는다 (`guest_debug_port.c` §spark).

### 4-d. publish — `cur` 칸

«지금 도는 블록» 은 `jit_vcpu_t.cur`(`[rbp + JIT_CUR_DISP]`) 한 칸이다.  소비자(SMC 가드 · SIGFPE · SIGILL)는
`jit_cur_block()` 으로 읽는다.  드라이버가 홉마다 적고, 엣지로 들어오는 블록은 머리에서 스스로 적는다.
공용 스텁 몸은 블록을 즉치로 못 싣으므로 이 칸으로 «자기 블록» 을 안다.

### 4-e. x87 — 엣지 앞에서 내린다

`fpu_live` 면 엣지 «앞» 에서 x87 을 내린다 (꼬리와 같은 자리).  x87 꼬리가 집을 내린 채 엣지로 뛰면 안 되므로
꼬리 앞에 reload-8 이 있다.

---

## 5-b. 엣지 목록 — 트레일러

엣지는 블록 트레일러 `jit_link_t` 에 든다: 들어오는 사슬 머리 + 나가는 엣지 2 × {목표 · 다음 · rip · 오프셋 ·
스텁}.  `jit_block_t` 에는 0 바이트를 더한다.

- **링크** — EDGE 로 나온 «다음 조회» 가 A 의 엣지 i 를 B 의 입구로 패치하고 B 의 in 사슬에 등록한다.  조건:
  `B.rip == A.edge_rip[i]` ∧ 같은 물리 페이지 ∧ 같은 모드.  ★사이에 초인종이 IRQ 를 배달하면 다음 조회는 ISR
  블록이다 — 링크 출처(`g_jit_link_from`)는 `jit_run_block` 진입에서 지운다.  드라이버는 미링크 엣지로 나온
  블록을 보통 홉으로 처리하고 그 자리에서 곧장 링크한다 (§link-now).
- **되돌리기** — `jit_block_unlink(b)` 를 `jit_code_free` 앞에 (퇴거 · 재번역): 들어오는 사슬을 걸어 각
  `jmp rel32` 를 자기 STUB 으로 되돌리고, 나가는 엣지를 목표들의 in 사슬에서 뺀다.  `jit_code_free` 가 영역
  첫 바이트에 free-list 링크를 쓰므로 되돌리기가 먼저여야 한다.  gen 랩(`jit_flush_all`)은 전부 같이 죽으니
  걷지 않는다.
- 축이 바뀌면(markverify 무장 · bisect · jprof — 드라이버가 꺼진다) 링크된 엣지가 C 축으로 새지 않게 체인 머리에서
  `jit_flush_all` 하고, 번역 꼬리는 드라이버 축일 때만 엣지를 낸다 — C 트램펄린은 «나온 블록» 을 `cur` 로 안 읽는다.

---

## 6. C 로 나가는 규약 — «나온 블록» 으로 장부한다

체인 뒤엔 «부른 블록 ≠ 나온 블록» 이다.  그래서 블록의 모든 이탈이 한 값을 돌려준다:

```
ESI = 이탈값:  비트 0–10 done(커밋한 명령 수) · 11–13 이탈 «종류»(JIT_RET_KIND_*) · 14–31 §pacer 출구 사이클
«나온 블록» = vcpu `cur` 칸
```

- EAX 가 아니라 ESI 인 이유: EAX 는 게스트 EAX 의 집이다.  ESI 는 이탈 시점에 죽어 있는 스크래치다.
- 이탈 꼬리는 프리미티브 하나 `je_exit_to_c` 다 (블록 안 이탈 넷 + 공용 스텁의 bail).  C 는
  `JIT_RET_DONE` / `JIT_RET_KIND` 로만 읽는다 (`jit_block.inc`).
- 종류: 보통 · EDGE0/1(미링크 엣지로 나왔다) · **RIPSET**(장치가 rip 을 정했다 — INOUT 스텁이 겹 뒤 `c->rip` 을
  자기가 쓴 값과 대조해 다르면 done = k+1 · RIPSET: C 는 rip 을 안 올리고 모드 워드를 더럽히고 초인종을 울린다;
  APM 포트의 SMM 진입이 이 길이다) · **JUMPED**(블록 안 뒤로 점프에서 초인종, §7-f) · STALE · MODE (`jit_block.inc` `JIT_RET_KIND_*`).
- 블록 포인터는 안정하다 — `g_jit_cache` 는 한 번 할당되고 안 움직인다.

---

## 7. 구성 — 드라이버 위의 엣지

드라이버(`jit_driver.inc`)는 직접 엣지의 «우회로» 가 아니라 **부품**이다 — 엣지가 있어도 D 부류 · 다른 페이지
E · 첫 통과 · 되돌린 뒤 재링크가 전부 드라이버로 간다 (QEMU: `goto_tb` 의 미스 경로 = `lookup_and_goto_ptr`).

```
DRIVER(c, b):  callee-saved 보존 ; rbp = c ; load-8 ; [rbp+cur] = b ; 호스트 플래그 올리기
   LOOP:       call [b.fn]                         ; 블록 = 프레임 없는 서브루틴
               이탈값 ≠ ninsn → 엣지 종류면 번호를 적고 홉 · 아니면 OUT (bail · side-exit · RIPSET)
               종결자가 체인 불가(no_chain · 그림자 · ends_branch 아님) → OUT
               초인종 → OUT
               조회 (CS 한계 · TLB · 해시 · 키) → 미스면 OUT
               [rbp+cur] = b′ ; jmp LOOP
   OUT:        flush-8 ; ret
```

- 블록에서 프롤로그·load-8·flush-8·에필로그가 빠졌다 — 모든 복귀에서 집이 살아 있어야 드라이버의 flush-8 이
  옳다 (DESIGN-RESIDENCY §12 ②).
- 드라이버는 블록 호출을 건너 상태를 들 레지스터가 없다 (집 여덟 + 스크래치 여섯이 전부 블록 것) — «지금
  블록» 은 `[rbp+cur]`.
- markverify · bisect · budget · jprof 가 서 있으면 드라이버 축이 닫히고 C 홉이다.  SWEEP 레그(cap=1)는 체인을
  못 보므로 CKSUM 레그와 실 OS 부팅이 체인의 게이트다.

### 7-b. 블록 «몸» — 메모리 접근의 빠른 길

홉을 없애면 남는 시간은 블록 몸이고, 그 대부분은 메모리 접근이 느린 길로 가는 데서 나온다.  빠른 길을
넓히는 다섯 레버가 들어가 있다:

1. **세그먼트 게이트의 expand-down 팔** — ring-3 데이터 셀렉터(expand-down)가 SS·DS 에 실리는 장면(Win95)을
   인라인으로 통과시킨다.  규칙은 `seg_access_vec` 한 벌을 옮긴 것: 폴트 ⇔ off ≤ limit ∨ off > upper ∨
   (upper − off) < w−1, upper = D ? 4G−1 : 0xFFFF (`jit_proc_rcp.inc`).
2. **`fast` 비트 = 소프트 EPT** — `guest_pages[]`(백킹) + `guest_pages_perm[]`(R/W): 읽기 fast ⇔ R, 쓰기 fast ⇔ W
   (`TLB_FAST_R/W`).  MMIO 등록 여부는 안 본다 — perm 그림자가 정본이다.  불변식 = «2 단이 바뀌는 모든 자리가
   소프트 TLB 를 비운다» (`vm_remap_page` · `vm_set_page_perm` 은 그 프레임만, `vm_map_region` · `mmio_register` 는
   전체).  ROM 안 변수 같은 «읽기 전용 RAM» 도 읽기는 빠른 길이다 (`mmu.c`).  LFB(RAM 위 BAR)도 같은 규칙
   (`guest_himaps[]`).
3. **게이트 여섯 + 걸침이 비교 하나** (§tlb-tags) — 항목의 `tag_rs/ru/ws/wu`(읽기·쓰기 × supervisor·user)가
   허용이면 페이지 주소, 아니면 `TLB_TAG_NONE`.  valid · fast · A/D · us · rw · CR0.WP 가 값에 접혀 있고, 꼬리는
   «마지막 바이트의 페이지»(lin+w−1)와 비교해 걸침도 접는다.  정본 필드가 바뀌는 자리마다 `tlb_tags_refresh`.
   CPL3 여부는 모드 워드(`JIT_MODE_CPL3`)라 번역 시간 상수다.
4. **느린 길을 블록 밖으로** — 공용 스텁 / proc (DESIGN-RESIDENCY §12-b · DESIGN-PROC).
5. **FLAT** — 모드 워드의 `JIT_MODE_FLAT`: PE ∧ ¬VM ∧ ES·SS·DS 가 전부 flat 이면 그 세 세그먼트의 게이트와
   `+ base` 를 안 낸다 (QEMU `HF_ADDSEG` 와 같은 자리).  PE 에서 ES/SS/DS 를 적재하는 명령은 디코더 사실
   `segw_data` 로 블록을 끝내고 모드를 더럽힌다.  FS/GS/CS 는 게이트 그대로.

### 7-d. 직접 엣지 — 링크 규칙과 §loop-pace

링크·되돌리기는 §5-b, 감사는 `JIT_LINK_AUDIT=1` — C 홉마다 나온 블록의 나가는 엣지(목표 valid · rip · jmp 가
실제로 목표 · 목표 in 사슬에 자기)와 들어오는 사슬을 걷고, 블록 머리에 진입 자검(`[rbp+rip]` · 모드 워드 대조
→ 어긋나면 STALE 이탈)을 굽는다.

**§loop-pace — LOOP 의 «뒤로 가는» 팔은 직접 엣지를 주지 않는다** (드라이버 홉 그대로).  링크된 `loop $` 는
실기의 몇 배 빠르고, Win95 는 IOS 초기화의 `loop $` 지연 루프로 보정 계수를 재다 넘쳐 «Windows 보호 오류» 를
낸다 (KB 234259 — AMD K6-2 350 MHz+ 의 같은 결함; Intel 은 LOOP 가 마이크로코드 5~7 사이클이고 86Box 도
486 7 · 386 11 사이클).  컴파일러는 LOOP 를 안 내고 실코드의 쓰임은 지연 루프뿐이라, «느린 명령» 인 채 두는
것이 실리콘과 같다.  JCXZ · jcc · jmp · call 은 링크한다.

### 7-e. 플래그와 분기

- 조건 분기는 진짜 분기(`jcc rel32`, `JLINK_TC_BRANCH_SITE`)다 — §2-c.
- 플래그 적재 `je_load_flags` 는 popfq 없이 `bt [rflags],11 · mov al,7Fh · adc al,0`(OF) · `mov ah,[rflags] · sahf`
  (7 명령, 깨는 것은 RSI 뿐).
- 블록 경계의 플래그 계약은 [`../DESIGN-FLAGS-RESIDENT.md`](../DESIGN-FLAGS-RESIDENT.md).

### 7-f. 블록 안 점프 (뒤로만)

jcc/jmp 의 목적지가 **이 블록 안의 이미 낸 명령 시작**(k′ ≤ k)이면 블록을 끊지 않고 호스트 `jcc/jmp` 로 그
명령의 호스트 오프셋(`g_xlate_hoff[]`)에 뛴다.
- 명령마다 «진입 상태»(호스트 오프셋 · `flags_live` · `fpu_live`)를 적고, 뛰는 자리가 **목적지의 계약**을 맞춘다:
  죽음→죽음 0 · 살아→살아 0 · 살아→죽음 병합 · 죽음→살아 적재.  x87 상주는 같을 때만.
- 뒤로 가는 팔은 홉을 안 지나므로 초인종을 스스로 본다.  울리면 `rip = 목적지 · done = k+1 · JUMPED` 로 나간다.
- LOOP(§loop-pace) · cap=1(markverify · TF) · 그림자 열림 · jcxz · LOOPE 는 제외.  뒤로 가는 `jmp` 는 블록을 끝낸다.
- `done` 이 정적 색인이라 명령 수 통계는 루프를 저평가한다.

---

## 8. §abs32 — 낸 코드가 전역을 절대 변위로 짚는다

드라이버 · 엣지 · GLCHK 가 전역과 표(초인종 · 블록 표 · 스텝 표 · TLB 기준 · …)를 **SIB 절대 변위**
(`… 04 25 disp32`)로 짚는다 — `movabs` 없이 한 명령.  그러려면 셋이 부호 있는 32 비트 안에 있어야 한다:
빌드가 **non-PIE**(`vmm.mk -no-pie` — .data/.bss 가 2 GB 아래)이고, 큰 표는 `pmm_alloc_pages_low`(`MAP_32BIT`)로
온다.  부팅 검사 `jit_abs32_check` 가 이름 붙여 확인하고, 하나라도 2 GB 위면 `g_jit_abs32_ok = 0` 이라 드라이버
축이 안 열린다.  호스트 주소는 어디에도 저장되지 않으므로 스냅샷·툴과 무관하다.

★자원 규약: 드라이버 · 스텁 · GLCHK 의 스크래치는 RSI · RDI · R8~R11, 집 여덟은 안 건드린다.  vcpu 칸
(`rip` · `cur` · 모드 워드)은 `[rbp+disp]`.
