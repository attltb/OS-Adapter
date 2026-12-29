/*
 * vga_card_shim.h — force-included (-include) into every card source, both
 * copies (vmm.mk).  §dual-head, docs/device/DESIGN-DUAL-HEAD.md §3.3.
 *
 * The card code registers its I/O ports and its MMIO regions as if it were the
 * only card.  With a second card both copies claim the same legacy addresses
 * (3B0-3DF, the S3 xxE8 file, A0000-BFFFF), so those registrations go through
 * vga_route.c instead:
 *   - ports: one router per port — a write goes to every card's handler, a read
 *     is the AND of their answers (86Box io.c inb/outb); each card's handler
 *     already ignores the cycle when its PCI COMMAND b0 is off;
 *   - MMIO: each card's region carries its card's PCI COMMAND b1 as a decode
 *     predicate (mmio_set_decode), so overlapping windows resolve to the card
 *     that decodes.
 * With one card (no `video2`) every call passes straight through — the card 0
 * build behaves exactly as before.
 */
#ifndef VGA_CARD_SHIM_H
#define VGA_CARD_SHIM_H

#include <efi.h>
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "guest/vga/vga_card.h"
#include "vm.h"

int  vga_card_mmio_register(int card, UINT64 base, UINT64 size, UINT32 ibase, void *ctx,
                            mmio_read_fn read, mmio_write_fn write);
void vga_card_ioport_set_read8  (int card, UINT16 port, ioport_read8_fn   fn);
void vga_card_ioport_set_write8 (int card, UINT16 port, ioport_write8_fn  fn);
void vga_card_ioport_set_read16 (int card, UINT16 port, ioport_read16_fn  fn);
void vga_card_ioport_set_write16(int card, UINT16 port, ioport_write16_fn fn);
void vga_card_ioport_set_read32 (int card, UINT16 port, ioport_read32_fn  fn);
void vga_card_ioport_set_write32(int card, UINT16 port, ioport_write32_fn fn);
/* A card's PCI COMMAND changed — the MMIO decode predicates may answer differently. */
void vga_card_decode_changed(void);
/* TRUE when the machine has a second video card (set before either card initializes). */
BOOLEAN vga_card_dual(void);

#define mmio_register(...)       vga_card_mmio_register(VGA_CARD_IDX, __VA_ARGS__)
#define ioport_set_read8(p, f)   vga_card_ioport_set_read8  (VGA_CARD_IDX, (p), (f))
#define ioport_set_write8(p, f)  vga_card_ioport_set_write8 (VGA_CARD_IDX, (p), (f))
#define ioport_set_read16(p, f)  vga_card_ioport_set_read16 (VGA_CARD_IDX, (p), (f))
#define ioport_set_write16(p, f) vga_card_ioport_set_write16(VGA_CARD_IDX, (p), (f))
#define ioport_set_read32(p, f)  vga_card_ioport_set_read32 (VGA_CARD_IDX, (p), (f))
#define ioport_set_write32(p, f) vga_card_ioport_set_write32(VGA_CARD_IDX, (p), (f))

/* Each card's LFB is its own relocatable region (vm.h map_region idx = card) — with
 * one region, CPU=HV_ONLY had the second card's LFB evict the first's. */
#define vm_map_region(v, g, h, s, e) vm_map_region_n((v), VGA_CARD_IDX, (g), (h), (s), (e))

/* Card 1 never maps or re-permissions the legacy window's pages (A0000-BFFFF):
 * they are shared guest pages, and card 0 owns their EPT state.  Card 1's legacy
 * accesses reach it only through its trapped MMIO regions — every one of which
 * carries its decode predicate — so its legacy datapath always runs emulated
 * (vga_mem.c forces the trap on card 1).  Its LFB and MMIO BARs map as usual. */
#if VGA_CARD_IDX == 1
#define VGA_CARD_LEGACY_GPA(g) ((UINT64)(g) >= 0xA0000u && (UINT64)(g) < 0xC0000u)
#define vm_set_page_perm(v, g, r, w, x) \
    (VGA_CARD_LEGACY_GPA(g) ? (void)0 : vm_set_page_perm((v), (g), (r), (w), (x)))
#define vm_remap_page(v, g, h, r, w, x) \
    (VGA_CARD_LEGACY_GPA(g) ? (void)0 : vm_remap_page((v), (g), (h), (r), (w), (x)))
#endif

#endif /* VGA_CARD_SHIM_H */
