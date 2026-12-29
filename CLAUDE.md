# OS Adapter

## Project Overview

**UEFI 를 지원하지 않는 OS 를 현대 하드웨어 위에서 돌릴 수 있게 해 주는 어댑터**다.
그러려면 그 OS 가 기대하는 기계(레거시 BIOS PC)를 통째로 에뮬레이션해야 한다.

★**목표 = 모든 시대의 OS 를 돌리는 멀티부팅 환경** (2026-12-01 사용자).  90년대만이 아니라 **위로도 아래로도 열려 있다** —
80년대 OS 부터 XP · 7 이후까지.  방점은 OS 다: 우리 앱은 OS Adapter 이지 머신 에뮬레이터가 아니므로 **당대 칩셋·장치를 그대로
구현할 필요는 없다**.  머신 클래스는 «92 · 97 · 02 년 BIOS 머신» 같은 연대 추상이고 칩셋·장치는 그 아래 옵션이다
(VM 생태계의 표준 반가상 장치 포함 — [docs/device/DESIGN-PARAVIRT-DEVICES.md](docs/device/DESIGN-PARAVIRT-DEVICES.md)).

DOSBox 와 달리 **범용 OS 위의 한 응용 프로그램이 아니라 기계 그 자체**로 동작한다 —
전원을 켜면 즉시 우리 앱의 빈티지 POST 화면이 뜨고 그게 게스트로 이어진다.
(2026-11-24 사용자) 같은 머신을 기존 OS 위에서 돌리는 **박스 실행기**가 번들로 있어도 정체성은 그대로다 —
베어메탈이 본체(성능 · 기능 · 신뢰도 기준)이고, OS 위 실행은 시험용 · 보조다.

★**"베어메탈 앱"은 정체성·UX 용어이지 구현 아키텍처가 아니다** (2026-04 pivot, [docs/platform/DESIGN-LINUX-KVM-PIVOT.md](docs/platform/DESIGN-LINUX-KVM-PIVOT.md) §불변 — **동결**). 실제 구조는 **thin Linux + 유저스페이스 VMM(KVM 백엔드)**이고, 커널은 우리가 소유·번들하는 **사용자에게 보이지 않는 펌웨어-유사 기반**이다. Linux 부팅 메시지·로그인·셸·branding은 일절 없다.

**기술적 경계선 (잠정) = Linux 시스템콜/유저스페이스 API 라인.** 그 위(우리 앱): 에뮬 머신 + 어플라이언스 UX + Linux API를 호출하는 얇은 백엔드. 그 아래(Linux): 드라이버·하드웨어·스케줄러·FS·네트워크. 지금은 커널/이미지를 소유·설정만 하고 시스템콜 라인 아래 코드는 짜지 않는다 — 단 **잠정 경계**다: 커널 소유의 이점(링 0·하드웨어 폴트·페이지 표 직접 제어 등)을 쓰는 안은 열려 있고, 넘을지는 사용자가 정한다 (2026-10-02 사용자: «깊게 고민한 결정이 아니었고 잠정이었다»).

## Architecture

### CPU Virtualization
- 순수 하이퍼바이저도 순수 인터프리터도 아닌 **하이브리드**다 — JIT(`src/guest/cpu/x86/jit/`)과 KVM 네이티브 실행(`src/kvm.c`)을 오간다.
- ★**CPU 모델 ≠ 엔진.**  가상 CPU 가 주인이고 JIT·HV 는 실행을 위임받는 엔진이다.  CPU 모델은 `HV_ONLY` · `JIT_ONLY` · `HYBRID` (판정에 따라 HV ↔ JIT 을 오감 · [docs/cpu/DESIGN-HYBRID.md](docs/cpu/DESIGN-HYBRID.md)) — 기본값 = `config.h` `DEBUG_EXEC_MODE`(지금 JIT_ONLY), 실행 노브 `CPU=HV_ONLY|JIT_ONLY|HYBRID` 로 재빌드 없이 바꾼다.  로그 첫머리 `[exec-mode] guest runs on:` 이 그 판의 모델이다.  `make new` 를 비롯한 거의 모든 실험이 JIT_ONLY 다 — **성능·동작을 논하기 전에 모델부터 확인한다.**  JIT 축의 JIT 는 우리가 꾸민 **링 0 런타임 VM** 안에서 돈다(정본 · `JIT_RING0=0` 이면 밖, docs/cpu/DESIGN-JIT-RING0.md) — 장치 MMIO 는 그 안의 함수 호출이라 **장치 접근마다의 KVM exit 은 없다**; exit 이 되는 것은 밖으로 넘기는 시스템콜뿐이다.  「VM-EXIT 왕복이 비싸서」는 HV 축(게스트 x86 를 하드웨어로)에서만 성립하는 설명이다.
- ★**`INTERP` 는 JIT 엔진의 «이름»**이다(`DEBUG_EXEC_INTERP`).  별개의 스칼라 인터프리터 엔진은 없다.
- **irqchip = split (로컬 APIC 만 커널) · LAPIC 머신 (i845) 의 HV 엔진일 때만** (2026-12-10 사용자 «split irqchip 으로 가 보자» · 노브 `SPLIT_IRQCHIP=0` = 예전 길).
  **LAPIC 없는 머신 (8259) 의 HV_ONLY · HYBRID 시작이면 8259 도 커널 (HV 엔진일 때) · 8254 는 GATE 를 고친 번들 커널이면 늘 · 정품 커널이면 HV_ONLY 시작은 부트 섹터부터 · HYBRID 시작은 보호 모드 OS 가 뜰 때부터 (§kpit-win · `KPIT_WIN=0` = 부트 섹터부터) (§kirq-pit · §kpit-late) (§kirq · 2026-12-11 사용자 · `KERNEL_IRQCHIP=0` = 예전 길).**  PIC/PIT/IOAPIC 은 여전히 우리 것이다; 로컬 APIC 은 엔진을 따라 주인이 바뀐다 (HV = KVM · JIT = `lapic.c` · 넘김은 `apic_bus_set_kernel`).  그 밖 (LAPIC 없는 머신 · JIT) 은 예전대로 IRQ 주입은 userspace, HLT는 `KVM_EXIT_HLT`로 나온다 — split 의 HV 에선 HLT 가 커널 안이다.  정본 [docs/platform/DESIGN-LINUX-KVM-PIVOT.md](docs/platform/DESIGN-LINUX-KVM-PIVOT.md) §2.3.

