/*
 * Intel 82371SB (PIIX3) PCI-ISA Bridge — Device 0:1.0
 *
 * References:
 *   Intel 82371SB (PIIX3) datasheet
 *   Bochs iodev/pci2isa.cc
 */

#include "guest/pci/piix3.h"
#include "guest/pci/piix3_usb.h"
#include "guest/irq/ioapic.h"     /* ICH2 GEN_CNTL APIC_EN → the I/O APIC decode (A1) */   /* CR 0x6A bit 4 shows/hides 00:01.2 */
#include "guest/a20.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"
#include "guest/pci/piix4_acpi.h"
#include "guest/machine.h"     /* machine_get — which SMI gate this board has */
#include "guest/pic/pic.h"
#include "guest/pic_spec.h"   /* IRQ_IDE_PRI / IRQ_IDE_SEC */
#include "guest/smm.h"
#include "guest/ioport.h"
#include "driver/acpi_pm.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "vm.h"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t piix3_snap_ops;

static pci_device_t *piix3_dev;

/* ================================================================== */
/* Config write callback                                               */
/* ================================================================== */

/*
 * Update ISA device decode enables based on XBCS register (config 0x4E).
 *
 * 82371SB datasheet, Section 4.1.20 (XBCS — X-Bus Chip Select Register):
 *   Bit 0: RTC decode enable (ports 0x70-0x71)
 *   Bit 1: Keyboard controller decode enable (ports 0x60, 0x64)
 *   Bit 2: BIOSCS# write-protect enable (we do not model a flash part)
 *   Bit 4/5: mouse IRQ12 / coprocessor error enable
 *   Bit 6/7: lower / extended BIOS enable
 *
 * ★The RTC bit was on bit 2 here (and the reset value 0x06 matched that
 * reading), which is off by two from the datasheet.  Caught 2026-08-04 by
 * diffing our PCI config trace against 86Box running the same period Award
 * BIOS: the very first config access of POST is a read-modify-write of this
 * register, and 86Box answered 0x03 (RTC+KBC on) where we answered 0x06.
 * The old mapping was self-consistent, so nothing broke — until a real BIOS
 * touches bit 2 to unlock BIOSCS#, which under the old reading would have
 * silently switched the RTC decode off instead.
 */
static void update_isa_decode(pci_device_t *dev)
{
    UINT8 xbcs = dev->config[0x4E];

    /* RTC: ports 0x70-0x71 */
    ioport_set_decode_range(0x70, 2, (xbcs & (1 << 0)) ? TRUE : FALSE);

    /* Keyboard controller: ports 0x60, 0x64 */
    BOOLEAN kbd_en = (xbcs & (1 << 1)) ? TRUE : FALSE;
    ioport_set_decode(0x60, kbd_en);
    ioport_set_decode(0x64, kbd_en);
}

static void piix3_config_write(pci_device_t *dev, UINT8 reg,
                               UINT8 old_val, UINT8 new_val)
{
    (void)new_val;

    /* §usb-enable — CR 0x6A bit 4 is the PIIX3's USB function switch.
     * 86Box: `dev->max_func = 1 + !!(val & 0x10)`, i.e. function 2 appears on
     * the bus only once this is set.  The part ships with it clear, so a BIOS
     * that never writes it sees a two-function PIIX3, which is also a real
     * configuration — this is a switch, not an initialisation step. */
    if (reg == 0x6A)
        piix3_usb_set_enabled((dev->config[0x6A] & 0x10) != 0);

    /* PIRQ routing registers: 0x60-0x63 */
    if (reg >= 0x60 && reg <= 0x63) {
        UINT8 old_pirq[4], new_pirq[4];
        for (int i = 0; i < 4; i++) {
            new_pirq[i] = dev->config[0x60 + i];
            old_pirq[i] = new_pirq[i];
        }
        old_pirq[reg - 0x60] = old_val;
        pci_irq_routing_changed(old_pirq, new_pirq);
    }

    /* XBCS: ISA device decode control */
    if (reg == 0x4E)
        update_isa_decode(dev);

    /* SMIREQ (0xAA/0xAB) is write-to-CLEAR, not write-to-set: the guest hands
     * back a mask of the bits it wants KEPT.  The generic writable-mask path
     * has already stored the raw byte, so undo that and apply the AND — same
     * as 86Box (`fregs[0xAA] &= val`, and for PIIX3 `fregs[0xAB] &= val & 1`).
     * Without this a handler could never acknowledge its own request and would
     * see the same reason forever. */
    if (reg == 0xAA)
        dev->config[0xAA] = old_val & new_val;
    else if (reg == 0xAB)
        dev->config[0xAB] = old_val & (new_val & 0x01);
}

