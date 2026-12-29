# Third-party code

OS Adapter itself is under the GNU GPL, version 2 ([LICENSE](LICENSE)).  This page lists the work of others in this repository.
Each keeps its authors' copyright, under a license compatible with version 2 of the GPL where it is built into the program; the full notices are in the files and folders named here.

## Built into the program

| Where | From | License |
|---|---|---|
| `src/guest/vga/voodoo/` | 86Box — Voodoo (Sarah Walker, Miran Grca and others) | GPL-2.0-or-later |
| `src/guest/vga/svga_core.*` · `svga_render.c` · `cirrus_gd54xx.c` · `s3d_3d.c` · `render.c` · `vga_render_gfx.c` · `ddc.c` (parts) | 86Box — SVGA core, Cirrus, S3 ViRGE, I²C | GPL-2.0-or-later |
| `src/guest/cpu/x86/timing/` | 86Box — 486 and P6 timing models | GPL-2.0-or-later |
| `src/guest/port/prt_escp.c` | 86Box — ESC/P 2 printer (Lili Kurek, after Frederic Weymann's code for DOSBox) | GPL-2.0-or-later |
| `src/guest/irq/vapic.c` · `vapic/` | QEMU — TPR optimization (Qumranet, Jan Kiszka) | GPL-2.0-or-later |
| `src/guest/acpi/dsdt.dsl` | Bochs / QEMU — ACPI tables (Fabrice Bellard) | LGPL-2.1-or-later |
| `src/guest/glidept/q3dfx/` · `qmesa/` · `glidept_exec.c` · `mesapt_*.c` | qemu-3dfx (KJ Liew) | GPL-2.0-or-later |
| `src/guest/sound/nuked_opl3.*` | Nuked OPL3 (Nuke.YKT) | LGPL-2.1-or-later |
| `src/guest/vga/vga_fonts.c` | VGA fonts collected by Joseph Gil, through SeaBIOS | public domain |
| `third_party/nuked-sc55/` | Nuked SC-55 (Nuke.YKT) | GPL-2.0-or-later |
| `third_party/munt/` | Munt mt32emu (Dean Beeler, Jerome Fisher, Sergey V. Mikayev) | LGPL-2.1-or-later |
| `third_party/lwext4/` | lwext4 | GPL-2.0 (some files BSD: their headers) |
| `third_party/zydis/` | Zydis and Zycore | MIT |
| `third_party/lua/` | Lua | MIT |
| `third_party/lodepng/` | LodePNG | zlib |
| `third_party/unifont/` | GNU Unifont | GPL-2.0-or-later with the font exception, or OFL-1.1 |
| `third_party/terminus/` | Terminus Font (Dimitar Zhekov) | OFL-1.1 |
| `third_party/virglrenderer/` | virglrenderer — its header only | MIT |

## Shipped beside the program

| Where | From | License |
|---|---|---|
| `third_party/seabios/` | SeaBIOS and SeaVGABIOS, with our changes | LGPL-3.0 |
| `appliance/kernel/patches/` · `appliance/busybox/` | patches and settings for Linux and BusyBox, downloaded when they are built | GPL-2.0-only |
| `tools/grub/` | patches for GNU GRUB, which is downloaded when it is built | GPL-3.0-or-later |
| `resources/printer-fonts/` | GNU FreeFont and others | see its [README](resources/printer-fonts/README.md) |

## For the guest

| Where | From | License |
|---|---|---|
| `tools/guestdrv/glide-pt/` | qemu-3dfx wrappers · vmdisp9x header · fixlink | GPL-2.0-or-later · MIT · MIT-0 — see its [README](tools/guestdrv/glide-pt/README.md) |
| `tools/guestdrv/nt-bochs/inc/` | DirectDraw driver headers (Ge van Geldorp and others) | public domain |
| `third_party/reactos-framebuf/` | ReactOS frame buffer display driver (Filip Navara) | GPL-2.0-or-later |
| `third_party/wine9x/` | Wine9x (Jaroslav Hensl) | LGPL-2.1-or-later |
| `tools/guestdrv/win9x-fix/` | the script only; the disk it makes holds patcher9x (MIT), FreeDOS (GPL-2.0-or-later) and CWSDPMI | see its [README](tools/guestdrv/win9x-fix/README.md) |

## For development only — not part of the program

| Where | From | License |
|---|---|---|
| `tools/86box/src/` | 86Box, with our debugging changes — the emulator we compare with | GPL-2.0-or-later |
| `tools/bochs/` | Bochs, with our debugging changes | LGPL-2.1-or-later |
| `tools/disks/freedos-dev/kernel/` | FreeDOS kernel | GPL-2.0-or-later |

Not in this repository, because they are not ours to give out: BIOS and sound ROMs, operating systems, games and benchmark programs.
The `disk.ini` files under `tools/disks/` say what a test needs and where it comes from.