### Boot Flow
1. 펌웨어 → 부트로더 → 우리 thin Linux 커널 → VMM이 PID 1로 화면을 즉시 점유 (Linux 가시성 0)
2. KVM VM 생성 및 게스트 진입
3. C:(게스트 디스크)의 MBR 실행 시도
4. MBR이 없으면 다른 디스크(USB 등)의 MBR을 순차 탐색하여 부팅 (레거시 BIOS 부팅 순서)

### Guest Disks — 패스스루 또는 이미지 파일 (2026-11-13 결정 · 동결)
정본 = [docs/platform/DESIGN-GUEST-DISK.md](docs/platform/DESIGN-GUEST-DISK.md).
- 게스트 디스크는 **둘 중 하나**다: ① 물리 디스크 통째 **패스스루** ② **이미지 파일**(raw `.img`) 통째.
  오프셋 변환·가상 MBR·호스트 GPT 동기화는 없다.
- 이미지 파일은 **머신 폴더의 `disks/`** 에 산다 — 머신 폴더는 설치 폴더(호스트 볼륨의 폴더 · 또는 부팅 USB 볼륨의
  설치 폴더) 안에 있다 ([docs/platform/DESIGN-INSTALL-LAYOUT.md](docs/platform/DESIGN-INSTALL-LAYOUT.md)).
  그래서 다른 OS(Linux·Windows·macOS)에서도 이미지를 꺼내 마운트할 수 있다 — OS 에 그 기능이 없으면
  우리 마운트 도구를 설치 때 함께 준다.  우리 파티션은 없다.

### Disk Access
- **호스트 디스크**(우리가 부팅한 디스크)는 게스트에게 통째로 숨겨진다.
- **그 외 모든 물리 디스크**(USB, 다른 HDD 등)는 게스트에게 패스스루로 노출된다.
- 게스트에서 FDISK 등의 도구를 실행하면 이미지 디스크 + 패스스루 디스크들이 목록에 나타난다.

### Device Emulation
머신 클래스 (연대 추상 · `tools/devspec.py` CLASSES) 를 고르면 그 아래 장치가 정해진다 — Devices 탭은 Machine 탭에 의존한다.
- **당대 장치** — 그 연대 OS 가 기본 드라이버로 아는 것 (VGA · Cirrus · S3 · Voodoo · SB/GUS · IDE · NE2000 · PIC/PIT/DMA/RTC · PS/2 · 시리얼/패러럴 …).
  클래스별 정본: [docs/device/DESIGN-486-CLASS.md](docs/device/DESIGN-486-CLASS.md) · [docs/device/DESIGN-P4-CLASS.md](docs/device/DESIGN-P4-CLASS.md) · 구현 현황 [DEVICE-TARGET.md](DEVICE-TARGET.md).
- **반가상 장치** (PCI 클래스의 옵션) — VirtIO · virtio-gpu · Bochs VBE · IVSHMEM 등.  목적은 VM 오픈소스 생태계에서 소외되지
  않는 것 ([docs/device/DESIGN-PARAVIRT-DEVICES.md](docs/device/DESIGN-PARAVIRT-DEVICES.md)).

