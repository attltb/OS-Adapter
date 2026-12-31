"""
tools/devspec.py — the ONE place a machine's device slots and every device's
options are declared (docs/host/DESIGN-SETUP-LAYOUT.md §2).

Consumers, all reading this file and nothing else:
  · tools/config.py       — which ini keys an instance may carry, what values
                            they may take, and the /SETUP.INI `[devices]` body
  · tools/gen-devspec.py  — build/devspec_gen.h, the C tables that
                            src/config/devcfg.c parses / writes / resolves with
  · (step 3+) the Setup UI — forms are generated from the same C tables

Naming follows 86Box where 86Box has the thing (sound slots ≙ sndcard..sndcard4,
device names ≙ its internal names, option names ≙ its device_config_t names:
base · base401 · irq · dma · dma16 · opl · dspver · emu_base · onboard_ram ·
gus_ram · framebuffer_memory · texture_memory · render_threads · sli).  Values
stay in OUR spelling (hex port numbers as written on the card, `on`/`off`).

The ini key of a slot is the slot's name (`video`, `sound1`, `midi_out` …); an
option of the device in that slot is `<slot>_<option>` (`sound1_irq`).  Which
options exist is decided by the device in the slot — `sound2_base` is valid only
if sound2 holds a device that has `base`.

What is NOT here: board facts that are code, not choices (SMI gate, which ROM,
PIIX4 ACPI …) stay in src/guest/machine.c `g_machines[]`; machines are tied by
name.  Keys that are not devices (display policy, debug ports, storage policy,
cpu_model/ram_mb …) keep their own sections in /SETUP.INI.
"""

from dataclasses import dataclass, field


@dataclass(frozen=True)
class Choice:
    ini: str            # spelling in the ini / SETUP.INI (case-insensitive on read)
    label: str          # what Setup shows
    value: int          # what the device model gets


@dataclass(frozen=True)
class Opt:
    cid: str            # C identifier suffix — unique across the catalog (DEVOPT_<cid>)
    name: str           # ini option name — 86Box's device_config_t name where it has one
    label: str
    choices: tuple = () # empty = free text (`text_len` bytes incl. NUL)
    default: str = ""   # ini spelling of the default
    text_len: int = 0


@dataclass(frozen=True)
class Device:
    name: str           # ini spelling — 86Box internal name where it has one
    cls: str            # slot class it plugs into
    label: str
    options: tuple = ()
    short: str = ""     # Setup value column (17 cells); "" = label
    # Devices that share one emulation instance: at most one of a group per machine.
    # (The SB family and the stand-alone AdLib are the same sb16.c module; the GUS
    # family is gus.c.)  This is today's runtime limit, stated, not a design rule.
    group: str = ""
    # The expansion bus the card needs ("" = no bus — software, cables, the
    # board's own ports).  A machine offers only cards for its own bus
    # (docs/device/DESIGN-486-CLASS.md §2).
    bus: str = ""
    # Known to the ini (experiments can name it) but not offered in Setup / New Machine —
    # a card whose emulation is still being built (DESIGN-P4-CLASS.md §4 V0–V2).
    hidden: bool = False
    # A VM-ecosystem device (docs/device/DESIGN-PARAVIRT-DEVICES.md) rather than a card of
    # the period.  New Machine offers it only when its «Paravirtual Devices» page says Yes
    # (§nm-pv · 2026-12-05 user); Setup offers it as before.
    paravirt: bool = False


@dataclass(frozen=True)
class Slot:
    name: str           # ini key
    cls: str
    label: str
    default: str = "none"
    help: str = ""      # Setup's right panel for the slot row
    # The devices this slot takes, when it is narrower than its class ("" = every
    # device of the class).  video2: a card Windows 98 or XP can run as a
    # secondary display (docs/device/DESIGN-DUAL-HEAD.md §1).
    only: tuple = ()


@dataclass(frozen=True)
class Cpu:
    name: str           # ini `cpu_model` spelling
    label: str
    model: int
    short: str = ""     # Setup value column (17 cells); label is for the popup          # setup_cfg_t.cpu_model — the CPUID profile; clocks = cpu_clock.c parts table


@dataclass(frozen=True)
class Machine:
    name: str           # = src/guest/machine.c g_machines[].name
    label: str
    slots: tuple = ()
    short: str = ""     # Setup value column (17 cells); label is for the popup
    # DESIGN-MACHINE D3 ② — what the socket / board takes.  Shown as lists in the
    # Machine tab even when there is one entry (DESIGN-SETUP-LAYOUT.md §1.1).
    cpus: tuple = ()    # Cpu names
    ram_mb: tuple = ()  # Extended Memory choices
    cores: tuple = (1,)
    bus: str = "pci"    # "pci" · "isa" (ISA + VLB, no PCI configuration space)
    hidden: bool = False  # ini only — not offered in Setup's board list (a test board)


