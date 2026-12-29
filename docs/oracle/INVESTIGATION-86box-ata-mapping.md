# INVESTIGATION — 86Box IDE/ATA 상태 ↔ 우리 페이로드 매핑

> 86Box ↔ 우리 ATA 스냅샷 페이로드의 필드 매핑 (설계 = [DESIGN-86BOX-SNAPSHOT.md](../platform/DESIGN-86BOX-SNAPSHOT.md) D1).
> 86Box 쪽 마샬링(`hdc_ide.c` 끝 `osa_*`)과 우리 `ata.c` §Snapshot support 가 이 표를 따른다.
>
> 대조 대상
> - 86Box: `tools/86box/src/src/disk/hdc_ide.c` (+ `include/86box/hdc_ide.h`).
>   ATAPI 는 별도 — `scsi_common_t`(`include/86box/scsi_device.h`) + `cdrom.c`.
> - 우리: `src/guest/disk/ata.c` §Snapshot support
> - §3 은 각 항목의 처리 결과까지 담는다.
> - 타겟 = i440fx + PIIX3 의 PCI IDE 2채널.  버스마스터(BMDMA) 레지스터는 이 모듈이
>   아니라 `src/guest/pci/piix3_ide.c` 의 자기 모듈(`piix3_ide_snap_v1_t`)이 든다 —
>   칩셋 항목.

## 0. 인덱싱 — 먼저 맞춰 둘 것

86Box 는 드라이브를 **평면 배열** `ide_drives[10]` 로 들고 채널은 `ide_boards[4]` 다.
`ide_drives[(board << 1) + d]` (`hdc_ide.c:2936, 3006`).  board 0 = primary(0x1F0),
board 1 = secondary(0x170) (`hdc_ide.c:3169` 및 `HDC_*_BASE`).

∴ 우리 `channels[c].drive[d]` ↔ 86Box `ide_drives[(c << 1) + d]`,
   우리 `channels[c]` ↔ 86Box `ide_boards[c]`.

## 1. ★제일 큰 차이 — 전송 모델 (DMA·FDC 와 같은 뿌리, 그런데 결론이 다르다)

- **86Box**: 명령이 `ide->buffer`(128 KB)에 섹터를 채우고, 게스트가 `tf->pos` 를
  2씩 올려 가며 뽑는다.  `pos` 는 **512 에서 랩**하고, 랩할 때 `secount--` +
  `ide_next_sector()` + 콜백 재무장 (`ide_read_data`, `hdc_ide.c:2045-2075`).
- **우리**: `sector_buf` 가 **최대 64섹터 배치 프리페치**다.  `buf_pos` 는 배치
  전체에 걸친 워드 인덱스이고 `batch_cur_sect`/`batch_n`/`batch_lba` 가 배치를
  관리한다 (`load_next_sector`/`flush_sector`, `ata.c`).  배치는 백엔드
  왕복을 줄이려는 **호스트측 최적화**다.

★**여기서 FDC·DMA 와 결론이 갈린다.**  거기서는 «세이프포인트에서 전송은 언제나
유휴» 라 전송중 버퍼가 아예 상태가 아니었다.  ATA 는 아니다 — 게스트는 `insw` 로
한 섹터를 256번에 나눠 뽑고 세이프포인트(`pc_run()` 진입부)는 명령 경계라 **그
중간에 얼마든지 걸린다.**  ∴ **전송중 섹터 데이터는 진짜 상태다.**

그럼 배치 전체를 실어야 하나?  아니다 — 갈라서 봐야 한다.

- **READ 의 미소진 프리페치**: 순수 캐시다.  `pio_lba` 가 다음 읽을 LBA 를 가리키고
  있으므로 로드 후 디스크에서 다시 읽으면 된다.  **싣지 않는다.**
- **WRITE 의 «채워졌지만 아직 안 쓴» 섹터들**: 캐시가 아니다.  게스트가 이미 건네준
  데이터인데 디스크에 없다.  버리면 **게스트 쓰기가 사라진다.**
- **양쪽의 «지금 진행중인 512 B 섹터»**: 진짜 상태.  **싣는다.**

★처리: **저장 시점에 계류중인 WRITE 배치를 디스크로 flush 한다.**  실물 컨트롤러는
섹터가 완성될 때마다 이미 썼을 것이고 우리 배칭이 그걸 늦추고 있을 뿐이므로, flush
는 우리를 **더** 충실하게 만든다.  그러면 남는 것은 진행중 512 B 하나뿐이라 페이로드가
86Box 모델(`buffer` 의 현재 섹터 + `pos`)과 정확히 같은 모양이 된다.
디스크가 스냅샷에 안 들어간다는 규약(D2: 저장 때와 같은 디스크로 로드)과도 어긋나지
않는다 — 게스트가 이미 «썼다» 고 믿는 섹터가 디스크에 있는 것뿐이다.

대안(배치 32 KB 를 통째로 싣기)은 86Box 가 만들 수 없는 32 KB 짜리 «우리 전용» 구역을
만든다 — 지금 걷어내려는 «구조체 원본 덤프» 냄새 그대로다.

## 2. 표현이 다른 것들 — 변환식

### 2.1 태스크 파일

86Box 는 `ide_tf_t` 하나에 union 으로 ATA/ATAPI 두 이름을 겹쳐 둔다.

| 82077 아니고 ATA 레지스터 | 86Box `tf->` | 우리 | 비고 |
|---|---|---|---|
| Status | `atastat` | `status` | 1:1 |
| Error | `error` | `error` | 1:1 |
| Features | `cylprecomp` | `features` | 1:1 (쓰기 포트가 Error 와 겹침) |
| Sector Count | `secount` | `nsect` | 1:1.  ATAPI 에선 phase(C/D·I/O) |
| LBA low | `sector` | `lbal` | 1:1 |
| LBA mid/high | `cylinder` (u16) | `lbam` + `lbah` | `cylinder = lbah<<8 \| lbam` |
| Device/Head | `drvsel` (drive 마다) | `device_reg` (**채널마다**) | §2.2 |
| 데이터 위치 | `pos` (섹터 안 바이트) | `buf_pos` (배치 전체 워드) | §1 · §2.3 |

### 2.2 Device/Head 레지스터 — 채널당 하나가 맞다

