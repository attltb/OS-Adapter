#ifndef GUEST_VGA_RENDER_H
#define GUEST_VGA_RENDER_H

#include <efi.h>
#include "render/surface.h"

/*
 * Guest VGA renderer — text, graphics, and VBE modes.
 *
 * Text mode rendering follows 86Box svga_render_text_80/_40 plus the line state
 * machine svga_poll drives them with (§text-one-function, render.c):
 *   - Dynamic cols/rows/font from CRTC registers
 *   - A DISPLAY-LINE walk holding the address counter, the row-scan counter and
 *     the line-double flip-flop, with every fetch through vga_scan_remap()
 *   - Hardware cursor with blink (counter vs cursor location, running visible
 *     flag rather than a scanline range test)
 *   - Character blink (attribute bit 7)
 *   - 9th pixel column (line graphics for C0-DF)
 *   - Start address / row step from cirrus_start_latch() / cirrus_rowoffset()
 *   - Pixel panning (horizontal + preset row scan)
 *   - Split screen (line compare)
 *   - VRAM font (plane 2 charmap, 512-character mode)
 */

/* ---- Text mode blink flags (Bochs BX_TEXT_BLINK_*) ---- */
#define TEXT_BLINK_MODE     0x01    /* blink mode active (vs intensity) */
#define TEXT_BLINK_TOGGLE   0x02    /* blink state just changed this frame */
#define TEXT_BLINK_STATE    0x04    /* currently in visible phase */

/* ---- Text mode info ---- *
 * The per-frame state the caller samples once and the display-line walk then
 * consumes.  The display start and the row step are NOT here: the renderer
 * derives them from cirrus_start_latch() / cirrus_rowoffset() itself, in the
 * counter units the address function wants (§one reader). */
typedef struct {
    UINT8  cs_start;            /* cursor start scanline (bit 5 = disable) */
    UINT8  cs_end;              /* cursor end scanline */
    /* The DISPLAY line the split takes effect on, already carrying the +1 and
     * the interlace scaling (vga_regs.c vga_split_display_line, §one reader).
     * NOT the raw compare: that one is in field lines, and the text loop's
     * index — like every renderer's — walks the doubled height.  UINT32 because
     * the disabled sentinel must stay above any height; as a UINT16 it wrapped
     * to 0 and would have split every frame at the top line. */
    UINT32 split_line;
    UINT8  h_panning;           /* horizontal pixel panning (adjusted) */
    UINT8  v_panning;           /* preset row scan (CRTC 0x08 bits 4:0) */
    UINT8  line_graphics;       /* 9th column replicates for C0-DF */
    UINT8  split_hpanning;      /* reset h_panning below split */
    UINT8  blink_flags;         /* TEXT_BLINK_* combination */
    UINT8  actl_palette[16];    /* attribute controller palette snapshot */
} vga_tminfo_t;

/* ---- Text raster geometry, derived from CRTC + sequencer ---- */
typedef struct {
    UINT32 cols;        /* character columns (CRTC 0x01 + 1)      */
    UINT32 rows;        /* character rows                          */
    UINT32 fontwidth;   /* dots per character (8 / 9, doubled)     */
    UINT32 fontheight;  /* scanlines per character (MSL + 1)       */
    UINT32 w, h;        /* raster the scan-out drives, in pixels   */
    UINT8  dwidth;      /* double-width character clock            */
} vga_text_geom_t;

/* Geometry only — what vga_render_text would size the image to.  The blank
 * path needs this without drawing (vga_device.c §blank-geometry). */
void vga_text_geometry(vga_text_geom_t *g);
BOOLEAN vga_text_attr_out(UINT32 line, UINT32 dot, UINT8 *out);   /* §vdt-mux */
BOOLEAN vga_gfx_attr_out(UINT32 line, UINT32 dot, UINT8 *out);    /* §vdt-mux */
/* §mac-text — the shown text page's characters (and attributes), cols × rows; FALSE outside a text mode. */
BOOLEAN vga_text_read(UINT8 *chars, UINT8 *attrs, UINT32 cap, UINT32 *cols, UINT32 *rows);

/* Geometry only — what vga_render_graphics would size the image to. */
void vga_gfx_geometry(UINT32 *w, UINT32 *h);

