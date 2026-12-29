# DESIGN — 장치별 소유권 + 장치별 락 (cluster B)

## 문제

VMM 은 멀티스레드다.  vCPU 스레드(BSP)가 게스트 I/O 를 처리하는 동안 워커 스레드들이 같은
장치 상태를 바꾼다.  보호하지 않으면 PIC IRR/ISR · i8042 OBF 손상(키보드 멈춤/폭주),
SB16↔8237 채널 경쟁이 생긴다.

## 결정

전역 락이 아니라 **장치별 소유권 + 장치별 락**.  각 장치는 소유 스레드가 있고 그 스레드만 락
없이 바꾼다.  **두 번째 스레드가 건드리는 공유 필드만** 그 장치 락으로 보호한다.  BSP 단독
장치는 락이 없다.

구현 방식: 장치 파일 상단에서 `#undef lock_acquire/lock_release` 후 그 장치 mutex 로 재정의한다
(`lock_t` 인자는 흔적일 뿐 무시).  전역 재귀 mutex `kvm_guest_lock` (`src/guest/dev_lock.c`,
`src/host/shim/lock.h`) 은 **항상 꺼져 있고 켜는 스위치도 없다** — 장치별 락과 섞어 켜면 양방향
순서가 생길 수 있다.  남은 전역 `lock_acquire` 사이트는 BSP 단독 장치의 no-op 이다.

## 스레드 역할

- **BSP (vCPU)**: 게스트 I/O + 모든 bsp_only 타이머 콜백 (PIT · i8042 typematic/pacer · piix4 · ne2k …).
- **타이머 스레드**: 휠 (`timer_tick`, `src/tools/timer.c`).  콜백의 **엣지** 조각(IRR 세우기)만
  여기서 돌고, «나머지»(상태 머신·큐 펌프·파일 쓰기)는 vCPU 로 큐잉된다
  ([DESIGN-GUEST-TIMER.md](DESIGN-GUEST-TIMER.md) §2.1 P3b).  RTC/CMOS 틱도 여기서 돈다.
- **audio 워커**: `audio_tick` → SB16 소비 + 8237 (SB16 채널) + OPL3 + cdda + pcspk 렌더 + `pic_spark(IRQ5)`.
- **present 워커**: `present_tick` → `ui_tick`/SDL 펌프 → i8042 배수; VGA 렌더 (게스트 VRAM 읽기 → surface).

## 소유권

| 장치 | 소유/변경 스레드 | 락 |
|---|---|---|
| PIT · ne2k · piix4-acpi · FDC · ATA · MPU-401 | BSP 단독 | 없음 (MPU 는 SB16 IRQ 상태를 `sb16_mpu_irq_update` 로만 — 그쪽이 SB16 락을 잡는다) |
| RTC/CMOS | 타이머 스레드 (틱) + BSP (포트) | `cmos_mtx` (비재귀) |
| PIC (8259) | BSP + audio 워커 + present 워커 (i8042 경유) + 타이머 스레드 (엣지) | `pic_mtx` (비재귀, **leaf**) |
| i8042 | BSP (I/O · typematic) + present 워커 (배수) | `i8042_mtx` (비재귀) |
| SB16 | BSP (DSP/믹서) + audio 워커 (DMA/렌더) | `sb16_mtx` (비재귀) |
| 8237 DMA | BSP (전 채널 프로그램) + audio 워커 (SB16 채널 · 공유 status/mask) | `dma_mtx` (**재귀** — `dma_set_drq → dma_service → dma_set_drq` 캐스케이드) |
| PC 스피커 | BSP (0x61 · PIT ch2) + audio 워커 | `pcspk_mtx` (비재귀, 단독 leaf) |
| CD-DA | BSP (ATAPI PLAY/PAUSE/STOP · 꺼내기) + audio 워커 (`cdda_render`) | `cdda_mtx` (비재귀, 단독 leaf — `read_raw` 를 쥔 채 읽어 꺼내기가 진행 중 렌더를 기다린다) |
| VGA | BSP (레지스터/메모리) + present 워커 (읽기) | `rendering` try-lock + lock-free surface |
| PCI INTx 배선 (`pci_irq.c` · §pci-irq-lock 12-15) | 지금은 BSP (모든 PCI 장치의 INTx · PIRQ 라우팅 레지스터) — 윈도우 doorbell 스레드 준비로 넣음 (그 스레드는 접음 · 12-15) | `g_mtx` (비재귀) — 순서 {장치 락} → 이것 → {ioapic \| pic} · 라우팅 레지스터는 콜백 «전» 에 바뀌므로 옮김은 `pirq_src` (라우팅과 무관한 정본) 와 맞춰 그 사이 다른 스레드의 올림·내림을 잃지 않음 |
| virtio (장치마다 · §virtio-lock 12-15) | 지금은 BSP (레지스터 · 알림 · BSP 타이머: net RX · gpu 3D 답 · vhost) — 윈도우 doorbell 스레드 준비로 넣음 (그 스레드는 접음 · 12-15 · DESIGN-WINDOWS-PORT §whpx-doorbell) | 장치마다 `lk` (비재귀 · `virtio_lock`) — 전송 계층이 레지스터 접근 (포트 · MMIO · MSI-X 표 창 · PCI 설정 쓰기) · 스냅샷에서 잡고 장치 콜백은 쥔 채 돈다 · 순서 virtio → {apic 버스 → lapic \| pci_irq → ioapic \| pic} |
| 타이머 휠 (장치 아님) | 타이머 스레드 + 등록/해제/주기 변경하는 모든 스레드 | `timer_mtx` (**재귀** — 콜백이 휠 안에서 자기 엔트리를 지우는 것이 정상 경로: `ch0_fire → ch0_halt → timer_unregister`) |