실물 ATA 에서 Device/Head 는 **채널에 하나**다(양 드라이브가 같은 쓰기를 본다).
우리는 `ata_channel_t.device_reg` 로 그렇게 들고 있다.  86Box 는 드라이브마다
`tf->drvsel` 사본을 두고 쓰기를 양쪽에 전파하며 선택은 `ide_boards[b]->cur_dev` 로
따로 든다.  ∴ 페이로드는 우리 모양(채널당 하나)을 쓰고, 86Box 로더가 두 드라이브의
`drvsel` 에 같이 써 넣고 `cur_dev` 를 비트 4 에서 유도한다.

### 2.3 전송 위치

```
우리 → 페이로드 :  pio_pos = (buf_pos - batch_cur_sect * 256) * 2      /* 섹터 안 바이트 */
                   pio_buf[drive] = sector_buf[batch_cur_sect*256 ..] 의 512 B
페이로드 → 우리 :  batch_n = 1 ; batch_cur_sect = 0
                   buf_pos = pio_pos / 2
                   sector_buf[0..255] = pio_buf[drive]
                   batch_lba = pio_lba          /* WRITE 는 §1 대로 flush 됐다 */
86Box  ↔ 페이로드:  pio_pos = tf->pos ;  pio_buf = buffer 의 현재 섹터 512 B
```

로드 후 우리 `load_next_sector()` 는 `batch_cur_sect + 1 < batch_n` (= `1 < 1`) 이
거짓이라 `pio_lba` 에서 새 배치를 받아 온다 — 프리페치를 버려도 정확히 이어진다.

### 2.35 ★shadow 드라이브 — 두 드라이브가 태스크 파일을 **공유**한다

슬레이브가 없고 마스터가 있는 채널에서 86Box 는 슬레이브를 shadow 로 만든다
(`ide_drive_reset`, `hdc_ide.c:3319-3323`):

```c
ide_drives[d]->type = ide_drives[d ^ 1]->type | IDE_SHADOW;
free(ide_drives[d]->tf);
ide_drives[d]->tf = ide_drives[d ^ 1]->tf;     /* ★같은 구조체를 가리킨다 */
```

∴ 그 쌍에서 **태스크 파일은 레지스터 하나**다.  `lba_addr`·`blocksize`·`cfg_*`·
`buffer`·`irqstat` 등 `ide_t` 자체의 필드는 드라이브마다 따로다.

실전 영향 둘:
- 로더가 쌍의 두 슬롯에 tf 를 쓰면 **나중 쓰기가 이긴다.**  같은 값이 오면 무해하다.
- 검증에서 쌍에 **서로 다른 값**을 넣으면 안 된다 — 하드웨어가 가질 수 없는 상태라
  «절반만 왕복» 처럼 보인다.
- `present` 는 `ide->type & ~IDE_SHADOW` 라 shadow 도 마스터의 타입을 보고한다.

### 2.4 ★`lba_addr` 는 싣지 않는다 (이중장부)

86Box 는 태스크 파일과 **별도로** `ide->lba_addr` 를 들고, sector/cyl_lo/cyl_hi/head
쓰기마다 해당 바이트를 갱신한다 (`hdc_ide.c:1708-1776`).  즉
`lba_addr == (head & 0xF)<<24 | cylinder<<8 | sector` 로 **완전히 유도된다.**
「원장 하나」 규칙대로 싣지 않고 86Box 로더가 재유도한다.
`ide_get_sector()` 가 CHS 모드에서는 `cfg_spt`/`cfg_hpc` 로 계산하므로 그쪽도 문제없다.

★**그 두 원장이 실제로 어긋나 있다 — 왕복 게이트가 잡아냈다.**  §2.35 의 shadow
드라이브는 tf 를 공유하지만 `lba_addr` 은 사적 필드라, 자기가 선택되지 않은 동안의
레지스터 쓰기를 놓쳐 낡는다.  실측(FreeDOS 프롬프트): 공유 tf 가 cylinder=3 ·
sector=0xB3 (= LBA 0x3B3) 인데 마스터의 `lba_addr` = 0x3B3, shadow 의 것은 **0xB3**.
86Box 안에서는 shadow 가 독립적으로 주소지정되지 않으므로 증상이 없다 — 그래서
UPSTREAM-DEFECTS 에 올리지 않고 여기 적어 둔다(증상 없는 내부 중복).

★**그리고 이게 내 버그를 하나 만들었다.**  save 를 `ide_get_sector()` 로 썼더니
LBA 모드에서 그 낡은 원장이 페이로드로 들어왔고, load 는 tf 에서 재유도하니
A ≠ B 가 되어 왕복 게이트가 1바이트 불일치로 빨간불을 켰다.  ★원장 하나 규칙을
load 에만 적용하고 save 에 적용하지 않은 것이 원인이다.  **양쪽이 같은 유도식을
쓰게** 고쳤다(`osa_ata_tf_lba()`).  교훈: 파생 필드는 save·load **둘 다** 같은
식에서 나와야 한다 — 한쪽만 고치면 게이트가 그 비대칭을 정확히 집어낸다.

### 2.5 SET MULTIPLE / INITIALIZE DEVICE PARAMETERS

| 86Box | 우리 | 비고 |
|---|---|---|
| `blocksize` | `multi_count` | SET MULTIPLE(0xC6) 블록 크기 |
| `blockcount` | — | 블록 안 진행 카운터.  우리는 `pio_block_sects_left` 로 **역방향**으로 센다 |
| `cfg_spt` / `cfg_hpc` | `cur_spt` / `cur_heads` | INITIALIZE DEVICE PARAMETERS(0x91) |
| `params_specified` | — | 0x91 을 받은 적 있는가.  IDENTIFY 워드 54-56 을 게이트한다 |
| `spt`/`hpc`/`tracks` | (백엔드 지오메트리) | 이미지 고유값 — 호스트 구성, 안 싣는다 |

`blockcount` 와 `pio_block_sects_left` 는 같은 것을 반대로 센다.  둘 다 자리를 만들고
각자 자기 것만 채운다(상대는 0) — 서로의 표현으로 변환하려면 `blocksize` 를 알아야
하는데 그 유도를 로더에 넣느니 자리를 만드는 편이 낫다는 DMA·FDC 의 판단과 같다.

