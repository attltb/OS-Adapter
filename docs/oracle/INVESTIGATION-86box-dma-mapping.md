# INVESTIGATION — 86Box 8237 DMA 상태 ↔ 우리 페이로드 매핑

> 86Box ↔ 우리 DMA 스냅샷 페이로드의 필드 매핑 (설계 = [DESIGN-86BOX-SNAPSHOT.md](../platform/DESIGN-86BOX-SNAPSHOT.md) D1).
>
> 대조 대상
> - 86Box: `tools/86box/src/src/dma.c` (+ `include/86box/dma.h`)
> - 우리: `src/guest/dma/dma.c` §Snapshot support (`dma_snap_v2_t`, magic `'DMA '`, v2)
> - 86Box 모듈: `tools/86box/src/src/dma.c` 끝의 `osa_dma_*` (파일-static 접근 때문에 그 안에 둔다)
> - §3 은 각 항목의 처리 결과까지 담는다.
> - 타겟 머신 = i440fx + PIIX3 (실험 ini 기본).  아래 «타겟머신 밖» 은 다른 칩셋에서만
>   초기화되는 경로라는 뜻이지, 없는 상태라는 뜻이 아니다.

## 0. 제일 큰 차이 — 전송 모델 자체가 다르다

이게 나머지 모든 필드 차이의 뿌리라서 먼저 적는다.

- **86Box = 장치가 바이트 단위로 당긴다(pull).**  FDC/SB16 이 `dma_channel_read()` /
  `dma_channel_write()` 를 한 바이트씩 호출한다.  카운트 감소는 **다음 호출로 미뤄져**
  `dma_stat_adv_pend` 비트에 걸려 있다가 `dma_channel_advance()` 에서 처리된다.
  컨트롤러는 «전송중» 이라는 지속 상태를 스스로 들지 않는다.
- **우리 = 컨트롤러가 블록으로 민다(push).**  장치가 `dma_set_drq()` 를 부르면
  `dma_service()` 가 등록된 콜백에 버퍼째 넘기고 그 자리에서 주소·카운트를 다 옮긴다.

∴ 86Box 의 `dma_stat_adv_pend` 는 우리에게 대응물이 없고, 우리의 `dack[]`/`hlda` 는
86Box 에 대응물이 없다.  **후자는 손해가 없다** — 86Box 의 전송은 원자적이라 세이프포인트
(`pc_run()` 진입부, D3)에서 항상 유휴다.  즉 86Box→우리 방향에서 `dack`/`hlda` 는 0 이
맞는 값이지 «몰라서 0» 이 아니다.

`dma_req_is_soft` 도 같은 이유로 스냅샷 필드가 아니다 — `dma_block_transfer()` /
`dma_mem_to_mem_transfer()` 안에서만 1 이고 함수를 나오기 전에 0 으로 되돌린다
(`dma.c:142,156,169,177`).  세이프포인트에선 언제나 0.

## 1. 채널 상태 — `dma_t dma[8]` ↔ `s[2].chan[4]`

86Box 는 채널 0-7 을 평면 배열로 들고 컨트롤러 구분을 인덱스 비트 2 로만 한다.
우리는 `s[0]`=DMA-1(ch 0-3), `s[1]`=DMA-2(ch 4-7).  ∴ `dma[i]` ↔ `s[i>>2].chan[i&3]`.

| 86Box | 우리 | 비고 |
|---|---|---|
| `ab` (u32) | `base_address` (u16) + `page_reg` | **표현 다름** — §1.1 |
| `ac` (u32) | `current_address` (u16) + `page_reg` | 위와 같음 |
| `cb` (u16) | `base_count` | 1:1 |
| `cc` (**int**) | `current_count` (u16) | **부호 주의** — §1.2 |
| `page` (u8) | — | `page_l` 의 마스킹된 파생본.  §1.1 |
| `page_l` (u8) | `page_reg` | 게스트가 쓴 raw 바이트.  이쪽이 1:1 |
| `page_h` (u8) | `page_high` (v2) | 0x480-0x487 high page.  우리 엔진은 미구현, 86Box 축에선 완전 왕복 — §3-5 |
| `mode` (u8, raw) | `mode_reg` (v2, raw) | v1 은 4필드 디코드라 하위 2비트를 잃었다 — §1.3 |
| `size` | (컨트롤러 인덱스로 암시) | `(c & 4) ? 1 : 0` 고정.  PS/2 에서만 바뀜 |
| `transfer_mode`, `ext_mode` | **없음** | 0x40B/0x4D6 확장모드.  타겟머신 밖 |
| `ps2_mode`, `arb_level`, `io_addr` | **없음** | PS/2 MCA 전용.  타겟머신 밖 |
| `sg_command`/`sg_status`/`ptr`/`ptr_cur`/`ptr0`/`enabled`/`addr`/`count`/`eot`/`wp` | **없음** | scatter-gather.  §3 |
| `m`, `stat`, `stat_rq`, `command`, `base` | — | **dead** — 같은 이름의 전역이 실제 상태를 든다.  트리 전체 grep 0 건 |
| — | `used` | 호스트측 장치 등록 여부.  게스트 상태 아님 — §4 |

