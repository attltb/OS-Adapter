# VBE LFB — BAR0 에 걸린 전용 relocatable VRAM 슬롯

> 구현: `src/guest/vga/vbe.c` (`vbe_lfb_reeval`) · `src/kvm.c` (`KVM_REGION_SLOT`, §region-lazy · §region-hole)
> · `src/guest/vga/vga_device.c` (BAR0 마스크 · `vga_pci_write_cb`) · `src/guest/pci/pci_emu.c` (옵션 ROM 창).

## 왜 슬롯인가

VGA 는 SeaBIOS 가 열거하는 PCI 장치이고, SeaBIOS 는 POST 에서 BAR0 를 PCI 홀
(`[0xE0000000, 0xFEC00000)`) 안 어딘가로 재배치한다.  그러니 LFB 는 상수 주소가 아니라
**BAR0 를 따라가야** 한다.

KVM 백엔드의 윈도우-위 고주소 매핑(`g_himap[128]`, kvm.c)은 페이지 단위 sparse 표라
128 × 4 KB = 512 KB 가 상한이다.  수 MB 의 VRAM 을 페이지마다 넣으면 넘친다.  그래서
VRAM 은 **덩어리 KVM 메모리 슬롯 하나**로 건다.  himap 은 옵션 ROM·shadow-BIOS 별칭 같은
작은 것에만 쓴다.

## 결정

| # | 결정 | 근거 |
|---|---|---|
| **D1** | LFB = 전용 relocatable KVM 슬롯 (`vm_map_region`, 고정 슬롯 번호 `KVM_REGION_SLOT`) — RAM 맵 재구성(`kvm_rebuild_slots`)이 지우지 않는다 | himap 512 KB 상한 회피 |
| **D2** | 게이트 하나 = `vbe_lfb_reeval()`.  켜짐 = «카드가 선형 창을 원함» ∧ COMMAND.MEMORY ∧ BAR0 유효 ∧ 디스플레이 메모리 켜짐.  BAR0 · COMMAND · VBE enable · S3 CR58 등 바뀔 때마다 다시 평가 | BAR0 는 바이트 단위로 써지므로 중간값이 생긴다 — PCI 창 밖 · VRAM 크기 비정렬 · 창 끝 넘김 베이스는 거절해서 그 중간값으로 슬롯을 만들지 않는다 |
| **D3** | 순수 게스트 RAM (EPT-direct, 쓰기마다 트랩 0, dirty-log 없음).  렌더러는 `vs.memory` 를 직접 읽는다 | LFB 의 존재 이유가 트랩 폭주 회피 |
| **D4** | 0xA0000 뱅크 창은 그대로.  LFB 는 다른 GPA, 같은 `vs.memory` 백킹 | 같은 VRAM 의 두 view |
| **D5** | BAR0 크기 마스크 = 카드의 실제 디코드 크기 (하위 크기·타입 비트 읽기 전용, 타입 = 32 bit 메모리 · non-prefetchable) | 전부 쓰기 가능한 마스크는 SeaBIOS 사이징이 틀린다.  광고 크기는 드라이버가 고르는 애퍼처도 바꾼다 (아래) |
| **D6** | 옵션 ROM BAR 매핑을 SeaBIOS PCI 창 전체 `[0xE0000000, 0xFEC00000)` (그리고 레거시 0xC0000 창)에서 받는다 | BAR0 크기가 바뀌면 SeaBIOS 의 PCI 배치가 밀려 ROM 이 좁은 창 밖으로 간다.  창 위(IOAPIC/HPET/LAPIC · 0xFFFC0000+ shadow-BIOS 별칭)는 계속 거절 |

### 카드별 «원함» 과 크기 (D2 · D5)

