# 선택 장치 — 소리 · MIDI 음원 · 3D 애드온 · 모니터 PnP · DVD

> 이 문서 = 아래 장치들의 지금 설계 (구현 · 86Box 와 다른 자리 · 검증 · 아직 없는 것).  사용자가 꼽은 «필수» 는 전부 구현됨 — SB Pro 2 (§1.1.0) · 카드별 자원 (§1.1.1) · GUS 클래식 · 3.7 (§1.1.2) · MT-32 · CM-32L
> (§1.1.3) · SC-55 (§1.1.4) · AWE32 · AWE64 (§1.1.6) · 녹음 (§1.1.7) · Voodoo 1 / 2 (§1.2.1) · 모니터 PnP (§1.3) · DVD-ROM 데이터 (§1.4) ·
> 듀얼 모니터 ① ([DESIGN-DUAL-HEAD](DESIGN-DUAL-HEAD.md)) · LPT1 ESC/P 2 프린터 ([DESIGN-SERIAL-LPT](DESIGN-SERIAL-LPT.md) §8) ·
> USB (UHCI · EHCI · HID · 저장장치) · Voodoo 3 ([DESIGN-P4-CLASS](DESIGN-P4-CLASS.md) §4).
> 지금 구현된 것의 정본은 [DEVICE-TARGET.md](../../DEVICE-TARGET.md).
>
> **남은 후보** (필수 아님): SB Pro 1 · PAS · Covox/DSS · 듀얼 모니터 ② (MDA/Hercules) · 조이스틱 · COM 장치 · DVD-Video · GUS MAX/ACE ·
> GUS 녹음 · 마이크 AGC.
>
> 관련: [../oracle/86BOX-SETTINGS-INVENTORY.md](../oracle/86BOX-SETTINGS-INVENTORY.md) (86Box 가 제공하는 설정 항목 전체 — 참조 범위).
> ini 키는 슬롯 키다 — `soundN = <장치>` · `soundN_<옵션>` · `addon3d` · `midi_out` ([../oracle/DESIGN-EXPERIMENT-INI.md](../oracle/DESIGN-EXPERIMENT-INI.md) §장치 슬롯 ·
> 정본 `tools/devspec.py`).

## 0. 방향 (사용자, 2026-11-04)

- 우리 앱이 제공하는 **환경의 폭과 선택지**를 늘린다.  당시 PC 에 있던 장치들 중에서.
- 86Box 수준 (사운드카드 88 · 비디오카드 146 · 기계 469 …) 은 현실적이지 않다 — **수요가 있을 법한 것만**.
- 고르는 길: Setup UI (Devices 탭) · 실험 ini 의 슬롯 키.
- 참조 범위 = 86Box 의 구현 (설정 항목 · 장치별 설정).

## 1. 장치

### 1.1 소리

남은 소리 후보:

| 등급 | 후보 | 86Box 쪽 사실 (인벤토리 §) | 메모 |
|---|---|---|---|
| 선택 | Sound Blaster Pro 1 | `sbprov1` (OPL2 ×2) | SB Pro 2 의 모델 분기로 갈 자리 |
| 선택 | Pro Audio Spectrum (PAS) | `pas` · `pasplus` · `pas16` · `pas16d` (§4) | Media Vision · 자체 디지털 + FM + SB 호환 모드.  PAS 만 되는 게임은 드물 것 |
| 선택 (작음) | Disney Sound Source · Covox | LPT 장치 `dss` · `lpt_dac` (Covox Speech Thing) · 스테레오 LPT DAC 등 (§6.1) | 프린터 포트 8 비트 DAC (DSS = ~7 kHz FIFO).  Duke3D 설정에 DSS · Tandy Sound Source 있음 (사용자) |
| 보류 | Ensoniq Soundscape | **없음** (Ensoniq 은 PCI AudioPCI ES1370/1371 뿐) | 게임 쪽에선 대체로 «좋은 GM 장치» → SC-55/GM 으로 갈음.  정본 없음 |
| 따로 안 둠 | WaveBlaster | — | 게임 입장 = «SB16 MPU-401 뒤의 GM 음원» = 지금 구성.  차이는 음색뿐 → «GM 사운드폰트 선택» 에 합친다 |

★**롬 파일**: MT-32 · SC-55 · AWE 는 실기 롬이 있어야 돈다.  DOSBox Staging 꼴 — 엔진은 제공, 롬은 사용자가 정해진 폴더에 넣는다
(파일 이름 무관 · 체크섬으로 모델 식별).  번들 안 함.  없으면 시리얼 로그 + 무음.

#### 1.1.0 Sound Blaster Pro 2

- `soundN = sbprov2` · `soundN_dspver = 3.01 | 3.02` (`sb16.c` 모델 분기).  SB16 은 SB Pro 스테레오 (믹서 0x0E bit1) 를 무시해 모노로
  튼다 (실 SB16 · 86Box 같음) — 그래서 따로 필요했다 (Second Reality «SoundBlaster Pro (stereo)»).
- 검증 = `tools/tests/device/sbpro.c` (`experiments/ini/sound/sbpro*.ini` · `sb16-jumpers.ini`): 레지스터 줄 86Box 와 같음 · 소리 구간 양축 0.5 dB 안.
- ★**첫 바이트 = 오른쪽**: 86Box `pollsb` 와 DOSBox Staging 둘 다 — 가이드 그림 3-3 (왼쪽 먼저) 과 다르다.  실기 확인 아님.
- ★**86Box 와 다른 자리**: D3h 를 안 불러도 리셋 뒤 스피커 꺼짐 = DAC 무음 (가이드 D1h · Staging) — 86Box 는 D3h 뒤에만 음소거.
- ★**짝 없는 바이트**: 스트림은 재시작을 넘어 이어진다 — 버리는 것은 가이드의 «무음 1 바이트» 뒤와 DSP 리셋뿐 (Staging).  시작마다
  버리면 (86Box `sb_start_dma` 꼴) Second Reality 의 65001 바이트 블록마다 좌우가 뒤바뀐다.
- **피치**: Second Reality 스테레오가 모노보다 약 5 % 낮다 — 우리 · DOSBox Staging 같음.  카드 재생 속도는 양쪽 다 채널당 20000 Hz 라
  카드가 만든 차이가 아니다 (데모 소프트웨어 믹서 쪽으로 보임 · 안 읽었다).
- **§coast**: 32 샘플 이상 블록은 블록 끝에서 스트림을 멈추지 않고 이어 간다 (넘겨 읽기는 블록 하나까지) — 짧은 재시작 블록에서
  8 ms 끊김을 막는다.  대가: 재장전 없이 끝나는 32-255 샘플 블록은 뒤에 최대 한 블록 꼬리 (자동 초기화 8237 일 때).
- ★미결: **86Box `sbprov2` 는 Second Reality 에서 «Failed to initialize the selected soundcard»** (IRQ 7 · 5 둘 다) — 감지 루틴의 둘째 IRQ 를
  못 받는다, 원인 못 찾음.  86Box 는 `sbpro` 시험의 `st_odd` 부터 끝까지도 안 간다 — 같은 뿌리인지 모름.

#### 1.1.1 여러 카드 동시 장착 — 카드별 자원 (사용자 2026-11-04)

