# DESIGN — 시리얼(COM) · 패러럴(LPT) 포트와 W83877F Super I/O

구현: `src/guest/port/` — `com.c` (16550A) · `lpt.c` (SPP+ECP) · `superio.c` (W83877F) · `port_dev.h` (③층 접합면).
범위는 **포트 슬롯까지** + ③층 장치 둘 — LPT 의 ESC/P 2 프린터 (§8) · COM 의 호스트 시리얼 포트 (§9).

대조 대상
- 정본: 86Box `tools/86box/src/src/device/serial.c` · `device/lpt.c` · `sio/sio_w83877.c`
- 제3축(계보 다름): Bochs `docs/ref/bochs-master/iodev/serial.cc` · `parallel.cc` (Super I/O 없음)
- 소비자: SeaBIOS `third_party/seabios/src/serial.c` (COM/LPT 검출 + INT 14h/17h)

---

## 0. 무엇을 위한 것인가

COM/LPT 가 없으면 세 곳에서 드러난다: 실 Award ROM POST 요약의 `Serial Port(s)` / `Parallel Port(s)`
(정본 `3F8 2F8` / `378`), SeaBIOS BDA, Win95 DETLOG 의 `*PNP0500\0000` · `\0001` (COM1/2) 과
`*PNP0401\0000` (ECP 프린터 378-37a, 확장 창 778-77a 까지 프로브).

계측 머신(p65up5)의 보드에는 **Winbond W83877F Super I/O** 가 달려 있다 (86Box
`device_add_params(&w83877_device, (void *)(W83877F | W83877_3F0))`).  Award ROM 은 `0x87` 두 번으로 언락한 뒤
`0x3F0`(index)/`0x3F1`(data) 에 수백 바이트를 써서 그것을 설정한다 — 그 두 포트를 FDC 가 잡고 있으면 설정 전체가
허공으로 간다 (§2.4).

---

## 1. 구조 — 3 층

```
 ③ 연결 장치   ESC/P 2 프린터 (§8) · 호스트 시리얼 포트 (§9) · (시리얼 마우스 · 모뎀 … 구현 없음)
      ↑ ops 구조체 + priv (com_attach / lpt_attach)
 ② 포트 슬롯   com_ports[4] / lpt_ports[4]  (채우는 것은 2 / 1)
      ↑
 ① 포트(칩)   16550A UART / LPT SPP+ECP 레지스터 모델
      ↑ 주소 · IRQ · 모드를 런타임에 꽂는다
    W83877F Super I/O (0x3F0/0x3F1 config 창)
```

### 1.1 ③층 접합면 = 구조체 포인터

`port_dev.h` 의 `com_dev_ops_t` / `lpt_dev_ops_t` + `com_attach(port, ops, priv)` / `lpt_attach(...)`.  역방향(장치→포트)은
함수: `com_rx_push` · `com_set_line` · `lpt_raise_ack` · `lpt_set_status` · `lpt_rx_push`.  호출자는 프린터 하나 (`lpt_raise_ack`).

꽂고 뽑기는 `machine_port_devices_sync()` (guest/machine.c) 한 곳 — 부팅 때와 Setup 에서 COM/LPT 슬롯의 장치·옵션을 바꿀 때마다
불린다 (케이블이라 라이브).  장치 하나 = 그 함수의 카탈로그 id 갈래 하나.

인자 나열이 아니라 ops 구조체인 이유: 86Box 는 콜백 하나를 더하려고 `serial_attach_ex_2` 를 따로 만들었고
`lpt_attach_ex` 는 인자가 9 개로 자랐다.  구조체면 콜백 추가가 소스 호환이다.  포트 번호는 명시 인자다 (86Box 의
`device_get_instance() - 1` 편의는 베끼지 않는다).

### 1.2 «빈 포트» 는 1 급 상태다

장치가 없는 포트는 죽은 포트가 아니라 **기본값을 내는 살아 있는 포트**다 — 게스트의 검출(POST · BDA · PnP)은 전부
빈 포트를 프로브해서 나온다.  86Box 도 같다 (`lpt.c`: 장치가 없으면 상태 = `0xd8 | low_bits`).  ③ 없이 ①②만 있는 것이
정본의 정상 경로다.

---

## 2. 구현 범위

### 2.1 UART — 16550A

| 항목 | 결정 |
|---|---|
| RBR/THR · IER · IIR/FCR · LCR · MCR · LSR · MSR · SCR | 전부 |
| DLAB + divisor latch | 전부 — 값 보관 · 되읽기 |
| 16 바이트 FIFO (송/수신), trigger 1/4/8/14 | 전부 |
| IIR 우선순위 (RLS > RDA > CTI > THRE > MSR) | 전부 |
| 루프백 (MCR bit 4) | 전부 — §3.1 의 주 검증 수단 |
| character timeout 인터럽트 | 전부 |
| break · parity/framing 에러 | ③ 이 알릴 때만 (`com_rx_push_err` · §9).  빈 포트에서는 항상 0 |
| baud 에 맞춘 송신 지연 | 모델 자신은 없음 — 송신은 즉시.  제 속도가 있는 ③ 은 `tx_state` 로 THRE/TEMT 를 내려 둔다 (§9) |

### 2.2 LPT — SPP + ECP (+EPP 되읽기)

Win95 는 ECP 로 확정하려고 확장 창(`0x778-0x77A`)과 **설정 모드의 CNFGA/CNFGB**, **테스트 모드(110)의 FIFO** 를 본다.