/* ================================================================== */
/* ELCR I/O ports (0x4D0-0x4D1)                                       */
/* ================================================================== */

static UINT8 elcr_read(UINT16 port)
{
    return pic_get_elcr((UINT8)(port - 0x4D0));
}

static void elcr_write(UINT16 port, UINT8 val)
{
    if (pic_get_elcr((UINT8)(port - 0x4D0)) != val)      /* rare — firmware, the OS's IRQ steering */
        serial_printf("[ELCR] %x %02x -> %02x\n", (UINT64)port, (UINT64)pic_get_elcr((UINT8)(port - 0x4D0)), (UINT64)val);
    pic_set_elcr((UINT8)(port - 0x4D0), val);
}

/* ================================================================== */
/* APM ports (0xB2-0xB3) — stub                                       */
/* ================================================================== */

static UINT8 apm_cmd;   /* last APM command byte (port 0xB2) */
static UINT8 apm_sts;   /* APM status byte (port 0xB3) */

static UINT8 apm_read(UINT16 port)
{
    return (port == 0xB2) ? apm_cmd : apm_sts;
}

/* Does the chipset currently turn an APM_CNT write into SMI#?
 *
 * WHICH gate is a property of the machine, not of this device — the two
 * firmwares we run arm different ones, both authentically, because they were
 * written for different boards (machine.h::machine_smi_gate_t).  This used to
 * read `PIIX3 pair || PIIX4 APMC`: accepting both is what a device model has
 * to do when nothing above it knows which machine is in play, and it makes a
 * machine where an APM write can fire SMI# through a gate the firmware in the
 * socket never touched.  See docs/device/DESIGN-MACHINE.md. */
static BOOLEAN apm_smi_armed(void)
{
    if (machine_get()->smi_gate == MACHINE_SMI_GATE_PIIX4_APMC)
        return piix4_acpi_apmc_smi_enabled();

    /* PIIX3 ISA (00:01.0) SMICNTL bit 0 && SMIEN bit 7 — 86Box models the same
     * pair as `apm_set_do_smi(apm, (0xA0 & 1) && (0xA2 & 0x80))`. */
    return piix3_dev &&
           (piix3_dev->config[0xA0] & 0x01) &&
           (piix3_dev->config[0xA2] & 0x80);
}

static void apm_write(UINT16 port, UINT8 val)
{
    if (port == 0xB2) {
        apm_cmd = val;
        if (!apm_smi_armed()) {
            /* Latch the command and stop — no SMI#, and therefore no SMIREQ
             * either.  The two must move together: a recorded reason for an
             * SMI that never fired is worse than neither. */
            return;
        }
        if (smi_log_on()) {
            serial_print("[PIIX3] SMI# triggered, APM cmd=0x");
            serial_print_hex(val);
            serial_print("\n");
        }
        /* ★Record WHY the SMI fired, in SMIREQ (config 0xAA) bit 7.
         *
         * The chipset — not the APM latch — owns this.  86Box does it in
         * `piix_apm_out()`, and it is the half we were missing: an SMI handler
         * reads SMIREQ to learn which source called it.  Answering 0 there
         * means "nobody asked", so a handler that dispatches on the reason
         * takes a different branch than it does on real hardware.
         *
         * Measured 2026-08-11 with the period Award BIOS on both axes: the two
         * config streams run byte-identical for 38 accesses and then split at
         * the first read of this register — us 0x00, the oracle 0x80 — after
         * which the PM code writes different values to SMICNTL/SMIEN.
         *
         * ★It is set only on the armed path (the early return above), because
         * the reason and the SMI must move together — a handler that reads a
         * reason for an SMI that never fired is worse off than one that reads
         * nothing. */
        if (piix3_dev && pci_cfg_read16(piix3_dev->config, PCI_DEVICE_ID) == 0x7000)
            piix3_dev->config[0xAA] |= 0x80;          /* PIIX3 SMIREQ APMC — the ICH2 reports it in SMI_STS */

        /* ACPI enable/disable intercept before SMI delivery */
        piix4_acpi_generate_smi(val);
        smm_enter();
    } else {
        apm_sts = val;
    }
}