/* §scan-remap — the CRTC address function (86Box svga_recalc_remap_func +
 * address_remap_func).  Takes the display address COUNTER and the row-scan
 * counter, returns the VRAM byte address.  Every scan-out path goes through it:
 * byte/word/dword mode and the CRTC17 bit0/bit1 row-scan substitutions are not
 * specific to one renderer.  Defined in vga_render_gfx.c. */
UINT32 vga_scan_remap(UINT32 addr, UINT32 scanline);
/* The same function with the register bytes handed in (CR14, CR17, Cirrus SR07
 * b0 «packed») — for a loop that reads them once per line instead of per fetch. */
static inline UINT32 vga_scan_remap_regs(UINT32 addr, UINT32 scanline, UINT8 c14, UINT8 c17,
                                         BOOLEAN packed)
{
    if (c14 & 0x40)
        addr = packed ? addr
                      : (((addr << 2) & 0x3fff0u) | ((addr >> 14) & 0xcu)
                         | (addr & ~0x3ffffu));
    else if (c17 & 0x40)
        ;                                   /* byte mode — identity */
    else if (c17 & 0x20)
        addr = ((addr << 1) & 0x1fff8u) | ((addr >> 15) & 0x4u) | (addr & ~0x1ffffu);
    else
        addr = ((addr << 1) & 0x1fff8u) | ((addr >> 13) & 0x4u) | (addr & ~0x1ffffu);

    if (!(c17 & 0x01))
        addr = (addr & ~0x8000u)  | ((scanline & 1u) ? 0x8000u  : 0u);
    if (!(c17 & 0x02))
        addr = (addr & ~0x10000u) | ((scanline & 2u) ? 0x10000u : 0u);

    return addr;
}

/* §renddbg (RENDDBG) — the scan-out's OWN numbers: the start latch it
 * loaded, the first VRAM address it fetched, the wrap mask, the row step, and
 * which shape/format arm it took.  Reasoning about those from a register dump
 * is where a whole session's wrong turns came from, so they are a measurement.
 *
 * ★They are LATCHED by the renderer and printed by whoever CAPTURES the frame
 * (the unit tester), never on change.  On-change printing was the first form
 * and it cannot be attributed per case: the state moves when the guest programs
 * the NEXT mode, so a case's last line already belongs to the next case, and
 * the same case printed two different answers in two runs.  The capture is the
 * only instant at which "these numbers made that image" is true. */
typedef struct {
    UINT32 frame;        /* vga_device_render_count() when the numbers were latched */
    UINT32 kind_frame;   /* ...when the render path below was recorded (0 = never)   */
    UINT8  kind;         /* VGATR_K_* — which arm actually drew that frame           */

    UINT32 latch, ma0, a0, vmask, line_offset, w, h;
    UINT32 incbypow2, msl, plane_offset;
    UINT8  combine8, old_addr, forcepacked, linedbl, vbe, vbe_bpp;

    /* §arm-inputs — the two ARGUMENTS the indexed renderer was called with, as
     * opposed to the state it re-derives.  `kind` above is too coarse to answer
     * "which arm": the S3 enhanced-4bpp override and the plain graphics arm both
     * report VGATR_K_VGA_GFX, so a frame drawn by the wrong one of the two reads
     * as `arm=vga.gfx` either way.  These two fields ARE the difference — the
     * override passes highres=1 / rss=1 unconditionally, the plain arm derives
     * highres from AR10 bit 6 and always passes rss=0.  Measured: this pair is
     * what identified vgafuzz-virge case 01E after `arm=` had said the path was
     * settled (see §s3-enhanced4bpp). */
    UINT8  highres, row_step_shift;
} vga_renddbg_t;

extern vga_renddbg_t g_renddbg;

BOOLEAN vga_renddbg_on(void);               /* RENDDBG, read once */
void    vga_renddbg_kind(UINT8 kind);       /* vga_device, after the render branch */
void    vga_renddbg_dump(const char *when); /* one line; no-op when off */

/*
 * Render VGA text mode to surface dst.
 *
 * dst: guest_surface (1:1, 0,0 원점 — scale/center 는 postfx 담당)
 * tm_info: the per-frame state sampled by the caller; everything else comes
 *          from the live registers, as it does in the graphics renderers.
 */
