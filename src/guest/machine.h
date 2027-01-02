#ifndef GUEST_MACHINE_H
#define GUEST_MACHINE_H

#include <efi.h>

/*
 * machine.h — WHICH machine we emulate, and standing it up.
 *
 * guest_machine_init() stands up the guest-side device models of the emulated
 * 1990s PC (PIC/PIT/CMOS/DMA/PCI[i440fx/piix3/piix4]/IDE/VGA/SB16/ne2k/SMM …).
 * Extracted into its own unit so the VMM entry (vmm_main) builds the guest
 * machine from one source.
 *
 * Guest-side emulation ONLY (KEEP — host-agnostic, no UEFI/Linux calls).  The
 * host I/O backends those devices ultimately talk to (disk image/block, display,
 * input, audio) are attached separately — that is §5.4 / phase 4.
 */
void guest_machine_init(void);

/* ==================================================================== */
/* Machine definition — the atom (docs/device/DESIGN-MACHINE.md D1/D2)          */
/* ==================================================================== */
/*
 * Pick a MACHINE and the board-level facts follow from it: which system ROM
 * runs, who owns the NVRAM layout, which gate the chipset turns an APM_CNT
 * write into SMI# through.  Letting those be picked one at a time is how a
 * machine that never existed gets built — measured: the SMI gate had become
 * `PIIX3 pair || PIIX4 APMC` inside piix3.c, i.e. the device code carrying a
 * fact the model had no place for, because the two firmwares we run arm
 * different gates and nothing above them said which machine was in play.
 *
 * Two machines exist today, and they are different KINDS (D4-b):
 *
 *   `90s`     PRODUCT.  An abstract late-90s PC, not a board that was ever
 *             sold: i440FX + PIIX3 plus the PIIX4 ACPI function at 00:01.3,
 *             which is the shape Bochs/QEMU's `pc` machine has and the shape
 *             SeaBIOS was written toward (smm_device_setup matches 8086:7113).
 *             Firmware is ours, so we control the whole story.
 *   `p65up5`  INSTRUMENT.  The period Award ROM 86Box's p65up5 runs, on our
 *             devices.  Dev-only (the ROM comes from the gitignored 86Box rom
 *             set).  It exists to measure how far our devices are from the
 *             oracle under IDENTICAL firmware — not as a product target.
 */
typedef enum {
    MACHINE_90S    = 0,   /* product default */
    MACHINE_P65UP5 = 1,   /* instrument axis — period Award ROM */
    /* 486 Class instrument board (docs/device/DESIGN-486-CLASS.md): ASUS
     * VL/I-486SV2GX4, SiS 85C471, ISA + VLB, its period Award ROM (86Box
     * `vli486sv2g`).  No PCI at all. */
    MACHINE_VLI486SV2G = 2,
    /* 486 Class PRODUCT board: the same SiS 471 ISA+VLB chassis under our
     * SeaBIOS (no PCI — shadow via the 471, VGA ROM via fw_cfg vgaroms/). */
    MACHINE_486VLB = 3,
    /* P4 Class board under construction (DESIGN-P4-CLASS §7): 82845 MCH + AGP bridge + ICH2 (P1-P2).
     * Hidden (ini only) until the class is switched on (M). */
    MACHINE_I845 = 4,
} machine_id_t;

/* The expansion bus the board has.  ISA_VLB = no PCI configuration space at
 * all: no CF8/CFC, no PCI functions; every card sits at fixed ISA addresses
 * and its ROM is an ISA option ROM in the C0000 window. */
typedef enum {
    MACHINE_BUS_PCI = 0,
    MACHINE_BUS_ISA_VLB,
} machine_bus_t;

/* The core-logic chipset — what owns the shadow window, SMRAM, port 92h. */
typedef enum {
    MACHINE_CHIPSET_I440FX_PIIX3 = 0,
    MACHINE_CHIPSET_SIS471,
    MACHINE_CHIPSET_I845_ICH2,         /* 82845 MCH + AGP bridge · ICH2 (LPC 1F.0 · IDE 1F.1 · SMBus 1F.3 · hub bridge 1E.0) */
} machine_chipset_t;

