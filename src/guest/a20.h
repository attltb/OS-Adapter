/* A20 gate — the address line 20 mask (docs/cpu/DESIGN-A20.md).
 *
 * The gate sits between the CPU and the system bus: when it is closed, address
 * bit 20 is forced low, so every CPU access above 1 MB wraps back into the
 * megabyte below it.  That wraparound is what 8086-era software relies on and
 * what HIMEM.SYS tests for before it will install itself as the XMS manager.
 *
 * TWO independent sources drive one gate and they are OR'd, not overwritten:
 * the KBC output port bit 1 and the "fast A20" bit 1 of port 0x92.  A single
 * boolean that the last writer wins would be the wrong model — a guest that
 * opens the gate through port 0x92 and then writes a KBC output port with the
 * bit clear must NOT lose A20.  86Box models the same OR (mem/mem.c:
 * mem_a20_key | mem_a20_alt | mem_a20_chipset).
 *
 * Power-on state is MASKED, matching real hardware (86Box resets the KBC output
 * port to 0xCD — bit 1 clear — and port 0x92's source to 0).  Firmware opens the
 * gate during POST.
 *
 * The mask applies to the CPU's physical addresses ONLY.  Bus masters and the
 * DMA controller drive the bus themselves and are not gated, so the host-side
 * mem_read / mem_write helpers stay unmasked.
 */
#ifndef GUEST_A20_H
#define GUEST_A20_H

#include <efi.h>

/* Physical-address mask: 0xFFFFFFFF when the gate is open, 0xFFEFFFFF when it
 * is closed.  Hot — the JIT ANDs this into every physical address, so
 * it is a plain global rather than a call. */
extern UINT32 g_a20_mask;

#define A20_MASK_OPEN    0xFFFFFFFFu
#define A20_MASK_CLOSED  0xFFEFFFFFu

static inline BOOLEAN a20_enabled(void) { return g_a20_mask == A20_MASK_OPEN; }

/* Source updates.  Each records its own bit and recomputes the OR; a change
 * flushes the JIT TLB (cached translations carry pre-mask frames). */
void a20_set_kbc(BOOLEAN on);      /* KBC output port (P2) bit 1 */
void a20_set_port92(BOOLEAN on);   /* System Control Port A (0x92) bit 1 */

/* Per-source readback — the register that owns each bit reports its OWN source,
 * not the OR, so a guest reading port 0x92 sees what it wrote there. */
BOOLEAN a20_kbc_bit(void);
BOOLEAN a20_port92_bit(void);

/* System Control Port A (0x92): bit 0 = fast reset (rising edge), bit 1 = the
 * A20 source above.  The chipset model decides whether the port decodes. */
void  port92_attach(BOOLEAN on);
UINT8 port92_latch(void);          /* snapshot */
void  port92_restore(UINT8 v);     /* snapshot */

/* Power-on: both sources clear → gate closed. */
void a20_reset(void);

/* The HV axis (KVM) cannot AND a mask into the CPU's addresses; kvm.c §a20-hma
 * realises the gate there by re-backing the HMA slot with [0, 64 KB) while it is
 * closed, synced from g_a20_mask before each entry (DESIGN-A20.md D4). */

#endif /* GUEST_A20_H */