@dataclass(frozen=True)
class MachineClass:
    """A kind of computer (DESIGN-MACHINE D3 · New Machine's first question).  Its
    defaults are what a TOP machine of its year had — most users take the defaults and
    should not need to know the period's hardware (2026-11-19 user)."""
    name: str
    label: str
    info: str           # one line under the name in New Machine ("" when not ready)
    top: str            # «suggested - a top <top>» next to the defaults
    board: str = ""     # Machine name it is built on ("" = not ready)
    cpu: str = ""       # Cpu name
    ram_mb: int = 0     # default Extended Memory — one of the board's ram_mb
    disk_mb: int = 0    # default hard disk image size
    video: str = ""     # default video card (a Device) — "" = the board's slot default.  A card of
                        # the period: the bare «std» VGA is not a card the OSes of then know
    disk_gpt: bool = True   # its OSes read GPT disks — False: MBR only (DOS · Win9x)
    disk_max_mb: int = 0    # the largest disk its OSes address safely · 0 = no limit (28-bit LBA: 128 GiB)
                        # A physical disk past either gets a warning where it is passed through (§pass-warn)
    # §nm-pv (2026-12-05 user) — New Machine asks «Paravirtual Devices?» right after a PCI class.
    # Yes = Machine ▶ Board & BIOS ▶ VirtIO on and these defaults in place of the period ones
    # ("" = the period default stays).  C: stays on IDE — XP Setup finds no VirtIO disk without
    # an F6 driver floppy (user).
    pv_video: str = ""
    pv_addon3d: str = ""
    pv_nic: str = ""
    # New Machine's disk sizes say what FAT does with them (DOS · Win9x) — False for an NTFS class (XP)
    fat_notes: bool = True
    # §mon-model (2026-12-06 user) — the guest monitor New Machine gives it (src/config/monitor_model.c):
    # a monitor of its year.  A 486 had a 14" VGA monitor with no DDC (DDC is VESA 1994).
    monitor: str = "crt17-1997"
    # §disk-sizes (2026-12-05 user) — the hard disk sizes offered for a new image (New Machine · Setup ▶
    # New Disk Image), MB: drives of its years around disk_mb; any other size is typed («Other size...»).
    disk_sizes: tuple = ()
    # §class-clock (2026-12-27 user) — the year a new machine's clock starts in (month · day · time = now)
    year: int = 0


@dataclass(frozen=True)
class OsPreset:
    """§os-preset (docs/host/DESIGN-OS-PRESETS.md · 2026-12-22 user) — New Machine «Recommended for an
    Operating System»: one OS → a class and what differs from its defaults.  Values come from the
    machines those OSes were installed and checked on (experiments/masters/installed)."""
    name: str
    label: str
    info: str           # one line under the name (the class and the cards)
    cls: str            # MachineClass name
    ram_mb: int = 0     # 0 = the class's
    disk_mb: int = 0    # 0 = the class's
    video: str = ""     # "" = the class's
    sound: str = ""     # "" = the board's (sound1 slot default) · a Device name
    freedos: bool = False   # C: starts from the FreeDOS disk (no installation media asked)
    media: str = "cd"   # the media row offered first: "cd" · "floppy" (a DOS boot floppy)
    now: bool = False   # §class-clock — the clock starts at the current time, not in the class's year


def _ch(*items):
    """_ch(("220", 0x220, "220h"), ("5", 5)) — (ini, value[, label]); label defaults to ini."""
    return tuple(Choice(i[0], i[2] if len(i) > 2 else i[0], i[1]) for i in items)


ON_OFF = (Choice("off", "Disabled", 0), Choice("on", "Enabled", 1))

# ---------------------------------------------------------------- options --

OPT_VIDEO_BIOS = Opt("VIDEO_BIOS", "bios", "Video BIOS",
                     (Choice("open", "Open", 0), Choice("real", "Card ROM", 1)), "open")

# §v3 — virtio-gpu's 3D mode (the same card: VIRTIO_GPU_F_VIRGL · host virglrenderer · QEMU virtio-vga-gl)
OPT_VGPU_3D = Opt("VGPU_3D", "3d", "3D Acceleration",
                  (Choice("off", "Disabled", 0), Choice("virgl", "VirGL (OpenGL)", 1)), "off")

OPT_V3D_FB  = Opt("V3D_FB",  "framebuffer_memory", "Framebuffer",
                  (Choice("2", "2 MB", 2), Choice("4", "4 MB", 4)), "4")
OPT_V3D_TEX = Opt("V3D_TEX", "texture_memory", "Texture Memory",
                  (Choice("2", "2 MB", 2), Choice("4", "4 MB", 4)), "4")
OPT_V3D_THR = Opt("V3D_THR", "render_threads", "Render Threads",
                  (Choice("1", "1", 1), Choice("2", "2", 2), Choice("4", "4", 4)), "2")
OPT_V3D_SLI = Opt("V3D_SLI", "sli", "SLI", ON_OFF, "off")

OPT_SB_BASE   = Opt("SB_BASE", "base", "I/O Base",
                    _ch(("220", 0x220, "220h"), ("240", 0x240, "240h"),
                        ("260", 0x260, "260h"), ("280", 0x280, "280h")), "220")
# `auto` = the model's own power-on line (SB16/AWE 5 · Pro 7), which the driver may
# then move through mixer 0x80 — what an absent key meant before the slot model.
OPT_SB_IRQ    = Opt("SB_IRQ", "irq", "IRQ",
                    (Choice("auto", "Card default", 0),) +
                    _ch(("2", 2), ("5", 5), ("7", 7), ("10", 10)), "auto")
OPT_SB_DMA    = Opt("SB_DMA", "dma", "DMA (8-bit)", _ch(("0", 0), ("1", 1), ("3", 3)), "1")
OPT_SB_DMA16  = Opt("SB_DMA16", "dma16", "DMA (16-bit)",
                    (Choice("none", "None", 4),) + _ch(("5", 5), ("6", 6), ("7", 7)), "5")