/* ================================================================== */
/* PCI RST_CNT register (0xCF9) + System Control Port A (0x92)         */
/* ================================================================== */

/*
 * PIIX3 Reset Control Register.  Datasheet §7.1 / Bochs
 * iodev/pci2isa.cc:327-337.
 *
 * Layout (8 bits):
 *   bit 0    — reserved
 *   bit 1    — RCPU (System Reset type select): 1 = hard (chipset
 *              RESET#, full PCIRST# to all devices), 0 = soft (CPU
 *              INIT only).  Latched on every write.
 *   bit 2    — SRST (System Reset): writing 1 triggers the reset using
 *              the currently latched bit-1 value.  Bochs and QEMU
 *              (hw/isa/piix.c:269-278) both trigger on any write that
 *              has bit 2 set — no rising-edge detection.
 *   bits 7:3 — reserved
 *
 * Mapping policy:
 *   RCPU=0 (soft) → VM_RESET_SOFT.  CPU INIT only, queued for the run
 *                   loop; reset_cpu() restarts at the reset vector with
 *                   device + memory state preserved (AT-era warm-boot).
 *   RCPU=1 (hard) → host_reset_warm().  Chipset RESET# semantics is
 *                   realized by re-exec'ing the VMM process so the
 *                   firmware POST runs again (boot screen + SeaBIOS POST)
 *                   instead of a shortcut to the reset vector.  Does not return.
 *
 * SeaBIOS's hard-reboot signature is `outb(0x02, 0xCF9); outb(0x06, 0xCF9)`:
 * the first write arms the hard-reset latch without triggering, the
 * second triggers with the latch still set — RCPU=1, takes the warm
 * UEFI reset path above.
 */
static UINT8 rst_cnt_latch;

static UINT8 reset_read(UINT16 port)
{
    (void)port;
    return rst_cnt_latch;
}

static void reset_write(UINT16 port, UINT8 val)
{
    (void)port;
    /* Always update the latch; keep only the type-select bit. */
    rst_cnt_latch = val & 0x02;
    if (val & 0x04) {
        if (rst_cnt_latch & 0x02) {
            serial_printf("[RESET SRC] CF9 ← %x (RCPU=1 → UEFI Warm)\n",
                          (UINT64)val);
            host_reset_warm();   /* does not return */
        } else {
            serial_printf("[RESET SRC] CF9 ← %x (RCPU=0 → SOFT)\n",
                          (UINT64)val);
            vm_request_reset(VM_RESET_SOFT);
        }
    }
}

/* System Control Port A (0x92) — the shared model is in guest/a20.c (port92_*). */

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

int piix3_ide_irq(UINT8 channel)
{
    if (channel == 0) return IRQ_IDE_PRI;
    /* MBIRQ0 (70h) is a PIIX3 register.  On the ICH2 board piix3_dev is the LPC bridge, whose 70h is
     * reserved (reads 0) — read as MBIRQ0 that routed the secondary channel to IRQ 0 (V7: Win98's
     * ESDI_506 timed out on the CD and failed the channel with Code 10).  ICH2 IDE = IRQ 14/15. */
    if (!piix3_dev || pci_cfg_read16(piix3_dev->config, PCI_DEVICE_ID) != 0x7000) return IRQ_IDE_SEC;
    UINT8 m = piix3_dev->config[0x70];
    if (m & 0x20) return IRQ_IDE_SEC;     /* legacy */
    if (m & 0x80) return -1;              /* MIRQ0 routing disabled */
    return m & 0x0F;                      /* MIRQ0 -> routed ISA line */
}