### 1.1 주소 — 여기가 제일 미끄럽다

86Box 의 `ab`/`ac` 는 **완성된 물리 주소**다.  page 를 이미 합쳐 넣었고, 16비트 채널은
주소 레지스터 값이 `<<1` 된 채로 들어 있다 (`dma16_write`: `val<<1` / `val<<9`).
읽을 때 되돌린다 (`dma16_read`: `(ac >> 1) & 0xff`).

우리는 `base_address`/`current_address` 가 **레지스터 raw**(16비트 채널이면 워드 단위)이고
합성은 전송 시점에 한 번 한다 (`dma.c:223`).

∴ 변환:
```
86Box → 우리 :  base_address    = (ab >> ma_sl) & 0xffff
                current_address = (ac >> ma_sl) & 0xffff
                page_reg        = page_l                  /* raw, 마스킹 안 된 쪽 */
우리 → 86Box :  ab = (page_l_masked << 16) | (base_address    << ma_sl)
                ac = (page_l_masked << 16) | (current_address << ma_sl)
                page_l = page_reg ;  page = page_l_masked
   여기서 page_l_masked = (ch >= 5) ? (page_reg & 0xfe) : page_reg   /* AT 기준 */
```

★ **`& 0xfe` 가 우리 쪽 버그를 지목한다.**  16비트 채널(5·6·7)에서 실물 8237 은 A16 을
**주소 레지스터**에서 뽑고 page 비트 0 은 쓰지 않는다.  86Box 는 이걸 `page & 0xfe` +
`ab & 0xff01ffff` 로 정확히 모델링한다 (`dma_page_write`, `dma.c:994-1002`).
우리는 `(page_reg << 16) | (current_address << 1)` 로 **OR** 한다 (`dma.c:223`,
`dma_channel_phys` 도 같음) — 게스트가 ch5-7 page 에 홀수 값을 쓰면 A16 이 오염된다.
D1 래칫이 예고한 그대로의 갭이다.  (ch 0-3 은 `dma_at` 이 참이라 raw 8비트 그대로 = 일치.)

### 1.2 카운트

86Box `cc` 는 `int` 이고 TC 에서 `cc--` 후 `cc < 0` 을 본다 (`dma_channel_advance`,
`dma.c:1565`).  autoinit 이면 `cc = cb`, 아니면 마스크 세트.
우리 `current_count` 는 UINT16 이고 `0xFFFF` 로 언더플로한 것을 TC 로 본다 (`dma.c:308`).
비트패턴은 같지만 **86Box 쪽으로 넣을 때 부호 확장이 필요**하다: `0xFFFF → -1`.
그냥 넣으면 65535 가 되어 TC 가 65536 바이트 뒤로 밀린다.

### 1.3 모드 — 왕복에서 2비트가 소실된다

86Box 는 0x0B 에 쓴 바이트를 그대로 `mode` 에 둔다.  우리는 4개 필드로 디코드하고
**하위 2비트(채널 선택)를 버린다.**  그래서 86Box→우리→86Box 왕복이 그 2비트를 잃는다.

복원은 안전하다 — 0x0B/0xD6 쓰기는 정의상 `val & 3 == 채널번호` 이므로
`mode = (mode_type<<6)|(address_decrement<<5)|(autoinit_enable<<4)|(transfer_type<<2)|(ch&3)`
로 재구성하면 원래 바이트가 그대로 나온다.  ★단 `wd76c10.c:1265` 처럼 `dma[c].mode` 를
그대로 읽어 게스트에 돌려주는 칩셋이 있으므로, 재구성이 아니라 «버린다» 로 두면 안 된다.

## 2. 컨트롤러/전역 상태