OPT_SB_OPL    = Opt("SB_OPL", "opl", "FM (OPL)", ON_OFF, "on")
# Ours, no 86Box counterpart: whether the card ALSO answers the AdLib ports 388h–
# 38Bh (86Box's SB always does).  With `opl = off` there is nothing to answer with.
OPT_SB_ADLIB  = Opt("SB_ADLIB", "adlib", "AdLib Ports (388h)", ON_OFF, "on")
OPT_SB_BASE401 = Opt("SB_BASE401", "base401", "MPU-401",
                     (Choice("none", "Disabled", 0),
                      Choice("300", "300h", 0x300), Choice("330", "330h", 0x330)), "330")
OPT_SB_DSPVER = Opt("SB_DSPVER", "dspver", "DSP Version",
                    (Choice("3.01", "3.01", 1), Choice("3.02", "3.02", 2)), "3.02")
# §audio-in — what is plugged into the card's input jacks: a host capture device
# (its ALSA name, as Host Audio lists it), `none`, or for the mic `auto` = Host
# Audio ▶ Microphone (the machine's, then this computer's, then the desktop's).
# Line In has no `auto`: the same mic on both jacks would be recorded twice
# (the CT1745 resets with both input switches on).  Ours, no 86Box counterpart.
OPT_SB_MICIN  = Opt("SB_MICIN", "mic_in", "Mic In", default="auto", text_len=64)
OPT_SB_LINEIN = Opt("SB_LINEIN", "line_in", "Line In", default="none", text_len=64)
OPT_AWE_EMU   = Opt("AWE_EMU", "emu_base", "EMU8000 Base",
                    _ch(("620", 0x620, "620h"), ("640", 0x640, "640h"),
                        ("660", 0x660, "660h"), ("680", 0x680, "680h")), "620")
OPT_AWE_RAM   = Opt("AWE_RAM", "onboard_ram", "Onboard RAM",
                    (Choice("0", "None", 0), Choice("512", "512 KB", 512),
                     Choice("1024", "1 MB", 1024), Choice("2048", "2 MB", 2048),
                     Choice("4096", "4 MB", 4096), Choice("8192", "8 MB", 8192),
                     Choice("16384", "16 MB", 16384), Choice("28672", "28 MB", 28672)), "0")

OPT_GUS_BASE = Opt("GUS_BASE", "base", "I/O Base",
                   _ch(("210", 0x210, "210h"), ("220", 0x220, "220h"), ("230", 0x230, "230h"),
                       ("240", 0x240, "240h"), ("250", 0x250, "250h"), ("260", 0x260, "260h")), "240")
# The GUS takes IRQ/DMA from software (its own registers, ULTRASND=…), so 86Box has
# no option for them; ours are the lines our model starts on.
OPT_GUS_IRQ  = Opt("GUS_IRQ", "irq", "IRQ",
                   _ch(("2", 2), ("3", 3), ("5", 5), ("7", 7), ("11", 11), ("12", 12), ("15", 15)), "7")
OPT_GUS_DMA  = Opt("GUS_DMA", "dma", "DMA",
                   _ch(("1", 1), ("3", 3), ("5", 5), ("6", 6), ("7", 7)), "3")
OPT_GUS_RAM  = Opt("GUS_RAM", "gus_ram", "Onboard RAM",
                   (Choice("256", "256 KB", 256), Choice("512", "512 KB", 512),
                    Choice("1024", "1 MB", 1024)), "1024")

# NIC host connection — free text, validated by the backends where used
# (net_bridge.c / net_tunnel.c / ne2k.c), as before.
OPT_NIC_BACKEND = Opt("NIC_BACKEND", "backend", "Host Backend", default="nat", text_len=48)
OPT_NIC_IPX     = Opt("NIC_IPX", "ipx_tunnel", "IPX Tunnel", default="off", text_len=96)
OPT_NIC_MAC     = Opt("NIC_MAC", "mac", "MAC Address", default="auto", text_len=24)
# The ISA NE2000's jumpers (86Box `ne2k`: base 300h · IRQ 3 by default).
OPT_NE2K_BASE   = Opt("NE2K_BASE", "base", "I/O Base",
                      _ch(("300", 0x300, "300h"), ("320", 0x320, "320h"),
                          ("340", 0x340, "340h"), ("360", 0x360, "360h")), "300")
OPT_NE2K_IRQ    = Opt("NE2K_IRQ", "irq", "IRQ", _ch(("3", 3), ("5", 5), ("9", 9), ("10", 10), ("11", 11)), "3")

# printer — 86Box lpt_prt_escp_config (names · choice order = its values)
OPT_PRT_PAPER   = Opt("PRT_PAPER", "paper_size", "Paper Size",
                      _ch(("letter", 0, "Letter"), ("a4", 1, "A4"),
                          ("legal_side", 2, "Legal (sideways)"), ("b4_side", 3, "B4 (sideways)")), "a4")
OPT_PRT_QUALITY = Opt("PRT_QUALITY", "quality", "Quality",
                      _ch(("draft", 0, "Draft"), ("lq", 1, "Letter Quality")), "draft")
OPT_PRT_AUTOLF  = Opt("PRT_AUTOLF", "auto_lf", "Auto LF", ON_OFF, "off")
# Where the pages go (docs/device/DESIGN-SERIAL-LPT.md §8.6): a PDF per job in the
# machine folder's PRINTOUT/, or a printer of this computer — `host_printer` names it:
# cups:<queue> (a CUPS queue) · ipp://<addr>:<port>/<path> (an IPP printer on the LAN).
OPT_PRT_OUTPUT  = Opt("PRT_OUTPUT", "output", "Output",
                      _ch(("pdf", 0, "PDF File"), ("host", 1, "Host Printer")), "pdf")
OPT_PRT_HOST    = Opt("PRT_HOST", "host_printer", "Printer", default="", text_len=96)