| 항목 | 결정 |
|---|---|
| SPP: 데이터 래치 · 컨트롤(하위 4 비트 반전) · 상태 | 전부.  장치 없을 때 상태 = `0xd8 \| low_bits` |
| 컨트롤 bit 5 (방향) + 양방향 데이터 읽기 | 전부 |
| IRQ enable (컨트롤 bit 4) + ACK 상승에서 IRQ | 있음 — 단 ACK 발생원이 ③이라 게스트가 닿는 발화 경로는 없다 |
| ECR 모드 비트 · FIFO 상태 · 확장 레지스터 되읽기 | 전부 |
| CNFGA / CNFGB (설정 모드) · 테스트 모드 FIFO | 전부 |
| ECP 실제 전송 + DMA | 없음 — 받을 장치가 없다 (§7 Q1) |
| EPP 데이터/주소 사이클 | 레지스터 되읽기까지.  타임아웃 비트는 항상 «없음» |

### 2.3 W83877F Super I/O

계측 머신 구성 **하나만**: `W83877F | W83877_3F0` → HEFRAS = 1.  머신 속성 `has_w83877_superio`
([DESIGN-MACHINE.md](DESIGN-MACHINE.md)) — **제품 머신 `90s` 에는 없다**: SeaBIOS 는 Super I/O 를 프로그램하지 않으므로
칩이 할 일이 없고, 0x3F0/0x3F1 소유권만 바뀐다.  그 머신에서 COM/LPT 는 레거시 주소(0x3F8 · 0x2F8 · 0x378)로 켜진 채 깨어난다.

| 항목 | 결정 |
|---|---|
| config 창 0x3F0/0x3F1, 언락 = 키 2 회 | 키 = `(hefras ? 0x86 : 0x88) \| HEFERE` → `0x87` |
| CR00/CR09 (LPT 모드) · CR16 · CR20–CR29 (주소 · IRQ · DMA) | COM/LPT/FDC 에 영향 주는 것만 효과, 나머지는 되읽기 저장소 |
| 리셋 기본값 | 86Box `w83877_reset()` 표 |
| 포트 재배치 · IRQ 재할당 · 비활성 | 전부 — ②층의 본체 |
| IDE 블록 | 범위 밖 (PIIX3 IDE 를 쓴다) |

FDC 대상 값이 우리 FDC 위치와 어긋나면 경고한다 (정상 부팅에서는 조용하다).

### 2.4 0x3F0/0x3F1 소유권

Super I/O 가 있으면 FDC 는 `0x3F2–0x3F5` 만 잡고 `0x3F0/0x3F1` 을 내놓는다 (`fdc.c`, 86Box `fdc.c` 의
`base + (super_io ? 2 : 0)` 와 같은 선).  없으면 FDC 가 `0x3F0–0x3F5` 전부를 잡는다.

---

## 3. 검증

장치가 안 붙은 포트에서 무엇이 관측 가능한가가 이 절의 전부다.

### 3.1 UART — 루프백

MCR bit 4 를 세우면 포트가 자기 상대가 된다: TX→RX 내부 연결, MCR 의 OUT1/OUT2/RTS/DTR → MSR 의 RI/DCD/CTS/DSR.
이것만으로 THR→RBR 경로 · LSR THRE/TEMT/DR 전이 · FIFO · trigger · overrun · IIR 우선순위 · IRQ (PIC 까지) · MSR delta ·
DLAB · scratch 가 장치 0 개로 검증된다.

### 3.2 검증 축 — 권위 순서

**① 절대 기준선 (오라클 불필요)** — SeaBIOS 검출 루틴:

```c
detect_serial:  outb(0x02, IER); inb(IER) == 0x02 && (inb(IIR) & 0x3f) == 0x02   /* THRE pending */
detect_parport: outb(inb(port+2) & 0xdf, port+2); outb(0xaa, port); inb(port) == 0xaa
```

IIR 조건은 정적 값으로 못 속인다.  통과하면 BDA 에 결과가 남는다: `0x400-0x407` COM1-4 base · `0x408-0x40F` LPT1-4 base ·
`0x410` bit 9-11 COM 개수 · bit 14-15 LPT 개수.

**② 인-게스트 테스트** (`tools/tests/device/`):

| 테스트 | 내용 | 축 |
|---|---|---|
| `comport.c` | 레지스터 계약 + 루프백 전수 + IIR | 우리 · 86Box · Bochs · native |
| `comirq.c` | 루프백으로 조건을 만들고 게스트 ISR 로 IRQ 를 센다 — 무게는 «안 울리는 쪽» (MCR.OUT2 게이트 · PIC 마스크 · 마스크 해제 시 물려 있던 요청의 전달) | 〃 |
| `lptport.c` | 데이터 래치 · 컨트롤 되읽기 · 상태 `0xd8` · ECR | 〃 |
| `sioport.c` | 언락 → 재배치 → 옛 주소 사망 → 전원 차단 → 복귀 → 재잠금 | **우리 단독** — 86Box 엔 0xE9 채널이 없고 Bochs 엔 Super I/O 가 없다.  교차축은 ③④ 가 진다 |

**③ POST 의 IO 스트림 diff** — realbios ini 에서 `tools/io-axis-diff.py` (`DBG_CLASSES=IO` ↔ `OSA86_IOLOG=1`).
0x3F0/0x3F1 구간이 줄 단위로 갈리지 않아야 한다.  `io-axis-diff.py phase` 부터.

