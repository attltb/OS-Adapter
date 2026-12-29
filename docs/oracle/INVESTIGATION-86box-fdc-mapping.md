# INVESTIGATION — 86Box 82077AA FDC 상태 ↔ 우리 페이로드 매핑

> 86Box ↔ 우리 FDC 스냅샷 페이로드의 필드 매핑 (설계 = [DESIGN-86BOX-SNAPSHOT.md](../platform/DESIGN-86BOX-SNAPSHOT.md) D1).
>
> 대조 대상
> - 86Box: `tools/86box/src/src/floppy/fdc.c` (+ `include/86box/fdc.h`), 드라이브측은
>   `floppy/fdd.c` (`fdd_t fdd[4]`, `fdd_changed[]`, `drive_empty[]`)
> - 우리: `src/guest/disk/fdc.c` §Snapshot support
> - 제3축(계보 다름): Bochs `docs/ref/bochs-master/iodev/floppy.cc`
> - §3 은 각 항목의 처리 결과까지 담는다.
> - 타겟 = 82077AA / AT 모드.  86Box 의 `FDC_FLAG_{PCJR,PS2,PS2_MCA,NSC,TOSHIBA,UMC,ALI,5550}`
>   경로는 «타겟머신 밖» 이라 적는다 — 없는 상태라는 뜻이 아니라 우리 구성에서
>   초기화되지 않는 경로라는 뜻.

## 0. 제일 큰 차이 — 여기도 전송 모델이 다르다 (DMA 와 같은 뿌리)

- **86Box = 비트 단위 미디어 모델.**  FDC 는 섹터 버퍼를 들지 않는다.  `fdd_readsector()`
  가 `d86f`/`img` 계층에 걸고, 그 계층이 바이트마다 `fdc_data()`/`fdc_getdata()` 로
  올려 주며 `fdc_callback()` 이 상태기계를 돌린다.  전송이 **여러 세이프포인트에 걸쳐
  진행**될 수 있다.
- **우리 = 블록 모델.**  `fdc_exec_cmd()` 가 첫 섹터를 `floppy_buffer` 에 읽어 두고,
  완료 타이머가 뜨면 `dma_set_drq()` 한 번으로 전송 전체를 끝낸다 (DMA 노트 §0 의 push
  모델과 짝).  전송은 원자적이다.

∴ 우리의 `floppy_buffer[512]` / `floppy_buffer_index` / `pending_irq_after_dma` 는 86Box
에 대응물이 없고, 86Box 의 `dat`·`data_ready`·`fifo`/`tfifo`·`sc`·`satisfying_sectors`·
`wrong_am` 은 우리에게 대응물이 없다.  **양쪽 다 0 이 맞는 값이지 «몰라서 0» 이 아니다** —
세이프포인트에서 우리 전송은 언제나 유휴고, 86Box→우리 방향에서 진행중 전송을 옮길
방법은 애초에 없다(그 상태로 스냅샷을 찍으면 두 축 다 재개 불가).  §4 참조.

## 1. 컨트롤러 레지스터 — 1:1 인 것들

| 82077AA | 86Box | 우리 | 비고 |
|---|---|---|---|
| DOR (0x3F2) | `dor` | `dor` | 1:1 |
| MSR (0x3F4 r) | `stat` | `msr` | 1:1.  ★저위 니블(ACTA-ACTD) 처리가 다르다 — §3.4 |
| DSR (0x3F4 w) | `dsr` | `dsr` | 1:1 |
| CCR (0x3F7 w) | `rate` (= `val & 3`) | `rate` | 우리는 DSR·CCR 둘 다 `rate` 를 쓴다.  86Box 는 DSR 쪽을 버린다 — §3.5 |
| ST0 | `st0` | `st0` | 1:1 |
| ST1/ST2 | `res[5]`/`res[6]` + sticky `st5`/`st6`+`error` | `st1`/`st2` (라이브) | 표현 다름 — §2.3 |
| PERPENDICULAR | `perp` | `perp_mode` | 1:1 |
| CONFIGURE 2바이트 | `config` | `config` | 1:1 |
| CONFIGURE 3바이트 | `pretrk` | `pretrk` | 1:1 (DUMPREG 9번 — §3.1) |
| SPECIFY 2바이트 | `specify[2]` | `specify[2]` | 1:1 — §3.1 |
| LOCK | `lock` | `lock` | 1:1 — §3.1 |
| TC | `tc` | `TC` | 1:1 |
| 인터럽트 계류 | `fintr` | `pending_irq` | 1:1 |
| 리셋 후 SENSE INT 드릴 | `reset_stat` (4→0) | `reset_sensei` (4→0) | 1:1 |

