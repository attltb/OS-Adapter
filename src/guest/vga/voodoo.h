#ifndef VOODOO_H
#define VOODOO_H

#include <efi.h>
#include "render/surface.h"

/*
 * voodoo.h — a 3dfx Voodoo Graphics / Voodoo 2 add-on: a PCI card beside the 2D card, that takes
 * over the monitor through its pass-through while a 3D application runs.
 *
 * The core is 86Box's (src/guest/vga/voodoo/, its FIFO and render threads included).  Glue:
 * voodoo_host.c (its host services) and voodoo.c (this machine).
 */

typedef struct {
    UINT8 model;       /* 1 = Voodoo Graphics · 2 = Voodoo 2 */
    UINT8 fb_mb;       /* 2 · 4 (Voodoo Graphics) · 2 · 4 (Voodoo 2: per 86Box) */
    UINT8 tex_mb;      /* 2 · 4 per TMU */
    UINT8 threads;     /* render threads: 1 · 2 · 4 */
    BOOLEAN sli;       /* two cards */
} voodoo_cfg_t;

void voodoo_dev_init(const voodoo_cfg_t *cfg);

/* Called at the end of a VGA frame: while pass-through is on, the frame shows the Voodoo's picture.
 * Returns TRUE if it replaced `inner`'s contents. */
BOOLEAN voodoo_scanout(surface_t *inner);
BOOLEAN voodoo_shown(void);              /* a card's pass-through is on (its picture owns monitor 1) */

#endif /* VOODOO_H */
