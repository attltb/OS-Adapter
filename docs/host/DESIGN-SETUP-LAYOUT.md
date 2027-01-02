# Setup — 머신 탭 · 데이터로 만든 폼 · 라이브 항목

이 문서가 정하는 것은 Setup 의 **탭 구성 · 항목 배치 · 편집 시점 규칙**이다 (2026-11-15 사용자와 합의 · 구현됨).  화면 미감 ·
위젯 · 핫키 디스패치 · Tools 앱은 [DESIGN-HYPERVISOR-UI.md](DESIGN-HYPERVISOR-UI.md) 가 정본이다.  항목 이름 · 도움말 · 배치의
정본은 코드 (`src/ui/ui_setup.c` 의 `*_items` · `build_slot_forms`) 다.

## 0. 왜

90 년대 BIOS PC 는 **첫 타깃**이지 유일한 타깃이 아니다 (2000 년대 이후 · Amiga · PC-98 …).  장치 선택지는
**상위의 머신 선택에서 유도**되어야 한다 — SATA 를 무조건 보이자는 게 아니라, SATA 머신을 고르면 디스크 선택지가
SATA 가 되는 것.

이 구분은 [DESIGN-MACHINE.md](../device/DESIGN-MACHINE.md) D3 의 3 층이다.  Setup 은 그걸 화면에 옮긴다.

| D3 층 | 무엇 | Setup 자리 |
|---|---|---|
| ① 보드 고정 | 칩셋 · 시스템 ROM · PIRQ 배선 · IDE 채널 수 | Machine 탭 — 읽기 전용 |
| ② 소켓 제약 | CPU · RAM · 캐시 | Machine 탭 — 머신이 준 범위 안에서 고름 |
| ③ 버스 자유 | 카드 · 드라이브 · 포트에 꽂는 장치 | Devices 탭 |

## 1. 탭

```
Main | Machine | Devices | Boot | Tools | Save & Exit
```

- **Advanced 탭은 없다.**  내용을 성질대로 나눴다: PCI 인벤토리 · IRQ 라우팅 · 전원 관리 → Machine (① 의 사실) ·
  Network · Serial → Devices (게스트 장치) · USB 자동 마운트 → Main 의 Host USB (호스트 동작).
- **Main** = Version Information · System Date & Time (위) + **OS Adapter Settings** 하위 메뉴 (아래 — 게스트 ↔ 호스트 경계라
  위 묶음과 **빈 줄 둘**, 묶음 사이 보통 간격은 한 줄 · 2026-11-18): ▶ Execution Engine (§3.6) · ▶ Host Displays (§3.5) ·
  ▶ Host Audio (§3.3) · ▶ Host USB (§3.8).  CPU · 메모리는 Machine 에 있다.
- **Machine** = **전부 클래스 아래** (2026-11-18 사용자): `Machine Class` 밑에 ▶ Board & BIOS · ▶ Processor & Memory ·
  ▶ Integrated Peripherals · ▶ Storage Controllers (§3.1) · ▶ PCI Configuration · ▶ Power Management (앞 둘은 ▶ 행 오른쪽에
  회색 요약 — `i440FX - SeaBIOS` · `300 MHz - 128 MB`).
  - 클래스 = 컴퓨터 종류 (`tools/devspec.py` `CLASSES` · 연도 순): **486 Class** (486DX2-66 · VLB · 1992 · CPU Speed (auto) =
    Real-time · 정본 docs/device/DESIGN-486-CLASS.md) · **Pentium II Class** (PII 300 · i440FX · 1997 · 기본) · **Pentium 4 Class**
    (P4 2.4 GHz · i845 · 2002 · DESIGN-P4-CLASS.md).  아미가 같은 비 BIOS 계열은 나중에 같은 층.
  - 보드 (클래스 아래): Generic 486 VLB (SeaBIOS) · ASUS VL/I-486SV2GX4 (Award) · Generic i440FX (SeaBIOS) · ASUS P/I-P65UP5
    (Award) · Generic i845 (SeaBIOS).  Board & BIOS = Board [선택] + Chipset · Super I/O · System BIOS (보드가 정함, 읽기 전용) +
    Award 보드면 `ROM File` (Picker · `[roms] system_bios` · 128 KB 는 아래에 0xFF 를 깔아 256 KB — 빌드가 내장 롬에 하는 것과
    같음).  보드를 고를 때 롬 파일도 고른다 (§3.3.1 §rom-ask); 그래도 부팅 때 파일이 없으면 Generic 보드로 부팅하고 로그가 그렇게 말한다.
  - 그 아래 노란 소제목 **Paravirtual Devices** (12-02 사용자) = VM 생태계 장치를 «버스에 둘지» 의 스위치들 — `VirtIO` · `IVSHMEM`
    (`Enabled / Disabled` · PCI 없는 보드는 `None (no PCI)`).  자세한 설정은 Devices 쪽 (VirtIO → Storage · Network · Display ·
    IVSHMEM → §3.8.2 Host Connection).  나중의 CPU 반가상 (Hyper-V enlightenment · kvmclock) 도 이 묶음 자리.
  - PCI Configuration 의 PnP OS · Power Management 네 줄은 보드에서 읽는다 — SeaBIOS 는 APM 1.2 (INT 15h AH=53h) 를 켜고
    빌드돼 있고 Off 는 ACPI S5 로, Standby/Suspend 는 받기만 한다.  Award 보드는 PIIX4 ACPI 가 없어 ACPI «None» · 전원 버튼 =
    전원 끊기.  PCI 인벤토리 · IRQ 라우팅은 실행 중에만 (머신 없이 연 Setup 은 «Shown while running» 한 줄).
- **Devices** = Machine 이 선언한 버스 · 컨트롤러 · 포트에서 만들어지는 폼 (§2 · §3).

### 1.1 읽기 전용이냐, 선택지 하나짜리 목록이냐

**같은 머신 클래스 안에서 달라질 수 있는 값이면 목록, 바꾸는 순간 다른 머신이 되는 값이면 읽기 전용.**

| 항목 | 표시 | 까닭 |
|---|---|---|
| CPU 종류 · 코어 수 · RAM · L2 캐시 | 목록 (지금 하나뿐이어도) | ② |
| COM / LPT 주소 · IRQ | 목록 (지금 하나) | 당대 BIOS 가 Super I/O 로 바꾸게 해 주던 값 |
| 칩셋 · 사우스브리지 · 시스템 ROM | 읽기 전용 | ① — 바꾸려면 머신 클래스를 바꾼다 |
| PCI 인벤토리 · PIRQ 라우팅 | 읽기 전용 | 설정이 아니라 실행 상태 |

선택지 하나짜리 목록도 `[ ]` 로 그리고 Enter 로 한 줄짜리 목록이 뜬다 — 선택지가 늘 때 화면은 그대로다.

### 1.1.1 머신 바꾸기 — 단계를 거친다 (2026-12-06 사용자 · §mach-change)

머신을 바꾸는 건 작은 결정이 아니다 — 고르는 즉시 바꾸면 새 보드가 못 받는 카드가 말없이 기본값이 된다 (되돌려도 안 돌아옴).

- **Machine Class ▶ 다른 클래스** = New Machine 의 질문을 차례로 — 반가상 장치 (PCI 클래스만) · 메모리 · 비디오 카드 ·
  사운드 카드.  단계마다 **알림 상자** («Change Machine - 2 of 4» · 질문 한 줄 · 뜻 한두 줄) → Enter/클릭 → 그 **목록**.
  마지막에 **요약** (바뀌는 것: 보드 · CPU · 메모리 · VirtIO · 카드 «전 -> 후» · 새 보드에 없는 슬롯의 카드 · 옮겨지는 디스크)
  → Yes 일 때만 작업본이 바뀐다.  **도중 어디서든 Esc · 우클릭 · 요약의 No = 그대로** (아무것도 안 바뀜).
- **Board ▶ 같은 클래스의 다른 보드** = 요약 → Yes/No 만.
- 목록마다 **지금 머신의 값을 새 보드가 받으면 그 값이 골라져 있다** (아니면 클래스 권장값) — Enter 만 이어 치면
  «최대한 그대로».  반가상 장치의 기본 = VirtIO 가 켜졌거나 VM 카드 (Glide pass-through 등) 가 있으면 Yes.
  Yes 는 VM 카드를 **빈 슬롯에만** 넣는다 (있는 카드는 그대로 — Win98 의 NE2000) · No 는 VM 카드를 슬롯 기본값으로.
- **묻지 않는 것**: 이름 · 디스크 · FreeDOS.  드라이브는 그 자리에 남고, 새 머신에 없는 VirtIO 위치 (VirtIO 꺼짐 · ISA 보드)
  의 드라이브는 **빈 IDE 자리로 옮긴다** — 요약에 «the OS may need the IDE driver to start».  빈 자리가 없으면 그
  자리에서 기다린다 (§3.1 unseen).  머신 변경 밖 (VirtIO 스위치만 끄기 등) 은 기다리기.
- 설치된 게스트 OS 와의 호환 경고는 없다 (어떤 OS 인지 알 길이 없다).

### 1.2 역의존 (Main ← Machine)

실행 엔진 권장값은 머신에 따라 다르다.  값에 **`(auto)`** 를 두고 풀이를 안에 보인다 (§5.1) — 머신을 바꿔도 Main 의
폼 모양은 그대로이고 풀이만 바뀐다.  지금 풀이: Engine (auto) = Pentium 4 Class 는 Hybrid · 나머지 JIT (DESIGN-HYBRID §4) ·
CPU Speed (auto) = 486 Class 는 Real-time · 나머지 Max.

## 2. 폼은 데이터에서 만든다

- **머신 정의가 버스 · 컨트롤러 · 포트를 선언한다** — IDE 채널 수 · ISA/PCI 슬롯 · COM/LPT 수.
- **장치마다 옵션 서술자** (86Box `device_config_t` 꼴) — base · IRQ · DMA · OPL · 메모리 …  화면 · ini 키 ·
  `tools/config.py` 검증이 모두 이 서술자 하나에서 나온다.