ISA 카드끼리 포트·IRQ·DMA 가 겹친다 → 카드마다 `soundN_base` · `_irq` · `_dma` · `_dma16` · `_opl` (켜기/끄기) · `_base401`.
`tools/86run.sh` 가 86Box 장치 설정으로 옮긴다.  기본값은 겹치지 않게 짠다 (SB16 220 · 5 · 1/5 · GUS 240 · 7 · 3).  SB16 의 IRQ/DMA 는
실기처럼 믹서 레지스터 0x80/0x81 로도 바뀐다.  게임은 `BLASTER=…` / `ULTRASND=…` 나 설정 화면으로 값을 받는다 — 특정 값만 지원하는
옛 게임이 있어 카드 하나여도 바꿀 수 있어야 한다.

| 겹치는 자리 | 사실 (86Box 인벤토리 §14) |
|---|---|
| 기본 포트 | SB16 · AWE 0x220 (240/260/280) · SB Pro v2 0x220 / 0x240 · GUS 86Box 기본 0x220 (210–260) — 86Box 기본값 그대로면 SB16 + GUS 가 0x220 에서 부딪친다 |
| AdLib 0x388 | OPL 달린 카드마다 원함 · 한 카드만 응답하게 |
| MPU-401 0x330 | 86Box `base401` 에 «Disabled» 선택 있음 |
| IRQ · DMA | SB16 · AWE `irq` 2/5/7/10 · `dma` 0/1/3 · `dma16` 5/6/7 · SB Pro v2 `irq` 기본 7 · GUS 는 카드 레지스터로 소프트웨어 설정 |
| AWE EMU8000 | `emu_base` 0x620/640/660/680 |

시험 `tools/tests/device/dualsnd.c` · `experiments/ini/sound/dual-*.ini` (우리 쪽만): 음원별 레벨이 혼자일 때와 같음 · 포트·IRQ·DMA
옮김 동작.  겹치면 시리얼 경고 (SB↔GUS 베이스·IRQ·DMA · GUS↔MPU 뿐): 같은 IRQ = 공유 선에서 둘 다 동작 · 같은 DMA = SB 가 채널을
갖고 GUS 등록 실패 · 같은 베이스 = GUS 가 포트를 차지 (★실기라면 둘 다 응답해 값이 섞인다 — 실기와 다름).
한계: 슬롯 = SB 하나 + GUS 하나 (86Box 4) · SB 계열 두 장 불가 · MIDI 음원 하나.  실제 게임으로 두 카드 동시 사용은 안 해 봄.

#### 1.1.2 Gravis UltraSound

- `src/guest/sound/gus.c` — 클래식 · rev 3.7 (ICS2101 믹서).  `soundN = gus | gusv37` · `soundN_base` 0x210–0x260 (기본 240) · `_irq` (기본 7) ·
  `_dma` (기본 3) · `_gus_ram = 256 | 512 | 1024`.  IRQ · DMA 는 실기에선 ULTRINIT 이 넣는 래치 — 켤 때 이미 들어 있는 것으로 둔다
  (Staging 과 같음 · 86Box 는 비어 있음).  게스트의 `ULTRASND` 는 사용자가 AUTOEXEC 에 둔다.
- **구조**: 칩은 BSP 소유, 포트 접근과 «다음 사건» (보이스 · 램프 IRQ · 타이머 · DMA 끝, 보이스가 돌면 최대 1 ms) 에 맞춘 원샷으로 G 까지
  진행.  48 kHz 프레임을 G 에 묶어 링에 두고 오디오 워커가 G − 20 ms 에서 읽는다 (§opl-gtime 과 같은 지연).  워커는 칩을 만지지 않는다.
- **검증** `tools/tests/device/gustest.c` · `experiments/ini/sound/gus.ini` · `gus-v37.ini`: 86Box 와 소리 구간 레벨 · 피치 · 파형 순도 같음.
  Second Reality `sr-gus.ini`: 자동 감지 · 음악 · 스테레오 · 스냅샷 왕복.
- **86Box 와 일부러 다른 자리**:
  | 자리 | 86Box | 우리 (근거) |
  |---|---|---|
  | 2X9h 쓰기 (타이머 제어) | **`case` 가 없어 무시** — 0x46 쓰기만으로 타이머가 돈다 | 2X9h 로 시작 · 정지 · 마스크 (SDK · Staging) |
  | 정지하며 끝난 보이스 위치 | 앞으로 가다 끝나면 `start` 로 | `end` 로 (Staging) |
  | 16 비트 표본 | 윗 바이트만 | 16 비트 전부 (Staging) |
  | DMA 부호 반전, 16 비트 데이터 | 양 바이트 | 윗 바이트만 (Staging) |
  | 8Fh 에서 웨이브 · 램프 동시 | bit 7 이 올라감 (거꾸로로 보임) | 둘 다 내림 (Staging) |
  | 4Ch bit 0 = 0 | 바이트만 저장 | GF1 리셋, DRAM 은 둠 (SDK · Staging) |
  | IRQ 조건 | 없음 | 4Ch bit 2 (보이스) · 2X0h bit 3 (래치) 게이트 (SDK · Staging) |
  | 8237 이 가려져 있을 때 DMA | 데이터 없이 TC | DRQ 유지, 풀리면 전송 (Staging) |
  | 활성 보이스 밖 | 32 개 다 돈다 | 활성 수만 (Staging) |
  | 팬을 쓴 적 없는 보이스 | 양쪽 0 (무음) | 7 = 가운데 (Staging) |
  | 조이스틱 트림 전원 값 | 0 (리셋 때만 29) | 29 |
- **86Box 를 따른 자리** (Staging 과 다름): 팬 법칙 (15−p, p)/7 · 정지 보이스는 무음 · 필터 없음 (Staging 은 8 kHz 저역 통과) ·
  2X9h 앞 2X8h = 4 필요 · 48 kHz 격자 앞 ZOH.
- ★**86Box 로 2X8h/2X9h 대조 불가** (위 표 첫 줄) — 이 두 포트는 Staging 만 근거다.
- **아직 없음 · 안 해 봄**: GUS MAX (CS4231 코덱 필요) · ACE · MIDI 입력 · 게임 포트 · SB 에뮬의 NMI (SBOS · MEGA-EM 은 안 돈다, 기계에
  NMI 소스 없음) · 녹음.  0x388/0x389 는 OPL 이 없을 때만 GUS 가 받는다.  MIDI 출력은 SB 쪽 MIDI 줄로 간다 (`mpu401_sb_midi_out`) — SB 를
  끄면 FluidSynth 가 없다.  ICS2101 의 CD · 마이크 입력은 값만 저장.  GM 게임용 패치 세트 · ULTRAMID · Windows 드라이버 · 다른 데모·트래커 안 해 봄.

#### 1.1.3 MT-32 · CM-32L

- `src/guest/sound/midi_mt32.c` + `third_party/munt` (Munt 2.7.0 · LGPL · 86Box 벤더 트리 그대로) — `midi_out = fluidsynth | mt32 | mt32_new |
  cm32l | cm32ln` (기본 fluidsynth).  MIDI 케이블에 하나만 꽂힌다.  C++ 는 Munt 뿐, libstdc++ 는 정적.
