/*
 * vmsvga.h — §x3 VMware SVGA II, 2D (DESIGN-PARAVIRT-DEVICES X3).  The basic card (VGA + DISPI, vga_device.c) with the
 * VMware identity and register file on top: card 0 only.
 */
#ifndef VMSVGA_H
#define VMSVGA_H
#include <efi.h>
#include "render/surface.h"

struct pci_device;

/* The card is VMware SVGA II (vga_device.c decided it before vga_state_init). */
BOOLEAN vmsvga_on(void);
BOOLEAN vmsvga_pointer(INT32 *x, INT32 *y);    /* §mac-ptr */
void    vmsvga_select(BOOLEAN on);
/* The card's VRAM (BAR1) — 16 MB, as QEMU's vmware-svga. */
#define VMSVGA_VRAM_BYTES (16u * 1024 * 1024)
/* After vga_device.c's generic PCI header: identity · BAR0 (I/O registers) · BAR1 (VRAM) · BAR2 (FIFO) ·
 * write/load callbacks chained in front of the card's (they still run). */
void    vmsvga_pci_setup(struct pci_device *d);
/* The hardware cursor over a finished DISPI frame (vbe_render.c · render thread). */
void    vmsvga_draw_cursor(surface_t *dst);

#endif
