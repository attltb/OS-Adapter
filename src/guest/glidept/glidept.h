/*
 * glidept.h — X2 G3: Glide pass-through (an `addon3d` kind · docs/device/SPEC-GLIDE-PT.md).
 */
#ifndef GUEST_GLIDEPT_H
#define GUEST_GLIDEPT_H
#include <efi.h>
#include "render/surface.h"

void    glidept_init(void);                 /* machine.c — addon3d = glide_pt on a PCI board */
void    glidept_soft_reset(void);           /* vm_reset.c — a guest restart that keeps the devices (CPU INIT) */
/* VGA frame end: while a Glide window is open and pass-through is on, the frame shows the Glide picture.
 * TRUE = `inner` was replaced. */
BOOLEAN glidept_scanout(surface_t *inner);
BOOLEAN glidept_shown(void);
/* §pt-hold — every VGA frame end: a signature of the display mode the guest has programmed (geometry · pitch · VBE) */
void    glidept_vga_mode(UINT64 sig);
void    glidept_ui_tick(void);             /* UI thread: a second OpenGL program was turned away → a toast */
void    glidept_vbl(void);                 /* §vbl — one retrace of the guest's display, after its scan-out */

#endif
