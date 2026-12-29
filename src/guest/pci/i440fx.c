/*
 * Intel 82441FX (i440FX) PCI/Memory Controller — Device 0:0.0
 *
 * The PMC controls how the CPU's physical address space is routed:
 * DRAM vs ROM vs PCI.  In our VM this is implemented via EPT/NPT
 * page permissions (see docs/device/DESIGN-PCI.md).
 *
 * References:
 *   Intel 82441FX (i440FX PMC) datasheet
 *   Bochs iodev/pci.cc
 */

#include "guest/pci/i440fx.h"
#include "guest/chipset/shadow.h"   /* PAM nibbles -> the shadow window routing */
#include "guest/cpu/x86/cpu_clock.h"   /* bus speed -> PMCCFG host-bus strap */
#include "guest/pci/pci_emu.h"
#include "guest/machine.h"      /* machine_get — DRB mirroring is a machine property */
#include "guest/mmio.h"
#include "guest/smm.h"
#include "guest/command.h"
#include "tools/pmm.h"
#include "vm.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "fs/meta.h"
#include "guest/bios/sysflash.h"


/* The global vcpu pointer (defined in vm.c) */
extern vcpu_t *vcpu;

static pci_device_t *i440fx_dev;

/*
 * Called when a PAM register (0x59-0x5F) is written.
 * Extracts the attribute nibbles and applies EPT/NPT changes.
 */
static void pam_update(pci_device_t *dev, UINT8 reg)
{
    UINT8 val = dev->config[reg];

    if (reg == 0x59) {
        /* PAM0: only high nibble (bits 5:4) → 0xF0000 region */
        shadow_set(0, (val >> 4) & 0x03);
    } else {
        /* PAM1-6: low nibble (bits 1:0) and high nibble (bits 5:4) */
        int idx = ((reg - 0x5A) * 2) + 1;
        shadow_set(idx,     (val >> 0) & 0x03);
        shadow_set(idx + 1, (val >> 4) & 0x03);
    }
}

/* ================================================================== */
/* FDHC — Fixed DRAM Hole Control (config 0x68)                        */
/*                                                                     */
/* 82441FX datasheet, Section 3.2.12:                                  */
/*   Bits [7:6]:                                                       */
/*     00 = No hole                                                    */
/*     01 = 512KB-640KB hole (not relevant for us)                     */
/*     10 = 15MB-16MB ISA memory hole                                  */
/*     11 = Reserved                                                   */
/*                                                                     */
/* When the 15-16MB hole is enabled, addresses 0xF00000-0xFFFFFF       */
/* are forwarded to ISA/PCI instead of DRAM.  We implement this by     */
/* removing R/W permissions on that range in EPT/NPT.                  */
/* ================================================================== */

#define FDHC_HOLE_15M_BASE  0x00F00000U  /* 15 MB */
#define FDHC_HOLE_15M_SIZE  0x00100000U  /*  1 MB */

static void fdhc_update(UINT8 val)
{
    UINT8 hole = (val >> 6) & 0x03;
    BOOLEAN mapped = (hole != 0x02);  /* 10 = hole enabled → unmap */

    UINT32 base = FDHC_HOLE_15M_BASE;
    UINT32 end  = base + FDHC_HOLE_15M_SIZE;
    for (UINT32 gpa = base; gpa < end; gpa += EFI_PAGE_SIZE)
        vm_set_page_perm(vcpu, gpa, mapped, mapped, mapped);
}

/* ================================================================== */
/* Config write callback                                               */
/* ================================================================== */