## 3. ★D1 래칫이 뽑은 것

### 3.1 멀티섹터 PIO 중 태스크 파일 진행 — 모드로 갈린다

ATA 스펙은 명령이 끝났을 때 커맨드 블록 레지스터가 **마지막으로 전송한 섹터**를 가리키고 Sector Count 가
0(에러면 남은 수)이 되도록 규정한다.  86Box `ide_next_sector()`(`hdc_ide.c:793`)는:

- **LBA 모드**: `ide->lba_addr++` **만** 한다 — `tf` 의 sector/cylinder/head 는 명령 시작 주소에 멈춰 있다.
- **CHS 모드**: `tf` 의 sector/head/cylinder 를 올린다.

`ide_get_sector()` 는 LBA 모드면 `lba_addr` 을, CHS 모드면 `tf` 로 계산한 값을 돌려준다 — «현재 위치» 의 원장이
모드마다 다른 곳에 있다.  우리 `pio_lba` 가 그 `lba_addr` 자리에 대응하고, CHS 진행은 §11, Sector Count 의
«남은 개수» 는 §10 이다.

### 3.2 PIO 섹터 버퍼 — 우리는 채널마다, 86Box 는 드라이브마다

`sector_buf`/`buf_pos`/`batch_*` 는 **채널마다** 한 벌이다 (`ata.c` `pio_ctx_t g_pio[]` —
Win98 이 두 채널 PIO 를 겹쳐 돌린다).  한 채널의 두 드라이브는 그 한 벌을 나눠 쓴다
(`pio_owner`).  86Box 는 `ide->buffer` 를 **드라이브마다** 갖는다.

페이로드는 86Box 모양(**드라이브당 512 B**)으로 둔다 — 그래야 86Box 축이 잃는 것
없이 실을 수 있고, 우리 쪽 제약이 페이로드에 박히지 않는다.  우리 save 는 전송중인
드라이브의 슬롯에만 쓰고, load 는 그 슬롯에서 채널 버퍼로 되돌린다.

### 3.3 ATAPI — §7 로 옮겼다

## 4. 페이로드에 싣지 않는 것

- **호스트 구성**: `base[2]`·`irq`·`bit32`·`inited`·`board`·`channel`·`hdd_num`·
  `is_jride`·`force_ata3`·`spt`/`hpc`/`tracks`·`mdma_mode`, 우리 `cmd_base`/
  `ctrl_base`·`drive[].disk`.  D2 대로 양축 다 같은 구성으로 부팅해 이미 서 있다.
- **파생**: `lba_addr`(§2.4), `cur_dev`(= device_reg 비트 4), 86Box `ide->drive`
  (= 채널 안 인덱스), `sector_pos`/`do_initial_read`(콜백 내부 진행).
- **READ 프리페치 잔량**: §1 — `pio_lba` 에서 다시 읽는다.
- **버스마스터 DMA 레지스터**: `piix3_ide.c` 의 자기 모듈이 든다(칩셋 항목).
  우리 `dma_pending`/`dma_lba`/`dma_count`/`dma_is_write` 는 «DMA 명령을 받아 두고
  BMDMA start 를 기다리는» 우리 모델의 상태라 여기 싣는다.  86Box 는 DMA 를
  `ide_callback()` 안에서 `bm->dma()` 로 동기 완료하므로 그런 계류 상태가 없다 —
  **0 이 정답**이다(DMA 의 `dack`/`hlda` 와 같은 부류).
- **타이머**: `ide_board_t.timer` / `ide->timer` 는 엔진이 리베이스한다.  장치가 다시
  걸지 않는다 (CMOS 에서 확정한 규약, `osa_snap_timers_rebased()`).

## 5. 확정 레이아웃 — `ata_snap_v2_t`

정본 = `src/guest/disk/ata.c`, 거울 = `tools/86box/src/src/disk/hdc_ide.c` `osa_ata_t`.
양축 `_Static_assert` 로 크기를 못 박는다.

| 블록 | 크기 | 내용 |
|---|---|---|
| `chan[2]` | 2 × 4 = 8 | `device_reg` · `devctl` · pad[2] |
| `drv[4]` | 4 × 48 = 192 | 태스크 파일 + 명령 문맥 + PIO/DMA 진행 (§2) |
| `atapi[4]` | 4 × 320 = 1280 | ATAPI 레코드 (§7) |
| `pio_buf[4][512]` | 2048 | 진행중 섹터 (§1 · §3.2) |
| `atapi_buf[2352]` | 2352 | ATAPI 데이터 버퍼 — 캐노니컬 형태 (§7.2) |

합계 **5880 B** (모듈 버전 3).  엔진 버퍼 경로 상한은 `io_buf` = 64 KB 이므로 여유가 크다
(`snapshot.h` 주석의 «~4 KB» 는 낡았다).

## 7. ATAPI

### 7.1 86Box 의 ATAPI 는 SCSI 명령 상태기계다

`ide->sc` 가 `scsi_cdrom_t` 의 «공용 블록»(`scsi_common_t` 레이아웃)을 가리킨다.
우리 인라인 ATAPI 필드와 대조하면 저쪽에만 있는 것이 무더기로 나온다 — D1 래칫대로
페이로드에 자리를 만들었다:

| 86Box | 페이로드 신설 | 비고 |
|---|---|---|
| `sense[256]` | `sense[256]` | ★우리는 key/asc/ascq **3바이트만** 들고 REQUEST SENSE 응답을 생성한다.  저쪽은 버퍼를 저장해 돌려준다 |
| `packet_status` | `packet_status` | PHASE_*.  우리는 status/nsect 에 인코딩 |
| `unit_attention` | `unit_attention` | |
| `total_length` · `block_len` · `sector_len` · `buffer_pos` | 같은 이름 | |

★`sense[256]` 을 안 실었으면 왕복이 깨졌을 자리다: 실측 baseline 의
`sense[0] = 0xF0`(valid + fixed-format response code 0x70)은 우리 3스칼라 어디에도
대응이 없다.  우리 save 는 모델링하는 세 바이트만 `sense[2]/[12]/[13]` 에 넣고,
양쪽 로더가 «스칼라가 전부 0 이면 sense 버퍼에서 읽는다» 로 서로를 받는다.