void vga_render_text(surface_t *dst, const vga_tminfo_t *tm_info);

/* Render standard VGA graphics modes (planar, CGA, chain-4, Mode X). */
void vga_render_graphics(surface_t *dst);

/* §raster (DESIGN-VGA-RASTER.md §2-d) — the indexed arm one scanline at a time.
 * vga_render_graphics_is_indexed(): would vga_render_graphics reach it (not one
 * of the S3 substitutes)?  prepare at the frame top (vc == 0) with the start
 * address latched at vertical retrace and the pan read now; then line per vc.
 * consts hands the driver the row-walk numbers the frame loop used to own. */
BOOLEAN vga_render_graphics_is_indexed(void);

/* §pal256 (vga_render_gfx.c) — the 256 DAC colours as 0x00RRGGBB, revalidated
 * against the live palette on every call (ask once per line).  Index is the raw
 * pixel byte: the pel mask is folded in.  kind 0 = the VGA DAC (dac_to_pixel),
 * 1 = the S3 streams CLUT. */
const UINT32 *vga_pal256(UINT32 kind);
/* Which line-split arm the frame took — set by vga_frame_dispatch(PROBE),
 * read by prepare/line below.
 *  LEGACY          plain VGA / S3 standard modes: geometry from
 *                  determine_screen_dimensions, combine8 from GR05.
 *  CIRRUS_IL_*     §raster-cirrus-il — the Cirrus engine-mapped legacy arms
 *                  (packed VGA / planar 16 / CGA over the interleaved store):
 *                  render_indexed_entry too, combine8 the card's decision
 *                  (cirrus_render_mode), not GR05's.
 *  CIRRUS_SVGA     §raster-cirrus-svga — Cirrus packed SVGA: geometry from
 *                  vga_cirrus_geometry.  8bpp is the shared indexed scan-out
 *                  (vga_render_packed_svga8's call, per line); 15/16/24bpp is
 *                  the flat `base + row*pitch` fetch, per line.
 *  S3_SVGA         §raster-s3-svga — S3 enhanced / streams (vga_render_s3):
 *                  8bpp enhanced through the indexed scan-out, the rest flat
 *                  per line; streams overlay + cursor after the lines.
 *  S3_ENH8 / ENH4  the S3 legacy substitutes (§s3-enh8, §s3-enhanced4bpp):
 *                  the indexed scan-out forced to 8bpp highres, ENH4 with the
 *                  row step doubled (s3_render_enhanced8's shift).  §s3-2bpp
 *                  keeps its own frame loop (frame-at-once). */
typedef enum { RASTER_ARM_LEGACY = 0, RASTER_ARM_CIRRUS_IL_PACKED, RASTER_ARM_CIRRUS_IL_PLANAR,
               RASTER_ARM_CIRRUS_SVGA, RASTER_ARM_S3_SVGA, RASTER_ARM_S3_ENH8, RASTER_ARM_S3_ENH4 } raster_arm_t;
void    vga_indexed_raster_set_arm(raster_arm_t arm);
BOOLEAN vga_indexed_raster_prepare(surface_t *dst, UINT32 ma_latch, UINT8 pan,
                                   UINT32 *w_out, UINT32 *h_out);
/* the SVGA arms' 8bpp: the indexed scan-out with the arm's own geometry */
void    vga_indexed_raster_prepare_8bpp(UINT32 w, UINT32 h, UINT32 ma_latch,
                                        BOOLEAN highres, UINT8 pan);
void    vga_indexed_raster_consts(UINT32 *rowcount, BOOLEAN *linedbl, UINT32 *row_step,
                                  UINT32 *vmask, UINT32 *pan_dots, BOOLEAN *half);
void    vga_indexed_raster_line(surface_t *dst, UINT32 dl, UINT32 memaddr,
                                UINT32 scanline, UINT32 pan_dots, BOOLEAN half);

/* Render VBE high-resolution modes (8/15/16/24/32 bpp). */
void vga_render_vbe(surface_t *dst);

/* ---- S3 ViRGE/DX enhanced (SVGA) modes ---- */
/* TRUE when the S3 card is in a packed enhanced mode we render (increment 1:
 * 8bpp).  FALSE for VGA/text, streams mode, or unimplemented hi-colour. */