- **롬**: `$MT32_ROM_DIR` → 자산 폴더 (`$OSA_ASSETS`) `/MIDI/ROMS` → 개발기 `tools/86box/roms/sound/<모델>`.  86Box 롬 저장소의 `mt32/` 는
  **Blue Ridge 개조판** (정품 1.07 아님) · `mt32_new/` = 2.04 · `cm32l/` = 1.02 · `cm32ln/` = 1.00 — 우리는 정품 1.0x 가 폴더에 있으면 먼저 고른다.
- **스냅샷**: 게스트 SysEx 를 전부 기록 (최대 256 KB · 모듈 리셋에서 비움) · 로드 때 신스를 다시 열고 재생.  울리던 음은 살리지 않는다.
- **검증** `tools/tests/device/mt32t.c` · `experiments/ini/sound/{mt32,mt32_new,cm32l,cm32ln}.ini`.  ★86Box 도 Munt 라 대조는 우리 연결
  (게인 · 출력률 · 시각) 확인일 뿐.  오라클 빌드: `tools/86box/build` 는 `MUNT=OFF` — 대조는 `build-munt` (`-DMUNT=ON`) · `OSA86_MIDI_WAV` ·
  `OSA_86BOX_BIN`.
- **86Box 와 다른 자리**: 스트림을 48 kHz 로 낸다 (86Box 는 32 kHz) · MPU 리셋이 모듈에 안 간다 (케이블 너머 일).
- **아직 없음 · 안 해 봄**: MPU-401 intelligent 모드 (UART 만 — 그것을 요구하는 옛 게임은 안 된다) · 모듈 LCD 메시지 표시 · 실제 게임 시험.

#### 1.1.4 SC-55

- `src/guest/sound/midi_sc55.c` + `third_party/nuked-sc55` (Nuked SC-55 `cc801b2` · GPL-2.0 이상 · 변경은 그 폴더 README.OSA) —
  `midi_out = sc55_100 | sc55_110 | sc55_120 | sc55_121 | sc55_200 | sc55mk2`.  플러그인이 아니라 원본 코드 (CLAP 판의 상용 조건을 피함 ·
  사용자: 상용 계획 없음, 홈페이지 광고 수익 정도).
- **롬**: `$SC55_ROM_DIR` → 자산 폴더 `/MIDI/ROMS` → 개발기 `tools/sc55-roms` (git 제외).  폴더 꼴은 Nuked CLAP 롬 묶음 그대로.
- **구조**: 전용 스레드가 모듈 칩을 돌려 G − 4 ms 까지 48 kHz 프레임을 링에 두고, 워커가 G − 25 ms 에서 읽는다.  재생 중 코어의 30–40 %.
  3 초 조용하고 할 일이 없으면 멈춘다.  ★출력률은 시간에서 계산하면 안 된다 (mk1 원본은 64000 Hz 로 재생해야 440 Hz) — 표본 수로 잰다.
  직류 +512 는 교류 결합으로 뺀다.
- **스냅샷**: 로드는 전원 재투입이 아니라 GS Reset + SysEx 재생 (원본의 리셋을 두 번째 부르면 펌웨어가 침묵한다).
- ★**§mk2-tune**: mk2 는 시작 직후 A4 = 414 Hz (원본 단독 빌드도 같음) — 부팅 뒤 GS Reset 을 넣어 440 Hz (mk2 만 · 리셋 뒤 4 칩초).
  실기 전원 투입 상태와 같은지는 확인 못 함.
- ★**대조축 없음**: 86Box 빌드는 `SOUNDCANVAS` 꺼짐 · 엔진 계보도 같다.  음질은 사용자 귀뿐 (v1.21 시험음 문제없음).  48 kHz 변환은 선형 보간뿐.
- **안 해 봄**: 실제 GM 게임.

#### 1.1.5 음량 = DOSBox Staging 기준 §vol-staging (사용자 결정 2026-11-05)

사용자: 음량은 실용 기준으로 DOSBox 값을 따른다 (86Box 정본의 예외 · SC-55 가 SB 보다 크게 들린 것이 계기).  Staging 0.83 을 SDL 파일
출력으로 잰 값 (Q8.8):

| 소스 | 게인 | ↔ Staging |
|---|---|---|
| SB 출력단 (DAC · FM · CD · SB Pro) | 124 | 0.01 dB |
| OPL 게인 | 397 | 0.01 dB |
| PC 스피커 | 72 | 0.02 dB |
| GUS | 466 | 가운데 한 보이스 약 0 dB · 한쪽 끝 보이스 약 +3 dB (팬 법칙은 86Box 대로) |
| MT-32 | 102 | 구간별 −2 ~ +4 dB.  우리는 R 이 2 dB 크다, 원인 미상 |
| FluidSynth `synth.gain` | 1.0 | 소스 읽기만 (못 잼) |
| SC-55 | 256 | ★**안 잼** — 귀로 맞출 자리 |
| AWE | SB 몫과 같은 +3.07 dB | Staging 에 AWE 없음 |

- ★Staging 은 마스터 컴프레서가 켜져 있어 큰 신호를 누른다.  비교는 그 아래 구간 값이다.  우리는 컴프레서가 없어 풀 스케일 사각파가
  1.79 dB 크고, 많이 겹치면 mix 에서 잘린다.
- 그래서 `sb16lvl` 등 음량 줄은 86Box 와 일부러 다르다 (+3.07 dB 등) — 86Box 소리 대조는 게인을 빼고 본다.
- 재현: `~/osa-dosbox-sr/lvl/*.conf` · `SDL_AUDIODRIVER=disk SDL_DISKAUDIOFILE=…` · f32 스테레오 48 kHz.

#### 1.1.6 AWE32 · AWE64

- `src/guest/sound/emu8k_core.c/.h` = 86Box `snd_emu8k.c` 그대로 (I/O 등록 · 파일 · 타이머 위치만 걷음) · `emu8k.c` = 연결.
  `soundN = sbawe32` (DSP 4.12) · `sbawe64` (DSP 4.13) · `soundN_emu_base = 620 | 640 | 660 | 680` · `soundN_onboard_ram = 0 | 512 | … | 28672`.
- **롬**: `awe32.raw` 1 MB — `$AWE_ROM_FILE` → 자산 폴더 `/MIDI/ROMS/awe32.raw` → 개발기 `tools/86box/roms/sound/creative/`.  없으면 칩은 답하되 ROM 뱅크가 무음.
- **구조**: 칩 합성은 부동소수점 · 무거움 → 전용 스레드만.  게스트 쓰기는 G 찍어 큐, 읽기는 큐에 넣고 스레드를 깨워 답을 기다린다.
  포인터 · WC 는 칩 없이 즉답.  48 kHz 프레임을 G 에 묶어 링 · 워커가 G − 25 ms 에서 읽는다.  조용 3 초 + 움직이는 오실레이터 없음이면 쉰다.
- ★**§awe-flush**: 게스트가 읽기를 기다리는 동안 큐 전체를 즉시 처리한다 — 안 하면 읽기가 앞선 쓰기 (G − 4 ms 뒤 처리) 뒤에 줄 서 페이서
  판은 멈췄다 (Doom 2 `DMX_Init`).