반대로 **우리만 있는 것**: `cd_locked`.  86Box 는 PREVENT/ALLOW MEDIUM REMOVAL 의
잠금 상태를 아예 들지 않는다(우리는 MODE SENSE 2A 페이지 비트로 돌려준다).
∴ 그 자리의 0 은 «0 이 정답» 이 아니라 **86Box 쪽 갭**이다.

### 7.2 버퍼 모델이 정반대다 — 그래서 데이터 버퍼는 캐노니컬 형태로 접는다

- 86Box: 한 명령의 결과를 **통째로** `buffer`(realloc, 가변)에 담고 `tf->pos` 로 훑는다.
- 우리: `atapi_next_lba` 에서 **한 블록씩** 흘려보낸다(`atapi_buf` 2352 B).

∴ 페이로드의 데이터 버퍼는 «아직 안 읽은 나머지» 를 **좌측 정렬**한 캐노니컬 형태로
정의했다.  86Box save 는 `buffer[pos .. packet_len)` 을 그대로 싣고(2352 B 안에 들면),
load 는 그것을 `buffer` 앞쪽에 놓고 `tf->pos = 0` 으로 맞춘다.  ∴ 임의 상태에서
1회 왕복은 **항등이 아니라 정규화**이고, 정규화된 형태는 **고정점**이어야 한다.
§7.4 가 그걸 실측으로 확인한다.

한 블록을 넘게 남았을 때는 현재 블록만 싣고 나머지는 우리 스트리밍 상태
(`next_lba` + `remaining_blocks`)로 넘긴다 — 매체 읽기면 저쪽이 다시 읽어 이어갈 수
있다(ATA §1 의 «READ 프리페치는 캐시» 와 같은 논리).  매체 읽기가 아닌 **생성 응답**
(INQUIRY·READ TOC·MODE SENSE …)은 그 방법이 없으므로 `flags` 의 truncation 비트를
세우고 `pclog` 로 남긴다 — ★조용히 잘리지 않는다.

### 7.3 ★86Box 세이프포인트는 ATAPI 데이터 페이즈에 사실상 걸리지 않는다 (실측)

FreeDOS 1.4 LiveCD(실제 ISO 마운트)에서 **부팅중 패키지 적재**와 **`dir d:\ /s /b`
재귀 순회** 두 워크로드로 스냅샷을 **24회** 떴다.  `next_lba` 가 243 → 363 으로
움직여 CD 가 실제로 읽히는 중이었음이 확인되는데도, `packet_status` 는
**24/24 전부 `PHASE_NONE`** 이었다.

이유: 86Box 세이프포인트는 `pc_run()` 진입부(타이머 슬라이스마다 한 번)이고,
2048 B PIO 배출은 한 슬라이스 안에서 끝난다.  ∴ 그 축에서 «전송중 ATAPI 버퍼» 는
거의 관측되지 않는 상태이고, §7.2 의 제한된 처리가 정당하다.
★단 이건 **86Box 세이프포인트 입도의 성질**이지 우리 축의 성질이 아니다 — 우리는
전과 같이 버퍼를 그대로 싣는다.

같은 실측이 준 유용한 수치: 실제 DRQ 블록 = `drq_bytes` = `block_len` = **2048 B**
(한 섹터).  페이로드 한도 2352 B **안**이라 truncation 비트는 한 번도 서지 않았다.

### 7.4 ★검증이 잡은 두 번째 버그 — 왕복마다 1씩 밀리던 `next_lba`

왕복 게이트는 PASS 였다(§7.3 대로 실제 세이프포인트엔 데이터 페이즈가 없어서
그 경로를 안 탄다 — **게이트가 통과했다고 검증된 게 아니다**).  TLV 패치로
`packet_status = PHASE_DATA_IN` 인 상태를 인위적으로 만들어 **두 번** 왕복시키자
`next_lba` 가 `0x3011 → 0x3010` 으로 밀렸다.

원인: save 가 `sector_pos + packet_len/block_len`, load 가 `sector_pos = next_lba - 1`
로 **서로 역함수가 아니었다.**  첫 정규화 뒤 `packet_len` 은 «남은 양»(0x7C0)이라
몫이 1 → 0 으로 떨어지면서 매 왕복 1씩 밀린다.  `next_lba` 를 «지금 블록의 다음»
(`sector_pos + pos/block_len + 1`)으로 정의해 양쪽을 역함수로 맞췄다.

★ATA 의 `lba_addr` 버그(§2.4)와 **같은 종류**다 — save 와 load 가 같은 식을 쓰지
않으면 갈린다.  다만 그때는 왕복 게이트가 잡았고 이번엔 게이트가 못 잡았다:
**정규화하는 표현은 «1회 왕복 항등» 이 아니라 «2회차부터 고정점» 으로 검사해야 한다.**

### 7.5 검증 결과

- 왕복 게이트: PASS (미디어 없는 구성 1,211,138 B / LiveCD 구성 최대 23,571,226 B).
  ★**비어 있지 않게** 통과했다 — baseline 디코드가 `cmd=0x43`(READ TOC),
  `sense = 0xF0/…/key 2/asc 0x3A`(MEDIUM NOT PRESENT, 디스크 없음), `pstat=0xFF`,
  ISO 마운트 시 `cmd=0x28`(READ(10)) · `block_len=2048` 로 전부 정합했다.
- TLV 패치(ATAPI 레코드 289 필드): **283 왕복**, 불일치 6 — 전부 설명됨:
  `packet_dma`(ATA 태스크 파일 Features 비트 0 에서 유도 = 원장 하나),
  `cd_locked`(86Box 미모델링 §7.1), 그리고 버퍼 4필드(§7.2 정규화).
- ★**2회차 왕복 = 0 불일치** — 정규화 형태가 고정점임을 확인(§7.4 수정 후).
- 우리 축: `SNAP_SELFCHECK` PASS, FreeDOS 1.4 부팅 + CD 드라이버 정상.

## 8. ★우리 축 `srt` 가 잡은 세 번째 버그 — «0 을 센티넬로 쓴 이중장부»

**일시적 상태가 아니라 구조적 결함이었다.**  판정이 늦어진 이유가 그 자체로 교훈이다.

### 8.1 증상과 «n=1» 의 정체

