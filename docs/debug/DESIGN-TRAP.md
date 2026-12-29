# DESIGN — 통합 트랩 (조건 만족 → 행동)

구현: `src/guest/debug/trap.{h,c}`.  노브: `TRAP=<spec>[,<spec>...]` (어플라이언스는 META의 `/meta/TRAP`
파일 내용을 `appliance-init`이 `TRAP`으로 export).

## 1. 모델

**트랩 = (조건 × 행동)**, 둘은 직교다.  조건 자리에서 **한 점** `trap_hit(cond, a, b)`로 디스패치하고, 행동은
기존 인프라를 재사용한다.  하나의 조건에 어떤 행동이든 걸 수 있다 (예: 그 명령어에서 «스냅» 대신 «콘솔»).

- **조건**: `resume · eip · icount · smi · lfb · garbage · triple · wedge · prot · wwatch · rwatch · fault` ·
  HV 축 DR: `hwatch · hrwatch · hexec`
- **행동**: `log`(감지·로그만) · `con`(콘솔) · `snap`(SNAPDBG) · `dump`(freeze 번들, 계속) · `ring`(blkring 8 MB
  실행링 + 지연 스냅) · `irq<N>`(IRQ 선 N을 한 번 세움) · `exit`(엔진 실행 끝).  `exit` 외에는 «발화 후 재개».
  **기본 = `con`** — 콘솔은 상위집합이라(거기서 스냅·검사·계속 다 된다) 안전한 기본값이다.
- **멀티액션** `/a+b+…` — 발화 순서 고정: snap → ring → dump → irq → con → exit.

**조건은 «정밀한 것» 만 둔다.** 블록 머리 주소·블록 수·JIT 예산 같은 근사/구현 부산물 트리거는 없다 — 위치는
`eip`(정확한 명령어, 블록 경계 무관), 카운트는 `icount`(게스트 명령어 수 gcount)가 맡는다.  C 디스패치 루프 훅은
체인으로 들어온 블록 방문을 못 보므로 쓰지 않는다.

### 1.1 이상 감지류는 «기본 로그만», 행동은 TRAP이 정한다

`garbage`·`triple`·`wedge`·`prot`·`smi`·`lfb` 검출기는 발견 시 **항상 로그만** 남긴다 (smi/lfb는 카운트도).
스냅샷/freeze/링 같은 추가 행동은 `TRAP=garbage/dump` · `TRAP=triple/ring`처럼 무장했을 때만 발화한다.
결정성 도구(`JIT_RECORD`/`REPLAY`)는 감지기가 아니라 모드라 이 가족 밖이다.

## 2. 문법

```
TRAP=<spec>[,<spec>...]
  spec   = <cond>[:<params>][/<action>[+<action>...]]       action 기본 = con
  params = eip:<cs>:<ip>[:<after>]  · icount:<N>  · smi:<N>  · lfb:<N>
           fault[:<eip>|:fetch]
           wwatch:<lin>[:<len>[:<N>[:nz]]]  · rwatch:<lin>[:<len>[:<N>]]     (창도 스펙 — 스펙마다 자기 창·적중 수)
           hwatch|hrwatch:<lin>[:<len 1|2|4|8>[:<N>]]  · hexec:<lin>[:<N>]   (HV 축 DR — 선형 주소, 그 길이로 정렬)
           resume · garbage · triple · wedge · prot = 파라미터 없음
```

**멀티트랩은 한 `TRAP=` 값의 콤마 리스트뿐이다** (환경변수는 이름 하나에 값 하나).  `,`·`:`·`/`는 셸 메타문자가
아니고, ini(`osaenv.TRAP=…`)도 줄 맨앞 `;`/`#`만 주석이라 안전하다.  무장 테이블은 최대 8개 (`TRAP_MAX`).

```
TRAP=eip:117:b240/snap               # 그 명령어 직전에 SNAPDBG.BIN
TRAP=eip:117:b240/con                # 그 명령어에서 콘솔
TRAP=eip:117:b240:1000000/dump       # gcount 100만 뒤 그 지점에서 freeze 번들(계속)
TRAP=icount:5000000/snap             # 5백만 번째 게스트 명령어 앞에서 스냅
TRAP=resume/con,garbage/dump         # 로드 직후 콘솔 + 런어웨이 감지 시 freeze
TRAP=triple/ring+exit                # 삼중폴트 시 실행링 뜨고 런 종료
TRAP=eip:cs:ip/irq0                  # 그 명령 앞에서 IRQ0 한 번
```

## 3. 디스패치

`TRAP=`을 한 번만 파싱해 무장 테이블(`trap_ent_t g_traps[8]`)에 넣는다.  조건 자리는 `trap_hit()` 한 줄이고,
무장 안 됐으면 파싱-플래그 하나 보고 반환한다 (상시 계측을 두지 않는다).  발화는 항목별 one-shot.

| 행동 | 재사용 대상 |
|---|---|
| `con`  | `ui_enter_console()` |
| `snap` | `tsc_pause_begin` → `snapshot_save_debug` → `tsc_pause_end` |
| `dump` | `debug_freeze_request("trap", FALSE)` → freeze.c 번들, 계속 |
| `ring` | `blkring_anomaly(cond명)` → 8 MB 실행링 + 지연 스냅샷 |
| `irq<N>` | `pic_inject_irq(N)` |
| `exit` | **§exit** — 엔진 실행 끝.  정책층이 없어 오늘은 `_exit(0)`(프로세스 종료)로 발현한다 |

## 4. 조건별 메모