void piix3_init(void)
{
    pci_device_t *d = pci_add_device(0, 1, 0);
    if (!d) return;
    piix3_dev = d;

    /* Fill config space */
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);       /* Intel */
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x7000);       /* 82371SB PIIX3 ISA */
    /* Command: bits 0-2 (I/O, Memory, Bus Master) are HARDWIRED to 1 on this
     * function — the ISA bridge always decodes.  Only bit 3 (special cycles)
     * and bit 8 (SERR# enable) move; see the writable mask below.  86Box
     * models the same rule in its write path:
     *   `fregs[0x04] = (val & 0x08) | 0x07;`  and  `fregs[0x05] = val & 0x01;` */
    pci_cfg_write16(c, PCI_COMMAND, 0x0007);
    /* Status: fast back-to-back capable + DEVSEL medium. */
    pci_cfg_write16(c, PCI_STATUS, 0x0280);
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0601);     /* ISA bridge */
    c[PCI_HEADER_TYPE] = 0x80;                        /* multi-function */

    /* PIRQ routing registers: disabled by default */
    c[0x60] = 0x80;  /* PIRQA */
    c[0x61] = 0x80;  /* PIRQB */
    c[0x62] = 0x80;  /* PIRQC */
    c[0x63] = 0x80;  /* PIRQD */

    /* XBCS: X-Bus Chip Select — default: RTC + keyboard enabled */
    c[0x4E] = (1 << 1) | (1 << 0);  /* 0x03: KBC + RTC decode on (86Box parity) */

    /* ── Power-on values for registers we do NOT model ────────────────────
     * ★These are not cosmetic.  `pci_add_device()` zeroes all 256 bytes, so
     * every byte a module never writes is published to the guest as 0 — and 0
     * is a MEANINGFUL value in most of this file, not a "nothing here" marker.
     *
     * Measured 2026-08-11: MBIRQ0 (0x70) was the whole of it.  Its bit 7 is
     * the routing-DISABLE bit — the same convention this function already
     * applies to PIRQA-D two lines above — so our 0x00 announced "MIRQ0 is
     * ENABLED and routed to IRQ0".  Win95 Setup's ATAPI driver then issued
     * IDENTIFY PACKET DEVICE, never got the completion interrupt, and gave up
     * with "no valid CD-ROM device driver".  Bisected to this single byte with
     * a positive control (experiments/win95-kor-realbios-postmenu-mb.ini).
     *
     * Values are read off 86Box's reset path for `type == 3` (= PIIX3),
     * chipset/intel_piix.c — the CODE, not a running instance, so that BIOS-
     * programmed state cannot be mistaken for a power-on value.
     *
     * ★Mostly READBACK fidelity only.  MBIRQ0 is the exception — the secondary
     * IDE interrupt follows it (piix3_ide_irq).  MBDMA/deturbo are not
     * implemented, and most of these registers are not in the writable mask,
     * so a guest write is dropped rather than stored.  That
     * is a known, separate gap — see [[project_piix3_config_defaults_are_zero_
     * not_reset_values]].                                                   */
    c[0x4C] = 0x4D;  /* IORT   — ISA I/O recovery timer                      */
    c[0x69] = 0x02;  /* TOM    — top of memory                               */
    /* ★MBIRQ0 is NOT just a routing knob on this part.  Bit 5 selects where the
     * SECONDARY IDE channel's interrupt goes (86Box chipset/intel_piix.c, and
     * only for `dev->type == 3` = PIIX3):
     *     bit5 = 1  ->  sff_set_irq_mode(bm[1], IRQ_MODE_LEGACY)   = IRQ15
     *     bit5 = 0  ->  sff_set_irq_mode(bm[1], IRQ_MODE_MIRQ_0)   = via MIRQ0
     * so the RESET value (0x80: MIRQ0 routing disabled, secondary IDE pointed
     * at MIRQ0) describes a machine whose CD-ROM interrupt goes nowhere.  The
     * board BIOS is what makes it work, by writing 0xA0 — routing still
     * disabled, secondary IDE back on legacy IRQ15.  That write is why 0x70 is
     * in the writable mask below; dropping it cost us a whole investigation.
     * We obey the bit (piix3_ide_irq), and our SeaBIOS writes 0xA0 like the
     * period ROM does (third_party/seabios pciinit.c piix_isa_bridge_setup).
     * Before both, this register said 0x80 while the CD interrupted on IRQ15 —
     * invisible here, a dead CD-ROM the moment a snapshot was grafted onto 86Box. */
    c[0x70] = 0x80;  /* MBIRQ0 — reset: routing disabled, sec IDE via MIRQ0   */
    c[0x71] = 0x00;  /* MBIRQ1 — PIIX3 powers up 0 here (86Box: type < 3)    */
    c[0x76] = 0x04;  /* MBDMA0                                               */
    c[0x77] = 0x04;  /* MBDMA1                                               */
    c[0x78] = 0x02;  /* PDMACFG                                              */
    c[0xA0] = 0x08;  /* SMICNTL                                              */
    c[0xA8] = 0x0F;  /* SEE — system event enable                            */

    /* Writable registers */
    /* Command: only special cycles (bit 3) and SERR# enable (bit 8) move —
     * bits 0-2 are hardwired 1 (see the reset value above).  The old 0xFF let
     * a guest clear I/O / Memory / Bus Master decode on the ISA bridge, which
     * no PIIX3 permits. */
    pci_set_writable(d, PCI_COMMAND,     0x08);
    pci_set_writable(d, PCI_COMMAND + 1, 0x01);       /* command bit 8 = SERR# */
    pci_set_writable(d, 0x4E, 0xFF);                  /* XBCS */
    /* ★These exist on the part and are R/W; we answered 0 forever, so a POST
     * that programs them read its own writes back as zero.  Masks from the
     * reference (intel_piix.c): 0x6A = val & 0x1F (deterministic latency /
     * trap control), 0xA4 = val & 0xFB and 0xA5 = val & 0xFF (fast-off
     * timer).  Measured on a real-Award POST: ours {00} against the oracle's
     * {00,10} / {00,02,12,32} / {00,01,02,06}. */
    /* ★0x6A 의 마스크는 0x1F 가 아니라 0xD1 이다.  위 주석이 인용한 «val & 0x1F»
     * 는 정본의 다른 갈래였고, PIIX3(type 3)는 `fregs[0x6a] = val & 0xd1` 이다
     * (86Box intel_piix.c).  그 차이가 그냥 비트 셋이 아니라 **기능 하나**인
     * 이유는 바로 아래 write_cb 에 있다 — 비트 4 가 USB 함수를 켠다. */
    pci_set_writable(d, 0x6A, 0xD1);                  /* DLC / trap / USB enable */
    pci_set_writable(d, 0xA4, 0xFB);                  /* fast-off timer lo   */
    pci_set_writable(d, 0xA5, 0xFF);                  /* fast-off timer hi   */
    pci_set_writable_range(d, 0x60, 4, 0xFF);         /* PIRQ routing */
    /* MBIRQ0.  Bit 4 reads back 0 on PIIX3 (86Box stores `val & 0xEF`).
     * ★0x71 (MBIRQ1) stays read-only: PIIX3 has no second MIRQ — 86Box's write
     * path bails on `addr == 0x71` for every type above 1. */
    pci_set_writable(d, 0x70, 0xEF);                  /* MBIRQ0 */

    /* ── Registers the board BIOS programs and we merely STORE ────────────
     * Same failure shape as MBIRQ0 above, minus the interrupt: read-only here
     * meant the Award BIOS wrote and we dropped it, so our machine described a
     * chipset nobody had configured.  Masks are 86Box's write path for
     * `type == 3`; measured landing values on that axis are in the comments.
     *
     * ★These three carry NO behaviour on our side yet — we do not model I/O
     *   recovery timing, top-of-memory forwarding, or SMI gating.  Storing the
     *   guest's value is strictly more faithful than answering with a stale
     *   power-on value, but it is not the same as honouring it.  In particular
     *   SMICNTL bit 0 gates whether an APM write raises SMI# on real PIIX3
     *   (86Box: `apm_set_do_smi(apm, (val & 1) && (fregs[0xA2] & 0x80))`) while
     *   we raise it unconditionally — a separate gap, deliberately not closed
     *   here because it changes SMM behaviour.                              */
    pci_set_writable(d, 0x4C, 0xFF);   /* IORT    — BIOS lands 0x09          */
    pci_set_writable(d, 0x69, 0xFE);   /* TOM     — BIOS lands 0xF2          */
    pci_set_writable(d, 0xA0, 0x1F);   /* SMICNTL — BIOS lands 0x09          */
    /* ★SMIEN belongs to the same measurement as SMICNTL, not to a later pass.
     * With 0xA2 read-only our machine still diverged: the trace shows the PM
     * code write 0xA2=0x80, us drop it, and its next SMICNTL write land on
     * 0x01 where the oracle lands on 0x09.  The pair is read together on real
     * hardware (86Box gates APM SMI on `(0xA0 & 1) && (0xA2 & 0x80)`), so
     * opening one alone cannot converge.                                     */
    pci_set_writable(d, 0xA2, 0xFF);   /* SMIEN   — BIOS lands 0xE0          */
    /* SMIREQ.  Opened so the write reaches piix3_config_write, which replaces
     * the stored byte with the AND — see the clear semantics there. */
    pci_set_writable(d, 0xAA, 0xFF);   /* SMIREQ low  — write-to-clear       */
    pci_set_writable(d, 0xAB, 0xFF);   /* SMIREQ high — PIIX3 keeps bit 0    */
    pci_set_writable_range(d, 0x80, 3, 0xFF);         /* DLC (device/legacy) */

    /* Config write callback */
    d->write_cb = piix3_config_write;

    /* PIIX3 fixed I/O ports (byte-only per datasheet).
     *
     *   0x4D0/0x4D1  ELCR — PIC edge/level control (byte rw)
     *   0x92         System Control Port A — A20 + fast CPU reset (byte rw)
     *   0xB2/0xB3    APM_CNT (byte rw) / APM_STS (byte rw)
     *   0xCF9        RST_CNT — reset control (byte rw)
     *
     * Note: only byte cycles reach 0xCF9 here.  Dword cycles at 0xCF8
     * are claimed by pci_emu's write32 handler (PCI CONFIG_ADDRESS) —
     * the two access paths are independent, matching real HW where
     * the host bridge decodes dword cycles and PIIX3 decodes byte
     * cycles on overlapping addresses. */
    ioport_set_read8 (0x4D0, elcr_read);   ioport_set_write8(0x4D0, elcr_write);
    ioport_set_read8 (0x4D1, elcr_read);   ioport_set_write8(0x4D1, elcr_write);
    port92_attach(TRUE);
    ioport_set_read8 (0xB2,  apm_read);    ioport_set_write8(0xB2,  apm_write);
    ioport_set_read8 (0xB3,  apm_read);    ioport_set_write8(0xB3,  apm_write);
    ioport_set_read8 (0xCF9, reset_read);  ioport_set_write8(0xCF9, reset_write);

    snapshot_register(&piix3_snap_ops);
}