## 2. 표현이 다른 것들 — 변환식

### 2.1 명령 페이즈 — `pnum`/`ptot` ↔ `cmd_pos`/`cmd_len`

86Box 는 명령 바이트(`command`)와 파라미터(`params[15]`)를 **분리**해 들고
`pnum`(받은 파라미터 수)/`ptot`(총 파라미터 수)로 센다.  우리는 `cmd_buf[16]` 하나에
명령 바이트를 0번에 넣고 `cmd_pos`/`cmd_len` 이 그걸 포함해 센다.

```
86Box → 우리 :  cmd_buf[0]     = command
                cmd_buf[1+i]   = params[i]
                cmd_pos        = (pnum || ptot) ? pnum + 1 : 0
                cmd_len        = (pnum || ptot) ? ptot + 1 : 0
우리 → 86Box :  command        = cmd_buf[0]
                params[i]      = cmd_buf[1+i]
                pnum           = cmd_pos ? cmd_pos - 1 : 0
                ptot           = cmd_len ? cmd_len - 1 : 0
```

중의성 없음: «명령 대기»(`cmd_pos == 0`)는 86Box 에서 `pnum == ptot == 0` 과 정확히
대응한다.  파라미터가 0개인 명령은 즉시 실행되므로 세이프포인트에서 그 조합은
언제나 유휴 상태다.

### 2.2 결과 페이즈 — ★«남은 바이트» 만이 아키텍처 상태다

86Box 는 `res[11]` 에 결과를 **뒤에서부터 채우고**(항상 `res[10]` 에서 끝난다)
`paramstogo` 만 센다.  읽기는 `paramstogo--` 후 `res[10 - paramstogo]` (`fdc.c:1622-1630`),
즉 다음에 나갈 바이트는 `res[11 - paramstogo]`.  우리는 `result_buf[16]` 을 앞에서부터
채우고 `result_len`/`result_pos`/`in_result` 로 센다.

★86Box 의 `paramstogo` 만으로는 «원래 몇 바이트짜리 결과였나» 를 복원할 수 없다.
그런데 그럴 필요가 없다 — **이미 읽힌 결과 바이트는 아키텍처 상태가 아니다.**
게스트가 앞으로 읽을 것은 남은 바이트뿐이고, 그건 양쪽 다 정확히 갖고 있다.
∴ 페이로드는 86Box 표현(우측 정렬 `res[11]` + `paramstogo`)을 그대로 쓴다.

```
우리 → 페이로드 :  paramstogo = result_len - result_pos
                   res[11 - paramstogo + k] = result_buf[result_pos + k]   (k < paramstogo)
페이로드 → 우리 :  result_len = paramstogo ;  result_pos = 0
                   result_buf[k] = res[11 - paramstogo + k]
                   in_result = (paramstogo != 0)
```

### 2.3 ST1/ST2 — 라이브 레지스터 vs sticky 에러 비트

우리는 `st1`/`st2` 를 라이브로 들고 결과 페이즈 진입 때 그대로 복사한다.  86Box 는
`st5`/`st6` 에 에러 비트를 sticky 로 모아 뒀다가 `fdc_poll_common_finish()` 에서
`error` 플래그가 서 있을 때만 `res[5]`/`res[6]` 에 OR 한다 (`fdc.c:1701-1707`).

세이프포인트에서 «결과 페이즈에 있다» 면 두 축 모두 최종값이 이미 `res[]` 안에 있다.
∴ **`res[]` 가 정본이고 `st1`/`st2` 는 파생**이다.  페이로드는 `res[]` 를 싣고,
우리 로드는 결과 페이즈일 때 `res[]` 에서 `st1`/`st2` 를 되짚지 않는다(다음 결과
페이즈가 다시 쓴다).  86Box 의 `st5`/`st6`/`error` 는 자리를 만들어 왕복시킨다 — 명령
실행 중에만 의미가 있어 세이프포인트에선 사실상 0 이지만, D1 대로 자리는 만든다.

### 2.4 실린더 — ★86Box 는 두 군데에 들고 우리는 한 군데다