우리 앱 콘솔의 `srt`(살아있는 게스트에서 save→load→save 바이트 대조)가 ata 를
diff 로 잡았다 — 한 번 보이고 재현이 안 됐다.  조용한 게스트(FreeDOS 1.4 프롬프트)에서
`srt` 를 5회 돌리면:

```
run 1 : diff ata  section_off=31
run 2..5 : ata 없음
```

★**«한 번만 나온다» 가 결함이 없다는 뜻이 아니었다** — 첫 왕복이 상태를
**영구히 오염**시키고, 그 오염된 값이 **자기 고정점**이라 2회차부터 조용해진다.
「2회차부터 고정점」은 §7.4 에서 정규화 표현의 *합격* 신호였는데, 여기서는
**결함이 숨는 메커니즘**으로 같은 모양이 나왔다.  ∴ 고정점 도달 자체로는
정상·결함을 못 가른다 — 고정점이 «옳은 값» 인지 따로 물어야 한다.

### 8.2 디코드 → 절대기준으로 닫힘

출력 창은 `d-8` 부터라 mismatch 바이트는 창의 **9번째**(인덱스 8)다.
`section_off=31` = `chan[2]`(8 B) 다음 `drv[0]` 레코드 오프셋 23 = `pio_words_left`
상위 바이트, 32-33 = `pio_pos`.

```
A: pio_words_left = 0    pio_pos = 512   ← 배출 완료된 섹터
B: pio_words_left = 256  pio_pos = 0     ← «섹터 하나가 통째로 계류중»
```

오라클을 볼 필요가 없었다.  코드가 그대로 답이다 (`ata_snap_load`):

```c
drv->pio_words_left = o->pio_words_left ? o->pio_words_left
                    : (UINT16)((512 - (o->pio_pos & 0x1FF)) / 2);
```

- save 는 배출 완료를 `words_left=0, pio_pos=512` 로 쓴다.
- `o->pio_words_left == 0` 은 «86Box 가 쓴 페이로드다» 라는 **센티넬**이었다
  (그 축은 이 필드를 일부러 0 으로 두고 `pio_pos` 만 싣는다).
- 그런데 **0 은 우리 축에서 합법값**(배출 완료)이라 자기 스냅샷에서 센티넬이 오발한다.
- 게다가 `512 & 0x1FF == 0` 이라 폴백이 `(512-0)/2 = **256**` 을 만든다.

즉 «전송 없음» → «풀 섹터 계류» 로 바뀐다.  두 번째 save 가 그 256 을 그대로 쓰고
(그때는 truthy 라 폴백을 안 타므로) 고정점이 된다 — 관측된 A/B 바이트와 정확히 일치.

**게스트에 미치는 실제 해**: 로드가 그 드라이브를 `pio_buf` **owner** 로 만들어
`sector_buf` 배치를 재구성한다.  save 시점의 owner 는 0xFF 였으니 그 슬롯은 **전부
0** — 재개된 컨트롤러는 «데이터 레지스터에 0 으로 채운 512 B 가 대기중» 이라고
믿는다.  `sector_buf` 는 드라이브끼리 나눠 쓰므로(§3.2), 진짜 전송중인 드라이브가
따로 있었다면 그 진행중 섹터가 **유령 드라이브에게 밀려 0 으로 덮인다.**

### 8.3 수정 — 원장을 하나로, 판정은 하드웨어 비트로

`pio_words_left` 와 `pio_pos` 는 **같은 양을 반대로 센 것**이다(§2.3).  §4 의
원장 규칙(«derivable 한 것은 싣지 마라»)이 이미 답을 갖고 있었다 — 하나만 싣는다.

- **`pio_pos` 가 유일한 원장**, 86Box 의 `tf->pos` 규약대로 **0..511, 512 에서 랩**.
  `pio_words_left` 는 `rsvd_words_left` 예약 구멍이 됐다(48 B 레코드 모양 유지).
- 랩하는 표현이라 `pos == 0` 이 «전송 없음» 과 «섹터를 막 걸었고 아직 안 옮겼음»
  둘을 겹쳐 갖는다.  ★가르는 것은 **`status` 의 DRQ** — 하드웨어 자신이 쓰는
  비트이고 **양축이 진짜 값을 싣는다**.  우리 엔진은 `pio_words_left > 0 ⟺ DRQ` 를
  불변식으로 지킨다(PIO 경로가 words_left 를 0 으로 떨어뜨리는 **같은 분기**에서
  DRQ 를 내린다, `ata.c` 의 두 자리).
- ★DRQ 만으론 부족하다: **ATAPI 데이터 페이즈도 DRQ 를 든다.**  거기서 위치는
  `atapi_drq_pos`/`buf_pos` 에 있고 `ata_data_read16` 은 ATAPI 분기를
  `pio_words_left` **보다 먼저** 타므로, 여기서 만든 0 아닌 값은 읽히지도 않으면서
  그 드라이브를 `pio_buf` owner 로 만들어 공용 배치를 망친다.  그 분기의 조건을
  그대로 미러링해서 뺀다.

86Box 축은 동작 변화 없음 — 원래도 그 필드를 0 으로 쓰고 로드에서 버렸다.  이름과
주석만 새 규약에 맞췄다(두 거울이 글자 단위로 어긋나면 다음 사람이 오독한다).

### 8.4 검증 — 예측을 먼저 적고 대조

우리 축은 콘솔에 load 명령이 없으므로 TLV 패치본을 `initial_state` 로 baked-in 해
부팅 시 로드시킨다(SB16 에서 쓴 방법).  ★**첫 시도는 무효였다** — `drv[0]`(= 살아
있는 C:)을 패치했더니 재개된 FreeDOS 가 save 전에 그 전송을 이미 **은퇴시켜서**
`srt` 는 idle 상태만 봤다.  디코드로 확인해서 걸렀다(§7.3 과 같은 함정).
∴ 패치 대상은 **게스트가 명령을 보낼 수 없는 드라이브** — `present=0` 인 슬레이브
둘로 옮겼고, 덕분에 양성·음성 대조를 **한 부팅에** 실었다.