/* ================================================================== */
/* Snapshot support — PIIX3 has only the APM port byte latches outside */
/* its config space (which pci_emu owns).  ELCR lives in pic.c.        */
/* ================================================================== */

/* ================================================================== */
/* P2 — ICH2 LPC bridge (82801BA · 00:1F.0 · 2440h)                    */
/* ================================================================== */
/* Register facts: ICH2 datasheet 290687 §9.1 (LPC config) — PMBASE 40h · ACPI_CNTL 44h (ACPI_EN = bit 4, not
 * ICH9's bit 7) · BIOS_CNTL 4Eh · TCO_CNTL 54h · GPIO_BASE 58h · GPIO_CNTL 5Ch · PIRQ[A-D]_ROUT 60-63h ·
 * SIRQ_CNTL 64h · PIRQ[E-H]_ROUT 68-6Bh (each 80h at reset: IRQEN# set) · GEN_PMCON A0-A4h · RTC_CONF D8h ·
 * decode E0-EFh · FUNC_DIS F2h.  The PIIX3's XBCS / USB-enable / SMIREQ have no meaning here and are not
 * registered; RTC and KBC stay decoded (the LPC_EN gates are stored, not enforced). */
static UINT8 ich2_pirq_irq(UINT8 p)
{
    if (!piix3_dev || p >= 8) return 0x80;
    UINT8 v = piix3_dev->config[p < 4 ? 0x60 + p : 0x68 + (p - 4)];
    return (v & 0x80) ? 0x80 : (UINT8)(v & 0x0F);
}
static void ich2_lpc_write(pci_device_t *dev, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)new_val;
    if ((reg >= 0x60 && reg <= 0x63) || (reg >= 0x68 && reg <= 0x6B)) {
        UINT8 p = reg < 0x68 ? (UINT8)(reg - 0x60) : (UINT8)(reg - 0x68 + 4);
        UINT8 o = (old_val & 0x80) ? 0x80 : (UINT8)(old_val & 0x0F);
        if (old_val != new_val)                          /* rare: firmware once, the OS's IRQ steering once */
            serial_printf("[ICH2] PIRQ%c %02x -> %02x\n", (UINT64)('A' + p), (UINT64)old_val, (UINT64)new_val);
        pci_irq_pirq_moved(p, o, ich2_pirq_irq(p));
    }
    if ((reg >= 0x40 && reg <= 0x43) || reg == 0x44)
        piix4_acpi_ich2_lpc_changed();
    if (reg == 0xF2)                                     /* FUNC_DIS: USB #1 / #2 (P3) */
        ich2_usb_func_dis(dev->config[0xF2]);
    if (reg == 0xD0 || reg == 0xD1)                      /* GEN_CNTL: APIC_EN b8 · XAPIC_EN b7 (A1 · §9.1.22) */
        ioapic_set_decode((dev->config[0xD1] & 0x01) != 0, (dev->config[0xD0] & 0x80) != 0);
}