- ★**§pm-awe**: SeaBIOS 가 우리 `etc/table-loader` 를 보면 PM 블록을 0x600–0x63F 로 옮겨 0x620–0x623 을 덮는다 → AWE 를 켜면 그 네 포트
  (PM 의 GLBEN) 를 카드에 남긴다.  PM 베이스는 안 옮긴다.  실 ROM 판은 안 봄.
- ★**§awe-dword**: 게스트는 32 비트 레지스터를 하위 · 상위로 나눠 쓴다 — 그 사이에 칩 샘플이 끼면 «새 하위 + 옛 상위» 주소가 CCCA 로
  되쓰여 음표가 다른 악기에서 시작한다 (Doom 2 «오토튠» 소리).  쌍을 같은 시각으로 묶는다.  실기의 쌍 처리는 확인 안 함.
- **검증** `tools/tests/device/awetest.c` · `experiments/ini/sound/awe32.ini`: 86Box (`sbawe32`) 와 레지스터 줄 전부 같음 · 소리는 +3.07 dB
  (§vol-staging).  ★86Box 코드 그대로라 독립 증거 아님.  대조 탭 `OSA86_WT_WAV`.
- ★한쪽 끝 팬 · 풀 스케일 한 음은 +3.07 dB 로 클리핑 — 실제 음악 음량에서 문제되는지는 귀로.
- **아직 없음 · 안 해 봄**: ISA PnP (AWE64 도 점퍼식 · 86Box 의 AWE64 는 PnP 뿐이라 대조는 AWE32 로) · 코러스 · 리버브는 근사 · EQ ·
  베이스·트레블 없음 (86Box 에 있음) · Windows 드라이버 · SoundFont 로더.

#### 1.1.7 녹음 — 카드 입력 단자 (§audio-in)

- 사용자 (11-21): Win3.1 · 95 · 98 에 녹음기가 있으니 게스트 녹음 경로를 만든다.
- SB 계열 (SB16 · Pro 2 · AWE32/64) 의 녹음 DMA 를 재생과 같은 게스트 시간 (§g-clock) 으로 돌리고 8237 write 사이클로 샘플을 쓴다
  (`sb16_advance_in`).  카드의 **Mic In · Line In** 단자에 호스트 캡처 장치를 단자마다 꽂는다 — 카드 Settings `mic_in` (기본 (auto) =
  Host Audio ▶ Microphone) · `line_in` (기본 (none)) (사용자 결정 11-21).  장치는 녹음하는 동안만 열고, 같은 장치는 한 번.
  믹서 경로는 [CONFORMANCE-SB16](CONFORMANCE-SB16.md) 머리말.
- **§rec-tap**: 카드 자신의 CD 입력과 FM (CT1745 의 «MIDI» = OPL) 을 오디오 워커가 녹음하는 동안만 링에 넣고, ADC 가 호스트 단자와 같은
  규칙으로 읽는다.  CD 36h/37h · FM 34h/35h · 스위치 3Dh/3Eh 비트 2·1 · 6·5 · Pro 는 0Ch = CD.  AWE 의 EMU8000 · MPU-401 음원은 넣지 않는다
  (86Box 도 OPL 만).  호스트 단자는 스위치가 켜진 동안만 연다.
- **86Box 는 마이크를 녹음하지 않는다** — 대조 축 없음.  Creative 문서의 CT1745 입력 믹서를 따랐다.
- **검증**: `tools/sb16rec-run.sh` · `tools/tests/device/sb16rec.c` · `experiments/ini/sound/sb16-rec.ini` (PipeWire 가상 싱크의 1 kHz) ·
  `recint` (FM · 톤 CD `tools/recint-cd.py`) · Win98 녹음기 (마이크 · CD 재생기) 끊김 없음.
- **아직 없음 · 안 해 봄**: 마이크 AGC (43h) · 마이크·라인의 출력 모니터 · GUS 녹음 · Win3.1 · 95 녹음기 · 실제 마이크 · 서로 다른 두
  장치를 두 단자에 동시에.  녹음 머리 70–130 ms 는 무음 (호스트 장치 여는 시간).

### 1.2 남은 후보 · 듀얼 모니터 방향

남은 후보 (사용자: 필수 아님):

| 후보 | 86Box 쪽 사실 (인벤토리 §) | 메모 |
|---|---|---|
| DVD-Video 재생 · DVD-R/RW 쓰기 | `scsi_cdrom.c` 에 REPORT KEY / SEND KEY (CSS) · 쓰기 명령 없음 | Video = 후보 (나중) — CSS · 지역 코드 · 재생기 · 86Box 정본 없음.  쓰기 = 보류 — 호스트에서 이미지를 만드는 편이 쉽다 |
| 듀얼 모니터 ② DOS 흑백 + 컬러 | 2 카드 구조 (MDA/Hercules + 컬러 카드) | 비디오 메모리 영역이 달라 (흑백 B000h · 컬러 B800h/A000h) 두 화면이 따로 돈다.  디버거 (SoftICE · Turbo Debugger · CodeView) · AutoCAD · Lotus 1-2-3 등 |
| 조이스틱 (게임 포트 0x201) | 형식 45 종 (`joystick_type`) + 호스트 축·버튼·POV 매핑 (§3.3) | 지금 게임 포트 없음 (SB16 이 «게임 포트 없음» 비트).  호스트 evdev 게임패드 → 아날로그 축 원샷 시간 (G 기준) · 버튼.  ★실기 패드 없이 시험하는 방법 확인 필요 |
| COM 포트에 달 장치 | Serial Passthrough · Named Pipe · File · Virtual Console · Loopback Plug · 직렬 마우스 (`msserial` · `mssystems` 등) (§6.1 · §3) | **Serial Passthrough ✅ (2026-12-26 · DESIGN-SERIAL-LPT §9)**, 나머지는 없음.  사용자 (11-05): 직렬은 지금도 제한적으로 쓰인다 · 어플라이언스가 잡은 호스트 직렬 장치 (USB-직렬 등) 를 패스스루로.  직렬 마우스 = 아주 옛 DOS · Win3.x 용 |
| 다른 LPT 장치 | Generic Text · PostScript · PCL 프린터 · 보호 동글 · Named Pipe · File · Loopback (§6.1) | ESC/P 2 프린터만 있다 |

★**듀얼 모니터 방향 결정 (사용자 2026-11-20)**: 당대 실기 꼴인 **보조 카드** 방식 — 「카드 1 장에 단자 2 개」 · 「온보드 + 카드」 는 하지 않는다.
① Win98 = 주 VGA 카드 + VGA 자원을 끈 보조 PCI 카드 · ② DOS = 컬러 카드 + MDA/Hercules (주소가 안 겹침).

★**86Box 확인 — 우리 세 카드의 Win98 보조 카드 여부 (2026-11-20)**.  축: 86Box 6.0 AppImage (Qt — 둘째 모니터 창은 Qt 판만) · p65up5
Award 실 BIOS · 한글 Win98 SE · 드라이버 = 전부 Win98 기본 내장 (CD) · `OSA_86BOX_GFXCARD` / `OSA_86BOX_GFXCARD2` (86run).