/* Which ROM image the machine boots. */
typedef enum {
    MACHINE_ROM_SEABIOS = 0,
    MACHINE_ROM_PERIOD_AWARD,
} machine_rom_t;

/* Which chipset gate arms APM_CNT (port 0xB2) -> SMI#.
 *
 * PIIX3_SMICNTL : PIIX3 ISA (00:01.0) SMICNTL bit 0 && SMIEN bit 7 — what a
 *                 period Award BIOS arms, and what 86Box models as
 *                 `apm_set_do_smi(apm, (0xA0 & 1) && (0xA2 & 0x80))`.
 * PIIX4_APMC    : PIIX4 ACPI (00:01.3) DEVACTB bit 25 (APMC_EN) — what a
 *                 QEMU-targeted SeaBIOS arms; it never looks at the PIIX3 pair.
 *
 * ★Measured 2026-08-12: gating on the PIIX3 pair alone hangs the SeaBIOS axis
 *   in early SMM setup, which is why this had to become a machine property
 *   rather than one of the two being declared "the" gate. */
typedef enum {
    MACHINE_SMI_GATE_PIIX3_SMICNTL = 0,
    MACHINE_SMI_GATE_PIIX4_APMC,
} machine_smi_gate_t;

typedef struct {
    machine_id_t        id;
    const char         *name;                /* ini spelling and log name */
    machine_rom_t       system_rom;
    machine_bus_t       bus;
    machine_chipset_t   chipset;
    /* The build embeds the NVRAM these ROMs authored (resources/nvram/, each keyed
     * by its ROM name).  TRUE only on the machines whose ROM wrote one — any
     * other firmware-owned NVRAM starts virgin. */
    BOOLEAN             nvram_seed;
    /* Is the system ROM a flash part (sysflash.c — SST 29EE010 at both
     * aliases)?  The PCI boards' are; the 486 board's is a plain EPROM
     * (86Box adds no flash device to vli486sv2g), so writes to it go nowhere. */
    BOOLEAN             rom_flash;
    /* Does the boot order live in CMOS 0x3C's low nibble (cmos_set_boot_sequence)?
     * A fact of ONE ROM — p65up5's NDKN0218, found by a Setup diff.  Patching it
     * into another Award ROM's NVRAM breaks that ROM's checksum (measured
     * 2026-11-20 on vli486sv2g: "CMOS checksum error" on every boot after the
     * first Save & Exit), so every other machine leaves the byte alone. */
    BOOLEAN             cmos_bootseq_3c;
    /* CPU Speed (auto) = Real-time on this board?  The 486 Class exists for exact
     * speed (DESIGN-486-CLASS — DOS games timed by the CPU); the PII class runs
     * as fast as it can (DESIGN-SETUP-LAYOUT §1: "CPU Speed (auto) = Max"). */
    BOOLEAN             speed_auto_realtime;
    BOOLEAN             engine_auto_hybrid;   /* Execution Engine (auto) = Hybrid (else JIT) — DESIGN-HYBRID §4 (P4 · 2026-12-06 user) */
    /* CPU Speed Max never below the part's clock?  Max's clock follows the host's
     * throughput (DESIGN-PACER §11) and dips under it in cold stretches — on the
     * 486 boards that is when the BIOS times the CPU ("at 50MHz" for a DX2-66,
     * measured 2026-11-20).  Only the exact-speed boards: a PII 300 runs slower than
     * the real part often enough (Windows work) that a floor would hold guest time
     * behind the wall clock there (user, 11-20). */
    BOOLEAN             max_floor_part_clock;
    /* TRUE = the system ROM owns the CMOS NVRAM layout, so our seeder stands
     * down and the axis persists to its own NVRAM file.  A period BIOS keeps
     * its Setup in the same registers we seed from the ini, reads back a third
     * value that is neither virgin nor anything it wrote, and branches on the
     * garbage (cmos_init). */
    BOOLEAN             firmware_owns_nvram;
    machine_smi_gate_t  smi_gate;
    /* Does the south bridge carry the PIIX4 ACPI function at 00:01.3?
     *
     * The product machine does, and that is not an accident to be corrected:
     * Bochs/QEMU's `pc` machine puts PIIX4's PM function on an i440FX+PIIX3
     * board, and SeaBIOS was written toward exactly that shape
     * (smm_device_setup matches 8086:7113).  It IS one machine, just not one
     * that was ever sold.
     *
     * The instrument machine must NOT: its whole job is to be the same machine
     * as 86Box's p65up5 under the same ROM, and measurement says that function
     * is the ONLY inventory difference left between the two (BDF and IDs match
     * everywhere else).  Without it, power management on that machine lives
     * where it lived on the period board — APM/SMM through the PIIX3 gate.
     *
     * ★Guest-visible: removing the function changes the PCI inventory, so the
     * instrument axis's snapshots are rejected by pci_inventory_hash and have
     * to be recaptured.  The product machine is untouched (DESIGN-MACHINE D5),
     * so no product asset moves. */
    BOOLEAN             has_piix4_acpi;
    /* A2 (DESIGN-P4-CLASS §6) — the CPU's local APIC is modelled (guest/irq/lapic.c): IA32_APIC_BASE resets to
     * FEE00900h, CPUID.1:EDX.APIC follows its enable, FEE00000 decodes.  Off = the old «no LAPIC» machine (the
     * period PII/Pentium boards and the 486 — their CPUs' APICs are not modelled; the 8259 alone). */
    BOOLEAN             has_lapic;
    /* Do the i440FX DRB registers (00:00.0 0x60-0x67) re-derive themselves
     * from the installed memory on every write, instead of keeping what the
     * guest wrote?
     *
     * ★This one is NOT a property of the silicon.  On a real 440FX a DRB is an
     * ordinary read/write config register: the BIOS sizes DRAM and writes the
     * row map, and it sticks.  It is a property of the ORACLE — 86Box's memory
     * size is fixed when the machine is built, so intel_4x0.c re-derives all
     * eight rows from its own DIMM population on any write into that range
     * (spd_write_drbs).  There is no SPD→DRB path in hardware to model.
     *
     * The instrument machine mirrors it anyway, because its whole job is to be
     * byte-comparable with 86Box under the same ROM: measured 2026-08-12 with a
     * 32 MB guest, the two axes issue IDENTICAL DRB writes (10×8, then 00×8,
     * then a 10,20,…,80 ramp) and then read back 10,20,…,80 here against
     * 01,02,03,04,04,04,04,04 there — a diff that says nothing about us.
     *
     * The product machine must NOT: firmware that sizes memory by writing a
     * DRB and reading it back would find its value gone.  SeaBIOS is the axis
     * we are protecting (DESIGN-MACHINE D5 — the firmware stays as it is and
     * the chipset differs per machine). */
    BOOLEAN             drb_mirrors_installed_rows;
    /* §post-jit — the BIOS's speed test overflows when the host CPU runs it (#DE for ever): HV_ONLY cannot start this
     * board, and Hybrid runs its POST on the JIT (hyb_meter.c hyb_post_begin). */
    BOOLEAN             post_needs_jit;
    /* Does the PIIX3 IDE bus-master BAR (00:01.1 0x20) decode only 16 bits,
     * i.e. do bytes 2-3 read 0 so the all-ones size probe answers 0x0000FFF1?
     *
     * Both answers are defensible and each belongs to one firmware:
     *   · The part decodes I/O, so its upper half is reserved and reads 0 —
     *     that is what the oracle answers (0xFFF1, measured 2026-08-12) and
     *     what the datasheet says.
     *   · SeaBIOS sizes a BAR as ~(readback & mask)+1 over the full 32 bits,
     *     so a zero upper half reads as a ~4 GB region and it panics with
     *     "PCI: out of I/O address space" — measured before, and again when
     *     this was briefly hardwired to 0 for both machines (the product
     *     machine stopped reaching a video mode at all).  QEMU, the platform
     *     SeaBIOS was written against, returns all-ones there.
     *
     * So the instrument machine answers like the period silicon and the
     * product machine like the platform its firmware targets. */
    /* Does the board carry a Winbond W83877F Super I/O?
     *
     * The instrument machine does — 86Box's p65up5 init hangs one on
     * (m_at_socket7.c, `W83877F | W83877_3F0`), its period Award ROM programs
     * it, and without the chip that whole configuration sequence lands on a
     * port nobody owns.  The chip is also what makes 0x3F0/0x3F1 belong to
     * configuration rather than to the floppy controller.
     *
     * The product machine does NOT, and that is not a gap to fill later:
     * SeaBIOS never programs a super I/O, so the chip would have nothing to
     * do but hold registers, while its ownership of 0x3F0/0x3F1 is a real
     * behaviour change for no gain.  On that machine the COM/LPT ports simply
     * power up at their legacy addresses, which is the chassis SeaBIOS was
     * written for.  docs/device/DESIGN-SERIAL-LPT.md §2.3. */
    BOOLEAN             has_w83877_superio;
    BOOLEAN             ide_bmiba_decodes_16bit;
    /* Does the PIIX3 IDE function (00:01.1) come up already decoding, i.e. is
     * its POR command 0x07 (I/O + MEM + bus master) with both IDETIM decode
     * bits (0x41/0x43 bit 7) already set?
     *
     * The silicon says no.  82371SB: PCICMD resets to 0x0000 (only the MEM bit
     * is hardwired 1 on this function) and IDETIM resets to 0x0000, so the
     * legacy 1F0/170 decode is OFF until firmware turns it on.  Measured
     * 2026-08-12 on the period Award ROM: the oracle answers 0x2800002 / 0x00
     * to the BIOS's first read of each and the BIOS then writes the enables —
     * we answered 0x2800007 / 0x80, i.e. a machine that was already on.
     *
     * The product machine must say yes, and for a reason that outlives this
     * diff: SeaBIOS never writes IDETIM at all (it takes IDE from fw_cfg and
     * only enables I/O+MEM in the command register), so a machine whose decode
     * gate starts closed has no disks under our own firmware.  The bus-master
     * bit is the same class — DOS UltraDMA drivers (FreeDOS UDVD2) read command
     * bits 0+2, and SeaBIOS's pci_config_maskw preserves whatever bit 2 holds,
     * so the "BIOS already enabled it" state has to come from the POR value.
     *
     * So: the instrument machine boots the part as it left the fab, and the
     * product machine boots it as its firmware assumes it was left by a BIOS
     * that is not there (DESIGN-MACHINE D5). */
    BOOLEAN             ide_enabled_at_por;
} machine_def_t;