BOOLEAN vga_s3_svga_active(void);
BOOLEAN vga_pointer(INT32 *x, INT32 *y);       /* §mac-ptr — the hardware cursor's place; FALSE = none is on */

/* Render the active S3 enhanced mode (increment 1: 8bpp packed). */
void vga_render_s3(surface_t *dst);
void vga_render_banshee(surface_t *dst);   /* Voodoo3 desktop (vbe_render.c) */

/* ---- Cirrus Logic GD5446 SVGA (packed/direct linear modes) ---- */
/* Geometry of the active Cirrus extended mode, derived from the CRTC +
 * Cirrus extended registers. */
typedef struct {
    UINT32 base;    /* byte offset of visible framebuffer start in VRAM */
    UINT32 pitch;   /* bytes per scanline */
    UINT32 w;       /* visible width in pixels */
    UINT32 h;       /* visible height in pixels */
    UINT8  bpp;     /* 8 / 15 / 16 / 24 / 32 (from SR07) */
    UINT32 yrep;    /* scanlines per MEMORY row (CRTC9 max-scan-line + double
                     * scan).  h is the raster; the source row for scanline gy
                     * is gy / yrep.  Never 0. */
    BOOLEAN highres;/* character-clock width the 8bpp render runs at.  Upstream
                     * picks it with one comparison at the top of
                     * gd54xx_recalctimings (vid_cl54xx.c:1855) —
                     * `linedbl = dispend * 9 / 10 >= hdisp`, lowres when the
                     * raster is tall relative to wide — and it is the ONLY
                     * thing separating svga_render_8bpp_lowres from _highres. */
} cirrus_geom_t;

/* Fill *g from the live registers.  Returns FALSE when no renderable
 * Cirrus extended mode is active (SR07 extended-enable bit clear, or
 * degenerate geometry). */
BOOLEAN vga_cirrus_geometry(cirrus_geom_t *g);

/* Render the active Cirrus packed/direct mode (P1: 256-color only). */
void vga_render_cirrus(surface_t *dst);

/* Render Cirrus planar 16-color over plane-interleaved VRAM (86Box-model
 * rewrite).  Used by the render arm when cirrus_engine_owns_mode() — the
 * 640x480x16 desktop.  See vga_render_gfx.c. */
void vga_render_cirrus_planar(surface_t *dst);
void vga_render_cirrus_packed_il(surface_t *dst);   /* §one-representation: 256색 (chain4 / Mode X) */
/* §indexed-one-function — Cirrus packed SVGA at 8bpp is the same renderer.
 * Geometry comes from vga_cirrus_geometry(), so the caller passes it in. */
/* §s3-enhanced4bpp — CR31 bit 3 replaces the standard-VGA scan-out with the
 * packed 8bpp high-res one and doubles the pitch (86Box s3_recalctimings).
 * Definition and the measurement in vga_render_gfx.c. */
BOOLEAN vga_s3_enhanced4bpp(void);
void    vga_render_s3_enhanced4bpp(surface_t *dst);

void vga_render_packed_svga8(surface_t *dst, UINT32 w, UINT32 h,
                                    BOOLEAN highres);
void vga_render_cirrus_cga(surface_t *dst);         /* §one-representation: CGA (shift_reg==1 / CRTC17 bit0=0) */

/* GD54xx hardware-cursor overlay (Win3.1 desktop mouse pointer).  Call AFTER
 * the base Cirrus render so it composites on top.  See vga_render_gfx.c. */
void cirrus_draw_hwcursor(surface_t *dst);

/* GD54xx hardware VIDEO WINDOW (the card's video overlay, CR31-CR3E).  A second
 * post-pass over the base render, drawn BEFORE the cursor so the pointer stays
 * on top of the video the way the card composites it.  See vga_render_gfx.c. */
void cirrus_draw_overlay(surface_t *dst);

/* One-shot comprehensive geometry dump (groups A-E) to the serial log ring.
 * Called from the console `shot` command; see vbe_render.c. */
void vga_geom_dump(const char *when);

/* Cirrus bank-switch total (geom diagnostic) — defined in vbe.c; the full
 * per-switch record is the [GEOM] trace (`log geom on`), this is just a count. */
extern UINT32 g_cirrus_bank_switches;

#endif /* GUEST_VGA_RENDER_H */