## 락 규율

1. **장치당 1 락**, 전역 락 아님.  BSP 단독 장치는 0.
2. 공유 필드만, cross-thread 경로에서만.
3. **순서**: `{i8042 | sb16 → dma} → pic`.  `pic_mtx` 가 유일한 leaf (PIC 는 어떤 장치 락도
   되부르지 않는다).  pcspk · cdda 는 다른 장치 락을 잡지 않는 단독 leaf.  장치 락끼리는 그 밖에
   중첩하지 않는다.
4. **비재귀 기본** — 예외는 `dma_mtx` 와 `timer_mtx` (위 표의 이유).
5. **짧게** — `opl3_render` · KVM ioctl · `bsp_kick` · 시리얼 로그 출력은 락 밖에서.

### 타이머 휠과의 순서

`timer_tick()` 이 `timer_mtx` 안에서 하는 일 중 장치 락을 잡는 것은 **엣지 조각
(`e->edge`) 하나뿐이고, 그것은 `pic_mtx` 만 잡는다** (`timer_set_edge` 계약 — 지금 등록된
엣지는 `ch0_edge` → `pic_spark_irq_coalesce`).  bsp_only 콜백은 큐로 넘어가 vCPU 가 락 밖에서
부르고, 워커 넘기기도 콜백을 `timer_mtx` 없이 부른다.  따라서 유일한 `timer_mtx → 장치락`
간선은 `timer_mtx → pic_mtx` 이고 pic 이 leaf 라 순환이 닫히지 않는다 — **장치 락을 쥔 채
타이머 API 를 불러도 교착하지 않는다.**

§lock-then-timer 는 교착 방지 요구가 아니라 **지연 위생**이다: 장치 락을 쥔 채 `timer_mtx` ·
`timerfd_settime` 까지 잡으면 그동안 그 장치 I/O 가 막힌다.  cmos.c 의 `g_rtc_resched_req`
(재스케줄 요청을 플래그로 미뤄 락 밖에서 처리) 가 그 예다.

## 검증 — PIC 경쟁 하니스

진짜 `pic.o` 를 링크한 하니스: `tools/kvm-harness/pic_race_harness.c`,
`make -f vmm.mk run-pic-race` (기본 테스트당 2 초, `MS=` 로 조절).

| 테스트 | 무엇을 | 판정력 |
|---|---|---|
| 1 **보존 법칙** | 라인마다 raiser 스레드 하나, 미결 엣지는 항상 1 개 (grant 될 때까지 다음 spark 없음) → 병합 불가 → `grants[i] == sparks[i]` 가 정확한 등식.  master · slave · 캐스케이드(IR2) 함께 | **강함** — 락을 no-op 으로 만들면 라인이 STALLED 로 실패한다 |
| 2 **coalesce + 게스트 포트** | IRQ0/IRQ8 을 `pic_spark_irq_coalesce` 로 때리며 vCPU 역이 OCW2 EOI + OCW1 마스크 처닝.  구조 판정 (아무도 안 올린 라인의 IRR/ISR 0 · 베이스 밖 벡터 0 · ISR 정숙) | 약함 — coalesce 가 잃은 엣지를 합법적으로 삼켜 락 없이도 통과한다.  판정은 테스트 1 이 진다 |

PIC 스냅샷 저장/로드 · `pic_state_capture/restore` 도 `pic_mtx` 를 잡는다 (raise 중간을 뜨면 존재한 적
없는 상태를 복원한다).  `pic_irq0_report()` 같은 로그 출력은 락 밖에서 부른다 (규율 5).
