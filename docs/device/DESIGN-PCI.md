# PCI 장치 설계

## 원칙: 버스가 아니라 효과를 재현한다

우리 VM 에는 PCI 버스라는 물리 매체가 없다.  버스 신호·트랜잭션이 아니라 **게스트가 config space 를 바꿨을 때의
효과**를 반영한다.  우리의 «PCI 장치» (`pci_device_t`, `src/guest/pci/pci_emu.{c,h}`) 는:

1. config space 레지스터를 담는 구조체 (쓰기 가능 비트는 `pci_set_writable` 마스크 — 마스크 밖 비트는 보존),
2. 게스트의 0xCF8/0xCFC 접근을 그 구조체로 잇는 핸들러,
3. 특정 레지스터가 바뀔 때 효과를 내는 콜백 (`write_cb` — 메모리 사상 · IRQ 라우팅 · 포트 디코드 등).

실 칩셋이 물리 주소를 DRAM/PCI/ROM 으로 라우팅하는 일은 2 차 주소 변환(EPT/NPT, JIT 축은 자체 페이지 표)이 대신한다.
게스트가 PMC 레지스터를 바꾸면 해당 범위의 사상을 고친다.

## 82441FX PMC (00:00.0) — `i440fx.c`

| 기능 | 레지스터 | 효과 |
|---|---|---|
| Shadow RAM | 0x59–0x5F (PAM0–6) | 0xC0000–0xFFFFF 13 구역의 읽기/쓰기를 ROM/RAM 중 선택 |
| DRAM Row Boundary | 0x60–0x67 (DRB0–7) | 평범한 R/W (계측 머신만 86Box 처럼 설치 구성으로 재유도 — [DESIGN-MACHINE.md](DESIGN-MACHINE.md)) |
| Fixed DRAM Hole | 0x68 (FDHC) | 15–16 MB ISA 홀 on/off |
| SMRAM | 0x72 (SMRAMC) | 0xA0000–0xBFFFF 를 SMM 에서 DRAM 으로 (`smm.c`, [../cpu/DESIGN-SMM.md](../cpu/DESIGN-SMM.md)) |

## PIIX3 Function 0 (00:01.0, PCI-ISA 브리지) — `piix3.c`

| 기능 | 레지스터 | 효과 |
|---|---|---|
| PIRQ 라우팅 | config 0x60–0x63 | PIRQA–D → IRQ 3–15 또는 꺼짐 (0x80) — `pci_irq_routing_changed` |
| ELCR | 포트 0x4D0–0x4D1 | IRQ 별 edge/level (`pic_set_elcr`) |
| X-Bus chip select | config 0x4E (XBCS) | RTC (0x70–0x71) · KBC (0x60, 0x64) 포트 디코드 on/off |
| APM/SMI | 포트 0xB2–0xB3 | SMI# — 무장 게이트는 머신 속성 (`smi_gate`) |

## PIIX3 Function 1 (00:01.1, IDE) — `piix3_ide.c`

ISA 호환 모드 전용 (prog_if 0x80).  커맨드/컨트롤 포트는 ISA 고정 주소(0x1F0–0x1F7 · 0x3F6 · 0x170–0x177 · 0x376) 이고
BAR0–3 은 읽기 전용으로 쓰기를 거부한다 (Bochs 와 같다).  동적 I/O BAR 은 BAR4 (BMDMA) 뿐이다.

| 기능 | 레지스터 | 효과 |
|---|---|---|
| 채널 활성화 | IDETIM 0x41 bit 7 · 0x43 bit 7 | primary/secondary 포트 디코드 on/off (`ioport_set_decode`).  POR 에 켜져 있는지는 머신 속성 (`ide_enabled_at_por`) |
| BMDMA 베이스 | BAR4 (0x20–0x23) | 버스마스터 레지스터 I/O 창 (`pci_register_io_bar`) |
| BMDMA 제어 | BAR4 + 오프셋 | 시작/정지 · PRD 표 |

IDE 인터럽트는 PIRQ 를 거치지 않는다 — legacy IRQ 14/15 직결 (INTERRUPT_PIN = 0).  BMDMA 완료도 같은 경로.

### BMDMA 전송 (§disk-async)

시작 비트가 서면 PRD 표가 덮는 섹터를 세고(쓰기면 게스트 메모리를 스테이징에 모은다) 연속 LBA 를 한 요청으로 작업자 스레드에
넘긴다.  그동안 BM 은 ACTIVE, 드라이브는 BSY 이고, 게스트 시간으로 `BM_POLL_US` 마다 완료를 본다 — 끝나면 (읽기는 PRD 대로 뿌리고)
상태 갱신 + IRQ.  비동기로 시작할 수 없으면, 그리고 기록·재생(jrr) 판에서는 vCPU 스레드에서 동기로 전송한다 (완료 시각이 호스트
I/O 에 묶이면 재생이 같은 자리에 IRQ 를 못 놓는다).

## 인터럽트 라우팅 — `pci_irq.{c,h}`

```
ISA 장치 (고정 IRQ):  PIT 0 · KBD 1 · FDC 6 · AUX 12 · IDE 14/15 · SB16 … ── pic_raise_irq(n) ──┐
                                                                                                ├─→ PIC
PCI 장치 (INTx):  pci_irq_assert/deassert(dev_slot, pin) → 보드 배선 → PIRQ → IRQ n ──────────┘
```

- **보드 배선 (고정)**: `src/guest/pci/board_slots.inc` 가 유일한 원장이다 — 슬롯마다 INTA–D 가 어느 PIRQ 로 가는지 (ASUS P/I-P65UP5,
  86Box `machine_at_p65up5_common_init` 에서 옮김).  `pci_irq.c` · SeaBIOS `pciinit.c` · `pirtable.c` 가 같은 파일을 include 하므로
  에뮬된 배선과 펌웨어 `$PIR` 이 어긋날 수 없다.
- **PIRQ → IRQ (동적)**: PIIX3 0x60–0x63.  바뀌면 활성 assert 를 새 라우팅으로 다시 평가한다.
- **레벨 공유**: deassert 는 같은 IRQ 를 쥔 다른 장치가 없을 때만 PIC 라인을 내린다.  edge/level 은 ELCR.
- INTx 를 쓰는 장치 예: NE2000 (`ne2k.c`) · PIIX4 ACPI SCI (`piix4_acpi.c`) · VGA (`vbe.c`) · VirtIO.

## I/O 디스패치 — `ioport.c`

```
I/O 접근 → ioport_dispatch() → ISA 디코드 켜짐? → 장치 핸들러   (꺼짐 → 0xFF)
                              → ISA 핸들러 없음 → pci_io_dispatch() → 현재 BAR 값과 매칭
```

1. **ISA 디코드 enable** (`ioport_set_decode` / `_range`): config 레지스터(IDETIM · XBCS 등)가 고정 ISA 포트의 디코드를 켜고 끈다.
2. **PCI I/O BAR** (`pci_register_io_bar` + `pci_io_dispatch`): 디스패치 시점에 BAR 의 현재 주소를 읽어 매칭한다 (BMDMA · NE2000 …).
   ISA 핸들러가 없는 포트에서만 탐색한다.

두 판단 모두 장치 내부가 아니라 디스패치 층에서 한다 — 실 하드웨어에서 PIIX3 가 장치 도달 전에 디코드를 정하는 것과 같다.