- `fdc->pcn[4]` = **FDC 가 아는** present cylinder number.  SENSE INTERRUPT 가 돌려주는
  값 (`fdc_sis`: `res[10] = pcn[res[9] & 3]`), DUMPREG 1~4번 바이트.
- `fdd[i].track` = **드라이브 캐리지의 물리 위치** (`fdd_current_track`).  `fdd_seek()`
  이 옮긴다.

우리 `fdc.drive[i].cylinder` 는 이 둘을 겸한다.  실물에서도 둘은 갈릴 수 있다(seek 실패,
recalibrate 중, 강제 시크).  **자리는 둘 다 만들고**(`pcn[4]` + `phys_track[4]`), 우리
save 는 같은 값을 양쪽에 쓰고 load 는 `pcn` 을 채택한다.  86Box 축에서는 완전 왕복한다.
헤드도 같은 구조 — `fdc->head`(현재 명령) vs `fdd[i].head`(물리).

### 2.5 EOT — 같은 이름, 다른 의미

- 86Box `eot[4]` (u16): `params[5]` 로 초기화한 뒤 섹터마다 **감소**하는 카운터
  (`fdc.c:737, 1810-1812`).
- 우리 `drive[].eot` (u8): 명령이 준 EOT **섹터 번호**, 전송 내내 불변
  (`increment_sector()` 가 `sector > eot` 로 비교).

세이프포인트에서 우리 전송은 원자적이라 우리 값 = 프로그램된 EOT 이고, 86Box 값은
«남은 섹터 수» 다.  둘 다 DUMPREG 7번 바이트로 나가는 «SC/EOT 레지스터» 이므로 한 자리에
u16 으로 싣되, 교차 로드에서 의미가 갈린다는 것을 여기 적어 둔다.

### 2.6 진행중 명령 — `interrupt` (부호 있음)

86Box `interrupt` 는 진행중 명령 코드이면서 리셋 경로를 **음수**로 표현한다
(`-1` 컨트롤러 리셋, `-5` 파워다운 리셋, `-6` DSR 리셋, `-3`/`-4` 터보 시크).
우리 `pending_command` 는 raw 명령 바이트 + 0=유휴 뿐이다.  페이로드는 `INT16` 으로
싣고 우리 로드는 **음수를 0 으로 떨어뜨린다** — 우리에게 그 상태가 없기 때문이고,
86Box 축에서는 완전 왕복한다.

### 2.7 디스크 체인지 라인

`fdd_changed[i]` (+ `drive_empty[i]`) ↔ 우리 `drive[i].dir_changed`.
DIR 비트 7 의 소스라 1:1.  `drive_empty` 는 우리 쪽에서 «`disk == NULL`» 이 대응하는데
그건 호스트 연결 상태(스냅샷 대상 아님, 로드 후 재연결)이므로 페이로드에 싣지 않는다.

## 3. ★D1 래칫이 뽑은 것 — 우리 쪽 결함 (페이로드 갭이 아니라 동작 결함)

DMA 때와 같은 성격.  아래는 전부 **절대기준**(82077AA 프로그래밍 모델)으로 닫았고,
Bochs 가 계보 다른 제3축으로 같은 결론을 준다 — 오라클 다수결이 아니다.

### 3.1 DUMPREG 결과 바이트가 7번부터 어긋나 있다 + SPECIFY/LOCK 은 상태가 없다

82077AA DUMPREG 는 10바이트를 다음 순서로 돌려준다:

| # | 내용 |
|---|---|
| 0-3 | PCN drive 0-3 |
| 4 | SRT<<4 \| HUT  (= SPECIFY 1바이트) |
| 5 | HLT<<1 \| ND   (= SPECIFY 2바이트) |
| 6 | SC/EOT |
| 7 | **LOCK<<7 \| (PERP & 0x7F)** |
| 8 | **CONFIG** (EIS/EFIFO/POLL/FIFOTHR) |
| 9 | **PRETRK** |

두 축이 정확히 이대로다:
- 86Box `fdc.c` case 0x0e: `res[5]=specify[0]`, `res[6]=specify[1]`,
  `res[8]=(perp & 0x7f) | (lock ? 0x80 : 0)`, `res[9]=config`, `res[10]=pretrk`.
- Bochs `floppy.cc:2768`: `result[4]=(SRT<<4)|HUT`, `result[5]=(HLT<<1)|ND`,
  `result[7]=(lock<<7)|(perp_mode & 0x7f)`, `result[8]=config`, `result[9]=pretrk`.

