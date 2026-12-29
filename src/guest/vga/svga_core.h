/*
 * svga_core.h — card-agnostic 86Box-faithful SVGA engine.
 *
 * A ground-up reimplementation of the VGA/SVGA memory + register + render
 * core modeled directly on 86Box's `svga_t` (tools/86box/src/src/video/
 * vid_svga.c), replacing the Bochs/QEMU-derived model in vga_mem.c.  The
 * defining property is a single, self-consistent VRAM representation:
 * VRAM is PLANE-INTERLEAVED — a guest offset `o` maps to four consecutive
 * bytes `vram[(o<<2)|plane]` — and the write path, BLT and renderers all
 * share it.
 *
 * This header defines the card-agnostic engine state (`svga_core_t`) and
 * the memory/timing entry points.  Card layers (Cirrus GD54xx, later S3)
 * embed an `svga_core_t` by value and drive it.  Ported from 86Box
 * vid_svga.h `struct svga_t`, retyped to our EFI types and stripped of
 * 86Box host infrastructure (mem_mapping_t / monitor_t) — the aperture is
 * wired through our mmio/EPT layer and the renderer writes guest_surface.
 *
 * Parts from 86Box vid_svga.c, Copyright 2008-2019 Sarah Walker, 2016-2019 Miran Grca (GPL-2.0-or-later).
 */

#ifndef SVGA_CORE_H
#define SVGA_CORE_H

#include <efi.h>

/* ---- adv_flags: Cirrus/extended write-engine mode bits (86Box parity) --- */
#define SVGA_FLAG_EXTRA_BANKS   0x01   /* dual-bank via extra_banks[] active   */
#define SVGA_FLAG_ADDR_BY8      0x02   /* Cirrus 8bpp packed: addr <<= 3       */
#define SVGA_FLAG_EXT_WRITE     0x04   /* extended write-mask semantics        */
#define SVGA_FLAG_LATCH8        0x08   /* 8-byte latch / count = 8             */
#define SVGA_FLAG_ADDR_BY16     0x10   /* Cirrus 16bpp: addr <<= 4 (wm 4/5)    */

/* 4- or 8-byte plane latch (86Box latch_t). */
typedef union {
    UINT64 q;
    UINT32 d[2];
    UINT16 w[4];
    UINT8  b[8];
} svga_latch_t;

struct svga_core;
typedef void (*svga_render_fn)(struct svga_core *svga);

typedef struct svga_core {
    /* ---- VRAM (plane-interleaved) + the three-tier mirror/wrap masks ---- *
     * decode_mask : size of the address space the engine decodes           *
     * vram_max    : real VRAM responds below this offset                    *
     * vram_mask   : wrap mask (memsize-1) applied last                      *
     * vram aliases the device VRAM allocation (vs.memory); no 2nd buffer.  */
    UINT8 *vram;
    UINT32 vram_mask;
    UINT32 vram_max;
    UINT32 decode_mask;
    UINT32 vram_display_mask;   /* renderer read clamp (CRTC[0x1b] bit1)    */

    /* ---- register files + index latches (86Box sizes) ---- */
    UINT8 crtc[256];
    UINT8 gdcreg[256];
    UINT8 seqregs[256];
    UINT8 attrregs[32];
    UINT8 crtcreg;              /* 0x3d4 index latch                        */
    UINT8 gdcaddr;              /* 0x3ce index latch                        */
    UINT8 seqaddr;             /* 0x3c4 index latch                        */
    UINT8 attraddr;            /* 0x3c0 index latch                        */
    UINT8 attrff;              /* attribute flip-flop                      */

    /* ---- write/read engine mode ---- */
    svga_latch_t latch;
    UINT8 fast;
    UINT8 chain4;
    UINT8 chain2_write;
    UINT8 chain2_read;
    UINT8 packed_chain4;
    UINT8 force_old_addr;
    UINT8 fb_only;
    UINT8 set_reset_disabled;
    UINT8 writemode;
    UINT8 readmode;
    UINT8 readplane;
    UINT8 writemask;           /* plane write-enable (SR02 map mask)       */
    UINT8 plane_mask;          /* colour-plane-enable (AR12)               */
    UINT8 adv_flags;           /* SVGA_FLAG_* (Cirrus extended write eng)  */

    /* ---- banking ---- */
    UINT32 banked_mask;        /* 0xffff (64/128K) or 0x7fff (32K)         */
    UINT32 extra_banks[2];     /* Cirrus dual-bank (GR09/0A/0B derived)    */
    UINT32 write_bank;         /* generic (non-Cirrus) window bank         */
    UINT32 read_bank;

    /* ---- geometry / scanout (filled by recalctimings) ---- */
    UINT32 memaddr;            /* current scanout address                  */
    UINT32 memaddr_latch;      /* start address (CRTC 0x0c/0x0d + ext)     */
    UINT32 memaddr_backup;
    UINT32 rowoffset;          /* CRTC 0x13 (+ ext), dwords per line       */
    UINT16 hdisp;
    UINT16 vtotal;
    UINT16 dispend;
    UINT8  bpp;                /* effective bits-per-pixel for the render  */
    UINT8  lowres;
    UINT8  linedbl;
    UINT8  rowcount;

    /* ---- render vtable (per-mode scanline emitter) ---- */
    svga_render_fn render;

    /* ---- card-layer write-engine hooks (86Box svga_t function ptrs) ---- *
     * translate_address: Cirrus BLT/transparency address remap (P4) — NULL   *
     *   means identity.  ven_write: vendor write modes 4/5 (Cirrus colour-   *
     *   expand, gd54xx_write_modes45) — NULL means writemode>=4 is a no-op.  */
    UINT32 (*translate_address)(UINT32 addr, void *priv);
    void   (*ven_write)(struct svga_core *svga, UINT8 val, UINT32 addr);

    /* back-pointer to the owning card layer (gd54xx_t *) */
    void *priv;
} svga_core_t;

/* ---- memory engine (svga_core.c) — ported from vid_svga.c ---- *
 * `linear` selects the banked (svga_decode_addr) vs pre-banked entry.      */
void  svga_write_common(svga_core_t *svga, UINT32 addr, UINT8 val, BOOLEAN linear);
UINT8 svga_read_common (svga_core_t *svga, UINT32 addr, BOOLEAN linear);

static inline void  svga_write_linear(svga_core_t *s, UINT32 a, UINT8 v) { svga_write_common(s, a, v, TRUE);  }
static inline UINT8 svga_read_linear (svga_core_t *s, UINT32 a)          { return svga_read_common(s, a, TRUE);  }
static inline void  svga_write        (svga_core_t *s, UINT32 a, UINT8 v) { svga_write_common(s, a, v, FALSE); }
static inline UINT8 svga_read         (svga_core_t *s, UINT32 a)          { return svga_read_common(s, a, FALSE); }

/* Banked-window address decode (86Box svga_decode_addr); returns
 * 0xffffffff when the access falls outside the mapped window. */
UINT32 svga_decode_addr(svga_core_t *svga, UINT32 addr, BOOLEAN write);

#endif /* SVGA_CORE_H */