| 보조 카드 (주 카드) | Win98 결과 |
|---|---|
| Cirrus GD5446 PCI (주 Trio64) | **됨** — 보조 화면에 Win98 안내문 · 설정 탭에 모니터 1·2 · 확장 켜면 둘째 화면에 바탕 화면 |
| S3 ViRGE/DX PCI (주 Cirrus) | **됨** — 같은 안내문 · 확장 켬 · 드라이버 `DXS3.INF` (s3v) |
| S3 Trio64 PCI (주 Cirrus) | **안 됨** — «이 시스템의 디스플레이 드라이버가 다중 디스플레이 지원과 호환되지 않습니다».  Win98 내장 드라이버 · **S3 제조사 드라이버 v2.11.03** (1996-06-12, 일반 Trio64 를 받는 가장 새 판) 둘 다 같음 |

- 그 뒤의 S3 v4.10.01.2108-2.41.07 (1997-12) 은 Trio64V+/V2 전용이라 시험 대상 아님.  보드 제조사판 · SciTech Display Doctor 는 안 봄.
  자료 `w98media:/drivers/s3/trio64-w9521103.img` · 출처 `w98media/__src/s3-trio64.txt`.
- ★86Box 의 «Video #2» 는 PCI 슬롯이 앞 → **BIOS 가 Video #2 를 주 VGA 로 POST** 한다.  «X 를 보조로» 는 `gfxcard = X` · `gfxcard_2 = 주 카드`.
- 86Box Qt 설정은 Video #2 로 GD5436/5446 PCI 와 MDA/Hercules 만 고르게 둔다 (`VIDEO_FLAG_TYPE_SECONDARY`).  ViRGE 보조는 86Box 가
  보증하지 않는 조합 (cfg 는 받아들임) — 카드 쪽 근거는 86Box 코드 하나뿐.
- 보조 카드의 VBIOS · EDID 등 이 판에서 나온 사실은 [DESIGN-DUAL-HEAD](DESIGN-DUAL-HEAD.md) §2.

### 1.2.1 Voodoo 1 / 2 애드온

- **구현**: `src/guest/vga/voodoo/` = 86Box 코어 그대로 (Banshee 제외) + x86-64 재컴파일러 · FIFO·렌더는 자체 pthread · 스캔라인 타이머
  스레드가 G 를 따른다.  `src/guest/vga/voodoo.c` = PCI · MMIO · 스캔아웃.  패스스루가 켜지면 `vga_frame_end` 맨 앞에서 Voodoo 화면이
  모니터를 차지한다.
- **ini**: `addon3d = none|voodoo1|voodoo2` · `addon3d_framebuffer_memory` · `_texture_memory` · `_render_threads` (기본 2) · `_sli`.
  86run 은 `addon3d` 를 `OSA_86BOX_VOODOO` 로 옮긴다.
- **계측**: `OSA_VOODOO_STATS=1` → 초당 스왑 · 삼각형 · Kpix.  ★대항해시대 4 PK 는 카드가 없어도 3D 를 소프트웨어로 그리므로 그림만으로는
  카드를 쓰는지 모른다 — 이 숫자로 본다.  동기 사례: 이 게임 (Direct3D DX6) 이 애드온 Voodoo 를 스스로 고른다 (86Box 에서 Voodoo 2 를 빼면 «3D» 가 느려짐).
- **★슬롯 = 0x0B (86Box 와 같음 · 둘째 카드 0x0C)**: Win98 PnP 인스턴스 경로에 슬롯이 들어가, 다르면 86Box 에서 설치한 드라이버 등록이 안 맞는다.
- 타이머 비교는 부호 있는 차이로 (µs<<32 가 호스트 가동 71 분 뒤 넘쳐 3dfx32v2.dll 의 V/H 창 기다림이 안 끝났었다).
- **§qword-bytes**: 버스가 8 바이트 저장 (x87/MMX) 을 바이트 콜백으로 준다 → dword 로 다시 모음 (버리면 CMDFIFO 패킷이 깨진다).
  ★2026-12-30 부터 JIT 도 정렬된 8 바이트 저장을 dword 두 번으로 낸다 (`jit/fpu.c §x87-dev-dword` · HV 와 같은 폭) — 바이트로 오는 것은
  정렬 안 된 것뿐.  바이트 8 번은 콜백도 버스 시간도 8 번이라 LFB 한 장이 56–85 ms (이제 22–25 ms): Test Drive 6 동영상이 33 ms 안에
  못 끝내고 그림 없이 화면을 넘겨 로고 · 까만 버퍼가 번갈아 보였다 (Hybrid 60 번 → 0 · 바쁜 PC 의 JIT 39 번 → 0).
  ★12-31 — 쓰기 하나의 값 (`OSA_VOODOO_STATS=1` 줄의 `LFB N K writes/s  M ns each`): 이쪽 (Ryzen 7 7745) 155–199 → 92 ns · 저쪽 (Ryzen 3 2200G · 베어메탈 Hybrid)
  ~215 (중간판) → 137 ns — 한 장 33 ms 에 드는 끝은 215 ns 다.  넷: **§fifo-batch** (`vid_voodoo_fifo.c` — FIFO 스레드가 LFB · 텍스처 쓰기를 64 개씩 묶어 읽은
  자리를 한 번에 알린다) · **§x87-dev-once** (`jit/fpu.c` — 이미 검사 · 변환한 장치 주소로 되쓴다) · MMX 게이트는 MXCSR 을 안 읽음 · 장치 함수 시간 재기는 `HYB_METER` 판만.
- `PCI_MAX_DEVICES` 16 (SLI 둘째 카드).
- **앱 (우리 쪽 · JIT_ONLY · PII 300 · Trio64 · Win98 SE · 3dfx 레퍼런스 3.02.02)**: 대항해시대 4 PK (D3D) · 3DMark99 MAX (D3D · 1826 3DMarks) ·
  Quake II 데모 (3dfxvgl · MiniGL · V1 · V2 · SLI) · Unreal Tournament (Glide) · GLQuake (MiniGL · V2 · SLI) 정상.
  ★GLQuake 전체 화면 = 검은 화면 · 스왑 0 — **86Box 도 같다**.  게임이 `WM_KILLFOCUS` 에서 스스로 최소화해 `SwapBuffers` 를 건너뛴다.
  누가 포커스를 뺏는지는 모른다.  카드 결함 아님.
- **86Box 대조**: `vootest` 레지스터 · LFB CRC 24 줄 같음 (V1 · V2) · 대항해시대 4 PK 인트로 4 프레임 픽셀 동일.  ★코어가 같은 코드라 독립 증거 아님.
- **스냅샷** (`voodoo_host.c`, 모듈 판 2): 카드마다 `voodoo_t` + FB 4 MB + 텍스처.  저장은 코어의 flush 로 카드를 세운다 — 다음 귀선에 할
  스왑은 저장 때 일어난다.  CMDFIFO 패킷 중간이면 이미지는 패킷 첫머리로 되감고 로드 뒤 다시 파싱한다 (최악 = 삼각형 하나 이중 그리기).
  타이머는 남은 시간으로 저장.  텍스처 캐시 · 재컴파일러 블록은 다시 만든다.  MMIO 창은 복원된 카드 레지스터로 놓는다 (PCI 모듈 로드 전이라).
  렌더 스레드 수는 호스트 선택이라 달라도 된다 (지문 = 모델 · SLI · FB · 텍스처).
