# INVESTIGATION — SB16 을 86Box 와 같은 페이로드로

> 정본 설계 = [DESIGN-86BOX-SNAPSHOT.md](../platform/DESIGN-86BOX-SNAPSHOT.md) (D1 = 교환 스키마는
> 우리 장치 페이로드).  같은 계열 노트: [DMA](INVESTIGATION-86box-dma-mapping.md) ·
> [FDC](INVESTIGATION-86box-fdc-mapping.md) · [ATA](INVESTIGATION-86box-ata-mapping.md).

## 0. 출발점

우리 SB16 페이로드는 **v1 `sizeof(sb16)` 구조체 원본 덤프**(904 B)였다.  VGA·FDC 에
이어 **세 번째**로 걷어낸다 — 다른 구현이 만들 수 없는 레이아웃이라 D1 교환 스키마가
될 수 없다.  게다가 그 덤프의 절반 이상이 **호스트 스테이징**이다:

    pcm_buf[256]  (512 B) · resamp{step,frac,prev[2]} · dma_frac · audio_handle

이것들은 게스트가 볼 수 없는 우리 오디오 파이프라인의 중간 버퍼다.  86Box 에도
대응물이 있지만(`dsp->buffer[SOUNDBUFLEN*2]`, `dsp->pos`, `record_buffer[0xFFFF]`)
그쪽도 똑같이 호스트측이다.  **양축 모두 싣지 않는다** — ATA 의 «READ 프리페치는
캐시라 버린다» 와 같은 판정이다.  잃는 것은 이미 8237 에서 뽑아 놓고 아직 안 울린
≤256 샘플 ≈ 5 ms 의 오디오 꼬리 하나뿐이다.

86Box 쪽 원본:  `sb_dsp_t`(snd_sb_dsp.h) + `sb_ct1745_mixer_t`(snd_sb.h).
파일 크기는 `snd_sb.c` 6683 줄 / `snd_sb_dsp.c` 3142 줄이지만, 그중 SB16 에 해당하는
부분은 얼마 안 된다 — 대부분이 ESS AudioDrive · Aztech 클론 · SB Pro 이하 · ESPCM ·
ADPCM 코덱 테이블이다.

## 1. 페이로드 v2 (3152 B)

`src/guest/sound/sb16.c` §sb16-snap-v2 에 정의.  86Box 쪽 미러는
`tools/86box/src/src/sound/snd_sb.c` 하단.  양쪽에 `_Static_assert` 를 걸어 한쪽만
바꾸면 컴파일이 깨지게 했다(FDC 와 같은 규약).

### 1.1 전송 채널 레코드 (`sb16_chan_snap_t`, 20 B × 2)

★**SB16 은 8비트 채널과 16비트 채널이 독립이다.**  86Box 는 그 사실대로
`sb_8_*` / `sb_16_*` 두 벌을 들고 있는데, **우리는 `sb16.dma` 한 벌뿐이다.**
이번 래칫의 가장 큰 구조적 발견이다.

| 필드 | 86Box | 우리 |
|---|---|---|
| `enable` | `sb_N_enable` | `dma.active \|\| dma.mode!=0` |
| `pause` | `sb_N_pause` | `dma.mode!=0 && !dma.active` |
| `autoinit` | `sb_N_autoinit` | `dma.mode == 2` |
| `output` | `sb_N_output` | `dma.is_output` |
| `format` | `sb_N_format` | ★신설 — 아래 |
| `length` | `sb_N_length` | `dma.count` |
| `origlength` | `sb_N_origlength` | `dma.block_length` |
| `autolen` | `sb_N_autolen` | ★신설 — 아래 |

카운터 의미는 양축이 정확히 같다 — 둘 다 «남은 수 − 1» 이고 총 `len+1` 샘플이
지나간다(86Box 는 `< 0` 에서, 우리는 `count == 0` 에서 IRQ).

**우리 엔진의 한계**: 두 채널을 동시에 못 든다.  다만 86Box 도 *출력*은 하나만
허용한다 — `sb_start_dma()` 가 8비트 출력을 걸 때 16비트 출력을 꺼 버린다(그 반대도).
둘이 공존하는 유일한 구성은 «한쪽 출력 + 한쪽 입력»(전이중)인데 우리 `sb16.dma` 는
한 벌이라 입력(ADC · §audio-in)과 출력이 한 채널을 나눠 쓴다.  그래서 저장은 `dma.bits` 가
가리키는 쪽 레코드만 채우고 반대쪽은 `enable=0` 으로 둔다.  ★그 0 은 «0 이 정답» 이 아니라
«우리가 아직 안 한다» 다 — ATAPI 의 `cd_locked` 와 같은 종류의 비대칭이고, 전이중을
구현할 때 닫을 숙제다.  로드는 enable 된 레코드를 고르되 출력을 우선한다.