- 머신을 바꿀 때 새 머신과 맞지 않는 장치는 요약에 보이고 확인받는다 (§1.1.1).
- 장치 옵션이 **3 개 이하면 슬롯 아래 들여쓰기 행, 4 개 이상이면 `▶ Settings` 하위 페이지** (`FORM_SLOT_SETTINGS` — 그 슬롯의
  장치 옵션으로 진입 때 만듦, Esc 는 연 페이지로).  SB 계열 · GUS · Voodoo 는 Settings, Video BIOS 같은 하나짜리는 행.
  범용 행 = `DV_SLOT_FIRST + 슬롯 번호` (슬롯) · `DV_OPT_FIRST + k` (옵션 — 장치를 바꾸면 행이 따라 바뀜).
- 어느 폼이든 한 화면을 넘으면 스크롤 (선택 행 따라감 · ↑ ↓ 표시).

### 2.1 구현

| 무엇 | 어디 |
|---|---|
| 정본 — 머신의 슬롯 · 장치 · 옵션 · 선택지 · 기본값 | `tools/devspec.py` |
| C 표 생성 | `tools/gen-devspec.py` → `build/devspec_gen.h` · `.inc` (Makefile `DEVSPEC_H`) |
| 저장 · `[devices]` 읽기/쓰기 · 장치 모델에 주는 뷰 | `src/config/devcfg.c/.h` — `setup_cfg_t.devs` 가 유일한 표현 |
| ini 검증 · SETUP.INI 생성 · 채운 표 덤프 | `tools/config.py` (`_dev_resolve` · `devices <ini>`) |
| 86Box 번역 | `tools/86run.sh` 가 `config.py devices` 의 채운 표를 읽는다 |
| 옛 키 이전 | `tools/migrate-device-keys.py` |

- **ini 키**: 슬롯 = `video` · `addon3d` · `sound1`–`sound4` · `midi_out` · `nic1` · `com1` · `com2` · `lpt1`, 옵션 = `<슬롯>_<옵션>`.
  장치 이름은 86Box 내부 이름 (`sb16` · `sbprov2` · `sbawe32` · `gus` · `gusv37` · `voodoo1/2` …), 옵션 이름은 86Box
  `device_config_t` 이름 (`base` · `base401` · `irq` · `dma16` · `opl` · `dspver` · `emu_base` · `onboard_ram` · `gus_ram` ·
  `framebuffer_memory` …).  값은 우리 철자 (`220` · `on`).  전체 표 = [../oracle/DESIGN-EXPERIMENT-INI.md](../oracle/DESIGN-EXPERIMENT-INI.md) §장치 슬롯.
- **한도는 장치의 `group`** — SB 계열 + 독립 AdLib 이 한 머신에 하나, GUS 계열 하나 (sb16.c · gus.c 가 인스턴스 하나).
  같은 group 둘째 장은 모달로 거절.
- **우리만 있는 옵션**: `soundN_adlib` (Blaster 가 388h 도 답하나 — 86Box SB 는 늘 답함) · GUS `irq`/`dma` (86Box 는 소프트웨어 설정이라 옵션 없음).
- **값 칸 (17 칸) 과 목록의 이름** (사용자 12-08): 목록 (팝업) 은 긴 이름 그대로 — 팝업은 가장 긴 이름에 맞춰 60 칸까지
  넓어진다.  값 칸엔 짧은 이름: 장치 · 보드 · CPU 는 devspec 의 `short` (gen 이 17 칸을 assert), 그 밖은
  `ui_setup.c` `value_column_short` 표 (Engine «Hybrid (HV + JIT)» · POST «720x400 (text)» · 녹화 «MKV (H.264+FLAC)» · Mouse Speed «(auto (Host))») ·
  호스트 오디오 장치는 넘치면 끝의 «(…)» 를 뗀다.  `SETUP_WIDTH_CHECK=1` = Setup 들어갈 때 이름 · 오른쪽 제목 · 지금 값
  (값 칸 기준) · 모든 선택지 (팝업 기준) 를 재서 넘치는 것을 `[setup-width]` 로 (남은 넘침 = 파일 이름 값 — 선택하면 가로로 스크롤).

시대별 Setup 디자인 (UEFI 머신이면 UEFI 셋업 모양 · Amiga · PC-98 …) 은 이게 전제다 — 데이터가 폼을 만들면
디자인 교체는 렌더러 교체다.  당장은 하지 않는다.

## 3. Devices 탭

### 3.1 Storage
- ★(2026-12-02 사용자 · §stor-ctl) **두 층** — 컨트롤러는 Machine ▶ **Storage Controllers**, 거기 다는 드라이브는 Devices ▶ Storage Configuration.
  - Storage Controllers = `Onboard IDE [Both Channels / Primary Only / Disabled]` (실기 BIOS 의 «On-Chip Primary/Secondary IDE» 처럼 **채널 단위** —
    «IDE 한 자리» 같은 실기에 없는 구성은 안 만든다) · `VirtIO Block [Disabled / 1–4 Disks]` · `VirtIO SCSI [Disabled / 1–4 Targets]` (뒤 둘은
    Board & BIOS ▶ VirtIO 가 켜졌을 때만).  ini `[ports] onboard_ide = both|primary|off` · `virtio_blk` / `virtio_scsi = 0–4` (기본 both · 4 · 4 — 다를 때만 씀).
  - Storage Configuration = **늘 하위 페이지** (사용자: 넘칠 때만 나누지 않는다 · 매체 교체는 Media 메뉴·핫키가 있다): ▶ IDE Drives · ▶ VirtIO Block ·
    ▶ VirtIO SCSI · ▶ Floppy Drives — 컨트롤러가 있는 것만 · ▶ 행 오른쪽에 회색 요약 (`1 HDD, 1 CD-ROM, 1 DVD-ROM`).
  - 자리마다 고를 수 있는 것은 제한하지 않는다 — IDE · SCSI 타깃 = `(none) / HDD / CD-ROM / DVD-ROM / CD/DVD Writer` (드라이브의 종류는 자리마다 · 2026-12-29 사용자) · VirtIO Block = `(none) / HDD` (virtio-blk 는 디스크라서).
    Primary Master 도 편집 가능 (기본 슬롯을 빼면 TOPOLOGY.INI 에 `present = no`).  호스트 디스크를 슬롯 목록에 늘어놓지 않는다.
  - 컨트롤러를 끄거나 칸 수를 줄여도 드라이브는 **옮기지 않는다** — 그 자리에서 안 보이게 기다리고 (게스트도 못 봄) 자리가 돌아오면 같이 돌아온다
    (USB 포트를 끌 때와 같은 규칙).  VirtIO 스위치도 드라이브를 옮기지 않는다.
  - (12-02 사용자 · §stor-hidden) 숨은 드라이브는 ▶ 행 요약에 표시 — `(none) + 1 unseen` (12-30: 칸 19 자에 안 들면 `N CD/DVD` 로 합치고 그래도 넘치면 «unseen» 을 뺀다) · 컨트롤러가 통째 꺼졌어도 기다리는 드라이브가 있으면 행이
    남아 `Off + 1 unseen` (Enter = «Controller Off» 안내 · 켜는 자리를 알려 줌).
  - 꺼진 IDE 채널 = 포트 디코드 끔 (읽기 0xFF) · PIIX/ICH IDETIM 의 decode enable 비트가 0 으로 고정 (Windows pciide · Linux ata_piix 가 이 비트로 채널을 끈다).
- **HDD 의 `Source`** (재부팅 항목) → 1 차 팝업 Disk Image File… · New Disk Image… · Passthrough Disk…:
  - Disk Image File… = Picker (디스크 풀에서 열림 · 필터 Disk Image).  Picker 에서 파일에 **Del** → 확인 모달 («Delete D.IMG
    (2 GB)?  Everything on it is lost.») → 지우고 목록 갱신.  슬롯에 있는 이미지 · 다른 머신이 쓰는 풀 이미지는 거절
    (DESIGN-INSTALL-LAYOUT §file-tools · §지우기).
  - New Disk Image… = 크기 팝업 (머신 클래스의 `disk_sizes` — New Machine 과 같은 목록 · «Other size...» · 제목에 남은 공간 · 볼륨이
    못 담는 크기는 회색 `[no space]`) → 폴더 · 이름 → 빈 이미지를 만들고 슬롯에 넣는다 (슬롯 바꿈은 재부팅 항목 · 파일은 즉시 —
    저장 안 하고 나가도 파일은 남는다).  크기 상한 · NTFS/exFAT sparse 불가 = Manager 의 New Machine 과 같은 규칙 (`manager_create.c`).
  - Passthrough Disk… = 후보 «이름 크기» 목록 · 호스트가 쓰는 디스크는 회색 `[in use]` · 고르면 이유 모달.  배타 규칙 =
    [DESIGN-GUEST-DISK.md](../platform/DESIGN-GUEST-DISK.md) §호스트와 게스트는 한 디스크를 동시에 쓰지 않는다.
  - (2026-11-18 사용자) **디스크 없는 HDD 슬롯은 없다** — Source 에 «(empty)» 가 없다.  위치를 HDD 로 바꾸면 Source 팝업이
    바로 뜨고, 디스크 없이 끝나면 (Esc · Picker 취소 · 패스스루 거절) 바꾸기 전으로 되돌린다 (`hdd_kind_settle`).  식별자 없는
    HDD 슬롯 (옛 TOPOLOGY.INI · Manager 의 «No hard disk») 은 (none) 으로 보이고 저장하면 그렇게 기록된다.  디스크를 빼려면 위치를 (none).
- **CD/FDD 의 Media** = 라이브 항목 (§5).  CD 는 (auto) / (none) / Image File... 팝업 (2026-12-28 · DESIGN-DEVICE-OPTIONS §1.4 §cd-live), 플로피는 바로 Picker.
- 저장된 이미지가 없거나 그 볼륨이 이 컴퓨터에 없으면 «이름 (missing)» (값 칸은 가운데를 줄여 끝을 남김 · 부팅은 그 슬롯을
  비우고 로그 — `media_ref_missing`) · **패스스루** 디스크가 없으면 «(not connected)» (대개 안 꽂힌 USB 라 구별 · 붙이지 않고 넘어감).
  HDD 자동 마운트는 없다.  게스트 디스크 정본 = [DESIGN-GUEST-DISK.md](../platform/DESIGN-GUEST-DISK.md).
- (2026-11-18 사용자) 디스크 이름에 `/dev/sda` · `/dev/loop28` 같은 커널 노드 이름을 쓰지 않는다 — 리눅스가 제멋대로
  붙이고 바꾸는 이름이고 우리가 디스크를 가리는 데 쓰지도 않는다.  `host_disk_t.model` (Storage 의 Source 와 Picker 의 볼륨
  행이 함께 쓰는 이름) = sysfs 의 드라이브 모델 → 루프 장치면 뒤의 파일 이름 → virtio 면 «Virtual Disk» → «Disk»;
  이미지 파일은 파일 이름 (host/disk_blockdev.c · disk_enum.c).