| 프로브 | 넣은 것 | 예측 | 로드→저장 결과 |
|---|---|---|---|
| `drv[1]` DRQ **set**, `pos=128` | lba `0x1234`, 섹터 A0..AF | words_left 192 유도 → `pos` 128 로 재인코딩(고정점), 섹터 보존 | `pos=128`, 패턴 512 B 그대로 ✓ |
| `drv[3]` DRQ **clear**, `pos=128` | lba `0x5678`, 섹터 A0..AF | 게이트가 `pos` 를 **무시** → words_left 0 → `pos` **0**, owner 아님 → 버퍼 버려짐 | `pos=0`, 버퍼 0 ✓ |

★음성 대조가 핵심이다 — 게이트를 무시하면 `drv[3]` 의 `pos` 가 128 로 왕복해
버렸을 것이다.  구별되는 LBA 를 넣은 덕에 «패치가 실제로 로드됐나» 도 같이 확인됐다.

- 우리 축: 조용한 게스트 `srt` **5/5 에서 ata 없음**(고치기 전엔 run 1 에서 diff).
  남는 diff 는 pit(살아있는 카운터) · i8042(설계상 예상) · irouter 뿐.
- 86Box 축: `snapcheck` **PASS** (1,479,354 B 바이트 동일) — 거울 변경이 무해함 확인.

## 9. ★거울 쪽 버그 — LBA 모드 전송중 `pio_lba` 가 명령 시작으로 되감겼다

§3.1 을 맞추다 **86Box 마샬링 자체의 결함**이 나왔다.  §2.4 는 `lba_addr` 을
«태스크 파일에서 완전히 유도되는 이중장부» 로 보고 싣지 않고 재유도했는데, 그
전제가 **명령 경계에서만** 참이다.

```
LBA 모드 전송중:   tf = 명령 시작 주소  /  lba_addr = 현재 위치   ← 서로 다르다
CHS 모드 전송중:   tf = 현재 위치       /  lba_addr 미사용
```

- **save**: `o->pio_lba = osa_ata_tf_lba(ide)` 가 LBA 모드에서 **시작 주소**를 실었다
  — 이미 옮긴 섹터 수만큼 뒤처진 값.
- **load**: `ide->lba_addr` 을 `tf` 에서 재유도해 전송을 **시작으로 되감았다** →
  남은 섹터가 같은 데이터를 다시 읽힌다.

★**왕복 게이트가 이걸 구조적으로 못 잡는다**: `tf` 는 멀쩡히 왕복하고 `lba_addr` 은
페이로드에 아예 없다.  이건 **양쪽이 같은 틀린 식을 쓰는** 경우다.  save·load 가 같은 식을 쓰면 왕복은 통과한다(§8 의 고정점과 같은
구조) — 「같은 유도식」 규약은 **그 식이 옳을 때만** 안전장치다.

### 9.1 수정 — 「현재 위치」의 정본은 `ide_get_sector()` 다

```c
save : o->pio_lba = (ide->type & IDE_SHADOW) ? osa_ata_tf_lba(ide)
                                             : ide_get_sector(ide);
load : ide->tf->lba ? (ide->lba_addr = o->pio_lba)
                    : /* CHS: tf 복원만으로 정합 — lba_addr 미사용 */ ;
```

★**shadow 분기가 필요하다** — 두 요구가 정확히 반대다.  실물 드라이브는 전송중
`lba_addr` 이 맞고 `tf` 가 낡는다.  반대로 shadow 는 마스터의 `tf` 를 가리키지만
`lba_addr` 은 사적 필드라 낡는다(§2.4 의 마스터 `0x3B3` vs shadow `0xB3`).  shadow 는
**독립적으로 주소지정되지 않으므로 전송이 걸릴 일이 없다** — 그래서 «전송중 최신값이
필요한 쪽» 과 «낡은 사적 원장을 피해야 하는 쪽» 이 깔끔하게 갈린다.

★**§2.4 를 되돌리는 것이 아니다.**  §2.4 는 save 를 `ide_get_sector()` 로 썼다가
왕복 게이트에 빨간불이 떠서 **양쪽을 tf 유도로 통일**한 기록이다.  그때 빨간불의
원인은 **shadow 의 낡은 사적 원장**이었고(§2.4 실측), 지금은 그 케이스를 분기로
빼냈으므로 같은 빨간불이 재발하지 않는다 — 실제로 `snapcheck` 가 통과한다.
곁가지로 로드가 shadow 의 `lba_addr` 을 tf 정합값으로 **바로잡게** 된다.  상류
결함을 감추는 것이 아니다: §2.4 가 이미 «증상 없는 내부 중복» 으로 판정해
UPSTREAM-DEFECTS 에 올리지 않았고, 애초에 페이로드가 그 낡은 값을 싣지 않으므로
로드가 보존할 방법도 없다.

### 9.2 검증 — 한 측정으로 두 분기를 가른다

LBA 모드에서 `ide_get_sector()` 는 전송 여부와 무관하게 `lba_addr` 을 돌려주므로,
**살아있는 명령 없이도** `tf ≠ pio_lba` 인 상태를 TLV 로 만들면 수정 전/후가 갈린다
(세이프포인트가 전송중에 걸리기를 기다릴 필요가 없다).  ★shadow 가 `tf` 를 **공유**
하므로 `drv[0]`·`drv[1]` 의 tf 필드에는 **같은 값**을 넣어야 한다 (§2.35).

| | 넣은 것 | 수정 전 예측 | 실측(수정 후) |
|---|---|---|---|
| `drv[0]` 마스터 | `tf`=1000, `pio_lba`=**1005** | 둘 다 1000 으로 붕괴 | `tf`=1000, `pio_lba`=**1005** ✓ |
| `drv[1]` shadow | `tf`=1000, `pio_lba`=1000 | 1000 | 1000 ✓ (tf 유도 유지) |

- baseline 디코드가 «내가 재려던 상태» 를 실제로 만들었음을 확인: `device_reg=0xe0`
  → **LBA 비트(0x40) SET**, `cmd=0xc4`(READ MULTIPLE) 완료 후 `nsect=0`.
- shadow 분기가 실효임도 같이 확인됐다 — 그 분기 없이 `ide_get_sector()` 를 쓰면
  shadow 는 §2.4 가 실측한 낡은 `0xB3` 을 실었을 것이다.