**④ 제품 신호** — 실 Award ROM POST 요약 `3F8 2F8` / `378` · DOS `MODE COM1:` / `MODE LPT1:` · INT 14h/17h ·
Win95 DETLOG 의 `*PNP0500\0000` · `\0001` · `*PNP0401\0000` 이 정본과 같은 자원(3f8/IRQ4 · 2f8/IRQ3 · 378-37a + 778-77a).

**⑤ 음성 대조** — Super I/O 로 포트를 끄면 검출이 실패해야 한다 (`sioport` 의 전원 차단 · zero-base 항목,
`serial_enabled = off` ini).  ECP/EPP 모드를 안 켠 상태에서는 확장 창이 죽어 있어야 한다.  이것이 없으면 «항상 있다고
대답» 하는 구현이 ①~④ 를 전부 통과한다.

---

## 4. 설정과 함정

### 4.1 섀시 = ini 키

`[ports]` 의 `serial_enabled` / `parallel_enabled` 를 세 축이 같이 읽는다 — 우리 `src/config/setup_cfg.c`, 86Box `tools/86run.sh`,
Bochs `tools/brun.sh`.  **키가 없으면 on** (제품이 만드는 섀시).  `off` 를 적은 ini 가 포트 없는 섀시 = 음성 대조다.
`OSA_86BOX_PORTS=1` 은 ini 무관 강제 on.

### 4.2 Bochs 축에는 W83877 이 없다

`comport` / `lptport` 는 Bochs 까지 축이 되지만 Super I/O 질문은 우리 ↔ 86Box 뿐이다.  축 수를 섞어 말하지 않는다.

### 4.3 호스트 COM 패스스루와 디버그 로그 — 규칙 (2026-12-26 사용자)

구현 = §9.  규칙:

1. **호스트 COM 은 게스트가 우선한다.**  게스트에 이어진 포트로는 우리 로그를 내보내지 않는다 — 로그는 Host Log 에만 남는다.
2. **새 머신의 COM1 = `(auto)` · COM2 = 비움** (2026-12-27 사용자 · 그 전에는 기본 `(none)`).  (auto) 가 잡는 것은 **USB 직렬 변환기 칩뿐**이다 (§9.1) —
   보드의 COM 이나 휴대폰 · 개발 보드 (CDC-ACM) 는 다른 용도로 쓰던 것일 수 있어 직접 골랐을 때만.
3. **로그의 표준 출력 (Setup ▶ Output Target 의 Stdout) 은 개발용이다.**  설치된 PC (`console=ttynull`) 에서는 고를 수 없다 — ✅ 구현
   (`serial_hw_tx_nowhere`).

지금 로그가 호스트 시리얼로 나가는 길은 하나다: 우리 앱은 포트를 열지 않고 표준 출력에 쓰며, 커널 콘솔이 `console=ttyS0` 인 시험용 이미지에서만
그것이 ttyS0 으로 간다.  그래서 규칙 1 이 실제로 걸리는 자리도 그 이미지에서 ttyS0 을 게스트에 이을 때다 (커널 자신의 메시지도 같은 포트로 나간다).

---

## 5. 구현 단계 — 전부 구현됨

M1 섀시 ini 키 (§4.1) + `port_dev.h` 접합면 (§1.1) · M2 UART 둘 + LPT 하나를 레거시 고정 주소에 · M3 W83877F (FDC 를 `+2..+5` 로
(§2.4) → config 창 · 언락 · 레지스터 파일 · 리셋 기본값 → 주소/IRQ/활성을 ②층에 반영) · M4 Win95 DETLOG · DOS `MODE` 검출 (§3.2④).

---

## 7. 열린 질문

- **Q1 — LPT ECP 범위.**  Win95 검출이 요구하는 만큼(설정 모드 CNFGA/CNFGB · 테스트 모드 FIFO)까지 구현.  ECR 010 (호환 FIFO)
  의 데이터는 장치로 곧장 나가며 포트가 STROBE 펄스를 낸다 (86Box `lpt_fifo_out_callback` 과 같다 · 미검증 — Super I/O 머신에서
  Windows ECP 드라이버가 이 길을 쓰는지 아직 안 봤다).  ECP 전송 DMA 는 없다.
- **Q2 — UART 송신 지연** — 닫힘 (2026-12-26): 모델은 즉시, 속도는 꽂힌 장치가 정한다 (`tx_state` · §9.2).  시간 상수는 없다.
- **Q3 — 게스트 COM 과 호스트 로그의 충돌** — 닫힘 (2026-12-26 사용자): 게스트 우선 · 기본값 `(none)` · Stdout 은 개발용 (§4.3).
- **Q4 — 슬롯 수.**  W83877F 는 UART 둘 · LPT 하나.  슬롯 배열은 4/4, 빈 슬롯은 `enabled = 0` 으로 조용하다.
- **Q5 — LPT 의 정의 안 된 비트** (상태 bit 2-0 · 컨트롤 bit 7-5) 는 0 인가 1 인가.  우리 · 86Box = 1 (ISA 풀업, 우리 `ioport.c` unclaimed 규칙과 같다),
  Bochs = 0.  실리콘으로 못 갈랐다 — 테스트는 판정하지 않고 기록만 한다.