/* The machine this run is on.  Resolved once from the ini (setup_cfg), then
 * cached.  Never NULL — a machine whose ROM is not embedded in this build
 * degrades to the product machine AS A WHOLE (see machine.c), because half a
 * machine is the very thing this model exists to prevent. */
const machine_def_t *machine_get(void);
/* P2 — where the add-in PCI slots are: behind the ICH2 hub bridge (00:1E.0), or bus 0 (NULL). */
struct pci_device;
struct pci_device *machine_pci_slot_parent(void);
/* The device number of add-in slot `slot` (1-based) on this board's slot bus: the 90s board's 09h-0Dh
 * (board_slots.inc) · the i845 board's 00h-05h (GA-8IRX PCI1-6 · board_i845.inc).  0xFF = no such slot.
 * Slot 2 = the NIC · 3-4 = Voodoo add-ons · 5 = a second video card · the USB 2.0 card the first free from the
 * end — the same slot numbers on both boards. */
UINT8 machine_pci_slot_dev(int slot);
int   machine_pci_slots(void);
UINT8 machine_pci_free_slot(void);   /* the first free add-in slot from the end · 0xFF = none */
void ich2_hub_bridge_init(void);

/* ini value <-> machine id.  The names live in ONE table (machine.c); the
 * config layer asks rather than keeping its own copy. */
BOOLEAN     machine_lookup(const char *name, UINT8 *id_out);
const char *machine_id_name(UINT8 id);

/* A machine's definition by id (NULL if none) — for showing a machine that is not
 * (yet) the running one, e.g. the Setup Machine tab's pending choice. */
const machine_def_t *machine_def(UINT8 id);

/* Can this build stand the machine up?  FALSE for a machine whose system ROM is
 * not embedded (machine_get would degrade it to `90s`). */
BOOLEAN machine_available(UINT8 id);

/* Devices ▶ Serial/Parallel are cables: plug/unplug to match setup_cfg, live. */
void machine_port_devices_sync(void);

#endif /* GUEST_MACHINE_H */
