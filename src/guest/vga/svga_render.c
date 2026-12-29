/*
 * svga_render.c — shared scanline renderers reading interleaved VRAM.
 *
 * P0 scaffold.  P2 ports the 86Box renderers (vid_svga_render.c:747
 * svga_render_indexed_gfx for 4bpp planar / 8bpp, plus 15/16/24/32bpp and
 * text) that walk the plane-interleaved VRAM the new engine writes.
 *
 * Parts from 86Box vid_svga_render.c, Copyright 2008-2019 Sarah Walker, 2016-2019 Miran Grca (GPL-2.0-or-later).
 */

#include "guest/vga/svga_core.h"

/* P2: per-mode scanline emitters assigned to svga->render by recalctimings. */