- **Q6 — LPT IRQ7 발행**은 미검증 — 프린터가 바이트마다 `lpt_raise_ack` 를 부르지만 (§8.2) IRQ 로 인쇄하는 게스트를 아직 안 돌렸다.
  UART IRQ 는 `comirq` 가 검증한다.

---

## 8. LPT 프린터 — Epson ESC/P 2 → PDF

구현: `src/guest/port/prt_escp.c` (86Box `printer/prt_escp.c` 포팅 · 해석기·래스터라이저는 86Box 그대로, 바꾼 곳은 ★ 주석) ·
`prt_cpmap.c` (86Box 코드페이지 표) · `prt_pdf.c` (우리 것 — PDF 쓰기) · `prt_host.c` (우리 것 — 호스트 프린터, §8.6).
카탈로그 `dot_matrix` (86Box internal name) — **LPT1 의 머신 기본값** (`tools/devspec.py` 슬롯 기본 · 2026-11-22 사용자: Win 3.1–98
설치가 다 프린터를 묻던 당대 PC 의 보통 구성).  옵션: `lpt1_output` (**pdf** · host) · `lpt1_host_printer` (§8.6) ·
`lpt1_paper_size` (letter · **a4** · legal_side · b4_side) · `lpt1_quality` (**draft** · lq) · `lpt1_auto_lf` (on · **off**).

Setup ▶ Devices ▶ Parallel Port Configuration: `LPT1 [ESC/P 2 Printer]` 밑에 들여 쓴 `▶ Settings` (옵션이 셋보다 많은 장치의 규칙 —
사운드 카드와 같다).  그 안: `Output` → PDF File 이면 들여 쓴 읽기 전용 `Output Folder /PRINTOUT/`, Host Printer 면 들여 쓴
`Printer [이름]` (목록 = 그 순간 찾은 프린터) · Paper Size · Quality · Auto LF.  케이블 장치라 전부 라이브다 (출력은 다음 작업부터,
용지·품질·Auto LF 는 프린터를 다시 꽂는다 = 진행 중 작업을 먼저 내보낸다).

**상시 비용**: 꽂아 두기만 하면 — 글꼴 7 개를 열어 둔 것 (mmap, 쓰는 쪽만 메모리에) · 쪽 버퍼 12 MB `calloc` (안 만지면 실제
메모리 0 — ★86Box 는 전원 켤 때 쪽을 `memset` 해 다 만졌다; 우리는 찍힌 쪽만 지운다) · 멈춰 있는 쓰기 스레드 하나.  휠 틱은 작업
중에만 돈다.  게스트가 아무것도 안 찍으면 하는 일이 없다.

### 8.1 출력 — 작업 하나 = PDF 하나

- 머신 폴더의 `PRINTOUT/PRINTnnnn.PDF` (번호 = 폴더의 가장 큰 번호 + 1).  쓰는 동안은 `PRINTnnnn.PDF.part` — PDF 는 트레일러가 있어야
  열리므로 끝난 작업만 제 이름을 갖는다.
- **작업의 끝 = 프린터가 5 초 (게스트 시간) 쉼.**  패러럴 포트엔 «작업 끝» 신호가 없다 — 86Box 가 반쯤 찍힌 쪽을 내보내는 시간 (5 초)
  과 같다.  쪽 중간에서 끝나면 그 쪽도 나간다.  케이블 뽑기 (Setup) 도 작업을 끝낸다.
- ★**머신이 사라지는 길에서도** — 게스트 전원 끔 (`host_power_off`) · 리셋 (`reexec_app`, exec) 은 `_exit`/exec 라 atexit 가 안 돈다.
  두 곳에서 `prt_escp_shutdown()` 을 직접 부른다 (작업 내보내기 + 쓰기 스레드 기다림, 최대 70 초 — 응답 없는 호스트 프린터가
  전원 끄기를 붙잡지 않게; 못 끝낸 것은 PRINTOUT/ 에 남는다).  atexit 는 그 밖의 exit 용으로 남겨 둔다.
- 쪽 = 360 dpi 8 비트 팔레트 그림 한 장 (`/Indexed /DeviceRGB` · Flate).  A4 한 쪽 1250 만 화소 → 글자 쪽 수십 KB.
- **스레드**: 게스트 쪽(vCPU)은 쪽을 복사해 큐에 넣을 뿐, 압축·파일은 쓰기 스레드가 한다.  ★그 스레드는 꽂을 때 (`prt_pdf_start`)
  만든다 — 장치 I/O 길은 링 0 런타임 VM 안이라 스레드 생성 (clone3) 을 넘길 수 없다 (DESIGN-JIT-RING0 §2.3 · 첫 판이 거기서 멈췄다).
  같은 까닭으로 글꼴은 꽂을 때 한 번 연다 (86Box 는 `update_font` 마다 파일을 새로 연다).
- 글꼴: `$PRINTER_FONT_DIR` → `<assets>/PRINTER/FONTS` (`tools/make-install-dir.sh` 가 깐다) → `tools/86box/roms/printer/fonts`.
  없으면 프린터를 꽂지 않는다 (86Box 와 같다).

### 8.2 케이블 (`lpt_dev_ops_t`)

- 바이트는 STROBE 하강 에지에서 받는다 — `strobe` 콜백 **한 곳**.  86Box 는 `write_ctrl` 에서 받는다 (그쪽 `strobe` 는 ECP FIFO
  에서만 불린다); 우리 `lpt.c` 는 CONTROL 쓰기마다 `strobe` 를 부르므로 둘 다 받으면 두 번 찍힌다.
