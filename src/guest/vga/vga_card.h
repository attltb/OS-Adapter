/*
 * vga_card.h — which video card this copy of the card sources is.
 *
 * §dual-head (docs/device/DESIGN-DUAL-HEAD.md): the card sources under
 * src/guest/vga/ (everything except vga_fonts.c and voodoo.c) are compiled
 * TWICE.  Card 0 is the build as it always was.  Card 1 — the secondary card
 * («Video #2», ini slot `video2`) — is the same sources compiled with
 * -DVGA_CARD_IDX=1, linked into one relocatable object, and every symbol it
 * defines renamed with a `c1_` prefix (vmm.mk, $(OBJDIR)/vga1.o).  So each card
 * owns its own copy of every global and static — `vs`, the region handles, the
 * raster state — with no change to how card 0's code reads them.
 *
 * Code that must differ between the copies (which ini slot, which PCI slot,
 * which surface, which snapshot module) tests VGA_CARD_IDX.  Code outside the
 * card sources reaches card 1 through the c1_ names (vga_card1.h).
 */
#ifndef VGA_CARD_H
#define VGA_CARD_H

#ifndef VGA_CARD_IDX
#define VGA_CARD_IDX 0
#endif

#define VGA_MAX_CARDS 2

#include <efi.h>

/* This build carries the maker's ROM of that card (the dev box's — vga_device.c). */
BOOLEAN vga_card_rom_builtin(UINT8 dev);

#endif /* VGA_CARD_H */
