#ifndef NE2K_H
#define NE2K_H

#include <efi.h>

/*
 * ne2k.h — NE2000 (RTL8029AS) PCI Ethernet guest device emulation.
 *
 * Emulates a National Semiconductor DP8390-based NE2000 PCI NIC
 * (RTL8029AS compatible).  The guest sees a standard NE2000 with
 * 32KB on-chip packet memory (16KB usable buffer at offset 0x4000).
 *
 * Packet I/O is bridged to the host network backend via the
 * host-net seam (host/net.h).
 *
 * PCI identity: vendor 0x10EC (Realtek), device 0x8029 (RTL8029AS).
 * PCI slot: 0:0A.0, interrupt pin INTA — the board's SECOND expansion
 * slot (the first, 0x09, holds the SVGA).  See NE2K_PCI_DEV below.
 *
 * Reference: Bochs iodev/network/ne2k.cc, DP8390 datasheet.
 */

/* ================================================================== */
/* Constants                                                           */
/* ================================================================== */

/* NE2000 on-chip memory layout (16-bit mode) */
#define NE2K_MEMSIZ    (32 * 1024)     /* 32KB total chip memory */
#define NE2K_MEMSTART  (16 * 1024)     /* Buffer starts at 16KB */
#define NE2K_MEMEND    (NE2K_MEMSTART + NE2K_MEMSIZ)

/* PCI slot assignment.
 *
 * ★0x0A, not the QEMU-convention 3.  We model the ASUS P/I-P65UP5, whose
 * expansion slots are PCI dev 0x09-0x0D (86Box machine_at_p65up5_common_init);
 * dev 3 is not a slot that board HAS.  D7 moved the SVGA to 0x09 for exactly
 * this reason and left the NIC behind, which made us neither board -- and made
 * a cross-axis snapshot from the oracle (NIC at 0:0A.0) abort our load, since
 * pci_emu_snap_load rejects a saved BDF that is not registered here.
 *
 * The guest-visible IRQ does NOT change: dev 3 INTA hit PIRQ index 2 under the
 * old swizzle, and the board wires slot 0x0A INTA to the same index 2
 * (pci_irq.c) -- IRQ 11 either way, which is also what the oracle reports.
 *
 * ★Moving this changes pci_inventory_hash(), so snapshots taken before it are
 * rejected.  Same cost D7 paid; accepted again 2026-08-09.
 */
#define NE2K_PCI_BUS   0
#define NE2K_PCI_DEV   0x0A
#define NE2K_PCI_FUNC  0

/* I/O BAR size: 32 bytes (0x00-0x1F) */
#define NE2K_IO_SIZE   32

/* ================================================================== */
/* API                                                                 */
/* ================================================================== */

/*
 * Register the NE2000 as PCI device 0:0A.0.
 * Must be called after pci_emu_init().
 */
void ne2k_pci_init(void);

/* The ISA card (no PCI board): jumpered base + IRQ.  Instead of ne2k_pci_init. */
void ne2k_isa_init(UINT16 base, UINT8 irq);

/*
 * Initialize the NE2000 device state and register I/O BAR handler.
 * Reads MAC address from the host NIC (or generates a default).
 * Also registers the periodic RX poll timer.
 *
 * Must be called after ne2k_pci_init(), host_net_init(), and timer_init().
 */
void ne2k_init(void);

/*
 * Apply the current setup_cfg policy to the NE2000 PCI device's
 * visibility.  When nic_enabled = FALSE the PCI vendor_id is set to
 * 0xFFFF so the guest's PCI scan skips slot 0:0A.0 entirely (no BAR
 * allocation, no IRQ routing).  Called at host bring-up after init —
 * Setup edits applied while running take effect across the full reset
 * that Save & Reset triggers (fresh ne2k_apply_setup_cfg runs from
 * guest_machine_init after the VMM re-execs).
 *
 * Note: pci_emu has no unregister API, so the device stays registered
 * but invisible.  ne2k's internal timers / host-net polling continue but
 * have no guest-visible effect.
 */
void ne2k_apply_setup_cfg(void);

/*
 * The MAC the guest actually sees, as six bytes.
 *
 * ★Not a constant.  ne2k_init() takes it from the host NIC when one is
 * reachable and only falls back to 52:54:00:12:34:56 when none is -- so a
 * host-side surface that prints the fallback literal is telling the user an
 * address the guest does not have.  Ask here instead.
 */
void ne2k_get_mac(UINT8 out[6]);

#endif /* NE2K_H */