- ACK: 받자마자 `lpt_raise_ack` (CONTROL bit 4 면 IRQ7) + 다음 상태 읽기 한 번에 nACK low.  BUSY 는 늘 «안 바쁨».

### 8.3 86Box 에서 고친 것 (계보가 같으니 86Box 일치는 증거가 아니다)

| 무엇 | 86Box | 우리 |
|---|---|---|
| `ESC .` (래스터 그래픽) | `fatal()` + `exit(-1)` — **에뮬레이터를 끈다** | 구현: c = 0 (날) · 1 (런 길이), v/h/m/n · 띠 뒤 x 만 전진.  c = 2 (TIFF · Stylus Color) 는 로그 후 무시 |
| `ESC ( C / V / v / c` 단위 | `defined_unit` (인치당 단위 수) 를 **곱한다** → `ESC ( v` 360/360″ 가 129600″ → 쪽마다 배출 | 나눈다 · `ESC ( U` 없으면 1/360″ (`$` · `\` 는 원래 나눴다) |
| `ESC @` · INIT 펄스 | 쪽을 지운다 (`new_page(dev, 0, 1)`) → FF 없이 끝난 쪽이 사라짐 | 찍힌 쪽이면 내보내고 새 쪽 |
| `select_codepage` | 표 끝 { -1, NULL } 을 code 0 으로 찾아 표 밖을 읽음 | `map != NULL` 로 끝 |

### 8.4 함께 고친 것 — 포트·BIOS

- **`lpt.c` 데이터 쓰기의 방향 게이트**: 평 SPP 엔 방향이 없는데 CONTROL bit 5 로 막고 있었다 — SeaBIOS INT 17h 가 CONTROL (SPP 는
  bit 5 = 1) 을 읽어 그대로 STROBE 와 함께 되쓰면, 프린터가 그 bit 를 되돌려 주고, 그 뒤 바이트가 프린터에 안 갔다 (`JJJJ…`).
  86Box `lpt_write` 처럼: ext/EPP 가 아니면 늘 내보낸다 · ECP 는 ECR 001 에서만 bit 5 를 본다.
- **SeaBIOS INT 17h 의 AH**: IBM PC BIOS 는 `(status & 0F8h) ^ 48h` (unused 비트를 끈다), SeaBIOS 는 마스크 없이 `^ 48h`.  우리 (·86Box)
  상태 bit 0–2 는 열린 버스 = 1 (Q5) 이라 AH bit 0 «시간 초과» 가 늘 섰고, FreeDOS PRN (`kernel/printer.asm`: `test ah, 29h`) 이
  «write fault» 로 모든 쓰기를 실패시켰다.  `third_party/seabios/src/serial.c` `LPT_AH()` 로 IBM 과 같게.  (QEMU 는 상태 bit 0 을 0 으로
  내므로 업스트림에서 안 드러난다.)

### 8.5 검증 — `experiments/ini/ports/prtjob.ini` (`tools/tests/device/prtjob.c`)

FreeDOS · SeaBIOS (90s) · JIT.  작업 1 = 포트 핸드셰이크로 텍스트 (굵게 · 기울임) · `ESC * 39` · `ESC ( U` + `ESC ( v` · `ESC . 1` + FF ·
2 쪽 + FF → 7 초 쉼 → `PRINT0001.PDF` 2 쪽 (자동 종료).  작업 2 = INT 17h 한 줄 + DOS PRN (INT 21h 핸들 4) 한 줄, FF 없음 → halt →
`PRINT0002.PDF` 1 쪽 (종료 시).  게스트 로그 `int17 worst=00 last=d0` · `prn cf=0 ax=001b`.  `pdfinfo` 로 A4 · 쪽 수, `pdftoppm` 으로
그림을 눈으로 확인 (ramp 2″ × 24 점 · 래스터 상자 2″ × 1/3″).

Win98 SE 한글: 프린터 추가 마법사 → Epson ▶ «Epson LQ-570 ESC/P 2» (ESCP2MS.DRV) · LPT1 → 시험 인쇄 → A4 1 쪽 — 로고 · 한글/영문
글자가 띠 끊김 없이 바르게 (드라이버가 어느 그래픽 명령을 썼는지는 안 셌다).  (prun 은 라이브러리 볼륨 안 ISO 를 못 연다 — CD 는 ISO
파일을 `[host.usb.…] image =` 로.)

**미확인**: 24 핀 LQ 계열 드라이버 (`ESC *`) · 응용 프로그램 인쇄 · Award 머신 (W83877F ECP) 경로 ·
IRQ 인쇄 · HV 축.  한글 (KS 코드 프린터) 은 범위 밖 — 이 모델의 문자 표는 코드페이지 표뿐이다 (Windows 는 그래픽으로 찍으므로 상관없다).

### 8.6 호스트 프린터 (`lpt1_output = host`)

사용자 결정 (2026-11-22): CUPS + IPP.  드라이버 설치가 필요한 길 (= 호스트 관리) 은 범위 밖 — 드라이버 없이 되는 것만.

| `lpt1_host_printer` | 찾기 | 보내기 |
|---|---|---|
| `cups:<큐>` | `cupsGetDests` (libcups 를 **dlopen** — 링크 안 함: 없으면 목록에서 빠질 뿐) | `cupsPrintFile` 로 작업 PDF — CUPS 가 변환 |
| `ipp://<주소>:<포트>/<경로>` | mDNS `_ipp._tcp.local` PTR 질의 한 번 (legacy unicast — 우리 포트에서 보내 데몬 불필요 · avahi 와 5353 을 다투지 않음) | IPP `Print-Job` (평 HTTP · ipps 아님): 프린터가 `application/pdf` 를 받으면 PDF, 아니면 **PWG raster** (IPP Everywhere 필수 형식 · 8 비트 회색 · 해상도는 프린터 목록에서 360 에 가까운 것, 대개 300/600) |

- 언제 찾나: Setup 에서 Printer 목록을 열 때 (~1 초).  CUPS 가 같은 이름의 driverless 큐를 스스로 만들어 두므로 같은 프린터의
  network 항목은 빼고 CUPS 큐 하나로 보인다.  저장된 프린터가 지금 안 보이면 «(not found)» 로 남긴다.
- 언제 보내나: 작업이 닫힐 때 쓰기 스레드가 (vCPU 밖).  첫 쪽에서 `Get-Printer-Attributes` 로 형식을 정하고, PWG 면 PDF 옆에
  `.PWG` 를 같이 쓴다.  보냈으면 PDF 는 지운다 (운반체였을 뿐), 못 보냈으면 PDF 가 PRINTOUT/ 에 남는다 (로그에 그 사실).
- busy (0x507) · temporary-error (0x505) · service-unavailable (0x502) 은 2 초마다 다시 (~1 분) — 한 작업씩 받는 프린터가
  앞 작업 중일 때 이렇게 답한다 (ippeveprinter 에서 실제로 났다).
- ★HTTP 응답은 Content-Length / 마지막 청크까지만 읽는다 — 프린터는 «Connection: close» 를 무시하고 연결을 열어 두므로, 닫힘을
  기다리면 작업마다 수신 시한 (30 초) 을 다 쓴다 (첫 판에서 그랬다).
- 어플라이언스: IPP 는 네트워크만 있으면 된다 (`appliance-init` 이 udhcpc 로 올린다).  CUPS 는 어플라이언스에 없으므로 거기서는
  IPP 와 USB (§8.7) 가 보인다.

- **윈도우 박스 러너** (§win-prt · `src/host/win/prt_host_win.c` · `spool_win.c`): 호스트 프린터 = 윈도우 스풀러의 프린터 전부
  (`win:<이름>` — 로컬 · 네트워크 · USB, 드라이버는 윈도우가 관리).  작업의 PWG raster 를 쪽마다 GDI `StretchDIBits` 로 그려
  어느 드라이버든 받는다.  CUPS · IPP 직접 · USB 직접은 리눅스 갈래.  `OSA_PRT_WIN_OUTPUT=<파일>` = 스풀러가 보내지 않고 그 파일에
  쓴다 (시험 · «Microsoft Print to PDF» 저장 창 없이).

검증 (dev-box): 시험 프린터 = CUPS 의 `ippeveprinter` 둘 (`-f application/pdf` · `-f image/pwg-raster`, avahi 광고) — 찾기 · 중복 정리 ·
`prtjob` 끝에서 끝 (PWG 2480×3507 · 300 dpi · A4 · 그림 = PDF 판과 같음) · Setup 경로 (Output = Host Printer → 목록 → DOS `echo … > prn`).
미확인: 진짜 프린터 · ipps (TLS) 만 받는 프린터 · Windows 게스트의 그래픽 작업을 호스트로 · 전원 끔/리셋 순간의 배수.

### 8.7 USB 프린터 (`lpt1_host_printer = usb:<vid>:<pid>:<serial>`)

`prt_usb.c` · 문서 `prt_doc.c` · 운반 `prt_xport.h`.  **Host USB ▶ Printer ▶ Allow Printer Conversion** (`[ports] usb_printer`,
기본 Enabled · 라이브) 이 Disabled 면 목록에 안 나오고, 이미 골라 둔 USB 프린터로 갈 작업은 PDF 로 남는다.

- **찾기** — sysfs 의 장치 중 class 7 / subclass 1 인터페이스가 있는 것.  인터페이스는 `descriptors` 파일 (첫 구성의 모든 alt
  setting) 로 본다 — sysfs 디렉터리는 지금 고른 alt setting 만 보여 주는데 IPP-over-USB 는 대개 alt 1 이다.  id 는 vid:pid:serial
  (꽂는 구멍이 바뀌어도 같다).  ★IPP-over-USB 인터페이스 (7/1/4) 는 **스캐너·복합기의 스캔 (eSCL)** 도 쓴다 — 이 dev-box 의
  Canon LiDE 300 (스캐너) 이 7/1/4 alt 를 둘 갖고 있었다.  그래서 7/1/4 만 있는 장치는 `Get-Printer-Attributes` 를 물어 PDF / PWG
  를 찍는다고 답할 때만 프린터로 친다 (LiDE 300: HTTP 404 → 빠짐).
- **보내기** — 우선순위:
  1. **IPP over USB** (7/1/4): usbfs (`/dev/bus/usb/BBB/DDD`) 로 인터페이스를 잡고 alt 를 맞춘 뒤 bulk 쌍 위에서 HTTP — 네트워크와
     같은 IPP 클라이언트 (`xport_t` 만 다르다).  그 인터페이스에 커널 드라이버가 있으면 잠시 떼었다가 돌려준다.
  2. **프린터 클래스** (7/1/1–3, 커널 usblp → `/dev/usb/lpN`): IEEE 1284 Device ID 의 `CMD:` 로 언어를 고른다 —
     PWG raster (300 dpi 회색) › PDF › PCL (PCL5 래스터 · 300 dpi 1 비트 · 압축 모드 2) › PostScript (Level 2 1 비트 이미지 ·
     RunLength + ASCII85).  `PJL` 이 있으면 UEL + `@PJL ENTER LANGUAGE=…` 로 감싼다.  그 어느 것도 없으면 (Epson ESC/P-R ·
     Canon BJ · GDI 프린터 — 제조사 드라이버가 있어야 하는 것) 거절하고 PDF 로 남긴다 (범위 밖 = 호스트 관리).
- 권한: 어플라이언스는 root 라 둘 다 연다.  데스크톱 사용자는 대개 노드를 못 열므로 거기서는 목록에서 빠진다 — 그 프린터는
  CUPS·ipp-usb 가 이미 잡고 있어서 CUPS 큐 / 네트워크 항목으로 보인다.
- 어플라이언스 커널은 이미 `CONFIG_USB_PRINTER=y` · usbfs 는 `CONFIG_USB` 에 딸림 · 노드는 devtmpfs 가 만든다 — 더 넣을 것 없음.

검증 (dev-box — 진짜 USB 프린터 없음): 서술자 걷기 = `lsusb` · IPP-over-USB 운반은 LiDE 300 의 7/1/4 에 HTTP POST → 404 응답
(usbfs 잡기 · alt · bulk 왕복 · HTTP 경계가 실물에서 돈다) · 1284 `CMD:` 언어 고르기 (HP PWG · Brother PCL · Epson ET 거절 · Kyocera
PCL5E → PCL) · PostScript 는 Ghostscript 로 바르게 · PCL 은 우리 해독기로만 (독립 증거 아님).

**실물 시험 (미룸 — 사용자: 설치기까지 만든 뒤 USB 프린터가 달린 컴퓨터에서 USB 설치로)** 체크리스트:
1. 그 컴퓨터에서 Setup ▶ Devices ▶ Parallel ▶ LPT1 ▶ Settings ▶ Output = Host Printer → Printer 목록에 `<제조사 모델> (USB)` 가 뜨나.
   안 뜨면 호스트 로그의 `[PRT]` 줄 (열기 실패 errno · 1284 ID · «not a printer») 을 본다.
2. DOS `echo … > prn` (텍스트) 와 Win98 시험 인쇄 (그래픽) 둘 다.  로그 `sent to … (PWG raster | PDF)` (IPP-USB) 또는
   `sent to … over /dev/usb/lpN` (클래스) — 종이가 나오나 · 크기 · 여백 · 위아래.
3. Host USB ▶ Allow Printer Conversion = Disabled → 목록에서 빠지나 · 그 프린터로 가던 작업이 PDF 로 남나.
4. 프린터 전원 끈 채 인쇄 → PDF 로 남고 머신이 멈추지 않나 (Windows 종료가 최대 70 초 기다림 안에서 끝나나).

---

## 9. 호스트 시리얼 포트 (`com1 = host_serial` · 2026-12-26 사용자)

게스트의 COM1/COM2 를 이 컴퓨터의 시리얼 포트에 잇는다.  규칙 = §4.3.
구현: `src/guest/port/com_pass.c` (③층 장치 · 작업 스레드) · `src/host/com_host.c` (Linux) · `src/host/win/com_host_win.c` (Windows 박스 러너).

### 9.1 고르기와 이름

Setup ▶ Devices ▶ Serial Port Configuration ▶ COMn = Host Serial Port ▶ **Host Port** — 목록은 열 때 새로 찾는다.
케이블이라 라이브다.  한 호스트 포트는 COM 하나에만.  ini = `com1_host_port` (빈 값 = (none)):

| 꼴 | 뜻 |
|---|---|
| `com:<n>` | 보드 · 카드의 포트 n (Linux `ttyS<n-1>` · Windows `COM<n>`) |
| `usb:<vid>:<pid>:<시리얼>:<인터페이스>` | USB 어댑터 — 꽂는 순서로 바뀌는 `ttyUSB0` · `COM3` 을 저장하지 않는다.  시리얼 번호가 한쪽에서 안 보이면 vid:pid:인터페이스가 하나뿐일 때만 그것 |
| `/dev/...` | 경로 (가상 tty · ini 로만) |
| `auto` | ★§com-auto — 꽂혀 있는 USB 직렬 변환기 |

**§com-auto** (2026-12-27 사용자 · 자리 규칙 = [DESIGN-P4-CLASS.md](DESIGN-P4-CLASS.md) §usb-place):
- 후보 = 우리 커널의 변환기 드라이버가 맡은 것 (`ttyUSB*`).  `ttyACM*` · `ttyS*` 는 아니다.  딴 COM 이 가졌거나 이름으로 정한 것 · USB 포트에
  이름으로 정한 것 · 이 머신에서 Hidden 으로 해 둔 것은 뺀다.
- 켤 때 꽂혀 있던 것도, 나중에 꽂은 것도 간다; 뽑으면 «아무것도 안 꽂힌 포트».  둘 이상이면 이름 순서의 첫째, 다시 꽂으면 그 판에서 갖고 있던 것이 먼저.
  (auto) 자리가 다 찼으면 USB 로 새지 않고 토스트만 — 두 번째를 쓰려면 COM2 를 (auto) 나 그 변환기로.
- Ctrl+Alt+Pause ▶ Media & USB 에 «COM1» 로 보이고 거기서 되돌려받거나 다시 준다 (USB 가 없는 머신에는 그 목록이 없다 → Setup 의 COM1).
  통째로 USB 로 넘기려면 USB 포트에 이름으로.
- 리눅스 · 윈도우의 박스 창에서는 아무것도 안 잡는다 — 거기 꽂힌 것은 그 OS 의 것 (이름으로 고르는 것은 그대로).
- 이미 만든 머신은 저장된 값 (COM1 = none) 그대로다 — Setup 에서 바꾼다.

- 없거나 못 여는 포트면 게스트 쪽은 «아무것도 안 꽂힌 포트» 이고 1 초마다 다시 찾는다 — 어댑터를 뽑았다 꽂아도 그대로 이어진다.
- 보통 Linux 사용자는 권한이 없을 수 있다 (`dialout` · `uucp`) — 목록에 «no permission», 고르면 푸는 법을 알린다.
- 우리 커널에는 USB 어댑터 드라이버를 내장한다 (`config-fragment` §com-pass: FTDI · PL2303 · CP210x · CH341 · ARK3116 · MCT · Keyspan · TI · CDC-ACM).

### 9.2 동작

- **게스트 → 선**: 바이트 · LCR/속도 · DTR/RTS 를 한 줄로 세워 순서를 지킨다.  내보내는 중인 것이 약 4 ms 어치 (최소 FIFO 하나 = 16) 가 되면 THRE 를 내려
  게스트를 선의 속도에 맞춘다.  더 쌓지 않으므로 CTS 가 떨어져 게스트가 멈추면 실제로도 곧 멈춘다.  TEMT 는 다 나간 뒤에.
- **선 → 게스트**: 호스트는 바이트를 묶음으로 준다 (USB 는 몇 ms 마다) → 16 KB 링에 받아 게스트의 FIFO 에 자리가 날 때마다 넣는다.  게스트가 수신 FIFO 를
  비우면 (FCR) 링도 비운다.  아무도 안 읽으면 오래된 것부터 버린다.
- **신호선**: CTS · DSR · DCD · RI 는 보내는 중 5 ms · 아니면 20 ms 마다 읽는다.  신호선이 없는 가상 tty 는 CTS · DSR · DCD 가 서 있는 케이블로 본다.
- **흐름 제어**는 호스트에서 켜지 않는다 — RTS/CTS · XON/XOFF 는 게스트의 드라이버가 한다.
- **우리 로그와 겹치면** (`console=ttyS0` 이미지에서 ttyS0 을 고름): 그동안 표준 출력은 `/dev/null`, 커널 메시지도 끄고, 딴 프로세스가 `/dev/console` 에 쓰는 것은 ttynull 로 돌린다 (TIOCCONS).  로그는 Host Log 에만 남는다.
- 스냅샷에는 UART 만 실린다.  불러오면 지금 꽂힌 포트에 저장된 속도 · 신호를 다시 건다; 선 저편의 상태는 되돌아가지 않는다.

### 9.3 한계

- 수신 에러 (패리티 · 프레이밍 · break) 는 FIFO 안의 그 바이트 자리가 아니라 받은 때 LSR 에 선다.  Windows 는 자리를 알려 주지 않아 묶음 첫 바이트에 붙인다.
- 1 문자 간격까지 재는 게스트 프로그램 (일부 산업용 프로토콜) 은 USB 어댑터의 묶음 때문에 어긋날 수 있다.

### 9.4 검증

`tools/com-host-test.py` + `tools/tests/device/comhost.c` (`experiments/ini/ports/comhost.ini`): 선 양끝에서 판정 — 폴링 · 인터럽트 (FIFO 14 · FIFO 없음) 수신,
폴링 · THRE 인터럽트 송신, 속도 · 정지 비트 변경.  `peer <소켓>` 은 어플라이언스 (QEMU 의 usb-serial · 16550) 의 맞은편.
2026-12-26 결과 (전부 13/13 · 양끝 데이터 일치): pty (JIT · HV_ONLY) · 우리 커널 + QEMU usb-serial (FTDI 드라이버) · 우리 커널 + 16550 (ttyS1) ·
usb-serial 을 뽑았다 꽂은 뒤.  ttyS0 = 로그 포트: 넘긴 뒤로는 게스트의 바이트만 나간다.  스냅샷: 불러오는 순간 저장된 2400 baud · 정지 2 가 다시 걸린다.
Windows 쪽은 `com_host_win.c` 만 Wine 에서 가상 단말로 (양방향 4096 바이트).
§com-auto (2026-12-28 · 우리 커널 + QEMU usb-serial): COM 설정이 없는 머신에서 13/13 · 꽂기 · 뽑기 토스트 · 메뉴로 되돌려받기 · 다시 주기.
**아직 안 본 것**: 실물 시리얼 포트 · 실물 USB 어댑터 · 실제 Windows · 패리티/break 의 실제 수신.
QEMU 의 usb-serial 은 소켓에 상대가 붙어 있을 때만 꽂힌 것으로 보인다.  QEMU 인자는 `OSA_QEMU_EXTRA` 로 더한다 (`run-disk-qemu.sh`).