### 1.2 DSP

| 페이로드 | 86Box | 우리 |
|---|---|---|
| `dsp_state` | `state` (NORMAL/RESET/RESET_WAIT) | `reset_state` 1비트 |
| `command` | `sb_command` | `dsp_cmd.cmd` |
| `data_stat` | `sb_data_stat` (−1 = 유휴) | `has_cmd` + `args_received` |
| `args[8]` | `sb_data[8]` | `dsp_cmd.args[8]` |
| `speaker` | `sb_speaker` | `speaker` |
| `test_reg` | `sb_test` | `test_reg` |
| `last_read` | `sbreaddat` | ★없음 — 아래 |
| `out_count`/`out_data[256]` | `sb_read_data[256]` + `wp`/`rp` | `dsp_out` fifo(64) |
| `freq` | `sb_freq` | `dma.sample_rate` |
| `pausetime` | `sb_pausetime` | `dma.is_silence` + `count` |
| `highspeed` | ★없음 | `dma.highspeed` |
| `prostereo` | (SB16 에선 A0/A8 무시) | `prostereo` |

- **`args_needed` 는 안 싣는다** — 명령 바이트의 순수 함수다(86Box `sb_commands[]`
  테이블, 우리 `dsp_args_needed()`).  로더가 다시 유도한다.  「원장 하나」.
- **FIFO 는 캐노니컬 형태**: «아직 안 읽은 바이트를 좌측 정렬 + 개수».  86Box 는
  256칸 링에 `wp`/`rp`, 우리는 64칸 링에 head/tail/count 로 서로 다른 표현이라
  중립형이 필요하다.  ★이 정규화는 1회 왕복부터 항등이다(save 가 항상 같은 바이트를
  만든다) — ATAPI 의 드리프트 함정과 달리 몫 연산이 없다.  용량은 256 으로 86Box
  쪽에 맞췄다; 실제로 제일 긴 응답은 0xE3 저작권 문자열 45 B 다.
- **`time_constant` 는 안 싣는다.**  우리 필드는 0x40/0x41 핸들러가 쓰기만 하고
  아무도 읽지 않는다(쓰고 그 자리에서 rate 로 환산).  86Box 의 `sb_timeo`/`sb_timei`
  도 `sblatcho`/`sblatchi` 를 만드는 중간값일 뿐 게스트가 읽을 명령이 없다.
  게스트가 관측할 수 있는 것은 **결과 주파수뿐**이라 `freq` 하나만 든다.
- **`sblatcho`/`sblatchi`/타이머 위상**: 엔진이 리베이스하므로 장치는 자기 타이머를
  다시 걸지 않는다(CMOS 에서 확정한 규약, `osa_snap_timers_rebased()`).  86Box 의
  `output_timer`/`input_timer` 는 그대로 두고 `sblatcho` 만 `freq` 에서 재유도한다.

### 1.3 CT1745 믹서

`mix_index` + `mix_reg[256]`.  ★**86Box 는 0x80/0x81/0x82 를 `regs[]` 에 쓰긴 하지만
읽을 때는 DSP 상태에서 만들어 낸다** (`sb_irqnum` / `sb_8_dmanum` / `sb_16_dmanum` /
`sb_irq8·16·401`).  우리는 반대로 `mix_reg[]` 가 원장이고 `irq`/`dma8`/`dma16` 을
거기서 유도한다.

∴ 페이로드의 `mix_reg[0x80·0x81·0x82]` 는 «**게스트가 읽으면 나오는 값**» 으로
정의한다.  86Box 저장 측이 합성하고, 로드 측은 `sb_dsp_setirq`/`setdma8`/`setdma16`
으로 되돌린다.  raw 쓰기값(예: 0x80 에 0x03 을 써서 IRQ2·5 를 동시에 켜려 한 경우)이
아니라 읽기값을 드는 이유는 그게 **양축 모두에서 고정점**이기 때문이다.

우리 `irq_pending` 은 `mix_reg[0x82] & 0x07` 의 순수 함수라 따로 안 싣는다.

### 1.4 SB16 전용 확장

`ram8051[256]` · `asp_regs[256]` · `asp_ram[2048]` · `asp_ram_index` · `asp_mode` ·
`asp_data_len` · `e2_value`/`e2_count`.  전부 86Box 에 있고 우리에겐 없던 것 — §2 참조.

## 2. 래칫이 뽑은 우리 결함