| 86Box | 우리 | 비고 |
|---|---|---|
| `dma_wp[2]` | `flip_flop[2]` | 1:1 ✓ |
| `dma_m` (u8 flat, 8ch) | `mask[2][4]` | 비트 재배치만 |
| `dma_stat` (u8 flat, TC) | `status_reg[2]` bit 0-3 | 분해/합성 |
| `dma_stat_rq_pc` (u8 flat, DRQ) | `status_reg[2]` bit 4-7 · `drq[2][4]` | 우리는 같은 정보를 **두 곳**에 든다 (§4) |
| `dma_command[0]` | `s[0].command_reg` | 1:1 ✓ |
| `dma_command[1]` | `s[1].command_reg` | **86Box 가 절대 안 쓴다** — §5 |
| `dmaregs[3][16]` | `dmaregs[3][16]` (v2) | v1 의 `ext_page_reg[16]` 이 부분집합이라 흡수 — §3-3 |
| `dma_stat_rq` | 없음 | 바이트 pull 모델 산물.  §0 |
| `dma_stat_adv_pend` | `adv_pend` (v2, 왕복만) | **진짜 지속 상태** — §3-4 |
| `dma_req_is_soft` | 없음 | 세이프포인트에서 항상 0.  §0 |
| `dma_e` | 없음 | 채널 인에이블.  `dma_reset` 이 0xff, via_pipc 만 건드림.  타겟머신 밖 |
| `dma_advanced`/`dma_mask`/`dma_at`/`dma_sg_base` | 없음 | 칩셋 구성값.  D2(동일 구성으로 부팅된 머신에 로드)가 커버 |
| `dma_buffer`/`dma16_buffer` | `dma_buf` | 둘 다 전송 내부 스크래치.  저장 대상 아님 ✓ |
| `dma_ps2` | 없음 | PS/2 전용 |
| — | `hlda`, `dack[2][4]` | 86Box 에 없음.  §0 대로 항상 0 이 정답 |

## 3. D1 래칫이 뽑아낸 «우리 갭» 목록 — 그리고 처리 결과

D1 = 86Box 가 들고 있는데 우리 페이로드에 자리가 없으면 그건 포맷 차이가 아니라 우리
구현의 갭이다.  적용 결과:

1. **★ch5-7 page 비트 0 — 우리 버그였다.**  §1.1.  합성식을 `dma_phys_addr()`
   하나로 모으고 16비트 컨트롤러에서 `page & 0xFE` 를 적용했다.  호출처가 둘
   (`dma_service` · `dma_channel_phys`)이라 갈라져 있던 것을 합쳤다.

