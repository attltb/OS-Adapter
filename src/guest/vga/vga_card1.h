/*
 * vga_card1.h — the second video card's entry points (§dual-head).
 *
 * Card 1 is the card sources compiled again with every symbol renamed c1_
 * (vga_card.h, vmm.mk vga1.o).  Code outside the card sources reaches it only
 * through these names.  Same contracts as the card-0 functions of the same name.
 */
#ifndef VGA_CARD1_H
#define VGA_CARD1_H

#include <efi.h>

void       c1_vga_device_pci_init(void);
void       c1_vga_device_init(void);
void       c1_ddc_init(const char *edid_path, UINT32 guest_mon, UINT16 max_w, UINT16 max_h);
EFI_STATUS c1_render_ctx_init(void);
void       c1_vbe_lfb_reeval(void);          /* snapshot.c — after a load, like vbe_lfb_reeval */

/* vga_route.c — set before either card initializes when `video2` is fitted. */
void    vga_card_set_dual(BOOLEAN on);
BOOLEAN vga_card_dual(void);

#endif /* VGA_CARD1_H */