### 2.1 ★`autolen` 이 «지금 블록 길이» 와 한 필드에 뭉개져 있었다

우리 `dma.block_length` 하나가 세 역할을 겸했다: ①DSP 0x48 이 지정하는 블록 전송
크기, ②지금 도는 블록의 원래 길이, ③auto-init 재적재 값.  86Box 는 ①③ = `sb_8_autolen`,
② = `sb_8_origlength` 로 나눠 든다.

관측 가능한 차이 두 개:

- `0x48` 로 N 을 세팅 → `0x14`(단발, 길이 M) → `0x1C`(auto-init).  86Box 는 N 으로
  돌고 우리는 M 으로 돈다.  86Box 의 `0x14` 는 `sb_8_autolen` 을 건드리지 않는다.
- `0x80`(무음 기간)이 우리 `block_length` 를 **덮어썼다**.  86Box 의 `0x80` 은
  `sb_pausetime` 만 세팅하고 블록 크기는 손대지 않는다.  즉 게임이 «블록 크기 지정 →
  짧은 무음 → auto-init 시작» 순서로 프로그램하면 우리만 무음 길이로 재생을 돌린다.

→ `sb16.autolen` 을 신설하고, `0x48`·`Bx`·`Cx` 가 그것을 쓰고, auto-init 재적재와
`0x1C`/`0x1F`/`0x2C`/`0x7D`/`0x7F`/`0x90`/`0x91`/`0x98`/`0x99` 가 그것을 읽게 했다.
`0x80` 은 이제 `block_length` 를 안 건드린다.

### 2.2 ★`format` 원본 바이트를 안 들고 있었다

우리는 `dsp_start_dma()` 에서 mode 바이트를 즉시 `is_signed`/`channels` 로 풀어
버리고 원본을 버렸다.  86Box 는 `sb_N_format` 에 그대로 든다.  같은 값의 두 표현이라
페이로드 왕복에서 ADPCM 코드(0x40/0x60/0x18…)가 소실된다.  `dma.format` 을 신설해
원본을 원장으로 삼고 `is_signed`/`channels` 를 거기서 유도한다.

### 2.3 ★믹서 IRQ 마스크(0x83)를 통째로 버리고 있었다

`mixer_write_data()` 의 `default:` 가 **저장 없이 return** 이라 0x83 쓰기가 사라졌다.
86Box 는 `sb_update_mask()` 로 8비트/16비트/MPU IRQ 를 각각 마스크한다(비트 1 = 언마스크,
리셋 기본값 0xFF).  마스크된 IRQ 는 라인이 안 올라간다.  → 0x83 을 저장하고
`dsp_dma_done()`/`0xF2` 의 IRQ 상승을 마스크로 게이트했다.

같은 `default:` 가 Creative 드라이버가 실제로 쓰는 미문서 레지스터들도 버린다.
86Box 가 `regs[]` 에 담아 그대로 되읽어 주는 것들 — 0x49·0x4A·0x8C·0x8E·0x90·0xFD·0xFE
— 을 저장하도록 넓혔다.  ★0x84(MPU/게임포트 제어)와 0xFF 는 86Box 가 `regs[]` 가 아니라
MPU 주소·게임포트 유무·DSP 타입에서 **계산해서** 돌려준다 — 쓴 값을 그냥 되돌려 주면
다른 방식으로 틀린다.  0x84 는 우리도 읽을 때 MPU 창에서 합성한다 (`mixer_derive_84()` ·
저장 바이트는 페이로드의 «게스트가 읽는 값» 용).  0xFF 는 저장하지 않은 채로 뒀다.

### 2.4 ★믹서 0x82 의 DSP 버전 비트가 없었다

86Box: DSP 4.05 면 `0x20`, 4.04 면 `0x10`, ≥4.11 이면 `0x80` 을 IRQ 상태 비트에 OR 해
돌려준다.  우리는 `mix_reg[0x82]` raw 라 그 비트가 0 이었다.  우리는 0xE1 로 4.05 를
보고하므로 `0x20` 이 맞다 — 믹서 리셋에서 세운다.  하위 3비트만 IRQ 상태라
ack 경로(`& 0x07`)는 영향 없다.

### 2.5 ★SB16 8051 RAM 을 하드코딩 세 값으로 흉내내고 있었다