### 3.2 Serial · Parallel
Storage 와 같은 모델 — 포트 행 (`COM1` …) 의 값 = 꽂은 장치 (`tools/devspec.py` 의 class `com` / `lpt` 장치 —
LPT1 기본 = Epson ESC/P 2 프린터 · 팝업 = (none) + 그 class 의 장치 · 도움말 = devspec `Slot.help`).  프린터처럼 호스트
연결이 필요한 장치는 고를 때만 하위 행이 나온다.  포트 수는 머신이 준다.  포트 자체 (Super I/O 가 켜나) 는 Machine ▶
Integrated Peripherals 의 Onboard Serial / Parallel (`serial_enabled` / `parallel_enabled`, D3 ① · 재부팅 항목) — 꺼져 있으면
포트 행이 «(port off)» 이고 Enter 에 모달.

- **(2026-11-18 사용자) 연결 장치 행은 라이브 항목.**  실기에서도 COM/LPT 케이블은 전원을 켠 채 뺐다 꽂았다 (규격상 권장은
  아니었지만 흔했다) — 바뀌는 것은 케이블 끝 장치뿐이고 포트 칩은 그대로.  그래서 슬롯 행은 마젠타 · 즉시 기록
  (`setup_cfg_copy_live`) · 즉시 적용 (`machine_port_devices_sync` — 바뀐 슬롯을 `com_detach`/`lpt_detach` 하고 새 장치를 붙임 ·
  부팅 때도 한 번).  `com_detach` 는 장치가 올려 둔 CTS/DSR/DCD/RI 를 내린다 (케이블을 뽑은 것처럼 게스트가 MSR 변화를 본다).

### 3.3 Sound
86Box 처럼 카드 4 슬롯.  MIDI 음원 (MT-32 · SC-55 · FluidSynth) 은 카드가 아니라 MIDI 출력 장치라 따로 둔다.
Devices ▶ Audio Configuration (보드 내장 오디오가 있는 머신은 그 줄이 위에):

```
Sound Cards
  Sound Card 1      [Sound Blaster 16]
    ▶ Settings                     ← 서술자에서 만든 카드별 하위 페이지 (§2)
  Sound Card 2      [Gravis UltraSound]
  …
MIDI
  MIDI Out          [MT-32 / SC-55 / FluidSynth / (none)]
Board
  PC Speaker        [Enabled]
    Path            [(auto) / Audio Mixer / Host PIT]
```

- **ISA 자원 겹침**: 카드끼리 I/O 범위 (SB base 16 · GUS base 16 + base+100h 창 16 · MPU 2 · EMU8000 세 창 · AdLib 388h) ·
  IRQ (auto = 모델 기본) · DMA 가 겹치면 양쪽 옵션 행 값이 빨강, 도움말에 «… is also Sound Card N's» (`slot_opt_conflict`).
  겹치는 카드는 **슬롯 행 값도 빨강** (`slot_any_conflict`) — Settings 에 들어가지 않아도 보인다.
  자원 표 · 겹침 사실 = [DESIGN-DEVICE-OPTIONS.md](../device/DESIGN-DEVICE-OPTIONS.md) §1.1.1.
- **PC 스피커 경로는 게스트 쪽** (2026-11-18 사용자): `Path` (`[audio] pcspk_backend = auto|audio_mixer|host_pit`, 기본 auto).
  모델 (61h · CH2 카운트 · 되읽기) 은 두 경로 모두 소프트웨어로 돌고, Host PIT 는 그 톤을 리눅스 입력층 `EV_SND/SND_TONE`
  (host/pcspkr.c) 으로 보낸다 (모드 2/3 정사각파 톤만 — PWM 디지털 소리는 믹서 경로).
- **Main ▶ Host Audio** = Output Device (ALSA 재생 장치 — `plughw:CARD=<id>,DEV=<n>`, 카드 id 라 순서가 바뀌어도 같음) ·
  Microphone (캡처 장치 · 카드 Mic In 이 (auto) 일 때 쓴다 · §audio-in: 카드 Settings 에 Mic In · Line In 단자별 줄) — 둘 다
  (auto) = 컴퓨터 층의 값 (§4.1) · Policies ▶ Prefer Host PC Speaker (`pcspk_prefer_host` — (auto) 경로가 이 컴퓨터 스피커가 있으면
  그쪽, 아니면 믹서 · 기본 No).
- **Volume — 베어메탈에만** (§host-vol · 2026-12-25 사용자): 어플라이언스는 카드를 0 dB 로 두므로 (§alsa-unity) 소리를 줄일 것이 아무것도 없다.
  창으로 도는 박스 실행기는 데스크톱의 볼륨이 그 일을 하므로 항목 · 핫키 · 이득이 모두 없다 (`host_vol_ours()` — 화면 백엔드가 답한다:
  drm.c = 예 · sdl_fb.c = 아니오).  **컴퓨터의 값** (`manager/hosts/<id>.ini` `[audio] volume · muted` · 모든 머신 공통 · 바로 적용) —
  Main ▶ Host Audio ▶ Volume · Manager ▶ This Computer Only ▶ Volume · 핫키 (§3.7) · 키보드의 볼륨 · 음소거 키 (host/evdev.c · 게스트에는 안 감).
  바꾸는 동안 화면 아래 가운데에 볼륨 바가 뜬다 (`ui_volbar_*` · 마지막 변경 1.5 초 뒤 사라짐 · 게스트는 멈추지 않고 모른다) · 누르고 있으면 초당 열 걸음.
  5 % 걸음 · 이득 = 제곱 (50 % = −12 dB) · 기본 50 % (어림값 — 실기에서 맞춘다).  스피커로 나가는 마지막 자리 (guest/sound/audio.c) 에만
  곱하므로 녹화 · 게스트 믹서 · 경보음은 그대로다.  호스트 PC 스피커 (Host PIT 경로) 는 톤만 내는 장치라 음량이 없다.

### 3.3.1 ROM File (2026-11-18 사용자)
롬은 앱에 동봉할 수 없으므로 롬이 필요한 장치는 사용자가 Picker 로 고른다.  카탈로그 폼에서 그런 장치 아래에
`ROM File [파일 이름]` 행 (`DV_ROM_FIRST + 슬롯`): MT-32 · CM-32L 계열 · SC-55 계열 · AWE32/64 는 늘, 비디오
카드는 슬롯마다 Video BIOS = Card ROM 일 때만.  Enter = Picker (`PICKER_FILTER_ROM` = .rom .bin .raw .vbi
.awd .ami .bio · `0402.001` 꼴) — 결과 볼륨 참조는 SETUP.INI `[roms] <장치 이름> = <ref>` (장치별 — 카드를 바꾸면 그 카드의
것).  로더는 `setup_rom_host_path` → `fs_ref_host_path` (커널 마운트를 런 내내 잡아 둠) 로 호스트 경로를 얻어 읽는다:
MT-32 · SC-55 = 고른 파일의 폴더에서 세트 · AWE = 그 파일 · 비디오 = 그 파일 (55 AA 확인 · 64 KB 로 0 채움).  고른
것이 먼저이고 그다음 환경 변수 · 자산 폴더 `MIDI/ROMS` · 개발 트리.  시스템 BIOS 롬 = Machine ▶ Board & BIOS (§1).

**§rom-ask — 롬 없이 넘어가지 않는다 (2027-01-02 사용자).**
- 롬이 필요해지는 선택 (Award 보드 · Machine Class · 카드 · Video BIOS ▶ Card ROM) 은 그 자리에서 Picker 를 연다 (둘 이상이면 차례로).
  취소하면 그 선택 전체가 고르기 전으로 돌아간다.  지우는 단추는 없다.  다음 롬은 방금 고른 폴더에서 연다.
- 틀린 파일은 말하고 Picker 를 그대로 둔다: 시스템 BIOS = 64 · 128 · 256 KB, 비디오 = 55 AA, AWE = 1 MB.
- 이미 롬이 없는 설정 (옛 것 · 손으로 쓴 SETUP.INI) 은 `(missing)` 으로 보이고, Save 가 보드 · 비디오 롬을 묻는다 — 취소하면 저장하지 않는다.
  소리 롬은 `(auto)` (자산 폴더에서 찾음) 라 저장을 막지 않는다.
- 롬이 든 빌드 (개발 PC · 시험 USB) 에만 «Use Built-in ROM» 단추와 `(built in)` 값이 나온다 — 배포판에는 없다.

### 3.3.2 Network Configuration (2026-11-18 사용자)
NIC 슬롯 + 연결 방식:
- **Connection** (`nic1_backend`): NAT / Bridge (auto) / Bridge: <인터페이스> (`/sys/class/net`, lo 제외).
- **IPX Tunnel** (`nic1_ipx_tunnel`): Off / Server (port 213) / Server on port… / Connect to… (host[:port]) — Bridge 면
  «(off - Bridge)» 이고 고르면 이유 모달 (net_demux 가 둘을 같이 안 띄움).
- **MAC Address** (`nic1_mac`): (auto) / Enter… (xx:xx:xx:xx:xx:xx 검사) + 카드가 실제로 쓰는 주소 (읽기 전용).
- 입력은 `ui_modal_input` (US 배열 전부 · Shift 로 대문자와 기호 — 2026-12-30; 대문자로만 저장하는 이름은 `ui_modal_input_upper`).  저장 값은 백엔드가 읽는 문자열 그대로.