# com — the serial port of this computer the guest's is wired to (docs/device/DESIGN-SERIAL-LPT.md §9),
# by id (src/host/com_host.h) · "auto" = a USB serial adapter, when one is plugged in (§com-auto · user 2026-12-27) · "" = none.
OPT_COM_HOST    = Opt("COM_HOST", "host_port", "Host Port", default="auto", text_len=96)

# ---------------------------------------------------------------- devices --

_SB_COMMON = (OPT_SB_BASE, OPT_SB_IRQ, OPT_SB_DMA)

DEVICES = (
    # video — one 2D card
    Device("std",           "video", "Standard VGA (VBE 3.0)", bus="pci"),
    Device("cirrus_gd5446", "video", "Cirrus Logic GD5446", (OPT_VIDEO_BIOS,), bus="pci"),
    Device("s3_trio64",     "video", "S3 Trio64",           (OPT_VIDEO_BIOS,), bus="pci"),
    Device("s3_virge_dx",   "video", "S3 ViRGE/DX",         (OPT_VIDEO_BIOS,), bus="pci"),
    # The basic VGA on the ISA bus (86Box `vga`, IBM VGA).  BIOS = our SeaVGABIOS ISA
    # build, or `real` = 86Box's ibm_vga.bin (the 486 instrument board's oracle card).
    Device("vga",           "video", "IBM VGA (ISA)",       (OPT_VIDEO_BIOS,), bus="isa"),
    # The Trio64 on the local bus (86Box `s3_trio64_vlb`, Phoenix BIOS = the PCI card's
    # 86c764x1.bin): same chip, CR36 bus strap = VLB, linear window from CR59/CR5A.
    Device("s3_trio64_vlb", "video", "S3 Trio64 (VLB)",     (OPT_VIDEO_BIOS,), bus="isa"),
    # The Cirrus GD5428 on the local bus (86Box `cl_gd5428_migrated_vlb`, its Generic BIOS =
    # Cirrus «CL-GD542X VGA BIOS 1.41» vlbusjapan.BIN): 2 MB · no PCI · SR17 bus = VESA ·
    # linear window from SR07[7:4] (below 16 MB) · BitBLT through GR20-GR3x only (no MMIO).
    Device("cirrus_gd5428_vlb", "video", "Cirrus Logic GD5428 (VLB)", (OPT_VIDEO_BIOS,), bus="isa"),
    # 3dfx Voodoo3 2000 PCI (86Box `voodoo3_2k_pci`: Banshee-class 2D/3D · 16 MB SDRAM · ROM 2k11sd.rom) —
    # docs/device/DESIGN-P4-CLASS.md §4 (V0–V6 done) — the P4 Class's card (M0).
    Device("voodoo3_2k_pci", "video", "3dfx Voodoo3 2000 (PCI)", (OPT_VIDEO_BIOS,), bus="pci"),
    # §v2 (docs/device/DESIGN-PARAVIRT-DEVICES.md V2) — the VM world's display cards (QEMU's, as it builds them).
    # bochs-display: the Standard VGA's DISPI framebuffer without the legacy VGA (1234:1111 · class 0380h · BAR2 MMIO ·
    # Linux `bochs` DRM · the VBIOS draws text into the framebuffer).  virtio-vga: the Standard VGA + a virtio-gpu
    # (1af4:1050 · Linux `virtio_gpu` · Windows viogpudo) — only while Machine ▶ Board & BIOS ▶ VirtIO is on.
    Device("bochs_display", "video", "Bochs Display (VBE, no VGA)", bus="pci", paravirt=True),
    Device("virtio_vga",    "video", "VirtIO VGA (virtio-gpu)",     (OPT_VGPU_3D,), bus="pci", paravirt=True),
    # §x3 — VMware SVGA II, 2D only (15ad:0405 · BAR0 I/O registers · BAR1 VRAM · BAR2 command FIFO · QEMU vmware-svga's VBIOS):
    # Win9x vmdisp9x (vmwsmini) · Linux `vmwgfx` · VMware Tools' drivers.  No SVGA3D (DESIGN-PARAVIRT-DEVICES §X3).
    Device("vmware_svga",   "video", "VMware SVGA II",              bus="pci", paravirt=True),

    # addon3d — a 3dfx card beside the 2D card (86Box `voodoo` + its `type`)
    Device("voodoo1", "addon3d", "3dfx Voodoo Graphics",
           (OPT_V3D_FB, OPT_V3D_TEX, OPT_V3D_THR, OPT_V3D_SLI)),
    Device("voodoo2", "addon3d", "3dfx Voodoo 2",
           (OPT_V3D_FB, OPT_V3D_TEX, OPT_V3D_THR, OPT_V3D_SLI)),
    # X2 (docs/device/DESIGN-PARAVIRT-DEVICES.md §8.7 · SPEC-GLIDE-PT.md) — not a card: the guest's Glide calls go to the
    # host GPU through a wrapper GLIDE2X.DLL and an IVSHMEM share of its own (subsystem 1af4:4750).
    Device("glide_pt", "addon3d", "Glide pass-through", bus="pci", paravirt=True),

    # sound — four ISA slots (86Box sndcard..sndcard4)
    Device("sb16",    "sound", "Sound Blaster 16",
           _SB_COMMON + (OPT_SB_DMA16, OPT_SB_OPL, OPT_SB_ADLIB, OPT_SB_BASE401,
                         OPT_SB_MICIN, OPT_SB_LINEIN), group="sb"),
    Device("sbprov2", "sound", "Sound Blaster Pro 2",
           _SB_COMMON + (OPT_SB_DSPVER, OPT_SB_OPL, OPT_SB_ADLIB,
                         OPT_SB_MICIN, OPT_SB_LINEIN), group="sb"),
    Device("sbawe32", "sound", "Sound Blaster AWE32",
           _SB_COMMON + (OPT_SB_DMA16, OPT_SB_OPL, OPT_SB_ADLIB, OPT_SB_BASE401,
                         OPT_AWE_EMU, OPT_AWE_RAM, OPT_SB_MICIN, OPT_SB_LINEIN), group="sb"),
    Device("sbawe64", "sound", "Sound Blaster AWE64",
           _SB_COMMON + (OPT_SB_DMA16, OPT_SB_OPL, OPT_SB_ADLIB, OPT_SB_BASE401,
                         OPT_AWE_EMU, OPT_AWE_RAM, OPT_SB_MICIN, OPT_SB_LINEIN), group="sb"),
    # The stand-alone FM card — what sb16.c gives when there is no Blaster.
    Device("adlib",   "sound", "AdLib", group="sb"),
    Device("gus",     "sound", "Gravis UltraSound",
           (OPT_GUS_BASE, OPT_GUS_IRQ, OPT_GUS_DMA, OPT_GUS_RAM), group="gus"),
    Device("gusv37",  "sound", "Gravis UltraSound (rev 3.7)",
           (OPT_GUS_BASE, OPT_GUS_IRQ, OPT_GUS_DMA, OPT_GUS_RAM), group="gus"),

    # midi_out — the synth on the MPU-401 wire (86Box midi_device)
    Device("fluidsynth", "midi_out", "General MIDI (FluidSynth)"),
    Device("mt32",       "midi_out", "Roland MT-32"),
    Device("mt32_new",   "midi_out", "Roland MT-32 (new)"),
    Device("cm32l",      "midi_out", "Roland CM-32L"),
    Device("cm32ln",     "midi_out", "Roland CM-32LN"),
    Device("sc55_100",   "midi_out", "Roland SC-55 v1.00"),
    Device("sc55_110",   "midi_out", "Roland SC-55 v1.10"),
    Device("sc55_120",   "midi_out", "Roland SC-55 v1.20"),
    Device("sc55_121",   "midi_out", "Roland SC-55 v1.21"),
    Device("sc55_200",   "midi_out", "Roland SC-55 v2.00"),
    Device("sc55mk2",    "midi_out", "Roland SC-55mkII"),

    # nic — 86Box net_01_card
    Device("ne2000", "nic", "NE2000 (Realtek RTL8029)",
           (OPT_NIC_BACKEND, OPT_NIC_IPX, OPT_NIC_MAC), bus="pci"),
    # The ISA card (86Box `ne2k`, Novell NE2000) — the 486 boards'.
    Device("ne2k", "nic", "Novell NE2000 (ISA)",
           (OPT_NE2K_BASE, OPT_NE2K_IRQ, OPT_NIC_BACKEND, OPT_NIC_IPX, OPT_NIC_MAC), bus="isa"),
    # §virtio-net (docs/device/DESIGN-PARAVIRT-DEVICES.md V1) — the VM ecosystem's NIC: Linux (in-box) ·
    # Windows (virtio-win NetKVM).  The same host backend as the NE2000 — one NIC carries it.
    Device("virtio_net", "nic", "VirtIO Network (virtio-net)",
           (OPT_NIC_BACKEND, OPT_NIC_IPX, OPT_NIC_MAC), bus="pci", paravirt=True),

    # com / lpt — what hangs on the port; the ports themselves are the chassis
    # (`serial_enabled` / `parallel_enabled`).
    # lpt: 86Box lpt_prt_escp_device — each job a PDF in the machine folder's PRINTOUT/
    # (docs/device/DESIGN-SERIAL-LPT.md §8).
    Device("dot_matrix", "lpt", "Epson ESC/P 2 Printer",
           (OPT_PRT_OUTPUT, OPT_PRT_HOST, OPT_PRT_PAPER, OPT_PRT_QUALITY, OPT_PRT_AUTOLF)),
    Device("host_serial", "com", "Host Serial Port", (OPT_COM_HOST,)),
)