- **안 해 봄**: **DOS Glide 앱** · Voodoo 1 Windows 드라이버.  `vootest` 의 zbuf · 스왑 · 텍스처 단계는 약함.
- **MDS 백엔드** (같은 때 고침): 프레임당 바이트 (0x10) 를 읽는다 (2448 서브채널 포함 MDF) · 세션 위치를 헤더 (0x50) 에서 — Alcohol 120% 2.x
  덤프는 0x60.  서브채널 내용은 게스트에 안 준다.  86Box 축은 `OSA_86BOX_CD=<x.mds>`.
- ★배치 규칙 (사용자 11-06): CD 에서 설치하는 게임은 media 에만 두고 게스트에서 직접 설치 · 바로 도는 게임만 winkit.  설치 원본 =
  `experiments/lib/media/__src/voodoo/`.

### 1.3 모니터 PnP

- **DDC**: `src/guest/vga/ddc.c` — 86Box i2c_gpio · i2c_eeprom 포팅 (그래서 프로토콜의 86Box 일치는 독립 증거 아님).  Cirrus SR8 · ViRGE
  E8h/MMFF20 · Trio64 MMFF20 (CR40 b0 뒤 — 데이터북에 레지스터 정의가 없어 86Box 를 따름).
- **§mon-model (2026-12-06 사용자)**: 게스트 모니터도 시대 장치다 — `src/config/monitor_model.c` 의 표: 14" VGA (DDC 없음 · DDC 는 1994 VESA) ·
  15" CRT 1996 (EDID 1.1 · 800×600) · 17" CRT 1997 (EDID 1.3 · 1024x768@60 · 이름 «OS Adapter» · 제조사 ID «OSA») · 17" LCD 2002 (1280×1024) ·
  19" CRT 2002 · 20" 와이드 LCD 2007 (1680×1050 CVT-RB) — 전부 아날로그 · 제품 코드가 모델마다 달라 Windows 는 새 모니터로 본다.
  `monitor_edid` = 모델 이름 | `host` | `none` | 파일 (1-256 바이트, 체크섬 고쳐 씀) · 비움 = 17" CRT 1997 · `monitor2_edid` = Monitor-2 (비움 =
  Monitor-1 과 같음).  카드의 DDC 는 그 카드가 연결된 게스트 모니터의 것 (CARD_MON_IDX).  New Machine = 클래스의 것 (devspec CLASSES
  `monitor`: 486 = none · PII = 17" CRT · P4 = 17" LCD) · 머신 바꾸기는 모니터를 그대로 둔다.  Setup = Devices ▶ Display ▶ Monitor Model.
  `tools/osa-edid.c <out> [모델]` 이 파일로 씀 (86run 이 86Box 에 줌).
- **§host-mon (2026-12-06 사용자)**: 기본은 가상 모니터이고 호스트 모니터는 고르는 선택지.  `monitor_edid = host` = 그 게스트 모니터가 보이는
  호스트 모니터 (`src/host/host_edid.c` — sysfs `/sys/class/drm/card*-*/{status,edid}` · 윈도우는 `host/win/host_edid_win.c` · 게스트 모니터의
  host 지정 → (auto) 는 Monitor-1 = 이 판이 쓰는 출력, 없으면 이름순 첫째 · Monitor-2 = Monitor-1 이 아닌 첫째).
  EDID 는 `monitor_fit_edid` 가 새로 만든다: 제조사 · 제품 · 일련번호 · 주 · 연도 · 이름 · 일련 문자열 · 크기 · 색 좌표는 호스트 것 ·
  선호 크기 = 패널 고유 크기 (카드가 보이면) · 아니면 카드가 보이는 크기 중 패널 비율 (2 % 안) 의 가장 큰 것 · 타이밍 = CVT-RB 60 Hz ·
  EDID 1.3 아날로그 1 블록.  카드 한도 (`machine.c card_max_mode`): std · bochs-display 2560×1600 · virtio-vga · VMware SVGA 1600×1200 ·
  Voodoo3 2048×1536 · 당대 카드 · ISA 1280×1024.  ★EDID 는 스냅샷에 담긴다 (`DDC0` · `DDC1`): 불러오면 저장 때의 모니터.  호스트에 EDID 가
  있는 출력이 없으면 기본 모델.  Setup 목록 = «Host Monitor (패널 이름)».  86run = 경고 뒤 86Box 기본 모니터.
  확인: XP · HV · std — 호스트 패널 1600×900 이 첫 로그온 해상도 · 스냅샷 왕복.  안 재 봄: 어플라이언스 (실 DRM) · 듀얼 헤드 · Win9x.
- **VBE 4F15h** (`third_party/seabios/vgasrc/vbe.c`): 실 ROM 처럼 핀으로 읽는다.  00 = Cirrus BX=0002 · ViRGE BX=0102 · 01 = Cirrus 는 DX≠0 이면
  AX 그대로 · ViRGE 는 DX 무시 · Trio64 는 00 → BX=0000 · 01 → 014F.  모니터 없음의 답 = 전에 재 둔 값.
- **검증**: `ddctest` — 같은 EDID 파일로 86Box (실 ROM) 와 줄 대조: Cirrus 전 줄 · ViRGE MMFF20 + VBE 전 줄 · Trio64 MMFF20 같음.  포트 E8h 는
  86Box 가 안 답해 대조 없음.  Win98 (Cirrus · ViRGE) 이 «플러그 앤 플레이 모니터» 로 인식.  Win98 Trio64 는 마법사 없이 바탕 화면.
- ★**실 Trio64 ROM 은 DDC 를 시도한다** (86Box IO 로그, 4F15/00): CR55=04 뒤 CR5C 를 비트뱅 (b1 = SCL · b0 = SDA) — 입력은 포트 3C8h.  86Box 에 그
  배선이 없어 BX=0000.  «DDC 없음» 은 이 ROM 의 고정 답이 아니다 (실기 확인 아님 · 3C8h 입력 비트는 미확인).
- **Win98 마스터**: Cirrus · ViRGE 와 실 ROM 판에 PnP 모니터를 설치해 구웠다 (사용자 결정 11-05).  ★마스터 체인을 다시 구울 때
  `tools/promote-direct.sh` 를 쓰면 안 된다 — 자식 체인 (`koumei → koumei-dx8 → full`) 의 부모 해시를 깬다; 부모부터 `osad.py make --parent`.
  새로 설치하거나 다른 마스터는 콜드 부팅 때 마법사가 뜰 수 있다.
- 안 재 봄: Win95 · NT · 표시 등록 정보의 해상도·주사율 목록이 EDID 로 바뀌는지.

### 1.4 DVD-ROM 데이터