### 3.4 Display — 게스트 장치만
Devices ▶ Display Configuration = 비디오 카드 (+ 옵션) · 3D 애드온 (Voodoo 1/2 + 옵션) · 출력 단자 (`Monitor` 행).  CRT · AA ·
Stretch 같은 화면 렌더는 게스트 장치가 아니라 호스트 쪽이라 Main 의 **Host Displays** 에 있다.  게스트 출력 ↔ 호스트 모니터
연결은 Host Displays 가 소유한다 (§3.5) — 게스트 Display 페이지는 카드 출력이 어느 게스트 모니터 (Monitor-1/-2) 에
연결됐는지만 고른다.  배정된 모니터가 이 컴퓨터에 없으면 첫 모니터로.
- **Monitor Model** (2026-12-06 사용자 · §mon-model): 카드의 Monitor 행 밑 — 그 카드가 연결된 게스트 모니터가 무슨 모니터인가 (DDC 로 OS 에
  알리는 EDID).  값 = «17" LCD 1280x1024» 꼴 (≤ 17 자) · 목록은 연도를 붙임 · 그 다음 «14" VGA (no DDC)» · «Host Monitor (패널 이름)» (§host-mon: 그 게스트 모니터가 보이는 호스트 모니터를 카드에 맞춰 · 값 «Host Monitor» · 없으면 «(none here)») · 파일이면 «File: 이름» · 맨 끝 «EDID File...» = Picker (필터 EDID = .bin .edid .dat .raw · 현재 파일에서 열림 · «Clear EDID File» = 기본 모델, Monitor-2 는 Monitor-1 과 같게).  고른 파일은 볼륨 참조 (`meta:/…`) 로 저장 — 예전 ini 의 맨 경로는 머신 폴더 기준으로 계속 읽는다.
  표 · 키 = [DESIGN-DEVICE-OPTIONS.md](../device/DESIGN-DEVICE-OPTIONS.md) §1.3.

### 3.5 여러 모니터 (2026-11-16 · 11-18 사용자 · 런타임 = [DESIGN-DUAL-HEAD.md](../device/DESIGN-DUAL-HEAD.md))

게스트에 모니터가 둘 이상일 수 있다 — DOS 디버깅의 MDA + VGA (SoftICE), Win98 의 PCI 카드 두 장, Voodoo 1/2 를
패스스루 대신 따로 물린 모니터.

- **게스트 쪽: 이름 붙은 게스트 모니터 둘 — Monitor-1 · Monitor-2.**  Devices ▶ Display Configuration 의 비디오 카드 아래
  `Monitor [Monitor-1 / Monitor-2]` — 장치 이름이 아니라 정의된 이름으로 연결.  당시 카드에 출력이 여럿이면 궁극적으로 출력마다 이 행.
- **호스트 쪽: 고정 지정이 아니라 «선호 + 폴백».**  Main ▶ Host Displays = 게스트 모니터마다 «이 컴퓨터의 어느 모니터인가»
  (Guest Monitor-1 = (auto) / 모니터 목록 · Guest Monitor-2 = (none) / (auto) / 목록 · 기본 (auto) 12-31) + 그 아래 `▶ Settings` (Stretch · Scale Cap ·
  AA · CRT · Scanline · RGB Mask — 모니터마다 · (none) 이어도 — Switch Guest Monitor 핫키 · 데스크톱 창의 둘째 창이 쓴다) +
  **Policies** (읽기 전용 — 값은 Manager, §4.1 · §4.2): Log on Spare Monitors · GPU Rendering (`gpu_postfx` — 환경 `POSTFX_GL` 이 이김) · Pause Dimming.
  (auto) 의 풀이 = 컴퓨터 층의 선택 → 연결된 호스트 모니터를 안정된 순서로 1 번부터.  머신 폴더가 USB 로 다른 컴퓨터에 가도 화면은 늘 나온다.
- **모자라면** 게스트 모니터 1 은 반드시 보이고, 나머지는 «표시 안 됨» (핫키 Switch Guest Monitor 로 1 과 바꿔 보기) — 게스트
  쪽에는 계속 «연결된» 모니터라 게스트 설정 (Win98 배치 등) 이 컴퓨터마다 흔들리지 않는다.
- 저장: SETUP.INI `[monitor1]` · `[monitor2]` (host · stretch_mode · scale_cap · anti_aliasing · crt_effect · crt_scanline ·
  crt_mask) · `[display] video_monitor`.
- **나머지 호스트 모니터** (2026-11-18 사용자 · `src/host/drm_spare.c`): GPU 장치에서 게스트 출력을 세운 직후, 게스트에
  주지 않은 출력마다 **Log on Spare Monitors** (기본 켬) 면 Host Log 콘솔 (`render/logcon.c` — Terminus 8x16 … 16x32 중 그 모니터에서
  줄 높이가 5.5 mm 에 가장 가까운 크기 (EDID 의 가로 mm · 없으면 96 dpi) · 없는 글자는 Unifont · 검은 바탕에 회색, 로그 출처별 색은 Host Log 앱과 같음 · 위부터 채우고 차면 스크롤 · 긴 줄은 접음 · 초당 최대 20 번
  · 맨 아래 줄 = 디버그 콘솔의 `>` 줄, 닫혀 있으면 흐리게 여는 키만 — 콘솔을 열면 주 화면도 이 화면이 된다 (2026-12-30 사용자 · DEBUG-INFRA §4)),
  끄면 그 CRTC 를 끈다 (신호 없음 → 모니터 절전).  다른 게스트 모니터의 host 선택이 가리키는 출력 · CRTC 가 모자란 출력도 끈다.
- ★§mon-follow **모니터 대피** (2026-12-30 · 사용자 요청 · 베어메탈 전용 · `src/host/drm_follow.c` + `drm.c output_move`): 화면은 꽂혀 있는 모니터를 따라간다.
  | 일어난 일 | 화면 |
  |---|---|
  | 쓰던 모니터가 빠짐 (2 초 이어지면) | 연결된 다른 모니터로 옮긴다 (그 모니터의 로그 화면은 비켜 준다 · 게스트 Monitor 2 가 쓰는 것은 피함) |
  | 게스트 Monitor 2 의 모니터가 빠짐 · 시작할 때 없음 | 1 이 안 쓰는 연결된 모니터에 나온다 (로그 화면보다 먼저) · 없으면 표시 안 됨 · 제 모니터가 오면 되돌아간다 (`head2_conn`) |
  | 1 의 모니터 없이 시작 | 연결된 첫 모니터 — Monitor 2 가 고른 것은 피함 (`display_pref_fallback`) |
  | 원래 모니터를 다시 꽂음 | 되돌아간다 — 대피 중에 게스트를 다시 시작했어도 (`OSA_SCREEN_HOME`) |
  | 하나도 안 남음 | 머신은 계속 돈다 · 아무 모니터나 꽂으면 나온다 |
  | 모니터 없이 켬 | 기다렸다가 꽂으면 시작한다 |
  | 다른 모니터만 꽂거나 뺌 | 로그 화면만 다시 배치한다 |

  저장된 설정은 안 바꾼다.  같은 그래픽 카드 안에서만 옮긴다.  Manager 도 같다.  노브 `MON_FOLLOW=0` = 끔 ·
  `MON_FOLLOW_TEST="20:Virtual-1=off,35:Virtual-1=on"` = 손 없이 뽑고 꽂기 (초:출력=on|off|detect).
  확인 = QEMU virtio-gpu 출력 둘 (`QEMU_GPU=virtio2` 그림까지 · GPU 합성은 `virtio2gl` 로그와 첫 출력의 그림).  실물 (amdgpu) = 한 모니터 머신에서 케이블을 뽑아 확인 (2026-12-30 사용자).
  게스트 모니터 둘 = `QEMU_OUTPUTS=3` 에서 비디오 카드 둘 머신으로 시작 · 빼기 · 꽂기 확인 (실물은 아직).
- 열린 안 (구현 안 됨): **컴퓨터별 배치 기억** — 연결된 모니터들의 EDID 조합을 열쇠로 VM 안에 배치 표를 두면, 알던 컴퓨터로
  돌아왔을 때 그 배치가 돌아온다 (처음 보는 조합 = Auto).

### 3.6 Main ▶ Execution Engine (2026-11-16 사용자와 정리)

실행 노브 (`CPU` · `JIT_PACE` · `JIT_PACE_MAX_MHZ/MIN_MHZ` · `JIT_RING0` · 콘솔 `ff`) 를 Setup 에 올리면서 **서로 다른 두 축을
한 이름으로 부르지 않는다**:

| 축 | 빨라지는 것 | 게스트 시계 | 타이머로 기다리는 곳 (로딩 대기 · 컷신 · 매크로) | CPU 로 꽉 찬 곳 |
|---|---|---|---|---|
| **CPU Speed** (Real-time / Max = `JIT_PACE` 4 / 5 · 1/2 … 1/64 = 느린 CPU) | 게스트가 보는 CPU 클럭 | 벽시계 그대로 | 안 빨라진다 | 호스트 한계까지 |
| **Fast Forward ×N** (콘솔 `ff`, DESIGN-PACER §10) | 게스트 시간 자체 | 벽시계의 N 배 | N 배 빨라진다 | 그 이상은 못 빨라진다 |

- 이름 (사용자 11-16): **Fast Forward** (한국어 문서 «빨리 감기»).  «Turbo» 는 쓰지 않는다 — 90 년대 PC 의 터보 버튼
  (끄면 느려지는 실기 기능) 을 머신 기능으로 에뮬할 자리와 부딪힌다.  «가속» 은 CPU Speed = Max 와 구별이 안 된다.
- 쓰임 (사용자): 옛 프로그램의 로딩 · 대기 · 게임의 로딩 · 매크로 작업을 몇 배 빠르게.  실사용에서 라이브로 바꿀 일이
  가장 많은 항목 중 하나.
- **정의 (사용자 11-16)**: ×N = 페이서가 따르는 벽시계를 N 배로 돌린다.  앞서면 기다리므로 N 이 상한이다.  max
  모드는 클럭 ≈ 호스트 처리량이라 클럭을 ÷ N 한다 (조정기도 처리량 ÷ N 을 겨눈다).  실시간 모드는 클럭이 모델 그대로이고
  호스트가 N 배를 못 내면 탕감이 메운다.  어느 쪽이든 게스트가 보는 CPU = min(모델, 처리량 ÷ N), 시간은 N 배.
  배율 = **×2 / ×4 / ×8**.  그래서 DOS `CHOICE` 같은 폴링 대기 (EMM386 V86 · BIOS 호출 — JIT 처리량이 PII-300 의 0.64 배) 도 준다.
  Win98 부팅 → 로그온 창 ≈ 10 s 는 어느 축으로도 안 준다 (차가운 번역 · 탕감) · Doom2 timedemo (CPU 꽉) 는 max 7.5 s 가 상한.
- 대가 (DESIGN-PACER §10.2–10.4): 소리 · 화면 프레임은 벽시계라 건너뛴다 · 더블클릭이 잘 안 된다 · 게스트 시계가 앞서 간다 · ff 중
  게스트는 CPU 가 느려졌다고 본다 (fps 를 재면 1/N).