| 조건 | 발화 자리 · 비고 |
|---|---|
| `resume` | 스냅샷 로드 완료, 첫 명령 전 (`vmm_main.c`).  `resume/dump` = 재개 직전 CPU·PIC·i8042 번들 |
| `eip` | 번역시점 브릿지 (§5) — 그 명령 «직전».  `after` = gcount 게이트 |
| `icount` | gcount 스케줄러 (§5) — N번째 게스트 명령 앞 |
| `smi` · `lfb` | 매 SMI / LFB (re)map 카운트+로그, `:N`으로 N번째 |
| `garbage` | real/V86가 IVT/BDA·0-슬레드 실행 — 로그·스택창 무조건 |
| `triple` · `wedge` · `prot` | blkring 이상 계열 (삼중폴트 · 전진 없음 · 렌더가 본 보호이상) |
| `fault` | PM(비 V86) 하드웨어 폴트 배달.  `fault` = 첫 폴트 · `fault:<eip>`(hex) · `fault:fetch`(#PF · cr2 == CS.base+EIP).  ★같은 스펙이 `[PMFAULT]` 로그(`JIT_PMFAULT_LOG`)의 EIP·fetch 필터도 된다 — 지목은 한 곳 |
| `wwatch` · `rwatch` | JIT 쓰기/읽기 워치 창.  적중 로그는 늘(64건까지), N번째·`nz`(값 ≠ 0)가 맞는 스펙만 발화.  창들의 외곽이 핫패스 거르개다.  읽기는 «읽기 전» 훅이라 값은 안 보인다 (who/where 만).  무장하지 않으면 store/load 게이트 비용이 0이다 (번역시점에 굽는다) |
| `hwatch` · `hrwatch` · `hexec` | **HV 축**(KVM 네이티브 구간)의 DR 트랩 (`KVM_SET_GUEST_DEBUG`).  슬롯 DR0·DR1·DR3 (DR2 = §leaf-bound), 넘치면 ★경고.  적중 로그 늘 (200건 뒤 해제).  DR에 «읽기만» 은 없어 `hrwatch` = 읽기+쓰기 |

## 5. gcount 스케줄러 — `icount` · `eip` 게이트 · bisect

`eip`/`icount`는 실행기 C의 gcount만으로 «명령 경계에서 정확히 정지» 를 못 한다 — JIT 링커가 브릿지를 달아야 한다.

- 명령 경계 브릿지(§ibridge — DESIGN-JIT-EMIT-C.md §9.15)의 예산 칸이 명령마다 `jit_cpu_t.budget_left`를 −1, 0이면 그 명령 «앞» 에서
  side-exit (`jit.c` §xcount).  **번역시점 opt-in**(`jit_budget_bridge_on()`)이라 평시엔 없고(비용 0), 무장하면 캐시
  flush 후 핫블록이 브릿지째 재번역된다.
- 파생 gcount: `gcount = g_xcount_base − budget_left` (run.c).  예산이 없으면 base = `XCOUNT_BIG`이라 gcount가 무한
  증가한다.

**정렬 큐 + 커서:**
1. 부팅 파싱 때 gcount 이벤트(`icount:N`, `eip`의 after 게이트, `JIT_BUDGET` bisect/perm-HV 목표 —
   `trap_gcount_set_bisect`)를 **오름차순 정렬**.  `budget_left` = 첫 이벤트까지의 갭, base = 첫 목표, 커서 = 0.
2. `budget = 0` → 커서가 겨냥한 이벤트가 due (검색 불필요).  같은 gcount의 이벤트를 다 발화하고 커서 전진,
   `budget_left` = 다음 «다른» gcount − 현재, base = 다음 목표로 재장전 (gcount는 매끈하게 이어진다).
3. 마지막 이벤트 뒤 base = `XCOUNT_BIG`.

bisect/perm-HV는 큐의 한 이벤트(도달 시 행동 = HV 전환)라 `budget = 0` 경로가 하나다.

예산 목표는 «큐 둘의 min» 이다 — 트랩 큐(icount·bisect)의 다음과 재생 큐(`JIT_REPLAY`의 IRQ·DMA)의 다음
(`run.c` `sched_retarget`).  재생 큐는 따로 두고 거기서 합친다.

**한 처리점(`run.c` `jit_budget_hit`), 두 식별 경로:**
- **ip 트랩(`eip`)**: 주소라 `budget = 0`으로 나오지 않는다.  타깃 cs:ip 명령을 번역할 때 **전용 브릿지**(jit.c
  §ibridge)를 심고, 그 `g_traps[]` 인덱스를 즉값으로 구워 발화 시 `g_trap_eip_idx`에 적고 side-exit 한다 → 
  `trap_eip_fire(idx)`.  런타임 무장은 `g_trap_eip_arm[idx]`(브릿지가 검사, one-shot 뒤 0).  `after` 게이트는
  스케줄러가 gcount = after에 «eip 브릿지 무장» 이벤트로 처리한다.
- **gcount 트랩**: `budget = 0` → `trap_gcount_fire_due(cur, &stop, &bisect_due)` — 스케줄러 커서가 곧 정체다.
- `snap`/`dump`는 인라인 발화 후 계속.  정지 행동(`con`)이나 bisect 도달이면 `JIT_EXIT_TRAP`으로 버스트를 끊어
  `vcpu_run`이 처리한다.

## 관련
- 행동 인프라: `src/guest/debug/freeze.c` (`debug_freeze_request`/`_service`)
- 조건 인프라: `src/guest/debug/wwatch.c` · `blkring.c` · `src/guest/cpu/x86/jit/run.c` (`jit_gcount` · §budget-bridge)
- 사용법 표: `DEBUG-INFRA.md` (TRAP 행)