pci_device_t *ich2_lpc(void) { return piix3_dev; }

void ich2_lpc_init(void)
{
    pci_device_t *d = pci_add_device(0, 0x1F, 0);
    if (!d) return;
    piix3_dev = d;
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x2440);       /* 82801BA ICH2 LPC */
    pci_cfg_write16(c, PCI_COMMAND, 0x000F);         /* I/O · memory · bus master · special cycles (RO 1s) */
    pci_cfg_write16(c, PCI_STATUS, 0x0280);          /* medium DEVSEL · fast back-to-back */
    c[PCI_REVISION_ID] = 0x05;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0601);    /* ISA bridge */
    c[PCI_HEADER_TYPE] = 0x80;                       /* multi-function */
    pci_cfg_write32(c, 0x40, 0x00000001u);           /* PMBASE: I/O space indicator */
    c[0x4E] = 0x00;                                  /* BIOS_CNTL: BIOSWE 0 · BLE 0 */
    pci_cfg_write32(c, 0x58, 0x00000001u);           /* GPIO_BASE */
    for (int i = 0; i < 4; i++) { c[0x60 + i] = 0x80; c[0x68 + i] = 0x80; }
    c[0x64] = 0x10;                                  /* SIRQ_CNTL */
    c[0xD8] = 0x00;                                  /* RTC_CONF */
    pci_set_writable(d, PCI_COMMAND, 0x00);
    pci_set_writable(d, PCI_COMMAND + 1, 0x01);      /* SERR# */
    pci_set_writable(d, 0x40, 0x80); pci_set_writable(d, 0x41, 0xFF);   /* PMBASE 15:7 (128 B) */
    pci_set_writable(d, 0x44, 0x17);                 /* ACPI_CNTL: ACPI_EN b4 · SCI_IRQ_SEL b2:0 */
    pci_set_writable(d, 0x4E, 0x03);                 /* BIOS_CNTL: BLE · BIOSWE */
    pci_set_writable(d, 0x54, 0x0F);                 /* TCO_CNTL */
    pci_set_writable(d, 0x58, 0xC0); pci_set_writable(d, 0x59, 0xFF);   /* GPIO_BASE 15:6 */
    pci_set_writable(d, 0x5C, 0x10);                 /* GPIO_CNTL: GPIO_EN */
    pci_set_writable_range(d, 0x60, 4, 0x8F);        /* PIRQ[A-D]_ROUT */
    pci_set_writable(d, 0x64, 0xFF);                 /* SIRQ_CNTL */
    pci_set_writable_range(d, 0x68, 4, 0x8F);        /* PIRQ[E-H]_ROUT */
    pci_set_writable_range(d, 0x88, 2, 0xFF);        /* D31_ERR_CFG / STS */
    pci_set_writable_range(d, 0x90, 2, 0xFF);        /* PCI_DMA_CFG */
    pci_set_writable_range(d, 0xA0, 5, 0xFF);        /* GEN_PMCON 1-3 */
    pci_set_writable(d, 0xD0, 0xFF); pci_set_writable(d, 0xD1, 0xFF);   /* GEN_CNTL low (APIC_EN b8 → A1) */
    pci_set_writable(d, 0xD8, 0x1F);                 /* RTC_CONF */
    pci_set_writable_range(d, 0xE0, 16, 0xFF);       /* COM/LPT/FDD decode · FB_DEC · GEN1 · LPC_EN · FWH_SEL · GEN2 */
    pci_set_writable_range(d, 0xF2, 2, 0xFF);        /* FUNC_DIS */
    d->write_cb = ich2_lpc_write;
    pci_irq_set_router(ich2_pirq_irq);

    ioport_set_read8 (0x4D0, elcr_read);   ioport_set_write8(0x4D0, elcr_write);
    ioport_set_read8 (0x4D1, elcr_read);   ioport_set_write8(0x4D1, elcr_write);
    port92_attach(TRUE);
    ioport_set_read8 (0xB2,  apm_read);    ioport_set_write8(0xB2,  apm_write);
    ioport_set_read8 (0xB3,  apm_read);    ioport_set_write8(0xB3,  apm_write);
    ioport_set_read8 (0xCF9, reset_read);  ioport_set_write8(0xCF9, reset_write);
    snapshot_register(&piix3_snap_ops);
    serial_print("[ICH2] LPC bridge 00:1F.0 (2440h)\n");
}