- **구현** (`src/guest/disk/ata.c` §dvd — 86Box 포팅): 드라이브마다 종류 — TOPOLOGY.INI `[cd.N] type = cd | dvd | writer` (기본 cd · Setup 의
  IDE · SCSI 자리에서 CD-ROM · DVD-ROM · CD/DVD Writer 로 고른다 · writer = §cd-pass · 실험 ini 는 `secondary_master = dvd` · 2026-12-29 사용자: 섞어 쓸 수 있게) · INQUIRY · IDENTIFY 이름 · GET CONFIGURATION (46h,
  두 모델 다) · READ DVD STRUCTURE (ADh, 형식 00 · 01 · 04 · FF, 두 층) · GET EVENT STATUS (4Ah, §gesn).  86Box 규칙: 1 GB (524287 섹터) 이상이면
  DVD 매체.  `dvd` · `writer` 는 86Box 에서 `86dvd` 가 된다 (`config.py 86box-devices`).
  예전의 머신 하나짜리 `SETUP.INI [storage] cd_model` 은 읽기만 한다: `type` 이 없는 (= 12-29 전의) `[cd.N]` 은 그 값이다.
- **실물 디스크 · CD 가 든 USB 가 갈 자리**: 그 디스크로 할 수 있는 일을 다 하는 빈 드라이브 (DVD → DVD 를 읽는 드라이브 · 쓸 수 있는 디스크 → Writer) 중 첫째, 없으면 첫 빈 드라이브.
  빈 디스크는 Writer 에만 간다.  디스크를 바꿔 넣으면 다시 고른다 (`disk.c` `cd_slot_for`).
- **검증**: `dvdtest` (`experiments/ini/disk/dvd-*.ini` · 5 GB 희소 이미지 `tools/tests/device/dvdimg.py`) 를 86Box 와 줄 대조 — 프로필 · 구조 ·
  4 GiB 넘는 읽기 · CD 매체의 05/30 같음.  Win98 Cirrus 를 DVD 드라이브로 콜드 부팅 — 새 하드웨어 창 없음.
- **86Box 와 남긴 차이**: ① ★기본 CD 드라이브는 큰 이미지를 계속 읽는다 (86Box 는 거부 — 따르면 지금 돌던 이미지가 안 돈다) ② 용량: 86Box 가
  0x95 크다 (리드아웃 기준) ③ 첫 TUR 의 UNIT ATTENTION ④ INQUIRY 문자열 ⑤ 디스크 정보의 리드아웃 시각 (바이트 20-22) 안 채움 ⑥ 오류 감지 키:
  86Box 0Bh 는 86Box 결함, 우리 05h.  끝을 넘어선 READ 는 05/21 (MMC).
- ★**§cd-live — 호스트 CD/DVD 드라이브** (`src/host/disk_optical.c` · 2026-12-27 사용자 · 내장이든 USB 든): 실물 디스크가 **비어 있는 첫 CD 자리**에
  들어간다 (자리 규칙 = [DESIGN-P4-CLASS.md](DESIGN-P4-CLASS.md) §usb-place).  게스트의 CD 드라이브는 늘 있고, 실물 드라이브를 뽑으면 «디스크 없음» 이다.
  - ★**Media = (auto) / (none) / Image File...** (2026-12-28 사용자 · TOPOLOGY.INI `[cd.N] media = none`): (auto) = 이미지가 없는 자리의 기본 (`media` 줄 없음 ·
    예전 머신도) — 실물이 들어오고 «이름 (auto)» 로 보인다; (none) = 비워 둠 (실물도 CD 가 든 USB 막대도 안 들어가고 토스트도 없음).  이미지를 꺼내면 (auto) 로 돌아간다.
    Setup 에서 고른다; Media 메뉴는 값만 보이고 Enter = Picker.
  - 이미지가 들어 있거나 **이름이 지정된** 자리는 이미지 것이다 → 토스트로 알리고 기다린다; Media 메뉴에서 꺼내면 실물이 들어간다.  실물이 든 자리에
    이미지를 고르면 실물이 비켜 준다.  메뉴 표시 = «이름 (auto)» — 꺼내기는 실물 드라이브의 버튼이나 게스트에서.
  - ★§cd-tray (2026-12-27 사용자): 게스트의 꺼내기 (탐색기 «꺼내기» = START STOP UNIT · LoEj) 가 **실물 트레이를 연다**; 넣기 명령은 닫는다 (전동 트레이만).
    게스트가 매체를 잠가 두었으면 05/53/02.  드라이브의 버튼은 잠그지 않는다.  이미지 파일에는 트레이가 없어 게스트의 꺼내기는 그대로 아무 일도 안 한다.
    노브 `HOST_TRAY=0` = 실물 트레이를 절대 움직이지 않는다 (사람이 옆에 없는 시험용 · 게스트에게는 «됐다» — 실패라고 하면 XP 의 굽기 마법사가 다 굽고도 오류로 끝난다).  `CD_PASS_LOG=<n>` = 실물 드라이브가 답한 게스트 명령 n 개와 답의 앞부분을 로그에.
    ★리눅스 박스 (2026-12-28 사용자 · 실물에서 나온 결함): 데스크톱에서는 드라이브가 우리 것만이 아니다 — udev 가 디스크를 넣을 때 문을 잠그고
    (`cdrom_id --lock-media` → 05/53) 데스크톱이 마운트한다.  그래서 파일 관리자와 같은 순서로 **내리기 (udisksctl) → 잠금 풀기 → 열기**.  강제로 내리지
    않는다: 쓰는 프로그램이 있으면 이름을 토스트로 말하고 («Files has the disc open…» · gio 의 내리기도 똑같이 거절됨) 디스크는 그대로 둔다 — 예전엔 놓았다가
    새 디스크로 다시 넣어 XP 가 탐색기를 열었다.  게스트의 명령은 결과가 나올 때까지 BSY (최대 8 초) 이고 못 열면 05/53/02.  IDE CD · virtio-scsi CD 둘 다 (뒤엣것은 가상 드라이브 + Debian `eject` 로 확인 · 거절 · 성공).
    거절 · 열림 · 다시 넣기 = 이 PC 의 실물 + XP 로 확인 (사용자).
    확인 = 우리 커널 + 가상 USB 드라이브 + XP 탐색기 (트레이 열림 · 게스트는 빈 드라이브) · 베어메탈의 실물 (LG GP62NB60 · 12-28 사용자 확인 — Media (auto) / (none) 과 새 커널도).
  - ★§ide-chips (2026-12-28 사용자 · `appliance-init` · `config-fragment`): 오래된 컴퓨터의 내장 CD 는 IDE 에 있다 — 인텔 · nForce 말고도 ATI/AMD (SB600 ~) ·
    JMicron · VIA · Marvell · ITE · SiS · ALi · Silicon Image · Promise · HighPoint 등의 드라이버를 모듈로 싣고, **드라이버가 없는 저장 장치 컨트롤러가 있을 때만**
    올린다; 그래도 남은 IDE 는 `ata_generic` (펌웨어가 맞춰 둔 대로).  확인 = 가상 PC 에서 범용 드라이버 · 인텔 IDE · AHCI 의 CD; 칩별 드라이버와 실물은 전.
  - 드라이브에는 읽기 전용 MMC 명령만 (`SG_IO` · `O_NONBLOCK` — 트레이를 잠그지 않는다).  목차는 전체 TOC (형식 2: 세션마다의 끝까지) → 안 되면 형식 0/1.
    READ TOC 형식 1 · READ DISC INFORMATION 이 마지막 세션을 말한다 — CD-Extra (음악 + 데이터) 의 파일 시스템은 거기 있다.
  - 음악: READ CD (게스트가 디지털로 읽음) 와 PLAY AUDIO (드라이브가 재생) 둘 다.  재생은 두 칸 미리 읽기 — 소리 스레드는 드라이브를 **기다리지 않는다**
    (회전 전이면 무음 · 위치도 안 움직임).  못 읽는 음악 프레임은 무음, 데이터 섹터는 읽기 오류.
  - §cd-lane: 실물 읽기는 하드 디스크와 **다른 줄 · 다른 스레드** (disk.c) — 회전에 몇 초 걸려도 하드 디스크가 안 선다.
  - 켤 때 최대 2 초 기다린다 (드라이브가 있을 때만 — 그 디스크로 부팅할 수도 있다).
  - 어디서: 베어메탈 · 리눅스 박스 (`KVM_HOST_OPTICAL=auto`).  개발 환경은 `KVM_HOST_OPTICAL=/dev/sr0 | <파일>` 로만.  윈도우 박스도 같다 (2026-12-28 · `src/host/win/optical_dev_win.c`).
  - 확인 (12-27): 실물 = LG GP62NB60 (USB) + CD-Extra 음반 — XP 가 음악 + 데이터 디스크로 알아봄 · 21 MB 파일 복사 비교 같음 (1.5 MB/s · 드라이브를 직접 읽어도
    1.2 MB/s) · Media Player 9 디지털 재생 · DOS `cddatest` 의 PLAY AUDIO/일시정지/정지.  가상 USB 드라이브 = 꽂기 · 교체 · 뽑기 · 이미지와의 양보 · CD 자리 없는
    머신에서 USB 로 통째 넘기기.
  - 베어메탈 통과 (12-27 사용자 · 같은 드라이브 · XP): 토스트 · CD 음악 · 디스크의 동영상 재생 · 버벅임 없음.
  - 없음: CD-Text · 데이터를 64 KB 넘게 한 번에 읽는 명령은 두 번째 덩어리부터 vCPU 가 기다린다.