고치기 전 우리 (`fdc.c` case `FDC_CMD_DUMPREG`) 는:

```
result_buf[4] = 0                                  /* SPECIFY 를 안 들고 있다 */
result_buf[5] = 0                                  /*        ″               */
result_buf[7] = (config & 0x40) ? 0x80 : 0x00      /* ★config 비트6 = EIS 를 LOCK 으로 보고 */
result_buf[8] = perp_mode                          /* ★한 칸 밀림 */
result_buf[9] = config                             /* ★한 칸 밀림, PRETRK 는 영영 안 나감 */
```

즉 **7번 바이트는 엉뚱한 레지스터**(EIS 를 LOCK 자리에), 8·9번은 한 칸씩 밀렸고,
PRETRK 는 저장은 하면서 어디로도 나가지 않았다.  뿌리는 두 개의 없는 상태였다:

- **`lock`** — LOCK/UNLOCK(0x94/0x14) 명령이 결과 바이트만 만들고 **아무것도 기억하지
  않았다.**  그래서 DUMPREG 가 대신 쓸 것을 찾다가 `config & 0x40` 을 집었다.
- **`specify[2]`** — SPECIFY(0x03) 가 ND 비트만 MSR 에 반영하고 SRT/HUT/HLT 를 버렸다.

→ 처리: `lock`·`specify[0..1]` 을 상태로 추가하고 DUMPREG 를 위 표대로 고쳤다.

### 3.2 LOCK 의 본래 기능 — 소프트 리셋으로부터 CONFIGURE 를 지키는 것 — 이 없다

82077AA 에서 LOCK 은 «FIFO 와 그 threshold(=CONFIGURE 로 설정된 값)를 **소프트웨어
리셋이 지우지 못하게** 보호» 하는 명령이다.  Bochs 가 그대로 구현한다
(`floppy.cc:405`): `if (s.lock == 0) { s.config = 0; s.pretrk = 0; }`, 그리고 하드
리셋만 `lock = 0`.

고치기 전 우리 `fdc_reset()`(DOR 비트2 릴리즈 = 소프트 리셋)은 `config`/`pretrk` 를 **아예
안 건드렸다** — 즉 항상 잠긴 것처럼 행동했다.

★여기서 축이 갈린다: 86Box 의 `fdc_ctrl_reset()` 은 `lock` 게이트를 **FIFO 필드에만**
건다 (`if (!fdc->lock && !fdc->fifointest) { fifo = 0; tfifo = 1; ... }`) — `config` /
`pretrk` 는 소프트 리셋에서 손대지 않는다(디바이스 하드 리셋인 `fdc_reset()` 에서만
`config=0x20, pretrk=0`).  86Box 는 `config` 에서 `fifo`/`tfifo` 를 파생시켜 두고
파생본만 되돌리므로, 잠기지 않은 소프트 리셋 뒤에도 DUMPREG 가 옛 `config` 를 계속
보고한다.  Bochs 는 원장(`config`) 자체를 지운다.

우리는 FIFO 를 모델링하지 않으므로 관측 가능한 것은 `config`/`pretrk` 뿐이다 →
**Bochs 쪽 모델이 우리 관측면에 그대로 대응**한다.  데이터시트의 «보호 대상 = CONFIGURE
로 설정된 값» 과도 맞는다.  → 처리: 소프트 리셋에서 `lock == 0` 이면 `config`/`pretrk`
를 0 으로, 하드 리셋(`fdc_dev_init`)에서 `lock` 도 0 으로.

### 3.3 (기각) implied seek 를 EIS 로 게이트하지 않는 것

86Box 는 READ/WRITE 의 implied seek 를 `config & 0x40`(EIS)으로 게이트한다
(`fdc_io_command_phase1`, `fdc.c:743`).  우리는 무조건 시크한다.

**이번에는 안 고친다.**  방향이 관대한 쪽(EIS=0 인데도 시크해 주는 것)이라 지금 돌아가는
게스트를 깨뜨릴 수만 있고, 스냅샷 페이로드와는 무관하다(EIS 는 `config` 안에 이미 실린다).
Bochs 도 게이트하지 않는다 — 즉 «두 축 대 한 축» 이고 절대기준(데이터시트 EIS 정의)은
86Box 편인데, **판정과 별개로 이번 커밋의 스코프가 아니다.**  여기 적어 남긴다.