**페이지** (`FORM_MAIN_EXEC` · SETUP.INI `[execution]`):

| 행 | 값 | 성질 |
|---|---|---|
| Engine | (auto (JIT)) 또는 (auto (Hybrid)) / JIT (Translated) / Host CPU (Direct) / Hybrid (Host CPU + JIT) | **라이브** (§engine-live) · `engine` (`auto`·`jit`·`hv`·`hybrid`) · Hybrid «켜기» 는 Hybrid 로 부팅한 판만 라이브 (계측 썽크 · 페이서가 부팅 때 정해진다 — 아니면 «다음 부팅부터» 모달 · DESIGN-HYBRID §3.0) · 부팅 때 환경 `CPU=` 가 이긴다 · 콘솔 `engine [jit\|hv]` · JIT_BUDGET · perm-HV · TEST_ENGINE · markverify · JIT_RECORD/REPLAY 판은 거절 (모달에 까닭) · 엔진 바꾸기는 Setup · 퀵 메뉴 · 핫키가 한 함수 (`engine_apply`) |
| `  CPU Speed` | (auto (Max)) 또는 (auto (Real-time)) / Max / Real-time / 1/2 … 1/64 («1/4 (75 MHz)» — 그 머신 클럭의 분수 · §cpu-slow · 2026-12-19 사용자 · DESIGN-PACER §11.1) | **JIT 엔진의 하위 행** (DESIGN-HYBRID D1) — Engine 이 JIT · (auto (JIT)) 일 때만 들여 써 보인다 · **라이브** · `cpu_speed` · 부팅 때 환경 `JIT_PACE` 가 이긴다 |
| `  Hypervisor APIC` | (auto (On)) / On / Off | **윈도우 박스 러너만** (리눅스는 숨김 — `SPLIT_IRQCHIP`) · 로컬 APIC 머신에서 Engine 이 JIT 아닐 때 들여 써 보인다 · **부팅 행** (파티션을 만들 때 정함) · `[execution] hv_apic` · On = 하이퍼바이저의 xAPIC (§whpx-split) · XP 등 32 비트 NT 는 Off (TPR 쓰기가 느려짐 — DESIGN-WINDOWS-PORT · 사용자 12-15) · 환경 `WHPX_SPLIT=0\|1` 이 이긴다 |
| Fast Forward | Off / ×2 / ×4 / ×8 | **라이브** · 켜짐/꺼짐은 저장 안 함 (부팅마다 Off · §5 의 예외) · ×N 을 고르면 그 배율이 `ff_rate` (기본 4) 로 저장 — 핫키 · 콘솔 `ff` 가 쓰는 배율 |

- (2026-11-18 사용자) «Running On» (Engine 과 중복) · «Fast Forward Rate» (On/Off 와 나눌 까닭 없음) · «Fast Forward
  Hotkey» 거울 (핫키는 Tools ▶ Hotkey Bindings 한 곳) 행은 두지 않는다.
- 핫키로 켜고 끄면 토스트 «Fast Forward x4» / «Fast Forward off».  콘솔: `ff` (마지막 배율로 토글) · `ff 2|4|8|off`.
- 요청은 Setup · 핫키 · 콘솔이 하고 적용은 vCPU 가 다음 페이서 자리에서 (`gt_ff_apply`, 로그 `[fast-forward]` · `[cpu-speed]`).
- **HV 엔진의 Fast Forward** (사용자: «원리적으로 안 될 이유가 없다»).  G 를 읽는 장치 (PIT · RTC · APIC 타이머 · ACPI PM ·
  귀선) 는 in-kernel irqchip 없이 전부 우리 것이라, 장부가 아닌 판에선 `guest_now()` = `base + N·(tsc_now − t0)` (`gtime.h` ·
  매개변수 묶음을 통째로 바꿔 끼움 · 켜기 · 끄기에서 G 연속) 이고 타이머 바퀴는 GUEST 도메인의 대기를 ÷N (`gtime_to_host_delta`).
  **게스트 TSC 는 그대로** — CPU 는 벽시계로 제 속도이므로 게스트 시간 1 초당 TSC 는 1/N, 곧 장부 판과 같은 «게스트에겐
  CPU 가 1/N» 이다.  같은 길이 페이서 없는 JIT (`JIT_PACE` 0 · 1) 에도 걸린다.  측정 (msdoskr trio64 bench · `CPU=HV_ONLY` ·
  CHOICE 20 s): 끔 19.79 · ×2 10.20 · ×4 4.78 · ×8 2.50 s.
- CPU Speed 는 HV 에서 의미가 없다 (페이서가 없다) — 행은 «고른» 엔진이 JIT 일 때만 보인다.  지금 도는 엔진이 아직 HV · Hybrid 여도
  (다음 시작에 쓸 머신 클래스를 바꾼 경우) 값을 고를 수 있고 저장된다 (§next-start · 2027-01-02 사용자).  MHz 도 고른 CPU 기준.  엔진도 이
  판에서 못 바꾸면 까닭을 알리되 저장은 한다.  `JIT_PACE` 2 · 3 (옛 페이서 · 검사만) 판은 CPU Speed · Fast Forward 둘 다 «n/a» · 고르면 이유 모달.

### 3.7 Tools ▶ Hotkey Bindings — 분류별 하위 페이지 (2026-11-16 · 11-18 사용자)

라이브 변경 대상 대부분이 핫키 대상이다 (사용자).  동작 목록은 **한 표** — `src/driver/hotkey.c` 의 `hotkey_actions[]`
(INI 키 · 이름 · 도움말 · 분류 · 51 개) — 이고, Setup 페이지 (`build_hotkey_forms`) · Manager ▶ Settings · SETUP.INI `[hotkeys]` ·
`input_router` 분기가 모두 그것을 따른다.  페이지의 소제목 · 들여 쓴 이름 = `hotkey.c` `hotkey_rows` (그 설정이 사는 Setup
페이지의 소제목 그대로).  Hotkey Bindings 루트 = 분류별 `▶` 페이지만:

| 분류 (페이지 이름) | 동작 (INI 키) |
|---|---|
| General | Open Menu (`menu`, 기본 Ctrl+Alt+Pause) · Open Setup (`setup`, 기본 Ctrl+Alt+S) · Open Debug Console (`debug_console`, 기본 Ctrl+Alt+B) · Pause / Resume (`pause`) · Power Off (`power_off`, 기본 Ctrl+Alt+End — **디버그 빌드에만**) · 베어메탈에만: Volume Up / Down (`volume_up` · `volume_down`, 기본 Ctrl+Alt+↑ / ↓) · Mute On/Off (`volume_mute`) · Switch Machine (`switch_machine`, 기본 Ctrl+Alt+Home — [DESIGN-MULTI-MACHINE.md](DESIGN-MULTI-MACHINE.md) §3 · Manager ▶ Settings 에만 · `(none)` 없음) — Setup · Manager 화면에서도 듣는다 |
| Snapshot, Screenshot & Video | 소제목 셋 — Snapshot: `snapshot_mgr` · `quick_save` · `quick_load` / Screenshot: `take_shot` · `open_gallery` / Video Capture: `video_capture` · `open_video_folder` — Tools 의 Snapshots · Screenshots · Video Capture 페이지와 같은 묶음 (2026-11-22 사용자) |
| Inspection Tools | `open_hostlog` · `open_exec` · `open_memview` |
| Input & Output Macro | Open Macro Editor (`macro_app`, 기본 바인딩 없음) — 게스트에서 바로 매크로 앱 (§11) · Stop / Resume Macros (`macro_stop`, 기본 바인딩 없음) — 매크로 킬 스위치 ([DESIGN-MACRO.md](DESIGN-MACRO.md) §7) (입력 녹화는 매크로 편집기의 Insert ▶ Record Input — [DESIGN-MACRO.md](DESIGN-MACRO.md) §11.14) |
| Performance & Fast Forward | **Performance Menu** (`perf_menu`, 기본 Ctrl+Alt+P) · Execution Engine: `engine_jit` · `cpu_speed` (들여 씀) · `engine_hv` · `engine_hybrid` · Fast Forward: `fast_forward` (마지막 배율로 토글) · `ff_x1` · `ff_x2` · `ff_x4` · `ff_x8` |
| Display Scaling & Effects | **Display Menu** (`menu_display`) · Scaling: `stretch` · `scale_cap` · `aa` · Effects: `crt` · `scanline` · `rgb_mask` · Guest Monitors: `switch_monitor` |
| Floppy & CD Media | **Media Menu** (`media_menu`, 기본 Ctrl+Alt+M) · Change Disc: `media_cd1..4` · `media_fda/b` (그 드라이브의 Picker 직행) · Eject Disc: `eject_cd1..4` · `eject_fda/b` |
| Windowed Mode | 박스 모드 (데스크톱 창) 에서만 — Full Screen On/Off (`fullscreen`, 기본 Ctrl+Alt+F) · Release Mouse / Key Grab (`mouse_release`, 기본 Ctrl+Alt+G) (2026-12-08 사용자: 따로 묶음) · 마우스와 키보드 독점은 한 몸 — 창 클릭이나 핫키로 함께 잡고, 핫키나 포커스를 잃으면 함께 놓는다 (2026-12-19 사용자 · `host/sdl_fb.c` §kbd-grab) |

- (2026-11-18 사용자) **고정 핫키는 없다.**  메뉴의 Ctrl+Alt+Pause 도 설치 기본값일 뿐 바꾸거나 풀 수 있다 (Pause 없는 키보드 ·
  회복 경로는 POST 중 Del).  Power Off (§quit-chord) 는 **디버그 빌드에만** 있다 (사용자: 하던 작업이 다 날아가는 리스크가 크다) —
  제품 빌드엔 행도 기본값도 분기도 없다.  기본값 = 위 표에 적은 것 (`hotkey_default_binding`) · 나머지는 미지정.
- INI 키 이름이 바뀐 것은 옛 파일의 뜻을 지키려고다: `open_setup` → `setup` · `open_console` → `debug_console` (옛 «open_console =
  none» 은 «고정 B 말고는 없음» 이란 뜻이라 새 규칙으로 읽으면 콘솔을 풀어 버린다) · `menu_perf` → `perf_menu` · `menu_media` →
  `media_menu` (기본 키를 얻을 때 · 옛 이름의 «none» 은 버리고 실제 chord 는 지킴 — `hotkey_action_from_ini`).