# Setup value-column spellings (17 cells) where the label is longer.
_SHORT = {
    "std": "Standard VGA", "cirrus_gd5446": "Cirrus GD5446",
    "voodoo1": "Voodoo Graphics", "voodoo2": "Voodoo 2", "glide_pt": "Glide PT",
    "sb16": "SB16", "sbprov2": "SB Pro 2", "sbawe32": "SB AWE32", "sbawe64": "SB AWE64",
    "gus": "GUS", "gusv37": "GUS rev 3.7", "fluidsynth": "GM (FluidSynth)", "ne2000": "NE2000",
    "ne2k": "NE2000 (ISA)", "s3_trio64_vlb": "Trio64 (VLB)", "cirrus_gd5428_vlb": "GD5428 (VLB)",
    "voodoo3_2k_pci": "Voodoo3 2000", "virtio_net": "VirtIO Net",
    "bochs_display": "Bochs Display", "virtio_vga": "VirtIO VGA", "vmware_svga": "VMware SVGA",
    "mt32_new": "MT-32 (new)", "dot_matrix": "ESC/P 2 Printer", "sc55_100": "SC-55 v1.00", "sc55_110": "SC-55 v1.10",
    "sc55_120": "SC-55 v1.20", "sc55_121": "SC-55 v1.21", "sc55_200": "SC-55 v2.00",
}
from dataclasses import replace as _replace  # noqa: E402
DEVICES = tuple(_replace(d, short=_SHORT.get(d.name, "")) for d in DEVICES)