우리 `0xF9` 는 `a[0]` 이 0x0E→0xFF, 0x0F→0x07, 0x37→0x38, 그 외 0 을 돌려주는
룩업이었고 `0xFA`(쓰기)는 아예 없었다.  86Box 는 진짜 `sb_8051_ram[256]` 을 들고
0xF9 로 읽고 0xFA 로 쓰며, 명령 실행 때 `[0x20]=현재 명령`·`[0x30]=직전 명령` 을,
0x41/0x42 때 `[0x13]/[0x14]=freq` 를 갱신한다(dosbox-x #1044).

→ `ram8051[256]` 을 신설하고 그 동작을 구현했다.  기존 세 하드코딩 값은 **초기값**
으로 남겼다 — 동작을 바꾸지 않은 채 실제 RAM 시맨틱만 얹으려는 보수적 선택이었다.

★**그런데 그게 추측이 아니었다는 게 나중에 드러났다.**  86Box 의 베이스라인 TLV 를
디코드했더니 `ram8051` 이 정확히 `{0x0E:0xFF, 0x0F:0x07, 0x37:0x38}` 이었다 —
`sb_dsp_init()` (snd_sb_dsp.c:2335-2338) 이 그 세 자리를 그렇게 초기화한다.
즉 우리가 «출처 불명의 Win98 호환 상수» 로 들고 있던 세 값은 **SB16 8051 RAM 의
파워온 내용 그 자체**였다.  같은 줄이 `sb_asp_ram` 을 **0xFF 로** 채우는 것도
거기서 봤고, 우리 리셋도 0 대신 0xFF 로 맞췄다.

★같은 경로로 하나 더: 86Box 의 DSP 리셋은 `sb_8_autolen = 0x7fff` 로 둔다(우리는 0).
0 이면 `0x48` 없이 온 `0x1C` 가 «1 샘플 블록» = IRQ 폭풍이 된다.  `dsp_reset()` 과
파워온에서 0x7FFF 로 맞췄다.

### 2.6 ASP/CSP — 페이로드에는 자리, 우리 카드는 ASP 없음

86Box 는 `sb_asp_regs[256]` + `sb_asp_ram[2048]` + `sb_asp_mode` + `sb_asp_ram_index` 로
레지스터 파일과 ASP 메모리 창(`reg 0x83` 을 통한 간접 접근)을 구현하고 `0x08` 에 ASP 있음(0x18)을
보고한다.  페이로드는 이 필드들을 싣는다(86Box 축은 칩이 있다).

우리 카드는 **ASP 없는 SB16** 으로 답한다 — `0x08` → 0xFF, `0x0E` 무시, `0x0F` 는 손대지 않은
레지스터 파일을 돌려준다.  마이크로코드 없이 ASP 를 광고하면 SB16 설치기가 CSP.SYS 를 넣고 CSP.SYS 가
부팅마다 실패하기 때문이다 (`sb16.c` `dsp_exec_cmd` 의 ASP 주석 ·
[CONFORMANCE-SB16.md](../device/CONFORMANCE-SB16.md) X3-X7).  `asp_ram[]`·`asp_ram_index` 는 페이로드 때문에만 남아 있다.

### 2.7 `0xE2` DMA 신원 확인

86Box 표·누산기(`sbe2`/`sbe2count`)대로 구현했다 — 결과는 8237 쓰기, 못 쓰면 읽기 큐 (`sb16.c` `sb_e2_table` ·
`e2_*`).  NT 3.1 SB Pro 드라이버가 이것에 의존한다.

### 2.8 (판단 보류) 빈 FIFO 를 읽으면 무엇이 나오나

86Box 는 `sbreaddat` — **직전에 읽힌 바이트**를 다시 돌려준다.  우리는 `0xFF`.
페이로드에 `last_read` 를 열어 두되 **동작은 안 바꿨다**: 우리 구현의 레퍼런스가
Bochs 라 Bochs 와의 일치는 독립 증거가 아니고
([[feedback_two_axes_that_share_lineage_are_one_axis]]), 게스트 관측으로 갈리는
자리라 계보 다른 축(DOSBox-staging / 실기 문서) 하나를 더 보고 닫아야 한다.

### 2.9 (판단 보류) 0x22C 쓰기 버퍼 상태의 busy 모델

우리는 DOSBox-staging 을 본떠 «활성 DMA 에 ~3 ms 넘게 남았으면 busy, 단 8회마다 한 번
ready» 이고, 86Box 는 `busy_count` 2비트 카운터 + `wb_timer`(1 µs) 다.  같은 값의 두
표현이 아니라 **서로 다른 모델**이라 중립 표현이 없다.  양축 모두 안 싣는다 —
우리 쪽은 원래부터 «의도적으로 스냅샷 제외» 로 구조체 밖에 둔 상태다.

## 3. 86Box 결함 후보

없음 (이번 라운드).  §2 는 전부 우리 쪽이다.