- **CD n** = IDE 순서 (PM · PS · SM · SS) 로 센 n 번째 CD-ROM 드라이브 — IDE 자리 이름이 아니라 번호 (사용자: Primary Slave ·
  Secondary Master 가 CD 면 CD 1 · CD 2).
- **퀵 메뉴** (`ui_request_quick_menu` · ui.c `qmenu_build`): 메뉴 핫키의 메뉴와 같은 상자를 게스트 위에 띄운다 —
  사용자: 핫키 여러 개를 외우는 것보다 쉽다.  열 때마다 지금 값으로 다시 만든다.
  - Performance = Engine (JIT · HV · Hybrid) · Fast Forward (Off · x2 · x4 · x8) · CPU Speed (Engine 이 JIT 이고 이 판에서 쓸 수 있을 때만 ·
    여덟 값을 세로로 늘어놓으면 640x350 게임 화면에 안 들어가 **한 줄** «◄ 1/4 (75 MHz) ►» — ←/→ 로 고르고 Enter 로 적용 · → 가 빠른 쪽) —
    지금 값 앞에 점.  커서는 **Fast Forward 의 지금 값** 에서 시작한다 (Engine 이 맨 위지만 바꿀 일이 드물다 — 사용자 11-22).
  - Display = Stretch Mode (Integer · Fit · Stretch) · Effects (Anti-aliasing · CRT Effect · Scanline · RGB Mask — 값은 오른쪽,
    Enter 마다 다음 값).
  - Media = Change (드라이브마다 한 줄, 오른쪽에 이미지 파일 이름 또는 (empty) · CD 는 (auto) / (none) · Enter = 그 드라이브의 Picker) · Eject (디스크가
    든 드라이브만).
  - Enter = 적용하고 게스트로 (토스트로 새 값) · Esc = 바꾸지 않고 게스트로.  값은 Setup · 값 핫키와 같은 길
    (`ui_setup_quick_set` → `pending_touched`) 이라 즉시 저장된다.
- 직행 진입 (`ui_request_setup_open` · `ui_request_inspect` · `ui_request_media_picker`): 메뉴 없이 게스트에서 바로 열고,
  Esc 는 게스트로 돌아간다 (메뉴 · Setup 경유로 연 경우는 한 단계 위로).  Media 메뉴 · 핫키의 Picker 는
  Setup 화면 없이 멈춘 게스트 위에 상자만 뜬다 (2026-12-19 사용자 · §picker-overlay — 코드로는 Setup 모드지만 그리기는 메뉴
  상자와 같은 `LAYER_OVERLAY`).  닫히면 게스트로.  게스트 화면이 상자 (639×304) 보다 작으면 캔버스를 상자 크기로 키우고
  게스트를 가운데 둔다 (`render/compositor.c`).  Setup 안의 행에서 연 Picker 는 Setup 위에 뜬다 (그대로).
- 값을 바꾸는 핫키 (Display · CPU Speed · Eject) 는 Setup 편집과 같은 길 (`ui_setup_hotkey_apply` → `pending_touched`) 이라
  라이브 항목처럼 즉시 저장된다.  누를 때마다 토스트로 새 값 (예 «Stretch: Fit» · «CD 1: already empty»).
- ★입력 라우터 스냅샷 블록은 `HOTKEY_ACTION_COUNT` 를 따라 크기가 바뀐다 — 크기가 다른 블록은 버리고 (UI 순간 상태뿐 —
  게스트 상태 아님) chord 에지를 새 부팅처럼 다시 건다 (안 그러면 동작을 더할 때마다 그 전 스냅샷이 전부 거절된다).
- 시험: `prun ctrlalt <키>` (바인딩은 머신 폴더 SETUP.INI `[hotkeys]` · `OSA_KEEP=1`) · 하니스 `prun ui` 는 Ctrl+Alt+Pause 를 넣는다.

### 3.8 Main ▶ Host USB · Devices ▶ PS/2 Configuration (2026-11-18 사용자)

- Main ▶ **Host USB** (Devices 의 USB Configuration 과 이름이 겹치지 않게 · Host Displays / Host Audio 와 나란히):
  **USB Device Defaults** (전체 화면 앱, 장치마다 Shown · Hidden — DESIGN-P4-CLASS §usb-list) · Storage (USB Storage Auto-mount · Allow Floppy / CD-ROM Conversion) · **Input**: USB Keyboard as PS/2 · USB Mouse as PS/2
  [Yes/No] (`[input] usb_keyboard_ps2 / usb_mouse_ps2`, 기본 Yes — Yes 일 때만 PS/2 의 호스트 쪽으로 USB 장치를 고를 수 있고
  (auto) 도 USB 장치를 쓴다 · No 로 게스트 키보드가 없어지면 USB 포트를 줄지 묻는다) · Printer (Allow Printer Conversion).
- **Devices ▶ PS/2 Configuration**: Host Keyboard · Host Mouse (`[input] keyboard / mouse` = `vvvv:pppp:<이름>`,
  "" = (auto) — 이벤트 번호는 부팅마다 바뀌어 쓰지 않는다) · Mouse Speed ((auto) = **Host Pointer** §mouse-host — libinput 기본 가속 곡선을 거친
  «화면 픽셀» 을 게스트 그림이 화면에 그려지는 크기로 나눠 게스트 픽셀로 · QEMU 창처럼 · 12-15 사용자 ·
  나머지는 §mouse-dpi 게스트 cpi: 같음 · 1/2 · 1/4 · Period = 게스트가 E8 로 고른 값; 환경 `MOUSE_DPI_GUEST` (`host` 포함) 가 이김 ·
  ★live — 고르는 즉시 적용·기록, 12-15 사용자) · Pointer Speed (`pointer_speed` — libinput speed −1.0 … +1.0 을 0.25 단위로 ·
  (auto) = 0 · 환경 `MOUSE_POINTER_SPEED`) · Mouse Acceleration (`mouse_accel` — (auto) = Off = libinput «flat» (속도와 무관한
  한 배율 1 + speed) · On = libinput «adaptive» · 환경 `MOUSE_POINTER_ACCEL=0|1`) — 둘 다 Host Pointer 에만 · ★live · 12-15 사용자
  (가속 켠 판을 써 보고 «빠를 때 맞춘 손이 느릴 때 어긋나 클릭마다 고쳐 가게 된다» → 기본 Off) · Report Rate (`mouse_rate`).
- 목록 · 판정은 `host/input_enum.c` 한 곳.  ★**게스트가 못 보는 것과 호스트가 못 보는 것은 다르다** (사용자 11-18):
  evdev 백엔드는 장치를 전부 잡고 (콘솔로 새지 않게) **전부 이 앱의 입력** — 핫키 · 메뉴 · Setup — 으로 쓰며, 규칙을
  통과한 것만 게스트에도 보낸다 (키보드: `kbd_dev_set_host_only` — 키 상태 · 콜백은 돌고 게스트 스캔코드 큐에만 안 넣음 ·
  마우스: 호스트 UI 가 떠 있을 때만 커서).  그래서 어떤 선택도 Setup 으로 돌아오는 길을 막지 못한다.  전원 버튼은 늘 게스트로.
- dev-box (SDL) 는 창 하나가 입력이라 선택이 적용되지 않고, 보통 `/dev/input` 을 못 읽어 목록이 (auto) 뿐이다.

