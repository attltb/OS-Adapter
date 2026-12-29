# OS Adapter

[한국어](README.ko.md)

**Runs operating systems that know nothing of UEFI on today's computers**: MS-DOS, Windows 3.1, 95, 98, XP, older Linux and more.

Those systems expect a legacy BIOS PC, so OS Adapter gives them a whole one: chipset, video and sound cards, IDE disks, floppy drives, serial
ports. It can start straight from power-on, like a real vintage PC: you see its POST screen, then your old OS. There is no desktop underneath to
log in to.

![Choosing an operating system for a new machine](docs/images/new-machine.png)

| Power-on: the POST screen | FreeDOS starting |
|---|---|
| ![Power-on: the POST screen](docs/images/post.png) | ![FreeDOS starting](docs/images/freedos.png) |

## Two ways to run it

| | What it is |
|---|---|
| **On the computer itself** | Installed next to your current OS, or on a USB drive. The computer boots into OS Adapter. This is the real thing: fastest, with the most features. |
| **In a window** | The same machines on Linux or Windows. Handy for setting up and trying things. |

Inside, a small Linux kernel you never see drives the hardware, and one program (this repository) is the emulated PC. Guest code runs through
KVM (Windows Hypervisor Platform on Windows), our own JIT compiler, or a mix of both that switches as the guest runs.

## What it emulates

- **Machines:** 486 (1992), Pentium II (1997), Pentium 4 (2002)
- **Video:** VGA, Cirrus Logic GD5428 / GD5446, S3 Trio64 / ViRGE, 3dfx Voodoo 1 / 2 / 3
- **Sound:** Sound Blaster Pro / 16 / AWE, Gravis UltraSound, AdLib, AudioPCI, General MIDI, MT-32 and SC-55 (with your own ROMs)
- **Paravirtual devices:** VirtIO, Bochs display, VMware SVGA II, IVSHMEM
- **Your real hardware:** whole disks, CD/DVD drives, USB devices, serial ports

The full list, with how far each one goes, is in [DEVICE-TARGET.md](DEVICE-TARGET.md) (Korean).

FreeDOS is included. Every other OS you install from your own disks; no commercial system and no copyrighted ROM comes with OS Adapter.

## What you need

- A 64-bit Intel or AMD computer with virtualization (VT-x / AMD-V) turned on in its firmware
- UEFI, to boot into OS Adapter without another OS

## Build and try it

On Ubuntu 24.04 or newer:

```bash
tools/setup-dev.sh      # packages (asks for sudo) and the FreeDOS CD
make pivot              # build the program: build/kvm-vmm
make new                # start a PC with the FreeDOS installer in its CD drive (asks for sudo)
```

`make help` lists everything else. To work on the code, start with [CONTRIBUTING.md](CONTRIBUTING.md).

## License

GNU General Public License, version 2 ([LICENSE](LICENSE)). Code from other projects and its licenses: [THIRD-PARTY.md](THIRD-PARTY.md).