static void i440fx_config_write(pci_device_t *dev, UINT8 reg,
                                UINT8 old_val, UINT8 new_val)
{
    (void)old_val;
    (void)new_val;

    /* PAM registers */
    if (reg >= 0x59 && reg <= 0x5F)
        pam_update(dev, reg);

    /* DRB0-DRB7 (0x60-0x67) — machine property, not silicon.
     *
     * Measured 2026-08-12, 32 MB guest: both axes issue byte-for-byte the SAME
     * writes here (10×8, then 00×8, then a 10,20,…,80 ramp) and then read back
     *
     *     ours    10 20 30 40 50 60 70 80    (what the guest wrote)
     *     oracle  01 02 03 04 04 04 04 04    (installed 32 MB in 8 MB rows)
     *
     * because 86Box re-derives the whole row map from its own fixed DIMM
     * population on any write into the range (intel_4x0.c → spd_write_drbs).
     * A real 440FX does not: a DRB is an ordinary R/W config register there.
     *
     * So this is mirrored ONLY on the machine whose job is to be byte-
     * comparable with that oracle — see machine.h drb_mirrors_installed_rows.
     * The product machine keeps the registers writable, because firmware that
     * sizes memory by write-then-read-back (SeaBIOS) must find its value
     * intact (DESIGN-MACHINE D5). */
    if (reg >= 0x60 && reg <= 0x67 && machine_get()->drb_mirrors_installed_rows) {
        UINT32 rows_8mb = (UINT32)(g_guest_ram_size / (8U * 1024 * 1024));
        for (UINT32 i = 0; i < 8; i++)
            dev->config[0x60 + i] =
                (UINT8)((i + 1 < rows_8mb) ? (i + 1) : rows_8mb);
    }

    /* FDHC — Fixed DRAM Hole Control */
    if (reg == 0x68)
        fdhc_update(dev->config[0x68]);

    /* SMRAM control (0x72) */
    if (reg == 0x72) {
        UINT8 cur = dev->config[0x72];

        /* D_LCK: once set, cannot be cleared until system reset.
         * When locked, D_OPEN is forced to 0. */
        if (old_val & SMRAM_D_LCK) {
            cur |= SMRAM_D_LCK;
            cur &= ~SMRAM_D_OPEN;
            dev->config[0x72] = cur;
        }

        smm_update_overlay(dev->config[0x72]);

        serial_print("[i440FX] SMRAM control = 0x");
        serial_print_hex(dev->config[0x72]);
        serial_print("\n");
    }
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

void i440fx_init(void)
{
    pci_device_t *d = pci_add_device(0, 0, 0);
    if (!d) return;
    i440fx_dev = d;

    /* Fill config space */
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);       /* Intel */
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x1237);       /* 82441FX (i440FX) */
    /* Command reset value 0x0006 = MEM + BUS MASTER, and no I/O — the PMC has
     * no I/O BARs (it answers CF8/CFC as a configuration cycle, not as a
     * decoded range), and it is a bus master by construction.  The reference
     * resets to exactly this (intel_4x0.c: regs[0x04] = 0x06, regs[0x07] =
     * 0x02) and lets the guest write ONLY bit 1; measured on a real-Award POST
     * we read back 0x0103 (I/O enabled, no bus master) against its 0x0106. */
    pci_cfg_write16(c, PCI_COMMAND, PCI_CMD_MEMORY | PCI_CMD_BUS_MASTER);
    pci_cfg_write16(c, PCI_STATUS, 0x0200);           /* DEVSEL medium */
    c[PCI_REVISION_ID] = 0x02;
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0600);     /* Host bridge */
    c[PCI_HEADER_TYPE] = 0x00;

    /* PAM registers: default all zeros (ROM mode, read-only) */
    /* 0x59-0x5F already zeroed by pci_add_device */

    /* DRAMC (0x57) / DRAMT (0x58) power-on values.  Not cosmetic: a period BIOS
     * reads these BEFORE writing them and branches on what it finds, so a wrong
     * default sends it down a different init path.  Values taken from the 86Box
     * oracle by comparing the FIRST read of every config register in both I/O
     * traces while the same Award ROM ran (2026-08-04) — the read-before-write
     * value IS the power-on value, which is a more direct source than reading
     * 86Box's per-chipset init switch. */
    c[0x57] = 0x01;   /* DRAMC — DRAM control */
    c[0x58] = 0x10;   /* DRAMT — DRAM timing */
    /* Same class as 0x57/0x58, found by the same question asked of the whole
     * config space (2026-08-11): a register we never write is published to the
     * guest as 0, and 0 is a legal value here rather than "absent".  These two
     * are what 86Box's chipset/intel_4x0.c sets for INTEL_440FX at init — the
     * CODE, so BIOS-programmed state cannot masquerade as a power-on value. */
    c[0x53] = 0x80;   /* DRAM control / detect                               */
    c[0x71] = 0x10;   /* MTT — multi-transaction timer                       */
    /* PMCCFG bits [9:8] (= 0x51 bits [1:0]) are the HOST BUS FREQUENCY strap:
     * 01 = 60 MHz, 10 = 66 MHz — a board+CPU property the PMC reports, and one
     * of the two must be true on a machine that is running at all.  We
     * published 0 (the reserved encoding) and the Award ROM read it back that
     * way after ORing in its own bit 7 (measured 2026-08-12: it reads 0x51, ORs
     * 0x80, writes back — the oracle answered 0x01 there and we answered 0x00).
     *
     * 66 MHz is OUR machine's answer: the CPUID table we hand the guest is a
     * Pentium II, and a 440FX board carrying one straps 66.  The oracle answers
     * 60 because its harness pins the guest clock at 120 MHz / ×2 — a
     * deliberate hardcode (tools/86run.sh: our time base is the host TSC, so a
     * guest clock rate is something we cannot honour), NOT a chipset fact.  So
     * this byte is expected to stay one bit apart on that axis. */
    /* ★그 «우리 기계의 답» 은 CPU 클럭이 정한다 (cpu_clock.h — ini 의 cpu_model ·
     * cpu_mhz).  정본도 상수가 아니라 버스 속도에서 유도한다 (intel_4x0.c, INTEL_440FX):
     *     cpu_busspeed <= 60 MHz        -> regs[0x51] |= 0x01
     *     60 MHz < cpu_busspeed <= 66.7 -> regs[0x51] |= 0x02
     * 실측 2026-08-21: PPro 120 MHz(×2 = 60 MHz 버스) 오라클 0x01 / 그때 우리 0x02. */
    c[0x51] = cpu_clock()->bus_khz <= 60000u ? 0x01 : 0x02;


    /* DRB0-DRB7 (0x60-0x67): DRAM Row Boundary registers — the power-on row
     * map.  Each holds the CUMULATIVE DRAM below it in 8 MB units, so the
     * eight of them describe where each row ends; only the last one equals the
     * installed size.  We used to write the full size into all eight, which
     * describes a machine with eight times the memory to anything that reads
     * the map instead of just the top register.
     *
     * What happens to guest writes afterwards is a MACHINE property — the
     * instrument machine mirrors the oracle's re-derivation, the product
     * machine keeps them plain read/write.  See i440fx_config_write. */
    {
        UINT32 rows_8mb = (UINT32)(g_guest_ram_size / (8U * 1024 * 1024));
        for (UINT32 i = 0; i < 8; i++)
            c[0x60 + i] = (UINT8)((i + 1 < rows_8mb) ? (i + 1) : rows_8mb);
    }

    /* FDHC (0x68): Fixed DRAM Hole Control — no hole by default */
    c[0x68] = 0x00;

    /* SMRAM control: default 0x02 (SMRAM space closed) */
    c[0x72] = 0x02;

    /* Writable registers */
    /* ★Unimplemented command bits read 0 (PCI 2.1 §6.2.2), and on this bridge
     * that is most of them: the reference makes bit 1 the only writable bit of
     * 0x04 and bit 0 (SERR# enable) the only one of 0x05 (intel_4x0.c case
     * 0x04 / 0x05, INTEL_440FX branch).  We had the whole 16 bits writable, so
     * the guest could turn on I/O decode and MWI that this device does not
     * have. */
    pci_set_writable(d, PCI_COMMAND,     0x02);
    pci_set_writable(d, PCI_COMMAND + 1, 0x01);
    /* Latency timer — R/W in the upper 5 bits (reference: regs[0x0d] = val &
     * 0xf8).  It was not writable at all here, so the BIOS's 0x20 read back as
     * 0 while the oracle reported 0x20 all POST long. */
    pci_set_writable(d, 0x0D, 0xF8);
    /* PMC / DRAM control block (0x50-0x58).  These hold no behaviour on our
     * side — nothing reads them back into the emulation — but they MUST be
     * writable storage, because a period BIOS programs them and then READS THEM
     * BACK to decide what to do next.  With them hard read-only the readback
     * returns 0, the BIOS never sees the value it just wrote, and it spins.
     *
     * Measured 2026-08-04 with 86Box's Award ROM for the board we model
     * (p65up5_cpknd, i440FX) running on OUR devices via BIOS_ROM=:  POST stalls
     * right after code 0xC1 in exactly that shape —
     *     outb(reg 0x50, 0x30) DROPPED / in b(reg 0x50) = 0 / outb(0x50, 0x10) …
     * repeating forever, while 86Box answers the same read with 0x30.  SeaBIOS
     * never exposed this: it takes RAM size from fw_cfg and never programs the
     * DRAM controller at all.
     *
     * Masks are the 82441FX-specific ones (86Box intel_4x0.c i4x0_write, the
     * INTEL_440FX arm of each case):
     *   0x50 PMCCFG 0xF4 · 0x51 0xC3 · 0x52 cache-control (full) · 0x54 0x82
     *   0x55/0x56 (full) · 0x57 DRAMC 0x77 · 0x58 DRAMT 0x7F · 0x90 ERRCMD 0x1B
     * Omitted on purpose: 0x53 (no 440FX arm — stays read-only).
     * 0x91 ERRSTS is write-1-to-clear (86Box: regs[0x91] &= ~(val & 0x11)), so
     * it goes through pci_set_w1c below, NOT the writable mask — with the bit
     * in `writable` a written 1 would SET the error flag instead of clearing
     * it, i.e. exactly backwards. */
    pci_set_writable(d, 0x50, 0xF4);
    pci_set_writable(d, 0x51, 0xC3);
    pci_set_writable(d, 0x52, 0xFF);
    pci_set_writable(d, 0x54, 0x82);
    pci_set_writable(d, 0x55, 0xFF);
    pci_set_writable(d, 0x56, 0xFF);
    pci_set_writable(d, 0x57, 0x77);
    pci_set_writable(d, 0x58, 0x7F);
    pci_set_writable(d, 0x90, 0x1B);
    pci_set_w1c(d, 0x91, 0x11);                       /* ERRSTS: write-1-to-clear */
    /* PAM0-PAM6 — 0x77, not 0xFF: bits 7 and 3 are reserved and read 0
     * (reference: regs[0x59..0x5f] = val & 0x77).  We kept whatever the guest
     * wrote, so a POST that writes 0xBB read it back instead of 0x33. */
    pci_set_writable_range(d, 0x59, 7, 0x77);         /* PAM0-PAM6 */
    pci_set_writable_range(d, 0x60, 8, 0xFF);         /* DRB0-DRB7 */
    pci_set_writable(d, 0x68, 0xC0);                  /* FDHC: only bits [7:6] */
    pci_set_writable(d, 0x72, 0xFF);                  /* SMRAM control */

    /* Config write callback */
    d->write_cb = i440fx_config_write;

}