2. **★소프트 요청과 마스크 — 우리 버그였다.**  86Box 는 소프트 요청에 마스크를 안 건다.
   - 독립 축: **QEMU** (`hw/dma/i8257.c`)는 포트 0x09 에서 `status` 비트를
     세우고 `i8257_dma_run()` 을 부르는데, 거기서 `(0 == (d->mask & mask))` 로
     **마스크를 검사한다** — 우리와 같다.  **DOSBox** 는 Request 레지스터를 아예
     무시한다(`case 0x9: break;`).  즉 2 대 1 로 우리 쪽이 다수였다.
   - **다수결이 아니라 절대기준으로 닫았다** ([[feedback_absolute_ground_truth_beats_oracle_diff]]).
     82C37A 데이터시트(Intersil/Renesas FN2967 rev 4.00) 원문:
     > **Mask Register** — "Each channel has associated with it a mask bit which can
     > be set to disable an **incoming DREQ**. ... This disables all **hardware** DMA
     > requests until a Clear Mask Register instruction allows them to occur."
     >
     > **Request Register** — "The 82C37A can respond to requests for DMA service
     > which are initiated by software as well as by a DREQ. ... These are
     > **non-maskable** and subject to prioritization by the Priority Encoder network."
   - ∴ 마스크는 **하드웨어 DREQ 라인만** 게이트한다.  **86Box 가 옳고 우리와
     QEMU 가 틀렸다.**  ★오라클 다수결로 닫았으면 정확히 반대로 갔을 자리다.
   - 구현: `soft_req[4]`(진짜 Request 레지스터)를 컨트롤러 상태에 추가하고,
     서비스 자격을 `dma_chan_eligible()` 한 곳으로 모았다 —
     `status 비트 && (soft_req || !mask)`.  Reset/Master Clear 가 지운다
     (데이터시트 명시).  서비스 후에도 지운다 — DREQ 라인과 달리 내려 줄 장치가
     없어서 남겨 두면 영원히 재발화한다(원본 8237A 는 "cleared upon generation
     of a TC" 로 명시).
   - 부수 효과: status 비트 4-7 은 «마스크와 무관하게» 요청중을 뜻하므로
     (데이터시트 Status Register 절), DREQ 를 내릴 때 소프트 요청이 남아 있으면
     status 를 지우지 않도록 고쳤다.

3. **`dmaregs[3][16]` readback shadow — 자리 만들고 기록까지, 읽기는 안 바꿨다.**
   우리 `ext_page_reg[16]` 이 이 shadow 의 부분집합이었으므로 **합쳤다** —
   추가 배열이 아니라 `ext_page_reg` 를 `dmaregs[2]` 로 대체했다(관측 동작 동일).
   포트 쓰기는 세 블록 모두 기록한다.  ★단 write-only 레지스터 **읽기** 는
   그대로 0xFF(부동 버스) 로 둔다 — 데이터시트가 정하지 않은 영역이라 D4b
   «세부 일치» 이고, 절대기준 없이 오라클을 따라가지 않는다.  바이트는 들고
   있으니 나중에 바꾸려면 한 줄이다.

4. **`dma_stat_adv_pend` — 자리만.**  86Box 의 지연 카운트 감소.  우리 블록
   전송 모델엔 대응물이 없어 `adv_pend` u8 로 왕복만 시킨다.
   ★우리→86Box 교차 로드는 여기 0 을 넣는다 = «반 바이트 어긋난» 상태를 못
   옮긴다.  전송 중 스냅샷의 알려진 한계.

5. **`page_h` / 0x480-0x487 — 자리만 있고 86Box 축에서는 완전 왕복한다.**
   우리 엔진은 구현하지 않는다(PIIX3 가 `dma_high_page_init()` 을 안 부른다) —
   우리 쪽 save 는 0 을 쓰고 load 는 무시한다.  86Box 쪽 모듈은 `d->page_h` 를
   그대로 싣고 되돌리므로 오라클 축에서는 손실이 없다.

6. **scatter-gather**, 7. **`ext_mode`/`transfer_mode`**, **PS/2 필드** — 자리도
   만들지 않았다(ali1543 / intel_sio / MCA 전용, PIIX3 밖).  필요해지면 v3.

## 4. 우리가 들고 86Box 가 안 드는 것

- `hlda`, `dack[2][4]` — §0.  86Box→우리 방향에서 0 이 정답.
- `used[2][4]` — 어느 장치가 그 채널에 콜백을 걸었는가.  **게스트 상태가 아니라 호스트
  레지스트리**다.  D2(이미 부팅된 머신에 값만 덮어쓴다) 아래에선 로드 시점에 이미
  올바르게 채워져 있으므로, 스냅샷에서 복원하면 오히려 덮어쓸 위험이 있다.
  → v2 는 **저장은 하되 로드는 무시**한다 (§6).
- `drq[2][4]` 와 `status_reg` bit4-7 이 **같은 정보의 이중장부**다 (`dma_set_drq` 가 둘 다
  건드린다).  86Box 는 `dma_stat_rq_pc` 하나뿐.  왕복에서 둘이 어긋나면 우리 버그다 —
  게이트가 잡아 줄 것.

## 5. 86Box 쪽 결함 하나 — `dma_command[1]`

`dma16_write` 의 `case 8` 은 **아무것도 안 하고 return** 한다 (`dma.c:904`).  즉 포트
0xD0(DMA-2 command) 쓰기가 통째로 버려진다.  그런데 `dma_channel_read/write/read_only`
는 채널 4-7 에 대해 `dma_command[1] & 0x04`(controller disable)를 읽는다
(`dma.c:1473,1497,1604`).  ∴ 86Box 에서 DMA-2 는 영원히 disable 될 수 없다.

우리 쪽은 0xD0 을 정상적으로 `s[1].command_reg` 에 저장한다 — **이쪽이 맞다.**
[UPSTREAM-DEFECTS.md](UPSTREAM-DEFECTS.md) §1.8.

마샬링에선: 우리 → 86Box 로 `dma_command[1]` 을 직접 써 넣으면 86Box 가 자기 콜드부팅
으로는 도달 못 하는 상태가 된다.  왕복 게이트(`snapcheck`)는 그래도 통과하지만,
그 실행은 D5 대로 **독립 축이 아니다**.  써 넣되 주석으로 못 박는다.

## 6. 페이로드 v2 — 확정 + 검증 결과

`dma_snap_v2_t` (188 B).  양축이 `_Static_assert` 로 12/68/188 을 못 박는다 —
한쪽만 바꾸면 컴파일이 깨진다.

| | v1 → v2 |
|---|---|
| mode | 디코드 4필드 → **raw 1바이트**.  우리 쪽도 `mode_reg` 하나로 단일화하고 사용처는 `chan_mode_*()` 접근자로 (이중장부 제거).  raw 여야 하는 이유는 §1.3 |
| 추가 | `soft_req[4]`(Request 레지스터) · `page_high`(채널당) · `adv_pend` · `dmaregs[3][16]` |
| 대체 | `ext_page_reg[16]` → `dmaregs[2]` 의 부분집합이라 흡수 |
| 유지하되 로드는 무시 | `used[4]` — 호스트 레지스트리지 게스트 상태가 아니다(§4) |

### 검증 — 왕복 게이트만으로는 부족하다

`snapcheck`(save→load→save 바이트 동일)는 PASS 하지만, 그것만으로 모듈을 검증할 수
없다.  `osa_snap.c` 재생 게이트 주석이 이미 지적한 그대로다 — «왕복은 우리가 저장한
바이트끼리 비교하는 것이라, 로드가 통째로 뭉개도 A 와 B 가 같게 나온다».

그래서 **살아있는 머신을 통과시키는 검사**를 따로 했다:

1. 스냅샷을 뜬다 → 파일 안의 DMA TLV 188 B 를 **구별되는 값으로 직접 패치**
   (주소·카운트·페이지·raw mode·마스크·flip-flop·status·adv_pend·dmaregs,
   그리고 ch5 page 를 **홀수 0x07** 로 — `&0xFE` 유효페이지 경로를 태우려고)
2. `snapload` → 6초 실행 → `snapsave`
3. 나온 페이로드를 패치한 것과 필드 단위로 대조

결과: **왕복해야 하는 필드 불일치 0건.**  대응물이 없어 떨어져야 하는 필드
(`dack` · `soft_req` · `used` · `hlda`)는 전부 0 으로 정확히 떨어졌다.
이건 로드가 실제로 살아있는 머신에 전부 써 넣고 세이브가 도로 읽어온다는 뜻이라,
바이트 동일 왕복보다 훨씬 센 증거다.

★**두 번 헛짚었고 둘 다 내 계측 결함이었다** — 기록해 둔다:
- TLV 헤더를 24 B 로 가정했는데 실제 **16 B**(`snap_inspect.py TLV_HEADER_SIZE`).
  8바이트 어긋난 패치가 «필드가 안 돌아온다» 로 보였다.  더 나쁜 건 그 어긋난
  값을 머신에 로드해 놓고 다음 baseline 을 거기서 떴다는 것 — 오염이 다음
  실험으로 번졌다.
- `snapsave` 뒤 «파일이 비어있지 않다» 로 기다렸다.  86run.sh 가 주석으로
  경고하는 그대로 «큐에 넣었다 ≠ 다 썼다» 라, 1242 B 짧은 파일을 복사해 패치했고
  로드가 RAM RLE 단계에서 실패했다(`load FAILED (부분 적용됨)`).  장치 TLV 는
  메모리보다 **앞** 이라 DMA 결과 자체는 유효했지만, 크기가 안정될 때까지
  기다리도록 고쳐 다시 돌렸다.
∴ 스냅샷 파일을 손으로 만질 땐 **헤더 크기는 정본 도구에서 읽고, 저장 완료는
크기 안정으로 확인**한다.

## 7. 우리 장치의 미해결

- **`current_count` 0xFFFF 의 중의성**: 86Box `cc` 는 int 라 «TC 도달(-1)» 과
  «65536 바이트 전송을 방금 프로그램함(0xFFFF)» 을 구분한다.  우리 UINT16 은
  둘을 같은 비트패턴으로 접는다 — 우리 엔진의 TC 판정
  (`current_count == 0xFFFF`) 자체가 같은 중의성을 갖는다.  마샬링 손실이 아니라
  **우리 장치 모델의 한계**다.  마샬링은 0xFFFF → -1 로 부호 확장한다(§1.2).
- **포트 0x09 읽기**: 82C37A 데이터시트는 Request 레지스터가 읽히며 «비트 4-7 은
  항상 1, 비트 0-3 은 채널별 request 비트» 라고 한다.  우리는 0x09 읽기에
  0xFF 를 준다(86Box 는 자기 shadow).  0x0F(마스크 readback)는 이미 그 규약으로
  구현돼 있으므로 대칭이 안 맞는다 — 다만 PIIX3 내장 8237 이 실제로 그런지가
  불확실해 이번 범위에서는 건드리지 않았다.
- **전송 모델**: §0.  블록 push vs 바이트 pull 은 페이로드로 메울 수 없다.
  재생 게이트(M3)가 이걸 물을 유일한 도구다.