# The midi_out device order IS the runtime model number midi_mt32_init / midi_sc55_init
# take (setup_cfg.h midi_model: 0 = GM, 1..4 = MT-32 family, 5..10 = SC-55 family).
MIDI_MODEL_ORDER = ("fluidsynth", "mt32", "mt32_new", "cm32l", "cm32ln",
                    "sc55_100", "sc55_110", "sc55_120", "sc55_121", "sc55_200", "sc55mk2")

SLOT_CLASSES = {          # class → label
    "video":    "Video Card",
    "addon3d":  "3D Add-on",
    "sound":    "Sound Card",
    "midi_out": "MIDI Out",
    "nic":      "Network Adapter",
    "com":      "Serial Port Device",
    "lpt":      "Parallel Port Device",
}

CPUS = (
    Cpu("pentium2",   "Intel Pentium II (Klamath)", 0, "Pentium II"),
    Cpu("pentiumpro", "Intel Pentium Pro",          1, "Pentium Pro"),
    # 486 Class (docs/device/DESIGN-486-CLASS.md §5): 86Box i486dx2 — no CPUID.
    Cpu("i486dx2",    "Intel 486DX2",               2, "486DX2"),
    # P4 Class (docs/device/DESIGN-P4-CLASS.md §5 C0): Northwood B0 0F24h, 400 FSB.
    Cpu("pentium4",   "Intel Pentium 4 (Northwood)", 3, "Pentium 4"),
)

# 8 MB is the floor (below it SeaBIOS's ZoneHigh falls back to 256 KB, too tight for
# the option-ROM stack); 1 GB the top this board model sizes (setup_cfg.h ram_mb).
_PC_RAM = (8, 16, 32, 64, 128, 256, 512, 1024)

_PC_SLOTS = (
    Slot("video",    "video",    "Video Card",   "std"),
    # §dual-head — a second PCI card for a second monitor (Windows 98 multi-monitor).
    # Only the cards 86Box + Win98 SE ran as the secondary (DESIGN-DEVICE-OPTIONS §1.2):
    # the Trio64's drivers (in-box and S3 v2.11.03) refuse multi-monitor.
    # Windows XP: neither starts there as the second card (code 10 — its S3 driver claims A0000 · C0000 for itself alone);
    # bochs_display has no legacy VGA at all and runs with our driver (osa-bochsvbe.iso) — DESIGN-DUAL-HEAD §1.
    Slot("video2",   "video",    "Video Card 2",
         help="A second video card for a second monitor. Windows 98: GD5446 or ViRGE/DX. Windows XP: Bochs Display, with the OS Adapter display driver.",
         only=("cirrus_gd5446", "s3_virge_dx", "bochs_display")),
    Slot("addon3d",  "addon3d",  "3D Add-on"),
    Slot("sound1",   "sound",    "Sound Card 1", "sb16"),
    Slot("sound2",   "sound",    "Sound Card 2"),
    Slot("sound3",   "sound",    "Sound Card 3"),
    Slot("sound4",   "sound",    "Sound Card 4"),
    Slot("midi_out", "midi_out", "MIDI Out",     "fluidsynth"),
    Slot("nic1",     "nic",      "Network Adapter", "ne2000"),
    # Addresses = the board's Super I/O (DESIGN-SERIAL-LPT.md) — the port itself is
    # the chassis (`serial_enabled` / `parallel_enabled`, Machine tab).
    Slot("com1",     "com",      "COM1", "host_serial", help="First serial port (3F8h, IRQ 4)."),
    Slot("com2",     "com",      "COM2", help="Second serial port (2F8h, IRQ 3)."),
    Slot("lpt1",     "lpt",      "LPT1", "dot_matrix", help="Parallel port (378h, IRQ 7)."),
)
# P4 Class (i845 · GA-8IRX): the sound is on the board (CT5880 · Machine ▶ Integrated Peripherals ▶ Onboard
# Audio) — no Sound Blaster by default (Q9 · user 11-30).
_P4_SLOTS = tuple(_replace(sl, default="none") if sl.name == "sound1" else sl for sl in _PC_SLOTS)
# 486 Class boards (docs/device/DESIGN-486-CLASS.md): ISA + VLB — no PCI, so no
# 3D add-on; the NIC is the ISA NE2000.  RAM = the board's 86Box range
# (1-64 MB) from 4 MB up.
_486_RAM = (4, 8, 16, 32, 64)
_486_SLOTS = (
    Slot("video",    "video",    "Video Card",   "vga"),
    Slot("sound1",   "sound",    "Sound Card 1", "sb16"),
    Slot("sound2",   "sound",    "Sound Card 2"),
    Slot("midi_out", "midi_out", "MIDI Out",     "fluidsynth"),
    Slot("nic1",     "nic",      "Network Adapter", "ne2k"),
    Slot("com1",     "com",      "COM1", "host_serial", help="First serial port (3F8h, IRQ 4)."),
    Slot("com2",     "com",      "COM2", help="Second serial port (2F8h, IRQ 3)."),
    Slot("lpt1",     "lpt",      "LPT1", "dot_matrix", help="Parallel port (378h, IRQ 7)."),
)

