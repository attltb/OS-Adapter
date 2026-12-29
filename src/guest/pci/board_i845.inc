/* board_i845.inc — the interrupt wiring of the P4 Class board (machine `i845` · DESIGN-P4-CLASS §7 P4).
 *
 * The ONE description of that wiring: the emulated lines (src/guest/pci/pci_irq.c), SeaBIOS's INTERRUPT_LINE
 * assignment (third_party/seabios/src/fw/pciinit.c) and its $PIR (pirtable.c) include it — the same rule as
 * board_slots.inc for the 90s board.  The DSDT (src/guest/acpi/dsdt_i845.dsl) carries the same table as _PRT
 * packages; keep the two together.
 *
 *   OSA_I845_WIRE(where, dev, slot_nr, a, b, c, d)
 *     where = 0 bus 0 · 1 the AGP bus (behind 00:01.0) · 2 the hub bus (behind 00:1E.0 — the PCI slots)
 *     a-d   = the PIRQ (0-7 = A-H) the device's INTA#-INTD# arrive on
 *
 * ICH2 internal functions (82801BA 290687 table 5-49, txt 5990-5997): SMBus INTB → PIRQB (with AC'97) · USB #1
 * (1F.2 · INTD) → PIRQD · USB #2 (1F.4 · INTC) → PIRQH.  IDE 1F.1 is legacy (IRQ 14/15) — its INTA row is unused.
 * AGP: INTA/INTB → PIRQA/PIRQB (the 845 AGP connector's pair).
 * ★The hub bus = the Gigabyte GA-8IRX (the P5 instrument board · DESIGN-P4-CLASS §7B S0, 11-30 user «실물 배선»):
 *  its BIOS F9 (8irx.f9 — 8irx.BIN 1DEC0h) carries the $PIR template — eight hub-bus rows with links and slot
 *  numbers, bus/devfn filled at run time — and its DSDT (ACPITBL.BIN · HUB0._PRT) names the devices: 08h → E F G H
 *  (the CNR / ICH2 LAN position) · 00h-05h and 0Ah → C F G A rotating by one per device.  The manual has six PCI
 *  slots + CNR + the on-board Creative CT5880: the six slots are the consecutive IDSELs 00h-05h and the odd one
 *  out, 0Ah, is the CT5880 — an inference from those three facts (no lspci of the board found).  Slot numbers are
 *  the template's (2-7 the slots, 8 the CT5880 row, 1 the CNR).
 *  Bus 0 row 1Fh: the DSDT's INTA → PIRQA (before 11-30 we had C here — unused: IDE 1F.1 is legacy). */
OSA_I845_WIRE(0, 0x1F, 0, 0, 1, 7, 3)
OSA_I845_WIRE(1, 0x00, 9, 0, 1, 2, 3)
OSA_I845_WIRE(2, 0x08, 1, 4, 5, 6, 7)
OSA_I845_WIRE(2, 0x00, 2, 2, 5, 6, 0)
OSA_I845_WIRE(2, 0x01, 3, 5, 6, 0, 2)
OSA_I845_WIRE(2, 0x02, 4, 6, 0, 2, 5)
OSA_I845_WIRE(2, 0x03, 5, 0, 2, 5, 6)
OSA_I845_WIRE(2, 0x04, 6, 2, 5, 6, 0)
OSA_I845_WIRE(2, 0x05, 7, 5, 6, 0, 2)
OSA_I845_WIRE(2, 0x0A, 8, 6, 0, 2, 5)