### 3.4 (기각) MSR 저위 니블을 결과 페이즈에서 지우는 것

`enter_result_msr()` 이 ACTA-ACTD 를 지우고 86Box 는 보존한다.  이미 `fdc.c` 주석이
«관측된 증상 없음, 손대지 않는다» 로 적어 둔 자리다.  그대로 둔다.

### 3.5 데이터 레이트 — 우리는 CCR 를, 86Box 는 DSR 을 버리고 있었다

우리 `fdc_io_write` case `FDC_REG_CCR` 는 본문이 없었다 («ignored for now»).
AT 모드에서 rate 는 되읽을 수 없고(DSR·CCR 둘 다 write-only, DIR 비트 0-1 은 PS/2 전용)
우리는 전송 타이밍을 모델링하지 않으므로 **우리 쪽 관측면은 없다**.  그래도 게스트가
쓴 상태이므로 D1 대로 자리를 만들고 보관한다 — 타이밍 동작을 지어내지는 않는다.

★그런데 같은 자리를 파 보니 **86Box 도 반대 방향으로 틀려 있다.**  82077AA 에서
DSR 비트 1-0 과 CCR 비트 1-0 은 **같은 DRATE SEL 비트**인데, 86Box 는 `fdc->rate` 를
CCR(`case 7`)에서만 갱신하고 DSR(`case 4`)에서는 `fdc->dsr` 만 저장한다.  실제로
쓰이는 것은 `fdc->rate` 이므로 DSR 로만 레이트를 세팅하는 게스트는 86Box 에서
레이트가 안 바뀐다.  Bochs 는 레지스터를 하나만 두고 두 포트가 같이 갱신한다
(`floppy.cc:781`, `:996-997`) — 계보 다른 제3축이 스펙 편이다.
UPSTREAM-DEFECTS.md §1.9 에 올렸다.

∴ 우리는 두 포트 모두 `rate` 를 갱신한다(스펙대로).  마샬링은 86Box 가 실제로 들고
있는 값을 그대로 실어야 하므로 — 감추면 그 축이 오라클 노릇을 못 한다 — DSR 로만
레이트를 준 게스트에서는 두 축 `rate` 가 갈리는 것이 **정상**이다.

### 3.6 완료 타이머 — 페이로드 v3 의 `pending_us`

우리 완료 타이머는 명령 OUT 과 완료 IRQ 사이 **미디어 접근 1양자(≈11 ms)** 동안 떠 있고,
그 창은 인터럽트 구동 드라이버가 실제로 기다리는 창이다.  게스트 레지스터는 «busy»(MSR)
만 말하고 «언제 끝나는가» 는 호스트 타이머에만 있으므로, 그 사이에 찍힌 스냅샷을 타이머
없이 로드하면 컨트롤러가 BUSY 로 굳고 완료 IRQ 가 영영 안 온다.

→ v3 가 남은 시간을 `pending_us` 로 싣고 `fdc_snap_load` 끝에서 재무장한다 (86Box 거울도
같은 필드).  v2 페이로드는 0 = 유휴로 읽힌다.  옛 자산은 `tools/snap_migrate_pending_us.py`.

## 4. 페이로드에 싣지 않는 것

- **호스트 구성**: `base_address`·`irq`·`dma_ch`·`flags`·`max_track`·`bit_rate`·
  `bitcell_period`·`boot_drive`·`drvrate[4]`·`rwc[4]`·`densel_*`·`enh_mode`·`swap`·
  `swwp`·`disable_write`·`drv2en`·`enable_3f1`·`media_id`·`fifo_p`.
  Super I/O / 머신 설정에서 오는 값이고 양축 다 부팅 때 같은 구성으로 선다(D2).
  우리 쪽 `drive[].disk` 도 같은 부류 — 로드 후 재연결.
- **타겟머신 밖**: `power_down`(ALI)·`fifointest`/`tfifo`(PS/55)·`noprec`(PS/2)·
  `watchdog_count`(PCjr)·`seek_dir`/`step`(PS/2 SRA)·`lastdrive`.
  ★`step`·`seek_dir` 는 우리가 SRA/SRB 에 0x00 을 돌려주는 것과 짝이다 — AT 모드에선
  두 포트가 정의되지 않아 관측면이 없다.