| 카드 | 선형 창을 원하는 조건 | BAR0 마스크 |
|---|---|---|
| std (Bochs DISPI) | DISPI LFB 모드가 켜져 있을 때 (`vs.vbe.lfb_enabled`) | — |
| Cirrus GD5446 | 메모리 디코드가 켜져 있으면 항상 (모드별 LFB 비트 없음) | 16 MB (`0xFF000000`) — 4 MB × 4 BitBLT 애퍼처 (§blt-apertures) |
| Trio64 | 선형 주소 켜짐 (§lfb-gate: CR58 b4 등) | 8 MB (`0xFF800000`) · CR58 b1-0 = 1/2 MB 창이면 그만큼만 |
| ViRGE/DX | 같음 (§lfb-gate) | 64 MB (`0xFC000000`) · 64 KB 창이면 CR6A 가 고른 한 쪽만 (§law64) |

S3 는 BAR0 쓰기가 CR59/CR5A 에 거울로 반영된다 (새 MMIO 창이 BAR0 를 따라가도록).
Trio64 CR53 b6 (니블 스왑, §nbl) 이 켜지면 슬롯 대신 MMIO 트랩이 창을 맡는다.

## JIT 축

KVM 슬롯은 HV 엔진만 쓴다.  JIT 은 RAM 위 GPA 를 `guest_himap` 범위 표로 푼다 —
`vbe_lfb_jit_set` 이 같은 범위를 한 항목(`guest_himap_replace`)으로 건다.  이 표는 연속
백킹을 한 항목으로 묶으므로 kvm.c `g_himap` 의 128 칸 한계와 무관하다.

KVM 슬롯 자체는 다음 VM 진입 직전에 맞춘다 (kvm.c §region-lazy) — Cirrus 시스템→화면
BitBLT 가 BLT 마다 LFB 를 내렸다 올리므로, 진입 사이의 짝은 아무 일도 안 한다.
슬롯 안 한 페이지를 MMIO 로 떼어내는 것(Cirrus BitBLT 레지스터 창)은 kvm.c §region-hole.

## 검증

- `tools/tests/device/lfbtest.c` (+ `tools/build-lfbtest-fixture.sh`) — LFB 쓰기·되읽기, 첫 페이지 너머까지.
  ini: `experiments/ini/video/lfbtest.ini` · `s3-lfbtest.ini` · `t64lfb.ini`.
- 매핑 로그 `[VBE] LFB slot mapped @… — map #n` · `TRAP=lfb[:N]` 으로 n 번째 (재)매핑에서 멈춘다.

## DISPI 를 끌 때 줄 간격 (§vbe-off-pitch · 2026-12-19)

Bochs VBE 의 DISPI 를 끄면 줄 간격을 CRTC 값으로 되돌린다 (`vbe.c`).  DISPI 가 켜진 동안은 CR13 쓰기가 줄 간격을 안 바꾸므로, 되돌리지 않으면 끈 뒤의
VGA 모드가 VBE 줄 간격 (1024×768×32 = 4096) 으로 그려진다 — XP 의 블루스크린이 위 9 줄에 눌렸다.  리눅스 확인 (12-19 · 7745 · 고침 전 = 그 한 줄만 뺀 빌드):
- XP (bochsvid 1024×768×32) 블루스크린: 고침 뒤 JIT_ONLY · HV_ONLY 정상 · 고침 전은 둘 다 눌림.
- DOS (모드 그림 → DISPI 켬 → 끔 → 같은 모드 그림 · JIT · HV): 고침 뒤 12h · 3h · 13h 앞뒤 같음 · 고침 전은 12h · 13h 가 다르다.
- 86Box (`OSA_86BOX_GFXCARD=bochs_svga`) 도 앞뒤 같고 12h · 3h 는 우리와 픽셀 모양이 같다.  그 카드의 13h 는 4 바이트를 한 픽셀로 묶어 그려 (32bpp 가 남은 꼴) 대조로 못 쓴다.
- Win98 (vmdisp9x · JIT_ONLY) 의 «종료하는 중» 그림 · MS-DOS 모드로 나가기 정상 (고침 전도 정상).
- ☐ 못 본 것: Win98 «이제 꺼도 됩니다» (그 설치본은 ACPI 로 꺼지고 S5 를 무시해도 검은 화면) · XP 의 종료 뒤 텍스트 화면.