typedef struct __attribute__((packed)) {
    UINT8 apm_cmd;
    UINT8 apm_sts;
    UINT8 port92;      /* System Control Port A latch — bit 1 is an A20 source */
    UINT8 reserved;
} piix3_snap_v1_t;

static UINT32 piix3_snap_size_fn(void) { return (UINT32)sizeof(piix3_snap_v1_t); }

static void piix3_snap_save(void *buf)
{
    piix3_snap_v1_t *s = (piix3_snap_v1_t *)buf;
    s->apm_cmd = apm_cmd;
    s->apm_sts = apm_sts;
    s->port92  = port92_latch();
    s->reserved = 0;
}

static EFI_STATUS piix3_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(piix3_snap_v1_t)) return EFI_COMPROMISED_DATA;
    const piix3_snap_v1_t *s = (const piix3_snap_v1_t *)buf;
    apm_cmd = s->apm_cmd;
    apm_sts = s->apm_sts;
    /* A20 is guest-visible state: restore this port's source bit into the
     * shared gate, or a resumed guest wakes with the gate in the wrong
     * position (the module powers up CLOSED). */
    port92_restore(s->port92);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t piix3_snap_ops = {
    .name        = "piix3",
    .magic       = 0x33584950U,    /* 'PIX3' */
    .version     = 2,             /* +port92 (A20 source); v1 predates the gate */
    .size        = piix3_snap_size_fn,
    .fingerprint = NULL,
    .save        = piix3_snap_save,
    .load        = piix3_snap_load,
};