- `snapcheck` **PASS** (1,479,354 B 바이트 동일) — 패치된 **살아있는** 상태에서 돌려
  새 경로까지 통과시켰다.

## 10. Sector Count 레지스터 = «남은 개수»

### 10.1 무엇이 틀렸나 — 절대기준으로 닫힌다

ATA-4 6.2: Sector Count 레지스터는 **아직 전송되지 않은 섹터 수**를 담는다(정상
완료 시 0, 에러면 못 한 나머지).  그래야 게스트 에러복구가 «어디서 멈췄나» 를 안다.
우리는 명령 시작 시점의 개수를 **전송 내내 그대로** 뒀다.

실측이 그 자체로 증거였다 — **1섹터 READ 가 정상 완료된 뒤 우리 `nsect` = 1**.
스펙대로 읽으면 «1섹터를 전송하지 못했다» = 실패 신고다.  같은 국면의 86Box 는 0.
오라클을 볼 필요도 없이 스펙 한 줄로 닫히는 자리였다
([[feedback_absolute_ground_truth_beats_oracle_diff]]).

★부수 효과가 M4 에 더 중요하다: 이 필드가 **축마다 다른 뜻**이었다(우리=원래 개수,
86Box=남은 개수).  같은 이름·다른 의미는 OPL3 타이머에서 이미 한 번 데인 부류다.

### 10.2 수정 — 섹터가 «실제로 완료되는» 자리에서 물린다

`ata_sect_count_retire()` 를 PIO 읽기·쓰기 완료 지점 둘에 넣었다(86Box 가
`secount--` 하는 바로 그 자리 — `hdc_ide.c:2057` 읽기, `:2568`/`:2651` 쓰기).

- ★**256섹터 특례가 필요 없다.**  이 레지스터는 256 을 0 으로 인코딩하므로 바이트
  감소 `0 → 255` 가 이미 «255 남음» 의 올바른 인코딩이다.  86Box 도 같은 랩에 의존한다.
- ★**명령으로 게이트한다.**  데이터 포트로 배출되는 전송 전부가 섹터 카운트를 쓰는
  게 아니다: IDENTIFY / IDENTIFY PACKET 은 섹터를 소비하지 않고 512 B 를 옮기고,
  ATAPI 경로에서 `nsect` 는 **인터럽트 이유 비트(C/D·I/O)** 를 담는다(§2.1).
  86Box 도 같은 세 READ 명령으로 게이트한다.
- ★**DMA 경로는 일부러 안 건드렸다.**  86Box 도 DMA 완료에서 `secount` 를 물리지
  않는다(감소 지점이 없다) — 이미 양축이 일치하므로, 여기서 «고치면» 측정 근거 없이
  오라클과 갈라진다.  별도 항목으로 남긴다.

### 10.3 검증 — 완료값만으로는 약하다, 감소 총량을 재야 한다

`nsect == 0` 을 한 번 본 것으로는 «감소 횟수가 섹터 수와 같은가» 를 못 판정한다
(1섹터 전송이면 1회 감소일 뿐이다).  그래서 **임시 계측**으로 불변식을 총량으로 쟀다
(섹터당 1회라 `insw` 핫패스가 아니고, 측정 직후 걷어냈다 —
[[feedback_never_leave_hotpath_instrumentation]]):

```
[NSECT-MEASURE] read completions ok=600 bad=0 max_sectors_per_cmd=62
```

★`max_sectors_per_cmd=62` 가 핵심이다 — 진짜 **멀티섹터** 전송이 있었고, 62회 감소가
정확히 0 에 떨어졌다.  «완료마다 0» 위반은 600건 중 **0건**.

- 기능 회귀: FreeDOS 1.4 완전 부팅(JemmEx·FreeCom·CuteMouse·CD 드라이버) +
  `dir c:\ /s` 가 **2,135 파일 / 318 디렉터리**를 끝까지 나열.  ★스냅샷 로드 **이후**
  에도 같은 `dir` 이 통과했다(재개된 게스트의 디스크 읽기까지 확인).
- `srt`: ata 없음(pit·i8042·irouter 만).  디코드로 `nsect=0` 확인 — 고치기 전엔 1.

### 10.4 `pio_sects_left` 는 `nsect` 에서 유도한다 (M4-c)

nsect 를 맞추다 드러났다.  두 축의 «남은 섹터» 카운터가 **READ 에서 off-by-one** 이다:

```
READ  : 우리 pio_sects_left = 아직 «버퍼에 안 올린» 섹터 수   = secount - 1
        86Box tf->secount   = 아직 «전송 안 끝난» 섹터 수(진행중 것 포함)
WRITE : 둘이 일치한다 (우리도 섹터 완료 지점에서 감소시키므로)
```

우리 READ 는 셋업에서 한 섹터를 미리 올리고 `pio_sects_left--` 를 하기 때문이다.
∴ 86Box 페이로드를 우리 엔진에 교차 로드하면 READ 에서 `pio_sects_left` 가 **1 크고**,
섹터 하나를 명령 범위 밖까지 더 읽는다.  `nsect` 가 양축 같은 뜻(§10)이므로
`pio_sects_left` 를 **`nsect` 에서 유도**한다(원장 하나 · 교차 로드 하니스 = 설계문서 §M4-a/b).

- **load 는 `nsect` 에서 유도한다** — 페이로드 필드를 읽지 않는다.  원장 하나.
  `remaining = nsect ? nsect : (DRQ ? 256 : 0)` · READ 계열이고 DRQ 면 `-1`
  (셋업이 미리 올린 한 섹터).  WRITE 는 그대로.
- **save 는 86Box 의 뜻으로 emit 한다** (`drv->nsect` = 그쪽 `tf->secount`).
  우리 내부 뜻을 그대로 실으면 **한 교환 필드에 두 뜻**이 들어간다.  86Box 는 이
  필드를 쓰기만 하고 로드에선 안 읽으므로(`hdc_ide.c:4070`) 양축 모두 진단용이다.
- **0 인코딩은 하드웨어 자신의 비트로 가른다.**  Sector Count 0 은 명령 발행 시 256,
  완료 시 0 인데 그 둘은 **전송이 실제로 떠 있는가(DRQ)** 로 갈린다 — 0 남았는데 DRQ 가
  서 있을 수는 없다.  ★256 케이스는 실재한다: 셋업이 nsect 를 다시 쓰지 않아 256섹터
  READ 는 첫 섹터가 빠지기 전까지 `nsect == 0` 으로 앉아 있다.