- **파생/전송중 전용**: 86Box `read_track_sector`·`format_sector_id`·`sc`·
  `satisfying_sectors`·`wrong_am`·`dat`·`data_ready`·`fifo`,
  우리 `floppy_buffer[512]`·`floppy_buffer_index`·`pending_irq_after_dma`·`multi_track`.
  §0 대로 세이프포인트에서 양축 모두 유휴다.  `multi_track` 은 `command` 비트 7 에서
  언제든 유도되므로 이중장부일 뿐이다 — **원장 하나로 줄인다**(DMA 의 `mode_reg` 와 같은 처리).
- **타이머**: `fdc->timer`·`fdc->watchdog_timer` 는 엔진이 리베이스한다.  장치가 다시
  걸지 않는다 — CMOS 에서 확정한 규약(`osa_snap_timers_rebased()`).  우리 완료 타이머의
  남은 시간만 싣는다 (§3.6).

## 5. 확정 레이아웃 — `fdc_snap_v3_t` (98 B)

정본 = `src/guest/disk/fdc.c`, 거울 = `tools/86box/src/src/floppy/fdc.c` `osa_fdc_t`.
양축에 `_Static_assert(… == 98)` 를 걸어 한쪽만 바꾸면 컴파일이 깨지게 했다(DMA 와 같은 처리).

| off | 필드 | 크기 | 출처 |
|---|---|---|---|
| 0 | `dor` / `msr` / `dsr` / `rate` | 4 | `msr` = 86Box `stat`; `rate` = §3.5 |
| 4 | `lock` / `perp` / `config` / `pretrk` | 4 | `lock` = §3.1 |
| 8 | `specify[2]` | 2 | §3.1 |
| 10 | `st0` / `st1` / `st2` | 3 | `st1`·`st2` 는 우리 라이브 레지스터 → 86Box 는 0 |
| 13 | `st5` / `st6` / `error` | 3 | 86Box sticky → 우리는 0.  §2.3 |
| 16 | `fintr` / `reset_stat` / `tc` | 3 | 우리 `pending_irq`·`reset_sensei`·`TC` |
| 19 | `command` / `pnum` / `ptot` | 3 | §2.1 |
| 22 | `paramstogo` | 1 | §2.2 |
| 23 | `cur_drive` / `rw_drive` / `cur_head` / `cur_sector` / `rw_track` | 5 | §2.4 |
| 28 | `gap` / `dtl` | 2 | 86Box 만 래치 → 우리는 0 |
| 30 | `format_state` / `format_n` / `format_sectors` | 3 | 86Box 상태기계 → 우리는 0 |
| 33 | `reserved0` | 1 | `interrupt` 를 짝수 오프셋에 두기 위한 정렬 |
| 34 | `params[15]` | 15 | 우리 `cmd_buf[1..]` |
| 49 | `res[11]` | 11 | §2.2 |
| 60 | `interrupt` | 2 (INT16) | §2.6 |
| 62 | `pcn[4]` | 8 (u16×4) | §2.4 |
| 70 | `phys_track[4]` | 8 (u16×4) | §2.4 |
| 78 | `eot[4]` | 8 (u16×4) | §2.5 |
| 86 | `head[4]` | 4 | §2.4 |
| 90 | `changed[4]` | 4 | §2.7 |
| 94 | `pending_us_lo` / `pending_us_hi` | 4 (u16×2) | v3 — 완료 타이머 남은 µs, 0 = 없음.  §3.6 (u32 로 두면 한쪽에만 패딩이 생겨 반으로 나눴다) |

합계 **98 B**.  `reserved0` 하나로 정렬을 맞춰 두면 우리 쪽 자연정렬 구조체와
86Box 쪽 `#pragma pack(1)` 거울의 오프셋이 전부 일치한다.

★**derivable 한 것은 싣지 않는다** — 「원장 하나」 규칙(DMA 가 `mode` 4필드를 raw
1바이트로 줄인 것과 같은 판단).  그래서 빠진 것들:
`processed_cmd`·`mfm`·`deleted`(전부 `command` 의 순수 함수 — 86Box 로더가 재유도),
`dma`(= `specify[1]` 비트 0 의 반전), FORMAT fill 바이트(양축 모두 `params[4]`),
모터 상태(양축 모두 DOR 비트 4-7 의 view).  우리 쪽에서도 같은 이유로 `multi_track`
필드를 없애고 `pending_command` 비트 7 에서 유도하게 바꿨다.