- ★**§cd-pass — 굽기 · 지우기 · 복사 방지 디스크** (2026-12-28 사용자 · `src/guest/disk/cd_pass.c`): 자리에 **실물 디스크**가 들어 있으면 게스트의 명령을
  그대로 드라이브에 보내고 답 · 오류 (sense) 를 그대로 돌려준다.  이미지 파일에는 해당 없음 — 이미지에 굽기를 시키면 «지원 안 함» 으로 거절한다.
  - 드라이브 종류: 굽기 프로그램은 드라이브가 굽는 드라이브라고 말해야 시작한다 → 그 자리를 **CD/DVD Writer** 로 (Setup ▶ Storage ▶ 자리).
    CD-ROM · DVD-ROM 이면 쓰기 명령은 넘기지 않는다.  복사 방지용 원시 읽기 (READ CD · 서브채널 · 전체 TOC · C2) 는 종류와 상관없이 넘긴다.
  - 원시로 읽은 섹터는 우리가 EDC 를 다시 검사하지 않는다 — 어긋난 섹터를 그대로 보여 주는 것이 복사 방지 검사가 보려는 것이다.
  - 스냅샷: 저장은 굽기를 방해하지 않는다.  굽는 중의 스냅샷을 **불러오면** 그 굽기는 이어지지 않는다 (실물 디스크는 되돌릴 수 없다) — 게스트는 곧바로 쓰기 오류를 받고 드라이브는 계속 쓸 수 있다.
  - 윈도우 박스: SCSI 통과 (일반 사용자 권한) · 매체 교체는 CHECK_VERIFY 의 횟수로 안다 (~1 초 늦음).
  - 이미 깔린 **XP 에서 종류를 Writer 로 바꾸면** 첫 부팅에 바로 CD-RW 드라이브로 잡힌다 (빈 디스크 · 디스크 없음 · 내용 든 디스크 · 7 회 중 7 회 창 없음 · QEMU 의
    XP + 가상 굽기 드라이브도 같음 4/4).  처음 판에서 «다시 시작해야 합니다» 가 뜨고 굽는 드라이브로 안 잡히던 것은 우리 결함이었다: READ CAPACITY 가 0 인 빈 디스크를
    «1 섹터 디스크» 로 보였다 (eac7ced1e 에서 고침 · 그 한 줄만 되돌리면 4/4 다시 뜸).  장치 관리자에서 지웠다 찾는 절차는 필요 없다.
  - 시험용 가상 드라이브: `KVM_HOST_OPTICAL=sim:<cdr|cdrw|dvdrw|cdrom>:<파일>` (`src/host/optical_sim.c`) · `OSIM_LOG=1` · `OSIM_BAD=부터-까지` (못 읽는 섹터) ·
    `OSIM_SUBQ=lba,…` (어긋난 Q 서브채널) · `OSIM_WRITE_MS=n` (느린 굽기) · `OSIM_NEXT=<종류>:<파일>` (트레이를 처음 닫을 때 다른 디스크).  ini = `experiments/ini/disk/burn-*.ini`.
  - 확인 (가상 드라이브만 · 12-28): Debian IDE · virtio-scsi — CD-RW TAO/SAO · 음악 · 둘째 세션 · 지우기 · CD-R · DVD-RW 순차/덮어쓰기/지우기, 읽어 비교 다른 바이트 0.
    XP SP3 탐색기의 CD 굽기 · 지우기 (185 파일 같음).  복사 방지 꼴 — 못 읽는 섹터의 오류 03/11 · 이웃은 정상 · 어긋난 Q 가 그대로 보임 · `readom -clone`.
    윈도우 11 박스 (일반 사용자 · JIT) = Debian 이 CD-RW 를 굽기 (TAO · DAO) · 꺼내기/넣기 · 지우기 · 되읽기 같음 — 드라이브는 `tools/iscsi-burner.py` (가상 드라이브를 iSCSI 로 내보내 윈도우에
    진짜 굽는 드라이브로 보인다: win/optical_dev_win.c 를 그대로 지난다) · FreeDOS CD 부팅 · 교체.
  - **안 해 봄**: 실물 드라이브의 굽기 · 지우기 · 실제 복사 방지 게임.
  - ★리눅스 게스트는 구운 뒤 디스크를 **한 번 꺼냈다 넣어야** 새 내용을 본다 (크기를 디스크 교체 신호 때만 다시 읽음 — 안 하면 마운트 · 둘째 세션 준비가 실패).
    사이에 `eject` · `eject -t` 를 넣으면 두 세션의 파일이 모두 같음 (2 회 중 2 회).  굽기 끝에 신호를 안 내는 것은 가상 드라이브의 동작 — 실물 드라이브는 실물 시험 때 본다.
- **§cd-da-user** (같은 날 · 이미지 파일에도): 음악 섹터는 어느 주 채널 비트로 청해도 2352 바이트다 (READ CD).  Windows Media Player 의 디지털 재생은
  `BE 04 … F0` 으로 청하는데 F8 만 받아 거절하고 있었다 («디지털 모드로 CD-ROM 드라이브를 읽는 중에 오류»).
- **안 해 봄 · 없음**: 실제 DVD 이미지 · 실물 DVD 디스크 · Win98 에서 UDF 읽기 · READ TRACK INFORMATION (52h, 86Box 는 있음).