MACHINES = (
    # Boards of the PC/AT (Pentium II) class (2026-11-18: the class is the kind of
    # computer, these are its motherboards — Setup ▶ Machine ▶ Board & BIOS).
    Machine("90s",    "Generic i440FX (SeaBIOS)", _PC_SLOTS, short="Generic i440FX",
            cpus=("pentium2", "pentiumpro"), ram_mb=_PC_RAM),
    Machine("p65up5", "ASUS P/I-P65UP5 (Award BIOS)", _PC_SLOTS, short="ASUS P/I-P65UP5",
            cpus=("pentium2", "pentiumpro"), ram_mb=_PC_RAM),
    # 486 Class product board — SeaBIOS (8 MB floor: see _PC_RAM).
    Machine("486vlb", "Generic 486 VLB (SeaBIOS)", _486_SLOTS, short="Generic 486 VLB",
            cpus=("i486dx2",), ram_mb=(8, 16, 32, 64), bus="isa"),
    # 486 Class instrument board.
    Machine("vli486sv2g", "ASUS VL/I-486SV2GX4 (Award BIOS)", _486_SLOTS, short="ASUS VL/I-486SV2G",
            cpus=("i486dx2",), ram_mb=_486_RAM, bus="isa"),
    # P4 Class product board (DESIGN-P4-CLASS §7 · M0): 82845 MCH + AGP bridge + ICH2 — SeaBIOS.
    Machine("i845", "Generic i845 (SeaBIOS)", _P4_SLOTS, short="Generic i845",
            cpus=("pentium4",), ram_mb=_PC_RAM),
)


# The classes New Machine offers, in order.  Defaults = a top machine with that CPU
# (2026-11-19, from general knowledge of the period — no sales sheet checked):
#   Pentium II: a PII 300 on i440FX = 1997-98; its top desktops had 64 MB (32 MB the
#     common build; 128 MB became the top desktop size in 1999, with PII 400+/PIII).
#     2 GB disk = the largest FAT16 drive (MS-DOS 6.22 and the FreeDOS disk reach it
#     whole; a bigger disk needs FAT32 or partitions) — period drives were 4-6 GB.
#     Video: S3 ViRGE/DX (86C375, 1997) — the common card of 1997-98 PII OEM desktops;
#     Windows 98 has its driver (the first Windows 95 may not — pick Cirrus / Trio64 then).
#   486 (2026-11-19 user: «1992 급» instead of the Pentium 90 — a wider gap to the PII and
#     the years whose DOS games time themselves by the CPU; docs/device/DESIGN-486-CLASS.md):
#     a 486DX2-66 on a VLB board, 1992-93.  8 MB = the top desktop of 1992 (4 MB the common
#     build); 340 MB = a top IDE drive of 1992-93 (Maxtor/Conner 340 MB) — DOS 6.22 takes it
#     whole.  Video: the board's ISA VGA (VLB SVGA cards come later).  CPU Speed (auto) =
#     Real-time on its boards (machine.c speed_auto_realtime).
#   Pentium 4 (docs/device/DESIGN-P4-CLASS.md M0 · 2026-12-05 user): a P4 2.4 GHz (Northwood) on
#     i845, 2002.  512 MB / 80 GB = a top desktop of 2002 (user).  Video: the Voodoo3 2000 PCI
#     (the class's built card — not 2002's top card); sound: the board's own CT5880 (Q9), so no
#     Blaster.  Windows XP: MBR only (no GPT on x86); 48-bit LBA from SP1, so the 128 GiB warning
#     stays for the first XP.  CPU Speed (auto) = Max.
#   Paravirtual (§nm-pv · 2026-12-05 user): both PCI classes ask.  Video = Standard VGA (Win9x
#     vmdisp9x · XP our Bochs driver · Linux bochs-drm) — virtio-vga has no XP / Win9x driver;
#     3D = Glide pass-through; NIC = virtio-net where its OSes have a driver (XP: virtio-win
#     0.1.173) — Win98 has none, so the PII keeps its NE2000.
# The list is in order of year (2026-12-05 user); DEFAULT_CLASS is New Machine's first pick and the
# class of a board no class claims.
DEFAULT_CLASS = "pentium2"
CLASSES = (
    MachineClass("i486",     "486 Class", "486DX2 66 MHz - VLB - 1992", "486DX2-66 PC",
                 board="486vlb", cpu="i486dx2", ram_mb=8, disk_mb=340, video="vga", disk_gpt=False, disk_max_mb=131072, monitor="none",
                 disk_sizes=(40, 80, 120, 240, 340, 540, 1024, 2048), year=1992),
    MachineClass("pentium2", "Pentium II Class", "PII 300 MHz - i440FX - 1997", "PII 300 PC",
                 board="90s", cpu="pentium2", ram_mb=64, disk_mb=2048, video="s3_virge_dx", disk_gpt=False, disk_max_mb=131072,
                 pv_video="std", pv_addon3d="glide_pt",
                 disk_sizes=(512, 1024, 2048, 4096, 8192, 16384, 32768), year=1997),
    MachineClass("pentium4", "Pentium 4 Class", "P4 2.4 GHz - i845 - 2002", "P4 2.4 GHz PC",
                 board="i845", cpu="pentium4", ram_mb=512, disk_mb=81920, video="voodoo3_2k_pci", disk_gpt=False, disk_max_mb=131072,
                 pv_video="std", pv_addon3d="glide_pt", pv_nic="virtio_net", fat_notes=False, monitor="lcd17-2002",
                 disk_sizes=(4096, 8192, 16384, 32768, 40960, 81920, 122880), year=2002),
)