### 3.8.1 Devices ▶ USB Configuration (2026-11-27 사용자 · §usb-cfg)
Machine ▶ Integrated Peripherals ▶ Onboard USB 가 Enabled 일 때만 Devices 에 생긴다 (두 층 — 컨트롤러는 Machine, 거기 꽂는 것은 Devices).
`USB Port N` = (none) · Keyboard · Mouse · Storage · Host USB Device / 그 아래 `Source` = (auto) · 이름 (Storage 는 IDE 하드 디스크와 같은 Source) — 두 층 (2026-12-27 사용자 · §usb-two).
(none) 이면 Source 행이 접히고, 포트 사이에 빈 줄은 없다 (보드 / USB 2.0 카드 두 묶음 사이만).
포트 수 = 보드 (`setup_usb_ports` — PIIX3 둘 · ICH2 넷: `USB Port 3/4` = USB #2).  보드에 없는 포트의 값은 파일에 남되 아무것도 안 꽂힌다.
한 호스트 장치는 한 게스트 장치로: PS/2 · 다른 포트가 이름으로 고른 장치는 목록에서 빠지고, (auto) 는 역할마다 한 곳 (§in-sink).
기본 연결 = 키보드 · 마우스는 PS/2 · USB 포트는 전부 Host USB Device / (auto) (2026-12-27 사용자).  정본 DESIGN-P4-CLASS §3 U7.

### 3.8.2 Devices ▶ Host Connection (2026-12-02 사용자 · §v4)
Machine ▶ Board & BIOS ▶ Paravirtual Devices ▶ IVSHMEM 이 Enabled 일 때만 생긴다 (VirtIO 스위치와 따로 — virtio 장치가 아니고 PCI 칸을 차지한다).
소제목 `IVSHMEM (Shared Memory)` 아래 `Mode [Plain / Doorbell]` · Plain 이면 `Size [1–1024 MB]` · `Shared Memory [이름]` (Enter = 글자 입력 ·
한 낱말 · `/` 없음) · Doorbell 이면 `Server Socket [경로]` (Enter = 글자 입력 · `/` 로 시작 · 길면 «...» + 끝) · `Vectors [1–64]`.  전부 재부팅 항목.
꺼도 세부 값은 남는다 — ini `[ports] ivshmem = on` · `ivshmem_mode = doorbell` · `ivshmem_size` · `ivshmem_name` · `ivshmem_server` ·
`ivshmem_vectors` (각각 기본값이 아닐 때만 씀).  나중의 virtio-vsock · virtio-console 도 이 페이지 (VirtIO 스위치를 따름).

### 3.9 Boot ▶ POST Screen (2026-11-18 사용자)
`POST Screen Style [Award]` (지금은 하나 — 스타일이 늘면 여기) + `▶ Settings` (Award POST Settings): Resolution · Logo ·
Cert Mark · With a Period BIOS.  Logo `[(auto) | (none) | BMP File...]` — (auto) = 설치 폴더 `boot/ASSETS/LOGO.BMP` 를 직접
읽음 (ini 값 `auto` · 머신마다 사본을 두지 않음 — 업데이트가 모든 머신에 닿는다 · 2026-12-20 사용자).  그림 파일은 Picker (`PICKER_FILTER_IMAGE` = .bmp) → SETUP.INI `[boot] post_logo_image /
post_mark_image` (`bmp_load_ref`).  마크의 기본은 (none) (2026-12-20 사용자), 빈 값 = **(none)** (안 그림).  Picker 의
«Remove Image» 가 (none) 으로.  키 이름이 `post_logo` 가 아닌 것은 옛 빈 값이 «기본 그림» 이었기 때문 — 새 뜻 (none) 으로 안 읽히게.
- (2026-11-24 사용자) **With a Period BIOS** `[Hide | Show]` (기본 Hide · SETUP.INI `[boot] post_with_period_bios`) — 실 BIOS
  (`MACHINE_ROM_PERIOD_AWARD`) 를 싣는 머신은 그 BIOS 가 제 POST 를 내므로 우리 POST 는 중복 → 기본은 안 그린다 (메모리 세기 ·
  dwell 도 없음 · 장치 초기화는 그대로).  그리기 여부는 한 함수 `ui_boot_hidden()` — Manager · Setup-only · Award 아닌 스타일 ·
  이 옵션.  Show 일 때 머리줄 = «OS Adapter v0.7, Booting <ROM 이름>» — 이 화면은 BIOS 가 아니라 실 BIOS 앞의 앱 화면이라
  «Modular BIOS · Powered by SeaBIOS» 는 거짓.  ROM 이름은 이미지에서 «Award Modular BIOS v…» 를 찾아 (`bios_period_rom_name`,
  vli486sv2g = v4.51G) · 못 찾으면 (p65up5 = 압축 ROM · 모르는 ROM) «Booting the board's own BIOS».  SeaBIOS 머신은 그대로.
- (§post-chipset) 칩셋 줄 · 바닥 BIOS ID 줄은 머신 칩셋에서: i440FX = «Intel 440FX PCIset (Virtual)» · `-i440FX,PIIX3-` ·
  SiS 471 = 칩셋 줄 비움 (실 486 Award 4.51G 는 그 줄에 보드 BIOS ID «#401A0-0402-1» — 86Box vli486sv2g) · `-SIS-85C471-`
  (실 ROM «11/19/97-SIS-85C471-I486SV2GC-00» 꼴).
- **Resolution 기본 = 640x350 (EGA)**: 실 Award v4.51PG (p65up5 + 실 VBIOS · `MODESET_DUMP`) 의 POST 본 화면은 EGA 모드 10h
  그래픽, 8x14 칸 80x25 + Energy Star 로고 (그 뒤 시스템 구성 표 · PCI 목록은 720x400 텍스트).  그래서 우리 POST 를 8x14
  (`vgafont14`) 칸으로 그린다 (ui_boot.c `boot_str` · `g_cw/g_ch`).  720x400 (VGA text) 이 다른 선택지.

## 4. Setup 은 VM 마다, OS Adapter 전체는 Manager

Setup 은 VM (머신 폴더) 마다 있고 **그 VM 에만** 영향을 준다 — Main 의 OS Adapter Settings 도 그 VM 의 값이다.
OS Adapter 전체 설정은 **OS Adapter Manager** ([DESIGN-INSTALL-LAYOUT.md](../platform/DESIGN-INSTALL-LAYOUT.md)) 가 맡는다:

- **Manager**: 머신 목록 (추가 · 이름 · 클론 · 삭제 · 숨기기 = `machines.cfg`) · 새 머신의 기본값 · 설치 · 업데이트 · 언어 +
  **Settings** (사용자 선호 층 §4.2 · 그 안의 This Computer Only = 컴퓨터 층 §4.1).
- **VM Setup**: 그 VM 이 실제로 쓰는 값 전부.
- ★**GRUB 자체 설정 (대기 시간 · 기본 항목 · 테마) 은 Manager 몫이 아니다** (사용자 2026-11-22): GRUB 은 호스트의 것이고
  OS Adapter 는 거기에 항목을 «더할» 뿐이다 (DESIGN-INSTALL-LAYOUT «GRUB 연동»).  Manager 가 쓰는 것은 우리 파일
  `machines.cfg` (우리 항목들) 까지 — 우리가 GRUB 을 직접 깐 경우 (GRUB 없던 컴퓨터 · 빈 USB) 에도 같다.
- 머신 값 (하드웨어 구성 등) 의 Manager 기본값은 머신을 **만들 때 한 번 복사**만 한다 — 실행 중 상속 없음 (같은 값 두 벌 금지).
  사용자 선호 층 (핫키 · 녹화 · Pause Dimming) 과 호스트 장치 값은 복사가 아니라 `(auto)` 상속 (§4.1 · §4.2).

| 층 | 묶이는 것 | 저장 |
|---|---|---|
| 사용자 선호 | 사람 | 설치 폴더 `manager/settings.ini` (부팅 USB 를 따라간다) |
| 컴퓨터 | 그 PC 의 하드웨어 | 설치 폴더 `manager/hosts/<id>.ini` |
| 머신 | 그 게스트 | 머신 폴더 `SETUP.INI` (등) |

### 4.1 컴퓨터 층 — 어느 값이 이 컴퓨터에 묶이나 (2026-11-19 사용자 · §host-cfg)

이 컴퓨터에 묶인 값까지 머신마다 저장하면 두 가지가 어긋난다: 머신을 만들 때마다 다시 고르고, 부팅 USB 를 다른 PC 에
꽂으면 머신마다 엇갈린다.  그리고 머신이 없는 Manager 자신이 쓸 값 (어느 모니터에 뜨나 · 입력) 이 없다.

| 항목 | 층 | 까닭 |
|---|---|---|
| Execution Engine — Engine · CPU Speed · Fast Forward 배율 | **머신** | 게스트마다 맞는 값이 다르다 (DOS = Real-time · Win98 = Max) |
| Host Displays ▶ 모니터마다의 Stretch · Scale Cap · AA · CRT | **머신** | 취향이 게스트를 따른다 (320x200 DOS 게임 = CRT · 정수 배율 / Win98 데스크톱 = 선명) |
| Host Audio — Prefer Host PC Speaker | **머신** | 게스트 소리의 경로 선택 |
| Host USB — 저장장치 변환 · 키보드 / 마우스를 PS/2 로 · USB 로 | **머신** | 아래 |
| Guest Monitor-1/2 = 어느 **호스트 모니터** · Host Audio Output Device / Microphone | **호스트 장치 값** — 머신은 `(auto)`, 그 뜻을 컴퓨터 층이 정함 | 장치 이름 · 단자는 호스트 하드웨어 사실 |
| Log on Spare Monitors · GPU Rendering | **컴퓨터** (앱 정책) | 그 컴퓨터의 모니터 · GPU 에 달렸다 (Prefer HDMI 는 2026-12-27 사용자 결정으로 없앰 — 모니터를 직접 고를 수 있다) |
| Volume (§3.3 · 베어메탈에만) | **컴퓨터** | 그 컴퓨터의 스피커에 달렸다 |
| Computer Clock (시계 칩이 UTC · 지역 시각) | **컴퓨터** | 그 컴퓨터의 다른 OS 가 정한다 · 어플라이언스만 ([DESIGN-HOST-CLOCK](../host/DESIGN-HOST-CLOCK.md)) |
| 호스트 입력 / USB 장치의 목록 · 식별자 | **컴퓨터** (저장 안 함 · 부팅마다 연다) | 호스트 사실 |

- ★**USB 변환은 머신 몫이다** (사용자 11-19): 그 장치를 게스트가 **어떤 꼴로 받을 수 있나** 에 달렸다.  게스트 USB
  (UHCI/EHCI · §usb-cfg) 가 있고 게스트 OS 가 USB HID · 대용량 저장장치를 아는 머신이면 USB 그대로 줄 수 있다.  USB 가
  없거나 키보드 · 마우스용으로 보급되기 전 시대의 머신 (DOS · Win3.x · 초기 Win95) 은 PS/2 · 플로피 / CD / IDE 슬롯으로
  **변환** 하는 길뿐이다.  같은 보드라도 게스트 OS 에 따라 답이 갈리므로 클래스만으로 정하지 못한다 → 머신마다.
- **호스트 장치 값**: 머신은 `(auto)` 를 저장하고 **`(auto)` 의 뜻을 컴퓨터 층이 정한다** — 푸는 순서 = 이 컴퓨터의 설정 →
  없으면 자동 감지.  화면은 §5.1 표기로 풀린 값을 보인다 (`(auto (HDMI-1))` · 오디오는 장치 이름의 «: » 뒤만).  한 머신만 다른
  장치를 쓰려면 그 머신에서 장치를 직접 고른다 — 다른 PC 에서 그 장치가 없으면 `(auto)` 로 떨어진다.  머신은 값을 복사해 갖지
  않으므로 «같은 값 두 벌 금지» 와 부딪치지 않고, 새 개념 («(Use Global)») 없이 `(auto)` 규칙 하나로 된다.
- **앱 정책** 은 컴퓨터 층에만 — 머신 Setup 에서는 읽기 전용 (Host Displays ▶ Policies · 도움말 «Set in Manager.»).
- **컴퓨터의 식별 · 저장**: `manager/hosts/<id>.ini` — id = DMI 시스템 UUID (`/sys/class/dmi/id/product_uuid`).
  UUID 가 비었거나 엉터리 (전부 0 · 전부 F) 인 보드는 보드 이름 + 모니터 · 오디오 구성으로 만든 대체 id (QEMU 가 그렇다).
  ① 이 컴퓨터에 설치면 파일 하나, ② 부팅 USB 면 꽂아 본 PC 마다 하나씩.  Manager 의 화면은 이 파일의 모니터를 따르지 않는다 (아래).
- **Manager 가 뜨는 모니터 = 연속성** (2026-12-25 사용자): 켜고 처음은 펌웨어 화면을 이어받고 (GPU 드라이버 안 올림 §mgr-no-gpu),
  머신이나 머신 Setup 에서 돌아오면 **거기서 쓰던 주 모니터 그대로** (§screen-keep · `OSA_SCREEN` · reset.c → drm.c `display_want`).
  GPU 드라이버로 옮겨 갈 때 펌웨어의 모니터는 EDID 로 찾는다 (커널 패치 0002 가 `boot_params.edid_info` 를 채움) · 펌웨어가 EDID 를
  안 주면 화면 크기로 추측 (§mgr-fw-monitor).
- **This Computer Only 의 모니터 목록** (§mgr-gpu-list): 드라이버가 안 올라온 Manager 는 이 페이지를 열 때 올리고 (re-exec · 화면이 한 번
  꺼짐) 같은 페이지로 돌아온다.  펌웨어 출력 (Unknown-1) 은 목록에 넣지 않는다 — 맞는 드라이버가 없으면 «(no monitor names)».
- **구현**: `src/config/host_cfg.{h,c}` — 처음 쓸 때 읽음 (`OSA_INSTALL` 이 없으면 파일 없이 기본값) · `OSA_HOST_ID=<id>` 가 id 를
  덮음 (시험).  앱 정책은 `setup_cfg_t` 에 없다 (SETUP.INI 의 옛 키는 읽고 버림) — 쓰는 곳 = drm_spare.c ·
  gl_postfx.c.  머신 `(auto)` 의 풀이 = `host_cfg_mon_spec` (drm.c `display_want` · drm_spare) · alsa.c (머신 → 컴퓨터 → (auto)
  차례로 시도 · 로그 `[alsa] using … (this computer's Host Audio)` · `[drm] this computer's monitor=… -> connector`).
  편집 = Manager ▶ Settings ▶ **This Computer Only** (행마다 고르기 페이지 · 고르면 바로 그 파일에 저장).  appliance-init 이
  머신 판에도 `OSA_INSTALL` 을 넘긴다.

### 4.2 사용자 선호 층 · Manager ▶ Settings (2026-11-22 사용자 · §pref-cfg)

- **Date & Time** (2026-12-16 · 어플라이언스만): Time Zone · Internet Time — [DESIGN-HOST-CLOCK](../host/DESIGN-HOST-CLOCK.md).

**사용자 선호** — 사람의 습관 · 취향이라 컴퓨터마다 다를 까닭도, 대개는 머신마다 다를 까닭도 없다.  항목 = 핫키 (`[hotkeys]`) ·
동영상 녹화 (`[video_capture]`) · Pause Dimming.

- **편집 자리 = Manager ▶ Settings** (목록의 단축키 S): Hotkey Bindings ▶ (분류 ▶ 동작) · Video Capture · Display (Pause Dimming) ·
  구분선 · **This Computer Only** (§4.1 — «이 컴퓨터에만» 이 핵심 · Settings 안이라 «무엇의» 는 경로가 말한다).  중첩 그룹 구조가 한 문법.
- ★선호 층은 «만들 때 한 번 복사» (§4) 가 아니다 — 머신이 값을 갖지 않고 위층에서 읽는다 (하나 바꾸면 모든 머신).
- **모델 = 이미 있는 `(auto)`** (사용자 11-22 — 새 의미 모델을 만들지 않는다): 머신 Setup 의 선호 항목은 전부 기본
  **`(auto)`** = Manager ▶ Settings 의 값을 이어받는다.  머신마다 다르게 둘 항목만 그 머신에서 값을 고른다.
  - 핫키: 기본 키 / `(none)` 의 배치는 선호 층의 공장 기본값 (선호 층 행에는 `(auto)` 가 없다).  머신의 `(none)` = «이 머신에선
    핫키 없음» (명시 값).  충돌 검사는 풀린 값끼리.  Setup 핫키 캡처에서 BkSp = `(auto)` · Del = `(none)`.  ★메뉴 핫키 (`menu`) 만은 `(none)` 이 없다 — 바꿀 수는 있어도 끌 수 없다 (Setup 은 Del → `(auto)` · Manager 는 Del 거절 ·
    옛 파일의 none 은 기본값 · DESIGN-MACRO §11.14 · 2026-12-28 사용자): 게스트에서 호스트로 돌아오는 길이자 녹화 모드를 끝내는 키다.  Manager 핫키 페이지는
    Ctrl/Alt + 키를 누르면 바로 저장 (다른 동작이 쓰던 키면 그 동작이 이 동작의 옛 키를 받는다 — Setup 과 같은 교환).
  - 동영상 녹화: 행마다 같은 규칙 (팝업 첫 줄 `(auto)` · Source Monitor 는 제외 — 그 행의 `auto` 는 값이다).
- **켜진 머신에도 바로** (2026-12-31 사용자 · §multi — Manager 가 머신과 함께 켜져 있다): 저장하면 `runreg_prefs` 의 번호가 오르고, 다른 프로세스는
  `pref_cfg_poll()` (UI 스레드) 로 그것을 보고 파일을 다시 읽는다.  핫키 · Pause Dimming 은 즉시, 녹화는 다음 녹화부터, 시간대 · 인터넷 시간은 다음 시작부터.
  방금 정한 키는 한 번 뗀 뒤부터 듣는다 (정하려고 누른 것이 첫 사용이 되지 않게).
- **머신 위의 핫키** (`hotkey_app_wide` — 지금은 Switch Machine 하나): 선호 층에만 있다.  머신이 같은 키를 다른 동작에 쓰고 있으면 전환이 이긴다 ·
  머신 Setup 은 그 키를 거절한다.
- **구현**: `src/config/pref_cfg.{h,c}` — `<install>/manager/settings.ini` (`OSA_INSTALL` 없으면 공장값).  머신 쪽 `(auto)` = 핫키
  `hotkey_auto()` (mods 0xFF · key 0) · 녹화 `VCAP_AUTO` (0xFF).  풀이 = `setup_cfg_hotkey()` · `setup_cfg_vcap()` (input_router ·
  vidcap · REC 표시가 쓴다).  SETUP.INI 두 절에 `layered = yes` 표식 — 없는 옛 파일은 코드 기본값과 같은 값을 `(auto)` 로 읽는다
  (한 번 · 그 뒤 저장은 `auto`).  녹화 행 표 · 도움말 = `vcap_rows` · `VCAP_HELP_*` · 핫키 소제목 = `hotkey_rows` (Setup 과 한 벌).
  화면에 다 안 들어가는 목록은 `ui_vmenu` 가 스크롤.
- Setup 표시 (사용자 11-22 · 값 칸 17 칸이 `(auto (Ctrl+Alt+Pause))` 를 잘라서): 값 칸은 `(auto)` 만 · 그것이 주는 값은 오른쪽
  도움말 첫머리 «Now: Ctrl+Alt+Pause (OS Adapter Manager > Settings).» (`auto_now_text`).  §5.1 의 `(auto (…))` 는 이 두 묶음엔 안 쓴다.

## 5. 라이브 항목 · 재부팅 항목

| | 라이브 항목 | 재부팅 항목 |
|---|---|---|
| 효과 | 바꾸는 즉시 | 다음 부팅부터 |
| 디스크 기록 | **바꾸는 즉시** (Save 와 무관) | Save Changes and Reset / and Exit |
| Exit Without Saving · Discard | 대상 아님 | 되돌림 |
| 화면 | **어두운 마젠타 — 값 칸만** (라벨은 파랑 · 범례 없음 — 2026-11-18 사용자: 라벨까지 칠하면 지저분 · 키 설명 칸에 색 설명은 안 맞음) | 파랑 |

- 라이브 항목: Execution Engine 의 **Engine · CPU Speed · Fast Forward** (FF 켜짐은 저장 안 함 — 부팅마다 Off · 배율은 저장) ·
  CD/FDD **Media** · **System Date/Time** · Host Displays ▶ Settings 의 **Stretch · Scale Cap · AA · CRT · Scanline · RGB Mask** ·
  Host Audio 의 **Output Device · Microphone** (§out-live · 2026-12-25 사용자: 호스트 쪽 출력 경로는 게스트와 무관하다 — 돌아가는 중에
  호스트 스트림만 닫고 새로 연다 `audio_output_switch` · 안 열리면 쓰던 장치로 되돌리고 알린다) ·
  USB Configuration 의 **포트와 Source** · Host USB 의 **USB 장치마다의 Shown / Hidden** (§usb-list — SETUP.INI 가 아니라 USBDISKS.INI) (§usb-live · 2026-12-26 사용자: «USB 는 원래
  라이브로 넣고 빼는 물건» — 컨트롤러 자체 (Onboard USB · USB 2.0 카드) 는 PCI 장치라 재부팅 항목) ·
  Serial / Parallel 의 **연결 장치** (§3.2) · Host USB 의 **Allow Printer Conversion** · Diagnostics 의 **Debug Port (0xE9 · 0x402) ·
  Output Target** · **Hotkey Bindings** · **Video Capture** 행 (SETUP.INI 쪽 정본 = `setup_cfg_copy_live` · Media 는 TOPOLOGY ·
  날짜/시간은 vCMOS).
- 까닭: 편집이 라이브 싱글턴에 즉시 들어가는데 디스크 기록은 Save 때만이면, ESC 로 나간 뒤 게스트 재부팅에서 넣은 미디어 ·
  바꾼 Stretch 가 사라진다.
- 색은 «항목의 성질» 로 칠한다.  예외는 도움말 창에서 말한다: 플로피 Media 는 드라이브 종류와 안 맞으면 다음 부팅으로
  미뤄진다 (드라이브 종류를 바꾸고 저장 안 한 경우) — 그때는 라이브도 영속도 아닌 작업본 값이다.
- Load Setup Defaults 는 라이브 항목도 기본값으로 바꾸고 즉시 기록한다.  **Media 와 USB 포트의 디스크는 예외** — 기본값이
  «디스크를 빼라» 는 뜻은 아니다.

### 5.1 표기 (2026-11-18 사용자)

- 특수 선택지는 괄호: `(none)` 처럼 `(auto)` · 풀어 쓴 값은 안에 — `(auto (JIT))` · `(auto (Max))` · `(auto (first connected))`.
- Stretch 기본 = **Fit** (2026-12-20 사용자 · 예전 Integer — 1024x768 이 1920x1080 에서 화면의 38 % 만 채웠다 · 비율을 지키므로
  4:3 이 안 늘어난다).  SETUP.INI 에 값이 적힌 머신은 그 값 그대로 · Manager 화면도 같은 기본 (Fit · 사용자).
- Stretch 순서 = Integer → Fit → Stretch (원본에 가까운 것부터 · 팝업 · 핫키 순환 같음).
- Main 맨 위 = «Version Information» · «Version Number» (펌웨어는 BIOS 만이 아니고 HV 는 엔진 하나일 뿐) ·
  버전 문자열은 `ui_setup.c` 의 `OSA_VERSION` 한 곳.
