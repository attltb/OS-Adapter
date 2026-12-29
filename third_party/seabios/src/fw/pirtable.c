// PIR table generation (for emulators)
// DO NOT ADD NEW FEATURES HERE.  (See paravirt.c / biostables.c instead.)
//
// Copyright (C) 2008  Kevin O'Connor <kevin@koconnor.net>
// Copyright (C) 2002  MandrakeSoft S.A.
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "config.h" // CONFIG_*
#include "output.h" // dprintf
#include "std/pirtable.h" // struct pir_header
#include "string.h" // checksum
#include "util.h" // PirAddr
#include "hw/pci.h" // pci_config_readl
#include "hw/pci_regs.h" // PCI_SECONDARY_BUS

/* [OS Adapter] The expansion-slot entries below are GENERATED from
 * src/guest/pci/board_slots.inc — the one description of the board we model
 * (ASUS P/I-P65UP5), which the emulated wiring (src/guest/pci/pci_irq.c) and
 * this firmware's IRQ assignment (pciinit.c) include from the same place.
 *
 * $PIR is what a PnP OS reads to steer PCI interrupts, so it must describe the
 * wiring the machine actually has.  Upstream ships QEMU's virtual board (slots
 * at dev 2-6); on our machine that left the SVGA (0x09) and the NIC (0x0A)
 * with no entry at all.  A hand-kept copy here would drift from pci_irq.c the
 * first time someone edited one and not the other, which is silent -- hence
 * the include rather than a transcription.
 *
 * ★The vendored tree is non-standalone by design: it builds only inside the
 * OS Adapter checkout. */
#define OSA_BOARD_SLOT(dev_, nr_, a_, b_, c_, d_) 1 +
enum {
    OSA_BOARD_SLOT_COUNT =
#include "../../../../src/guest/pci/board_slots.inc"
        0
};
#undef OSA_BOARD_SLOT

struct pir_table {
    struct pir_header pir;
    /* one embedded entry (the PCI-to-ISA bridge) + the board's slots */
    struct pir_slot slots[1 + OSA_BOARD_SLOT_COUNT];
} PACKED;

#define OSA_BOARD_SLOT(dev_, nr_, a_, b_, c_, d_)                    \
        {                                                                \
            .dev = (dev_) << 3,                                          \
            .links = {                                                   \
                {.link = 0x60 + (a_), .bitmap = 0xdef8}, /* INTA# */     \
                {.link = 0x60 + (b_), .bitmap = 0xdef8}, /* INTB# */     \
                {.link = 0x60 + (c_), .bitmap = 0xdef8}, /* INTC# */     \
                {.link = 0x60 + (d_), .bitmap = 0xdef8}, /* INTD# */     \
            },                                                           \
            .slot_nr = (nr_),                                            \
        },

static struct pir_table PIR_TABLE = {
    .pir = {
        .version = 0x0100,
        .size = sizeof(struct pir_table),
        .router_devfunc = 0x08,
        .compatible_devid = 0x122e8086,
    },
    .slots = {
        {
            // first slot entry PCI-to-ISA (embedded)
            .dev = 1<<3,
            .links = {
                {.link = 0x60, .bitmap = 0xdef8}, // INTA#
                {.link = 0x61, .bitmap = 0xdef8}, // INTB#
                {.link = 0x62, .bitmap = 0xdef8}, // INTC#
                {.link = 0x63, .bitmap = 0xdef8}, // INTD#
            },
            .slot_nr = 0, // embedded
        },
#include "../../../../src/guest/pci/board_slots.inc"
    }
};
#undef OSA_BOARD_SLOT

/* [OS-Adapter] P4 — the i845 board's $PIR, from src/guest/pci/board_i845.inc (the same wiring the emulated
 * lines and pciinit.c's INTERRUPT_LINE use).  Router = ICH2 LPC 00:1F.0 (2440h) · link values = the
 * LPC's PIRQ routing registers (60h-63h = A-D · 68h-6Bh = E-H).  The AGP and hub-bus numbers are read
 * from the bridges' Secondary Bus registers once pciinit has numbered them. */
#define OSA_I845_WIRE(w, dev, nr, a, b, c, d) 1 +
enum { OSA_I845_WIRE_COUNT =
#include "../../../../src/guest/pci/board_i845.inc"
    0 };
#undef OSA_I845_WIRE

struct pir_table_i845 {
    struct pir_header pir;
    struct pir_slot slots[OSA_I845_WIRE_COUNT];
} PACKED;

#define I845_LINK(p) ((p) < 4 ? 0x60 + (p) : 0x68 + (p) - 4)
#define OSA_I845_WIRE(w, dev_, nr, a, b, c, d)                          \
        {                                                               \
            .bus = (w),          /* replaced by the real bus number */  \
            .dev = (dev_) << 3,                                         \
            .links = {                                                  \
                {.link = I845_LINK(a), .bitmap = 0xdef8},               \
                {.link = I845_LINK(b), .bitmap = 0xdef8},               \
                {.link = I845_LINK(c), .bitmap = 0xdef8},               \
                {.link = I845_LINK(d), .bitmap = 0xdef8},               \
            },                                                          \
            .slot_nr = (nr),                                            \
        },

static struct pir_table_i845 PIR_TABLE_I845 = {
    .pir = {
        .version = 0x0100,
        .size = sizeof(struct pir_table_i845),
        .router_devfunc = 0xF8,
        .compatible_devid = 0x24408086,
    },
    .slots = {
#include "../../../../src/guest/pci/board_i845.inc"
    }
};
#undef OSA_I845_WIRE

static int pirtable_i845(void)
{
    if (pci_config_readl(0, PCI_VENDOR_ID) != 0x1a308086)
        return 0;
    u8 agp_bus = pci_config_readb(pci_to_bdf(0, 0x01, 0), PCI_SECONDARY_BUS);
    u8 hub_bus = pci_config_readb(pci_to_bdf(0, 0x1e, 0), PCI_SECONDARY_BUS);
    int i;
    for (i = 0; i < OSA_I845_WIRE_COUNT; i++) {
        u8 w = PIR_TABLE_I845.slots[i].bus;
        PIR_TABLE_I845.slots[i].bus = w == 0 ? 0 : w == 1 ? agp_bus : hub_bus;
    }
    dprintf(1, "init PIR table (i845 · AGP bus %d · hub bus %d)\n", agp_bus, hub_bus);
    PIR_TABLE_I845.pir.signature = PIR_SIGNATURE;
    PIR_TABLE_I845.pir.checksum -= checksum(&PIR_TABLE_I845, sizeof(PIR_TABLE_I845));
    copy_pir(&PIR_TABLE_I845);
    return 1;
}

void
pirtable_setup(void)
{
    if (! CONFIG_PIRTABLE)
        return;

    if (pirtable_i845())
        return;

    dprintf(3, "init PIR table\n");

    PIR_TABLE.pir.signature = PIR_SIGNATURE;
    PIR_TABLE.pir.checksum -= checksum(&PIR_TABLE, sizeof(PIR_TABLE));
    copy_pir(&PIR_TABLE);
}