# §os-preset — in order of year.  Korean and English editions: the same machine.
OS_PRESETS = (
    OsPreset("msdos",   "MS-DOS 6.x",       "486 Class - S3 Trio64 - SB16", "i486",
             ram_mb=32, disk_mb=512, video="s3_trio64_vlb", media="floppy"),
    OsPreset("win31",   "Windows 3.1",      "486 Class - S3 Trio64 - SB16", "i486",
             ram_mb=32, disk_mb=512, video="s3_trio64_vlb", media="floppy"),
    OsPreset("win95",   "Windows 95",       "Pentium II Class - S3 Trio64 - SB16", "pentium2",
             ram_mb=32, disk_mb=4096, video="s3_trio64"),
    OsPreset("win98",   "Windows 98",       "Pentium II Class - S3 Trio64 - SB16", "pentium2",
             ram_mb=128, disk_mb=4096, video="s3_trio64"),
    OsPreset("winxp",   "Windows XP",       "Pentium 4 Class - Voodoo3", "pentium4"),
    OsPreset("freedos", "FreeDOS 1.4",      "Pentium 4 Class - Voodoo3 - SB16", "pentium4",
             sound="sb16", freedos=True),
    OsPreset("linux",   "Linux (Debian 12)", "Pentium 4 Class - Voodoo3", "pentium4",
             now=True),       # apt and TLS refuse a clock before their signatures
)


# ------------------------------------------------------------------ queries --

def device(name: str):
    for d in DEVICES:
        if d.name == name.lower():
            return d
    return None


def machine(name: str):
    for m in MACHINES:
        if m.name == name.lower():
            return m
    return None


def slot(m, name: str):
    for s in m.slots:
        if s.name == name.lower():
            return s
    return None


def cpu(name: str):
    for c in CPUS:
        if c.name == name.strip().lower():
            return c
    return None


def choice_of(opt: Opt, spelling: str):
    for c in opt.choices:
        if c.ini == spelling.strip().lower():
            return c
    return None


def check():
    """Self-consistency — raises on a malformed table (run by the generator)."""
    cids = {}
    for d in DEVICES:
        assert d.cls in SLOT_CLASSES, d
        names = [o.name for o in d.options]
        assert len(names) == len(set(names)), f"{d.name}: duplicate option name"
        for o in d.options:
            if o.cid in cids:
                assert cids[o.cid] is o, f"cid {o.cid} reused by two options"
            cids[o.cid] = o
            if o.choices:
                assert choice_of(o, o.default), f"{o.cid}: default {o.default!r} not a choice"
                assert o.text_len == 0
            else:
                assert o.text_len > len(o.default)
    assert len({d.name for d in DEVICES}) == len(DEVICES)
    for m in MACHINES:
        for s in m.slots:
            assert s.cls in SLOT_CLASSES
            for n in s.only:
                assert device(n) and device(n).cls == s.cls, (m.name, s.name, n)
            if s.default != "none":
                d = device(s.default)
                assert d and d.cls == s.cls, (m.name, s)
                assert not d.hidden, (m.name, s, "slot default is hidden")
                assert not d.bus or d.bus == m.bus, (m.name, s, "card for another bus")
    for x in CPUS + MACHINES:
        assert x.short and len(x.short) <= 17, x
    for d in DEVICES:
        assert len(d.short or d.label) <= 17, f"{d.name}: needs a short label (<= 17 cells)"
    for m in MACHINES:
        assert m.cpus and all(cpu(c) for c in m.cpus), m.name
        assert m.ram_mb and list(m.ram_mb) == sorted(m.ram_mb), m.name
        assert m.cores
    assert sorted(c.model for c in CPUS) == list(range(len(CPUS)))
    dflt = [k for k in CLASSES if k.name == DEFAULT_CLASS]
    assert dflt and dflt[0].board, "DEFAULT_CLASS must be a ready class (New Machine's default)"
    for k in CLASSES:
        if k.board:
            m = machine(k.board)
            assert m and k.cpu in m.cpus and k.ram_mb in m.ram_mb, k.name
        assert k.disk_mb > 0 and k.ram_mb > 0, k.name
        assert not k.video or (device(k.video) and device(k.video).cls == "video"), k.name
        assert not k.video or not device(k.video).hidden, (k.name, "default card is hidden")
        assert not (k.video and k.board) or not device(k.video).bus or device(k.video).bus == machine(k.board).bus, k.name
        # §disk-sizes — a short list (one screen) that holds the default
        assert 0 < len(k.disk_sizes) <= 8 and list(k.disk_sizes) == sorted(set(k.disk_sizes)), k.name
        assert k.disk_mb in k.disk_sizes, (k.name, "default disk size not in its list")
        # §nm-pv — the paravirtual defaults: real, offered devices of the right class, on a PCI board
        for n, cls in ((k.pv_video, "video"), (k.pv_addon3d, "addon3d"), (k.pv_nic, "nic")):
            if n:
                d = device(n)
                assert d and d.cls == cls and not d.hidden, (k.name, n)
                assert k.board and machine(k.board).bus == "pci", (k.name, "paravirtual defaults on a non-PCI class")
                assert not d.bus or d.bus == "pci", (k.name, n)
    for n in MIDI_MODEL_ORDER:
        assert device(n) and device(n).cls == "midi_out"
    for o in OS_PRESETS:                                  # §os-preset — real, offered things of its class's board
        k = [c for c in CLASSES if c.name == o.cls]
        assert k and k[0].board, (o.name, "class not ready")
        m = machine(k[0].board)
        assert not o.ram_mb or o.ram_mb in m.ram_mb, (o.name, "memory size its board does not take")
        for n, cls in ((o.video, "video"), (o.sound, "sound")):
            if n:
                d = device(n)
                assert d and d.cls == cls and not d.hidden and not d.paravirt, (o.name, n)
                assert not d.bus or d.bus == m.bus, (o.name, n, "not on its board's bus")
        assert o.media in ("cd", "floppy"), o.name
    return True