## 대조 오라클 (4축)

우리 · **86Box**(주력) · QEMU · Bochs.  **86Box 가 사실상의 정본**이다 — 사이클 단위
하드웨어 에뮬이라 실기에 가장 가깝다.  정본·규약 = [docs/oracle/ORACLE-86BOX.md](docs/oracle/ORACLE-86BOX.md).
★우리 구현이 어떤 오라클의 포팅이면 그 오라클과의 일치는 독립 증거가 아니다 — 계보가
다른 축을 하나 더 댄다.
반가상 장치 (VirtIO 등) 는 86Box 에 없다 — 그 축의 참조 구현은 **QEMU** 이고 계보가 다른 축은 실제 게스트 드라이버
(Linux 본선 · virtio-win) 다 ([docs/device/DESIGN-PARAVIRT-DEVICES.md](docs/device/DESIGN-PARAVIRT-DEVICES.md) §2).

## Installation & User Experience
- 현대 OS(Windows, Ubuntu 등) 설치와 유사한 경험을 제공한다.
- 설치 프로그램은 **윈도우용 · 리눅스용 둘뿐**이다 (기존 OS 위에서 실행 · 2026-11-24 사용자).  옵션 = ① 이 컴퓨터에 설치 · ② 이동식 드라이브에 설치 (부팅 USB · 외장 SSD 등) · ③ 이미 설치된 OS Adapter 용 호스트 번들만 설치.  따로 배포하는 설치 전용 부팅 매체는 없다 — 부팅 USB 가 곧 «설치 디스크» 다: USB 로 켠 Manager 에서 그 컴퓨터에 설치하고, USB 의 머신과 CD · 플로피 이미지도 함께 복사할 수 있다 (2026-12-18 사용자 · §bm-install · 실기 전).
- 설치 시 사용자에게 다음을 질문한다:
  - 게스트 디스크 이미지의 개수와 크기 (또는 패스스루할 물리 디스크)
  - FreeDOS 등 기본 DOS를 게스트 디스크에 설치할지 여부
- GRUB 등 기존 부트로더와의 연동을 지원한다.
- 두 용도: ① 이 컴퓨터에 설치 (ESP 에 우리 GRUB + 펌웨어 부팅 항목 «OS Adapter» 를 맨 뒤에 · 기존 부팅 순서는 그대로 · 앱 파티션 없이 호스트 볼륨의 설치 폴더) ·
  ② 이동식 드라이브에 설치 = 부팅 USB (컴퓨터 부팅 설정은 안 건드림 · ★USB 는 늘 지우고 새로 나눔 — 경고 · 2026-11-24) — 리눅스 설치기만 «기존 GRUB 메뉴에도 추가» 옵션이 있다 (2026-12-18 사용자 · §own-grub) — 배치 정본 [docs/platform/DESIGN-INSTALL-LAYOUT.md](docs/platform/DESIGN-INSTALL-LAYOUT.md).
- **FreeDOS**를 기본 번들로 포함한다 (GPL 라이선스).

## Tech Stack
- **Language**: C (유저스페이스, `int main()` — freestanding EFI 빌드 아님)
- **Build**: gcc + Makefile (`make pivot` → `build/kvm-vmm`)
- **Virtualization**: KVM (VT-x / SVM)
- **호스트 백엔드**: SDL2 / GLESv2 · ALSA · evdev · slirp — 전부 Linux API 호출
- **Test**: dev-box는 `tools/prun.sh`(일반 Linux 프로세스), 어플라이언스는 `tools/qrun.sh` / `make new-qemu`(QEMU+OVMF가 어플라이언스 **디스크**를 부팅). 상세는 [DEBUG-INFRA.md](DEBUG-INFRA.md) §2

## 장치 현황

구현된 장치는 [DEVICE-TARGET.md](DEVICE-TARGET.md)에 있다 (코드 기준).  BIOS 구현은 2026-04 SeaBIOS pivot 이후 우리 스코프 아님 — 시스템 BIOS 는 SeaBIOS 또는 실 Award ROM 을 싣는다.

## Debug Infrastructure

현재 4단계(디버깅 및 안정화)에 진입했다. 디버깅 작업을 시작하기 전에 반드시 [DEBUG-INFRA.md](DEBUG-INFRA.md)를 읽는다 — `tools/qrun.sh` / `tools/qctl.py` / `CHECKPOINT()` 매크로 사용법과 fidelity/navigate 두 모드의 규약이 정리되어 있다. 도구를 찾을 때는 [tools/INDEX.md](tools/INDEX.md) (무엇을 할 때 어느 도구 · 도구를 넣고 뺄 때 같이 고친다) 부터 본다. 새 디버그 도구를 만들기 전에 항상 그 인프라로 풀리는지 먼저 검토한다.
