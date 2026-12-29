/*
 * board_slots.inc — THE description of our guest board's PCI expansion slots.
 *
 * We model the ASUS P/I-P65UP5 (docs/platform/DESIGN-86BOX-SNAPSHOT.md §D7 / §D7b).
 * A board has exactly one wiring, so this file is the single place that says
 * what it is.  Everything that has an opinion about PCI interrupt routing
 * INCLUDES THIS FILE rather than repeating the numbers:
 *
 *   src/guest/pci/pci_irq.c                  the emulated wiring
 *   third_party/seabios/src/fw/pciinit.c     the firmware's IRQ assignment
 *   third_party/seabios/src/fw/pirtable.c    the $PIR the firmware publishes
 *
 * ★Why this is one file and not three copies.  A firmware's $PIR is a
 * DESCRIPTION of the wiring, not a second opinion about it; when the copies
 * drift, the firmware tells the guest to steer an interrupt down a line the
 * hardware does not use, and nothing reports it.  That is not hypothetical --
 * it is exactly the state this project was in until 2026-08-09, when the
 * emulated wiring said P65UP5 for the SVGA and QEMU for the NIC while SeaBIOS
 * described a QEMU board that had neither of them.
 *
 * Values transcribed from 86Box's machine_at_p65up5_common_init()
 * (tools/86box/src/src/machine/m_at_socket7.c), which is the same board's real
 * slot table.  86Box writes them as PCI_INTA..PCI_INTD (1..4); here they are
 * already the PIRQ INDEX (0..3), i.e. the offset into the PIIX3 routing
 * registers at config 0x60-0x63.
 *
 * ★No include guard on purpose — every consumer includes it again with its own
 * OSA_BOARD_SLOT definition.  Keep it free of types, headers and #ifs so that
 * both a 64-bit EFI/KVM build and SeaBIOS' 16-bit real-mode build can eat it.
 *
 * OSA_BOARD_SLOT(dev, slot_nr, inta, intb, intc, intd)
 *   dev      PCI device number of the slot
 *   slot_nr  the physical slot label the board silkscreens ($PIR slot number)
 *   int*     PIRQ index 0-3 that pin is wired to
 *
 * ★A consumer that expands this into DESIGNATED INITIALISERS must not name its
 * macro parameters after the fields it is filling: `#define OSA_BOARD_SLOT(dev,
 * ...)` rewrites `.dev` into `.0x09`.  pirtable.c uses trailing underscores.
 */

/*                 dev   slot  A  B  C  D */
OSA_BOARD_SLOT(   0x09,    1,  3, 0, 1, 2)
OSA_BOARD_SLOT(   0x0A,    2,  2, 3, 0, 1)
OSA_BOARD_SLOT(   0x0B,    3,  1, 2, 3, 0)
OSA_BOARD_SLOT(   0x0C,    4,  0, 1, 2, 3)
OSA_BOARD_SLOT(   0x0D,    5,  3, 0, 1, 2)