**검증** — 유도 필드는 페이로드에 안 보이므로 로드 경로에 한 줄을 남기고(전송이 떠
있을 때만 찍는다) TLV 로 그 국면을 인위적으로 만들어 쟀다.  페이로드의 그 필드에는
**일부러 쓰레기값(999)** 을 넣어 «더 이상 원장이 아니다» 를 음성 대조했다:

| 패치한 상태 | 나온 값 |
|---|---|
| READ(0x20) DRQ=1 nsect=5 | `pio_sects_left=4` (staged 1) ✓ |
| WRITE(0x30) DRQ=1 nsect=5 | `pio_sects_left=5` (staged 0) ✓ |
| READ(0x20) DRQ=1 nsect=0 | `pio_sects_left=255` (= 256−1) ✓ |
| READ(0x20) DRQ=0 nsect=0 | 0, 로그 안 찍힘(전송 없음) ✓ |

999 는 네 경우 어디에도 안 나타났다.  같은 축 왕복 게이트도 PASS.

## 11. CHS 모드에서 태스크 파일이 진행한다

§10 과 같은 ATA-4 6.2 조항이다 — 명령이 끝났을 때 커맨드 블록
레지스터가 **마지막으로 전송한 섹터**를 가리켜야 한다.

### 11.1 모드로 갈린다 (§3.1)

`ata_tf_advance()` 는 `ide_next_sector()`(`hdc_ide.c:793`)의 거울이고, **모드 분기까지**
그대로다:

- **CHS** — 태스크 파일이 위치의 유일한 원장이므로 여기서 진행시킨다.
- **LBA** — 진행시키지 **않는다**.  86Box 는 sector/cylinder/head 를 명령 시작 주소에
  두고 진행은 `lba_addr` 에 싣고, 우리 대응물이 `pio_lba` 다(§3.1 · §9).  여기서
  레지스터를 올리면 **우리만 다른 축**이 되어 교차 로드 대응이 깨진다.

호출 지점은 «다음 섹터가 남아 있을 때» 뿐이다 — 그래서 완료 시점에 레지스터가 한 칸
넘어가지 않고 **마지막 전송 섹터**에 머문다.  우리 READ 의 `pio_sects_left > 0` 조건이
86Box 의 `secount != 0` 과 정확히 같은 지점임은 §10 에서 카운터를 맞추며 확인했다.

★**지오메트리를 `chs_geometry()` 하나로 묶었다.**  `get_lba()`(디코드)와
`ata_tf_advance()`(증가)는 **같은 매핑의 정방향·역방향**이라, 유효 지오메트리를
각자 계산하면 «올린 섹터» 와 «디코드되는 섹터» 가 조용히 갈린다.  이 노트가 계속
잡아 온 결함군(§8 이중장부, §9 유도식 불일치)과 정확히 같은 모양이라 구조로 막았다.

### 11.2 검증

**셀프테스트** — `ata_tf_advance()` 와 `get_lba()` 가 서로의 역이므로 디스크·게스트·VM 진입 없이 서로 대조한다:
N번 올리면 디코드가 `start + N` 이어야 하고, 레지스터가 아키텍처 범위 안에 있는지도 같이 본다.

```
[ATA-CHS-SELFTEST] total: 9 PASS / 0 FAIL
  63x16 4096스텝(다중 실린더 횡단) · 트랙 경계 · 실린더 경계 · 17x4 소형 지오메트리
  · 255 spt(바이트 랩) · 단일 헤드 · 1x1 퇴화 · 고실린더 · LBA no-op 대조
```

★**셀프테스트를 `ata_dev_init()` 에서 부른다** — `cd_backend_selftest` 배터리가 **아니다**.  피벗 빌드는
`src/host/fs_disk_stubs.c` 를 링크해 그 배터리를 빈 함수로 만들기 때문에 거기 달면 dev-box 에서 안 돈다.

**게스트** — FreeDOS 1.4 · MS-DOS 6.22 · 6.2 · Windows 3.1 은 전부 LBA 로 주소지정한다 (PIO CHS 명령 0 건).
그래서 CHS 경로는 `tools/tests/device/idetest.c` **Phase D** (`experiments/ini/disk/ide.ini`) 가 몬다:

- 트랙(헤드) 경계를 넘는 케이스 + **실린더** 경계를 넘는 케이스, 각각 4섹터 CHS READ.
- 완료 후 커맨드 블록 레지스터를 읽어 **마지막 전송 섹터**의 C/H/S 와 대조(§11) +
  Sector Count 가 0 인지(§10).
- 기대 데이터는 **같은 섹터를 LBA 로 다시 읽어** 워드 단위로 비교한다 — 어느 디스크 이미지에서도 자기검증된다.

```
[IDETEST] chs_geometry=heads=16 spt=63
[IDETEST] chs_taskfile=case=0 got c=0 h=1 s=2  want c=0 h=1 s=2  PASS   (헤드 경계)
[IDETEST] chs_seccount_zero=case=0 seccnt=0 PASS
[IDETEST] chs_data_matches_lba=case=0 mismatched_sectors=0 PASS
[IDETEST] chs_taskfile=case=1 got c=1 h=0 s=3  want c=1 h=0 s=3  PASS   (실린더 경계)
[IDETEST] chs_seccount_zero=case=1 seccnt=0 PASS
[IDETEST] chs_data_matches_lba=case=1 mismatched_sectors=0 PASS
```

★**게스트 레벨 음성 대조도 했다** — `ata_tf_advance()` 를 즉시 return 으로 되돌리니
(= 수정 전 동작) 두 케이스가 **명령 시작 주소 그대로**(`c0/h0/s62`, `c0/h15/s63`) 나오며
FAIL.  ★그때도 `chs_data_matches_lba` 는 **PASS** 였다 — 데이터 경로는 `pio_lba` 로
돌아 태스크 파일과 독립이기 때문이다.  ∴ 이 결함을 잡는 것은 **레지스터 검사뿐**이고,
데이터 비교만 있는 테스트였다면 통과시켜 보냈을 것이다.
