# OS Adapter

[English](README.md)

**UEFI를 모르는 운영체제를 요즘 컴퓨터에서 돌려 줍니다.** MS-DOS, Windows 3.1, 95, 98, XP, 옛 리눅스 같은 것들입니다.

이런 OS는 레거시 BIOS PC를 기대합니다. 그래서 OS Adapter는 칩셋, 비디오·사운드 카드, IDE 디스크, 플로피, 직렬 포트까지 PC 한 대를 통째로
만들어 줍니다. 전원을 켜면 옛 PC처럼 POST 화면이 바로 뜨고, 이어서 옛 OS가 시작됩니다. 로그인할 다른 OS가 밑에 보이지 않습니다.

![새 머신에 쓸 운영체제 고르기](docs/images/new-machine.png)

| 전원을 켜면 나오는 POST 화면 | FreeDOS 시작 |
|---|---|
| ![전원을 켜면 나오는 POST 화면](docs/images/post.png) | ![FreeDOS 시작](docs/images/freedos.png) |

## 돌리는 방법 두 가지

| | 설명 |
|---|---|
| **컴퓨터에서 바로** | 지금 쓰는 OS 옆이나 USB 드라이브에 설치합니다. 컴퓨터가 OS Adapter로 부팅합니다. 이쪽이 본체이고, 가장 빠르고 기능도 가장 많습니다. |
| **창 안에서** | 같은 머신을 리눅스나 윈도우의 창에서 돌립니다. 준비하거나 시험해 볼 때 편합니다. |

안에서는 화면에 드러나지 않는 작은 리눅스 커널이 하드웨어를 맡고, 프로그램 하나(이 저장소)가 옛 PC 노릇을 합니다. 게스트 코드는 KVM(윈도우에서는
Windows Hypervisor Platform)이나 직접 만든 JIT 컴파일러로 돌고, 둘을 오가며 돌 수도 있습니다.

## 에뮬레이션하는 것

- **머신:** 486 (1992), Pentium II (1997), Pentium 4 (2002)
- **비디오:** VGA, Cirrus Logic GD5428 / GD5446, S3 Trio64 / ViRGE, 3dfx Voodoo 1 / 2 / 3
- **사운드:** Sound Blaster Pro / 16 / AWE, Gravis UltraSound, AdLib, AudioPCI, General MIDI, MT-32와 SC-55 (롬은 직접 준비)
- **반가상 장치:** VirtIO, Bochs 디스플레이, VMware SVGA II, IVSHMEM
- **실물 연결:** 디스크 통째, CD/DVD 드라이브, USB 장치, 직렬 포트

장치마다 어디까지 구현했는지는 [DEVICE-TARGET.md](DEVICE-TARGET.md)에 있습니다.

FreeDOS는 들어 있습니다. 다른 OS는 가지고 계신 디스크로 설치합니다. 상용 OS와 저작권 있는 롬은 들어 있지 않습니다.

## 필요한 것

- 가상화(VT-x / AMD-V)를 펌웨어에서 켠 64비트 Intel · AMD 컴퓨터
- 다른 OS 없이 바로 부팅하려면 UEFI

## 빌드하고 켜 보기

우분투 24.04 이상에서:

```bash
tools/setup-dev.sh      # 패키지 (sudo를 물어봄) 와 FreeDOS CD
make pivot              # 프로그램 빌드: build/kvm-vmm
make new                # CD 드라이브에 FreeDOS 설치 CD가 든 PC를 켬 (sudo를 물어봄)
```

나머지는 `make help`에 있습니다. 코드를 고치려면 [CONTRIBUTING.md](CONTRIBUTING.md)부터 보세요.

## 라이선스

GNU General Public License 2 ([LICENSE](LICENSE)). 가져다 쓴 코드와 각자의 라이선스는 [THIRD-PARTY.md](THIRD-PARTY.md)에 있습니다.
