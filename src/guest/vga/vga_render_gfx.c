/*
 * vga_render_gfx.c — VGA graphics mode renderer.
 *
 * Renders all standard VGA graphics modes to a 32bpp RGB888 surface:
 *   shift_reg=0: Standard planar 16-color (EGA/VGA) + CGA 640x200x2
 *   shift_reg=1: CGA 320x200x4 color
 *   shift_reg=2: 256-color (Mode 13h chain-4, Mode X)
 *
 * 1:1, 원점 (0,0). Integer scaling + centering + R-B swap 은 postfx
 * 에서 수행한다.
 *
 * Translated from Bochs vgacore.cc update() graphics paths.
 */

#include <stdlib.h>              /* getenv — KVM_PLANARDBG */
#include <stddef.h>              /* offsetof — §pal256 */
#include <string.h>                /* memcmp — §pal256 */
#include <stdint.h>
#include <emmintrin.h>            /* §nt-row */
#include "tools/serial.h"          /* serial_printf — KVM_PLANARDBG */
#include "guest/vga/vga_state.h"
#include "guest/vga/render.h"
#include "guest/vga/vga_raster.h"   /* §edge-latch */
#include "guest/vga/vga_device.h"      /* vga_device_render_count — §renddbg */
#include "guest/vga/cirrus_gd54xx.h"   /* cirrus_display_mask — §display-wrap */
#include "guest/vga/s3_accel.h"        /* s3_accel_dbg_dump — §accdbg */
#include "render/surface.h"

/* ================================================================== */
/* §renddbg — scan-out numbers, latched here, printed at the capture   */
/* ================================================================== */

static inline UINT32 cirrus_ext_col(int idx);   /* §HWCDBG — defined below */

vga_renddbg_t g_renddbg;

static int renddbg_level(void)
{
    static int lv = -1;
    if (lv < 0) {
        const char *e = getenv("RENDDBG");
        lv = (!e || !*e) ? 0 : (*e - '0');
        if (lv < 0) lv = 0;
    }
    return lv;
}

BOOLEAN vga_renddbg_on(void)
{
    return renddbg_level() > 0 ? TRUE : FALSE;
}

/* Level 2 — WHERE THE BYTES ARE, at the same instant.  The scan-out numbers
 * above say which address the renderer walks; they cannot say whether anything
 * was ever stored there.  A guest whose aperture READBACK agrees with the
 * reference proves nothing about that: a write and a read through the same
 * window stay self-consistent however the bytes are laid out underneath
 * (feedback: readback agreement is not write-path innocence).  So print the
 * nonzero extents of VRAM directly, merged at 1 KB, first megabyte only. */
static void renddbg_vram_extents(void)
{
    const UINT8 *m = vs.memory;
    UINT32 cap = renddbg_level() >= 3 ? vs.memsize : 0x100000u;   /* 3 = whole VRAM */
    UINT32 lim = vs.memsize < cap ? vs.memsize : cap;
    UINT32 blk = 0x400u, printed = 0, run_start = 0;
    BOOLEAN in_run = FALSE;

    if (!m || !lim)
        return;

    serial_printf("[RENDDBG] vram nz(1KB):");
    for (UINT32 off = 0; off <= lim; off += blk) {
        BOOLEAN nz = FALSE;
        if (off < lim) {
            UINT32 end = off + blk > lim ? lim : off + blk;
            for (UINT32 i = off; i < end; i++)
                if (m[i]) { nz = TRUE; break; }
        }
        if (nz && !in_run) { in_run = TRUE; run_start = off; }
        else if (!nz && in_run) {
            in_run = FALSE;
            if (printed < 24u) {
                serial_printf(" %05x-%05x", (UINT64)run_start, (UINT64)off);
                printed++;
            }
        }
    }
    if (printed >= 24u)
        serial_printf(" ...");
    serial_printf("\n");
}

void vga_renddbg_kind(UINT8 kind)
{
    if (!vga_renddbg_on())
        return;
    g_renddbg.kind       = kind;
    g_renddbg.kind_frame = vga_device_render_count();
}

void vga_renddbg_dump(const char *when)
{
    if (!vga_renddbg_on())
        return;

    /* Index = VGATR_K_* (vga_trace.h), same names decode-vga-trace.py prints. */
    static const char *const kn[] = {
        "none", "s3", "vbe", "cl.text", "cl.planar16/IL", "cl.planar16/LEG",
        "cl.packed8/IL", "cl.packed8/LEG", "cl.packedSVGA", "vga.gfx",
        "vga.text", "cl.cga/IL", "cl.cga/LEG",
    };
    const vga_renddbg_t *d = &g_renddbg;
    UINT32 now = vga_device_render_count();

    /* f= the frame this capture sees / the frame the indexed renderer last
     * latched.  ★They must be EQUAL for the numbers below to describe the image
     * that was just captured — a different arm (VBE, packed SVGA, text) drew it
     * otherwise, and the latch is whatever the last indexed frame left. */
    serial_printf("[RENDDBG] %a f=%u gfx@%u arm=%a(%u)@%u "
                  "latch=%05x ma0=%06x a0=%06x vmask=%06x lo=%u geom=%ux%u "
                  "c8=%d old=%d fp=%d inc=%u msl=%u ldbl=%d hr=%d rss=%u "
                  "poff=%06x vbe=%d/%u\n",
                  when, (UINT64)now, (UINT64)d->frame,
                  d->kind < (sizeof(kn) / sizeof(kn[0])) ? kn[d->kind] : "?",
                  (UINT64)d->kind, (UINT64)d->kind_frame,
                  (UINT64)d->latch, (UINT64)d->ma0, (UINT64)d->a0,
                  (UINT64)d->vmask, (UINT64)d->line_offset,
                  (UINT64)d->w, (UINT64)d->h,
                  (INT64)d->combine8, (INT64)d->old_addr,
                  (INT64)d->forcepacked, (UINT64)d->incbypow2, (UINT64)d->msl,
                  (INT64)d->linedbl, (INT64)d->highres, (UINT64)d->row_step_shift,
                  (UINT64)d->plane_offset, (INT64)d->vbe, (UINT64)d->vbe_bpp);

    if (vga_card_is_s3())
        s3_accel_dbg_dump();

    /* Cirrus hardware cursor, at the same instant and for the same reason: the
     * pointer is drawn by cirrus_draw_hwcursor from these fields alone, so when
     * it is invisible the question "was it enabled, where, from which pattern"
     * is the whole diagnosis and it cannot be answered from a register dump
     * taken at another time. */
    if (vs.cirrus.active)
        serial_printf("[HWCDBG] ena=%d %ux%u at=(%d,%d) addr=%06x "
                      "sr10=%02x sr11=%02x sr12=%02x sr13=%02x fg=%06x bg=%06x\n",
                      (INT64)vs.cirrus.hwc_ena,
                      (UINT64)(vs.cirrus.hwc_xsize ? vs.cirrus.hwc_xsize : 32u),
                      (UINT64)(vs.cirrus.hwc_xsize ? vs.cirrus.hwc_xsize : 32u),
                      (INT64)(INT16)vs.cirrus.hwc_x, (INT64)(INT16)vs.cirrus.hwc_y,
                      (UINT64)cirrus_hwc_addr(),
                      (UINT64)vs.cirrus.sr[0x10], (UINT64)vs.cirrus.sr[0x11],
                      (UINT64)vs.cirrus.sr[0x12], (UINT64)vs.cirrus.sr[0x13],
                      (UINT64)cirrus_ext_col(0x0F), (UINT64)cirrus_ext_col(0x00));

    if (renddbg_level() >= 2)
        renddbg_vram_extents();
}

/* Effective pel_pan for the current frame, resolved once per render in
 * vga_render_graphics() via vga_effective_scroll() (latched commit pair
 * during smooth-scroll, else live).  The planar / chain-4 / mode-X
 * helpers read this rather than the live register so start_addr and pan
 * stay a coherent pair. */
static UINT8 s_eff_pan;


/* ================================================================== */
/* DAC palette lookup helper                                           */
/* ================================================================== */

static inline UINT32 dac_to_pixel(UINT8 dac_index)
{
    /* GD5446 HDR extended 8-bit modes bypass the palette (TRM §8.37 table):
     * 11xx1000 = 8-bit grayscale, 11xx1001 = 3:3:2 RGB.  The bit expansion is
     * spec-silent — high bits replicated into the low ones. */
    if (vs.cirrus.active && (vs.cirrus.hidden_dac & 0xCE) == 0xC8) {
        UINT32 v = dac_index & vs.pel.mask;
        if (!(vs.cirrus.hidden_dac & 0x01)) return (v << 16) | (v << 8) | v;
        UINT32 r = (v >> 5) & 7u, g = (v >> 2) & 7u, b = v & 3u;
        r = (r << 5) | (r << 2) | (r >> 1);
        g = (g << 5) | (g << 2) | (g >> 1);
        b = b * 0x55u;
        return (r << 16) | (g << 8) | b;
    }
    dac_index &= vs.pel.mask;
    UINT32 r = vga_dac8(vs.pel.data[dac_index].red);
    UINT32 g = vga_dac8(vs.pel.data[dac_index].green);
    UINT32 b = vga_dac8(vs.pel.data[dac_index].blue);
    /* surface 는 RGB888 저장 — GOP swap_rb 변환은 postfx 담당 */
    return (r << 16) | (g << 8) | b;
}

/* §pal256 — the 256 DAC colours as a table, so a pixel is one load.
 *
 * Measured (Win95 Trio64 8 bpp desktop, render worker, perf cycles:u): 71 % of
 * the render was dac_to_pixel + vga_dac8 — the hidden-DAC test, the pel mask,
 * three palette loads and three divides by 63, redone for every pixel.
 *
 * The table is keyed on the inputs themselves — the 768 palette bytes and the
 * pel mask (contiguous in vga_state_t), the DAC width, the Cirrus hidden DAC —
 * and the caller asks once per LINE: one memcmp of 769 bytes against ~640
 * pixels of work.  No write site has to remember to invalidate it (there are a
 * dozen: port writes, the VBE DAC-width switch, snapshot restore), and a
 * palette change between lines is seen at the next line exactly as the live
 * reads saw it.  Built from a copy of the key, so a vCPU write racing the build
 * can only make the next line rebuild, never leave a table that disagrees with
 * its key.  Per thread: the render worker, the frame-at-once path and the
 * screenshot path each keep their own.
 *
 * kind 0 = dac_to_pixel (the analogue VGA curve, Cirrus HDR bypass included)
 * kind 1 = the S3 streams processor's CLUT (low-order zero pad, §10.2.1) */
_Static_assert(offsetof(vga_state_t, pel.mask) - offsetof(vga_state_t, pel.data) == 768u,
               "§pal256: palette + pel mask must be one contiguous key");
typedef struct {
    UINT8  key[769];
    UINT8  shift, cact, hdac, valid;
    UINT32 lut[256];
} pal256_t;
static __thread pal256_t t_pal256[2];

const UINT32 *vga_pal256(UINT32 kind)
{
    pal256_t *P = &t_pal256[kind & 1u];
    const UINT8 *live = (const UINT8 *)&vs.pel.data[0];
    const UINT8 cact = vs.cirrus.active ? 1u : 0u;
    if (P->valid && P->shift == vs.dac_shift && P->cact == cact
        && P->hdac == vs.cirrus.hidden_dac && memcmp(P->key, live, sizeof P->key) == 0)
        return P->lut;

    UINT8 k[769];
    memcpy(k, live, sizeof k);
    const UINT8 shift = vs.dac_shift, hdac = vs.cirrus.hidden_dac, mask = k[768];
    for (UINT32 i = 0; i < 256u; i++) {
        UINT32 v = i & mask;
        UINT32 r = k[v * 3u], g = k[v * 3u + 1u], b = k[v * 3u + 2u];
        if (kind & 1u) {                    /* s3_str_clut8 */
            if (shift) { r = (r & 0x3Fu) << 2; g = (g & 0x3Fu) << 2; b = (b & 0x3Fu) << 2; }
        } else if (cact && (hdac & 0xCEu) == 0xC8u) {   /* dac_to_pixel's HDR bypass */
            if (!(hdac & 0x01u)) { r = g = b = v; }
            else {
                r = (v >> 5) & 7u; g = (v >> 2) & 7u; b = v & 3u;
                r = (r << 5) | (r << 2) | (r >> 1);
                g = (g << 5) | (g << 2) | (g >> 1);
                b = b * 0x55u;
            }
        } else if (shift) {                 /* vga_dac8 */
            r = ((r & 0x3Fu) * 255u) / 63u;
            g = ((g & 0x3Fu) * 255u) / 63u;
            b = ((b & 0x3Fu) * 255u) / 63u;
        }
        P->lut[i] = (r << 16) | (g << 8) | b;
    }
    memcpy(P->key, k, sizeof k);
    P->shift = shift; P->cact = cact; P->hdac = hdac; P->valid = 1u;
    return P->lut;
}

/* ================================================================== */
/* get_vga_pixel — extract a planar 16-color pixel                     */
/* Attribute-controller palette lookup — ATC 0x10 bit 7 (internal palette size)
 * decides whether bits 5:4 come from the register or from ATC 0x14. */
static UINT8 vga_attr_pal(UINT8 idx)
{
    UINT8 prv = vs.attribute_ctrl.palette_reg[idx & 0x0Fu];

    if (vs.attribute_ctrl.mode_ctrl.internal_palette_size)
        return (UINT8)((prv & 0x0Fu) |
                       (UINT8)(vs.attribute_ctrl.color_select << 4));
    return (UINT8)((prv & 0x3Fu) |
                   (UINT8)((vs.attribute_ctrl.color_select & 0x0Cu) << 4));
}

/* §chain4-linear-scan — is VRAM laid out flat (byte n of the window at VRAM n)?
 * The remap's dword / word arms assume 86Box's store, where a chain-4 write of
 * window offset n lands at plane n&3, plane offset n&~3 (svga_write_common), so
 * the dword scan-out multiplies the counter by 4.  Ours does not spread it: a
 * chain-4 window is mapped straight onto VRAM (vga_mem.c — «for the modes we
 * map direct the shared representation is the linear one»), and the trapped
 * chain-4 write stores linear too.  So on the plain card (no S3 — it has its own
 * old-address fetch — and no Cirrus, whose engine keeps the interleaved store)
 * chain-4 means a flat scan-out, the same thing Cirrus SR07 b0 means.  Without it
 * mode 13h read VRAM at 4n: the picture shrank to a quarter both ways, four
 * copies across (Super Tetris on IBM VGA (ISA) and on Standard VGA, 2026-11-20). */
static inline BOOLEAN vga_store_is_packed(void)
{
    if (vs.cirrus.active) return (vs.cirrus.sr[0x07] & 0x01) ? TRUE : FALSE;
    return (!vs.s3.active && vs.sequencer.chain_four) ? TRUE : FALSE;
}

/* §scan-remap — the CRTC address function, ported from 86Box
 * svga_recalc_remap_func + address_remap_func (vid_svga_render_remap.h).
 * CRTC14 bit6 dword, CRTC17 bit6 byte, else word; CRTC17 bits 0/1 substitute
 * the row-scan counter into MA13 / MA14.  Cirrus and plain VGA scan through
 * this; the S3 has its own path (§old-addr in render_indexed_gfx). */
UINT32 vga_scan_remap(UINT32 addr, UINT32 scanline)
{
    return vga_scan_remap_regs(addr, scanline, vs.CRTC.reg[0x14], vs.CRTC.reg[0x17],
                           vga_store_is_packed());
}
static UINT32 vga_row_ma_scale(void)
{
    if (vs.CRTC.reg[0x14] & 0x40) return 1;   /* dword — the remap gives the x4 */
    if (vs.CRTC.reg[0x17] & 0x40) return 4;   /* byte  — the remap is identity   */
    return 2;                                 /* word  — the remap gives the x2 */
}

/* §indexed-one-function — get_vga_pixel() (the per-pixel planar extractor the
 * deleted loops called) went with them; the shared reader fetches a dword of
 * plane data and shifts it, which is what the card's shifter does. */



/* ================================================================== */
/* Screen dimension determination                                      */
/* ================================================================== */

static void determine_screen_dimensions(UINT32 *width, UINT32 *height)
{
    UINT32 h, v;

    /* S3 CR5D b1 = display end bit 8 (DB014-B · DB019-B CR5D) */
    h = (((UINT32)vs.CRTC.reg[1] | ((vga_card_is_s3() && (vs.s3.crtc[0x5D] & 0x02)) ? 0x100u : 0u)) + 1)
      * vga_dots_per_clock();
    /* §one reader (vga_regs.c): the height is where the CRT stops painting, not
     * where the display-end register alone says — a retrace starting first ends
     * the field (a blank does not: §blank-active). */
    v = vga_vdisplay_end();

    if (vs.graphics_ctrl.shift_reg == 0) {
        *width = 640;
        *height = 480;
        if (vs.CRTC.reg[6] == 0xBF) {
            /* 200/350-line EGA modes (0Dh/0Eh/10h/13h) all set CRTC[6]=0xBF.
             * Trust CRTC h/v directly — without this branch, small EGA modes
             * fall through to the 640x480 fallback below. */
            /* No register-equality special case here.  There used to be one —
             * CR17==0xA3 && CR14==0x40 && CR09==0x41 reported a flat 320x240 —
             * and the reference has nothing of the kind: svga_recalctimings
             * derives the raster from the character count times the dots per
             * clock and from dispend (vid_svga.c:808-843, :773-788), and the
             * shift register only picks which RENDERER walks it, never how big
             * it is.  Mode 13h's own raster is 640x400 by that arithmetic, which
             * is what the reference reports, and the triple above is just mode
             * 13h's CRTC — so any case that perturbed GR05's shift field into the
             * planar arm got 320x240 stamped over the correct numbers.  Measured:
             * the last 3 `dims` rows of the 500-case fuzz (057 / 0C5 / 0FD), all
             * three ours 320x240 against the reference's 640x400. */
            *width  = h;      /* §one reader: h already carries bit3 */
            *height = v;
        } else if (h >= 640 && v >= 400) {
            *width = h;
            *height = v;
        }
    } else if (vs.graphics_ctrl.shift_reg == 1) {
        /* CGA 4-colour (modes 04h/05h).  Report the RASTER the CRT scans, for
         * the same reason the 256-colour branch below does: 40 character clocks
         * of 8 dots with the divided dot clock (SR01 bit3) is 640 dots, and the
         * 200 lines are double-scanned into 400.  86Box arrives at the same
         * numbers — svga_recalctimings multiplies hdisp by 16 exactly when
         * seqregs[1] & 8 — and reported 640x400 against our hardcoded 320x200
         * on vgatrans 12 and 14.
         *
         * The renderers already expect the raster: render_cga_4color[_il] folds
         * x back with x_dotclockdiv2 and y with vga_y_scanrepeat(), so they were
         * being handed a surface half the size they address. */
        *width  = h;             /* §one reader: h already carries bit3 */
        *height = v;
        if (*width < 320 || *height < 200) { *width = 320; *height = 200; }
    } else {
        /* shift_reg == 2: 256-color modes */
        if (vs.CRTC.reg[0x14] & 0x40) {
            /* Doubleword mode (Mode 13h).  Report the RASTER the CRT scans,
             * not the 320x200 the mode is named after: 80 character clocks of
             * 8 dots = 640 dots wide, and 400 scanlines that doublescan pairs
             * into 200 memory rows.  render_chain4 folds both back down.
             *
             * The mode's logical size is not a property of the display — it
             * is a property of memory.  Keeping the surface in raster units
             * is what makes overscan geometry land on whole pixels (the
             * border is timed in dots, and mode 13h's is an odd number of
             * them in logical space) and is the only basis on which our
             * output can be compared with real hardware's. */
            *width  = h;
            *height = v;
        } else {
            /* Mode X or other 256-color */
            *width = 320;
            *height = 240;
            if (h >= 320 && v >= 200) {
                *width = h;
                *height = v;
            }
        }
    }
}

/* Geometry only, for callers that must know the raster without drawing it —
 * the blank path (vga_device.c §blank-geometry).  Every graphics renderer here
 * sizes its surface from determine_screen_dimensions(), so this is the same
 * answer they would produce. */
void vga_gfx_geometry(UINT32 *w, UINT32 *h)
{
    determine_screen_dimensions(w, h);
}

/* ================================================================== */
/* Pixel writer — 1:1 to surface                                       */
/* ================================================================== */

static inline void put_pixel(surface_t *dst,
                             UINT32 gx, UINT32 gy, UINT32 pixel)
{
    dst->pixels[gy * dst->stride + gx] = pixel;
}

/* Vertical scanline-replication factor from CRTC Maximum Scan Line (reg 9):
 * each memory row spans (max_scan_line+1) scanlines, doubled again if the
 * double-scan bit (7) is set.  Mode 13h / Mode-X 320x240 → 2; the SR
 * lens/zoomer "4x vertical" tweak (CRTC[9]=0x03) → 4.  Computed live from
 * the raw register so it is correct after snapshot load and supersedes the
 * old binary y_doublescan (which only ever produced 2x). */
static inline UINT32 vga_y_scanrepeat(void)
{
    UINT32 r = ((UINT32)(vs.CRTC.reg[9] & 0x1F) + 1)
             * ((vs.CRTC.reg[9] & 0x80) ? 2u : 1u);
    return r ? r : 1;
}

/* §cga-fold — the CGA modes divide the vertical axis TWICE, and only one of
 * the two is a repeat.  In 86Box's line loop (svga_poll) CRTC 0x09 bit7
 * (linedbl) draws each display line twice, while the row-scan counter still
 * steps 0..rowcount per display line and CRTC 0x17 bit0 folds its low bit into
 * MA13 — that fold IS the 0x2000 bank interleave, and it is what makes
 * consecutive display lines come from alternating halves of the CGA buffer.
 *
 * vga_y_scanrepeat() multiplies the two together, which is right where the
 * row-scan counter only repeats a row (mode 13h: rowcount 1, no linedbl) and
 * wrong here: mode 04h sets BOTH (CRTC 0x09 = 0xC1), so the product is 4 and
 * the renderer walked a quarter of the picture stretched over the screen.  The
 * bank alternation and the character-row step are open-coded in the four
 * renderers below, so what they need from the fold is the line double alone. */
static inline UINT32 vga_cga_linedbl(void)
{
    return (vs.CRTC.reg[9] & 0x80) ? 2u : 1u;
}

/* §pan-256 — attribute controller 0x13 counts DOTS, and a 256-colour pixel is
 * clocked over two of them, so a path that pans in SOURCE PIXELS has to halve
 * it.  86Box (svga_poll, the unconditional per-frame block at vc == vtotal)
 * does exactly this for the 8bpp renders — `half_pixel = scrollcache & 1;
 * scrollcache = (scrollcache & 6) >> 1` — and only the text and 2/4bpp renders
 * keep the raw 0..7.
 *
 * Measured on srfeat 08/09 (mode 13h, AR13 = 2 then 4): with the raw value we
 * moved two pixels per step where the oracle moved one, and the label decoder
 * read the pair as (-2,-2) against (-1,-2).  The vertical halves agree, so the
 * start address is right and this is the whole residual.
 *
 * The legacy render_modex adds pan in DOT space before halving x, which gets
 * the same value for even pan (and approximates half_pixel for odd), so it must
 * NOT use this helper on top.
 *
 * Not implemented: 86Box's `half_pixel`, the odd bit of AR13, which shifts by
 * one dot inside a doubled pixel.  The 256-colour pan is defined in 2-dot units
 * so the bit is unused in practice; no scenario covers it. */
/* §pan-256-clamp — the 8bpp scroll cache is CLAMPED TO 7 before it is split,
 * and that clamp is not cosmetic: it is what makes an even AR13 odd.
 *
 *     if (svga->scrollcache > 7) svga->scrollcache = 7;
 *     svga->half_pixel  = svga->scrollcache & 0x01;
 *     svga->scrollcache = (svga->scrollcache & 0x06) >> 1;
 *
 * AR13 is four bits, so 8..15 all fold onto 7 -> pan 3 with half_pixel set.
 * Every value we had ever tested is <= 7, where the clamp does nothing: mode
 * 13h leaves AR13 = 0 and srfeat exercises 2 and 4.  A BIOS TEXT mode set
 * leaves AR13 = 0x08 (the 9-dot character offset), and 256-colour shift turned
 * on over those timings carries it straight into this path — vgacase 02. */
static inline UINT32 vga_scroll_256(void)
{
    UINT32 v = (UINT32)s_eff_pan & 0x0Fu;
    return v > 7u ? 7u : v;
}

static inline UINT32 vga_pan_256(void)
{
    return (vga_scroll_256() & 0x06u) >> 1;
}

/* §half-pixel — the odd bit of the clamped scroll cache shifts the picture by
 * HALF a 256-colour pixel, which the shifter does by pairing the low nibble of
 * the previous byte with the high nibble of the current one (86Box
 * svga_render_indexed_gfx, the `svga->half_pixel` arm of the combine8bits
 * branch):
 *
 *     col &= 0xf0; col |= (ccombined >> 4);  p0 = map8[col];
 *     col  = (ccombined << 4);
 *
 * i.e. out[n] = ((byte[n-1] & 0x0F) << 4) | (byte[n] >> 4).  Blink has already
 * been applied to both bytes at this point, so it composes on the substituted
 * values, not the raw ones. */
static inline BOOLEAN vga_half_pixel_256(void)
{
    return (vga_scroll_256() & 1u) ? TRUE : FALSE;
}

/* §256-dot-double — the 256-colour pixel is clocked over TWO dots, and on THIS
 * card that is unconditional.  Generic VGA picks the dot width from ATC 0x10
 * bit 6 (`svga->lowres = !!(attrregs[0x10] & 0x40)`, vid_svga.c:783/834), but
 * the Cirrus recalctimings overrides it outright: with SR07's SVGA bpp clear,
 * `else if (svga->gdcreg[5] & 0x40) svga->render = svga_render_8bpp_lowres`
 * (vid_cl54xx.c:1941) — GR05 bit 6 alone, attribute controller not consulted.
 *
 * Measured, because the generic rule looked like the answer here: over TEXT
 * timings (vgacase 02) AR10 bit 6 is clear, so generic VGA would clock one
 * pixel per dot.  Rendering it that way put odd-length runs (1 and 3 dots) on
 * our screen while every non-black run on the oracle's was even (2, 4, 6) —
 * the oracle was still doubling.  Keep the halving unconditional. */

/* ================================================================== */
/* Render: CGA 640x200x2 (shift_reg=0, CRTC[0x17] bit0=0)            */
/* ================================================================== */


/* ================================================================== */
/* Render: Standard planar 16-color (shift_reg=0, CRTC[0x17] bit0=1)  */
/* ================================================================== */


/* ================================================================== */
/* Render: CGA 320x200x4 (shift_reg=1)                                */
/* ================================================================== */


/* ================================================================== */
/* Render: 256-color doubleword mode (Mode 13h, shift_reg=2, DW)       */
/* ================================================================== */

/* §256-one-reader — the chain-4 loop that stood here is GONE.  It walked
 * `((start << 2) + (y / vrep) * line_offset) + (x >> 1)` as a pure f(x, y):
 * no address path, no row-scan counter, no split, its own pel-pan copy.  The
 * shared indexed scan-out below is the reference's own function for this mode
 * class and carries all four.  Mode X keeps its loop (plane-separated store).
 */

/* ================================================================== */
/* Render: 256-color byte mode (Mode X, shift_reg=2, !DW)              */
/* ================================================================== */

/* Forward — the 256-colour chain-4 arm of vga_render_graphics() now goes to the
 * shared indexed scan-out defined below (§256-one-reader, legacy half). */
static void render_indexed_entry(surface_t *dst, BOOLEAN combine8);
static void s3_render_2bpp(surface_t *dst);          /* §s3-2bpp, below */
static void s3_render_enhanced8(surface_t *dst, UINT32 row_step_shift);  /* §s3-enh8 */



/* ================================================================== */
/* Main graphics render dispatch                                       */
/* §indexed-one-function — the four hand-written legacy loops that stood here
 * (render_cga_2bpp / render_planar / render_cga_4color / render_modex) are GONE.
 * They were pure f(x, y): no address path, no row-scan counter, no split state,
 * each with its own copy of the pel pan, and modex approximating byte/word mode
 * as `(pixelx >> 1) & ~1`.  render_indexed_gfx() below is the reference's own
 * single function for all of 2 / 4 / 8 bpp and it reads either store shape. */

/* ================================================================== */

void vga_render_graphics(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.memory) return;

    UINT32 iWidth, iHeight;
    determine_screen_dimensions(&iWidth, &iHeight);
    if (iWidth == 0 || iHeight == 0) return;
    if (iWidth > dst->w || iHeight > dst->h) return;  /* 수용 불가 */

    surface_set_used(dst, iWidth, iHeight);

    /* Resolve the coherent (start_addr, pan) pair for this frame.  During
     * smooth-scroll this is the pair committed at the last pel_pan write,
     * which avoids rendering torn mid-commit states; otherwise it's the
     * live registers.  s_eff_pan feeds the planar / chain-4 / mode-X
     * helpers. */
    /* The legacy plane-separated renderers below take a 16-bit start; they run
     * only when the engine has NOT taken the aperture, i.e. never on this card's
     * extended modes, so the truncation is of bits that cannot be set there. */
    UINT32 sa32;
    vga_effective_scroll(&sa32, &s_eff_pan);
    /* §start-latch — 32 bits, NOT 16.  The latch that comes back here already
     * carries this card's extension bits (cirrus_start_latch(): Cirrus CR1B/CR1D,
     * S3 ma_ext from CR69/CR51/CR31), and truncating it to a UINT16 threw all of
     * them away — every legacy renderer below then scanned the low 256 KB no
     * matter where the card was displaying from.
     *
     * MEASURED: with the S3 register file dumped from the real VBIOS
     * (s3vdump-trio64 — legacy modes leave CR31=05/CR32=40, VBE modes CR31=09),
     * 96 of the 109 vgafuzz-trio64 rows where the ORACLE draws black and we draw
     * content are cases whose start address points past the written VRAM.  The
     * card is right to be dark there; we were drawing because the address never
     * left the first 64 KB. */
    UINT32 start_addr = sa32;

    /* §indexed-one-function, legacy half — 2 / 4 / 8 bpp are ONE renderer here
     * too.  Upstream has six entry points and they are all
     * `svga_render_indexed_gfx(svga, highres, combine8bits)`; the pixel format is
     * re-derived inside from GR05, not carried by the choice of function
     * (vid_svga_render.c:1029).  What stood here was four hand-written loops
     * (planar / cga2bpp / cga4color / modex), each a pure f(x, y) with its own
     * approximation of the address path: none of them read the CRTC17 bit0/bit1
     * row-scan substitutions, none carried the scanline counter, and modex
     * open-coded byte/word mode as `(pixelx >> 1) & ~1`.
     *
     * MEASURED on vgafuzz-trio64 frames: case 00E (planar640) drew ONE two-row
     * band where the oracle drew three blocks of 64-103 rows — the loop was
     * addressing outside the data for almost every line.
     *
     * WHICH STORE the bytes are in is the only thing that differs from the
     * interleaved callers, and that is a parameter now: chain-4 is linear here
     * (§one-representation, the aperture is EPT-direct) so four consecutive bytes
     * are four consecutive pixels, and everything else the CPU writes planar goes
     * to the plane-separated store. */
    /* §s3-enh8 — CR3A bit 4 REPLACES the renderer with packed 8bpp high-res,
     * above whatever GR05 picked, exactly as the CR31 bit 3 arm below it does.
     *
     * ★ORDER IS THE WHOLE POINT.  86Box picks the renderer from GR05[6:5] in the
     * shared svga_recalctimings (0x20 -> 2bpp), and s3_recalctimings then
     * OVERWRITES it — the enhanced_8bpp_modes arm with svga_render_8bpp_highres
     * — before the S3 2bpp substitution at the tail, which only fires
     * `if (svga->render == svga_render_2bpp_*)`.  So a state that is both
     * enhanced and GR05[6:5]==01 renders 8bpp, never 2bpp.  We tested the GR05
     * bits alone and took the 2bpp path.
     *
     * WHY THIS ARM EXISTS HERE and not in the enhanced framebuffer path: the
     * latter (vga_render_s3 / s3_decode_mode) requires GR06 bit 0 to say
     * graphics.  The reference's text test is `!(GR06&1) && !(AR10&1)` — BOTH —
     * so a mode where only the attribute controller says graphics is still
     * graphics to the card and still enhanced.  That is the gap.
     *
     * enhanced_8bpp_modes = (CR3A bit4) && !lowres, and lowres itself is
     * `AR10 bit6 && !(CR3A bit4)` (vid_s3.c:3773) — with CR3A bit 4 set lowres
     * is FALSE by construction, so the whole expression reduces to the bit.
     *
     * MEASURED (vgafuzz-trio64 case 081, base svga640x8): the oracle's resolved
     * state is rowoffset=312 / 8bpp highres; we drew s3_render_2bpp. */
    /* §virge-enh8-pair, second site — the ViRGE requires GR05 bit 6 here too.
     * Its gate is `(gdcreg[5] & 0x40) && (crtc[0x3a] & 0x10)`
     * (vid_s3_virge.c:917); the Trio64's has no GR05 term (vid_s3.c:3773).
     * s3_decode_mode() carries the same test for the enhanced-framebuffer arm —
     * gating only THAT one moved the frame from arm=s3 to arm=vga.gfx and then
     * this arm forced packed 8bpp anyway, so the picture did not change.
     * MEASURED (vgafuzz-virge 043): gr5=00 (planar) with c8=1 in the latch. */
    if (vs.s3.active && (vs.s3.crtc[0x3a] & 0x10)
        && (vga_s3_is_trio64() || (vs.graphics_ctrl.shift_reg & 0x02))) {
        s3_render_enhanced8(dst, 0u);
        return;
    }

    /* §s3-2bpp — this card substitutes its own renderer for the CGA 4-colour
     * shift mode (86Box s3_recalctimings tail).  See s3_render_2bpp. */
    if (vs.s3.active && vs.graphics_ctrl.shift_reg == 1) {
        s3_render_2bpp(dst);
        return;
    }

    render_indexed_entry(dst, vs.graphics_ctrl.shift_reg >= 2);
    return;

    surface_dirty_mark(dst, 0, iHeight);
}


/* §256-one-reader — the 256-colour scan-out has ONE address function, not two.
 *
 * 86Box draws every 8bpp mode with svga_render_indexed_gfx: it fetches the dword
 * at `remap_func(svga, memaddr)` and, with GR05's 256-colour shift on, the four
 * plane bytes come back out as four consecutive pixels (shift_values 067452301
 * picks the nibble pairs that reassemble each byte).  WHICH address function
 * that is comes from the CRTC alone — CR14 bit6 dword, CR17 bit6 byte, else
 * word — the same svga_recalc_remap_func every other mode class goes through
 * (§scan-remap).  There is no chain-4 term in it; SR04's chain bit governs how
 * the CPU reaches VRAM, which is a different question.
 *
 * We had TWO readers split on CR14 bit6 instead: one that open-coded the dword
 * remap and one that open-coded byte mode and approximated word mode as
 * (pixel >> 1) & ~1.  This is a REWRITE, not a bug fix — every mode we cover
 * reads the same bytes as before, and the sweep confirmed it (no row moved).
 * Term by term the pair equals the reader below in byte and dword mode, and in
 * word mode the approximation also coincides while the start address is 0 and
 * the counter stays under MA15, which is every word-mode case we have.  What it
 * buys is that the address function is now derived in ONE place for all mode
 * classes, so word mode with a nonzero start — where the approximation drops
 * the remap's doubling of the start term — cannot silently diverge.
 *
 * It is expressly NOT the cause of vgacase 02.  That row was the reason to look
 * here (256-colour shift over TEXT timings puts the CRTC in word mode), but
 * unifying the readers left its CRC bit-for-bit unchanged.  See the verifier
 * design doc for what the row actually turns on.
 *
 * The legacy plane-separated pair (render_chain4 / render_modex) still carries
 * the old split.  It runs only when the engine has not taken the aperture and
 * its store is not the interleaved one, so converting it is a separate move. */
/* ================================================================== */
/* §indexed-one-function — 2 / 4 / 8 bpp are ONE renderer              */
/* ================================================================== */
/* 86Box has SIX indexed renderers and they are all the same function:
 *
 *     svga_render_2bpp_lowres/highres  -> svga_render_indexed_gfx(svga, ?, false)
 *     svga_render_4bpp_lowres/highres  -> svga_render_indexed_gfx(svga, ?, false)
 *     svga_render_8bpp_lowres/highres  -> svga_render_indexed_gfx(svga, ?, true)
 *
 * (vid_svga_render.c:1029 — 2bpp and 4bpp agree in BOTH arguments.)  The pixel
 * format is not carried by the choice of renderer; it is re-derived inside from
 * GR05 (`shift4bit` = bit 6, `shift2bit` = bits 6:5 == 01), and all three cases
 * generate addresses with the same CRTC address function.
 *
 * We had five renderers here (planar / cga2bpp / cga4color / chain4 / modex),
 * split again by VRAM layout into ten, and the two CGA ones did not use the
 * address function at all — they open-coded `start + ((y & 1) << 13) +
 * 80 * (y / 2) + x / 4`, i.e. the 80-byte row and 8 KB bank interleave of a real
 * CGA, as constants.  The fuzz moves CR13 and CR09 and CR17, so those constants
 * came apart from the raster: 19 cases in that state failed and 0 passed.
 *
 * The colour depth was wrong there too, and that is why fixing only the
 * addressing would not have moved the bucket: the canonical 2bpp path groups
 * TWO 2-bit values into one 4-bit index (`edat = (edat & 0xCCCC3333) | ...`) and
 * runs it through the attribute controller, so a CGA mode yields 16 colours.
 * Ours indexed the ATC with the raw 2 bits — four colours, hard ceiling.
 *
 * What the loop below models that the per-pixel address function could not:
 * the reference walks a row with STATE (memaddr, edat, and two counters), so
 * "load a dword every N character clocks" and "advance the address every M"
 * (SR01 bits 2/4, CR17 bit 3, CR14 bit 5) are expressible; as a pure f(x, y)
 * they are not.  The row-scan counter is part of that state as well, and it is
 * NOT the memory row: it runs 0..CR09[4:0] within one row, and CR17 bits 0/1
 * substitute it into MA13/MA14.  Our two halves disagreed about it — the
 * per-pixel path passed the memory row, the group path passed the raster line.
 */
/* §raster-line (DESIGN-VGA-RASTER.md §2-d) — the indexed renderer is split the
 * way 86Box splits svga_poll / svga_render_indexed_gfx: everything that is a
 * function of the register file alone is folded ONCE into idx_consts_t, and one
 * scanline is drawn from the (memaddr, scanline) the CRTC walk hands over.
 * render_indexed_gfx() is the frame-at-once caller (today's path); the raster
 * driver calls prepare when the shadow changed and line per vc. */
typedef struct {
    UINT8   c17, c14;       /* c14 / packed: the remap arm re-reads them per line (§line8-fast) */
    BOOLEAN packed;         /* vga_scan_remap's Cirrus SR07 b0 */
    BOOLEAN old_addr, combine8, shift4bit, shift2bit, half;
    UINT32  incbypow2, incevery, loadevery;
    UINT32  dwshift, dotwidth, charwidth;
    UINT32  pmask, bmask, bval, shift_values;
    UINT32  vmask, memmask, rowcount, row_step;
    BOOLEAN linedbl;
    UINT32  iWidth, iHeight;
    UINT32  pan_dots;
    BOOLEAN forcepacked;    /* §band-snap-idx */
    UINT32  lut16[16];
} idx_consts_t;

static void indexed_line(const idx_consts_t *K, UINT32 *row, UINT32 memaddr,
                         UINT32 scanline, UINT32 pan_dots, BOOLEAN half);

static void indexed_prepare(idx_consts_t *K, UINT32 iWidth, UINT32 iHeight,
                            UINT32 ma_latch, BOOLEAN highres, BOOLEAN combine8,
                            UINT32 row_step_shift, UINT8 pan)
{
    const UINT8 sr1 = vs.sequencer.reg1;
    const UINT8 c14 = vs.CRTC.reg[0x14];
    const UINT8 c17 = vs.CRTC.reg[0x17];

    /* §old-addr — WHICH address function this card has.
     *
     * 86Box's `svga->force_old_addr` is not a quirk flag, it is a card property,
     * and `s3_init` sets it for EVERY S3 (vid_s3.c:10950).  Under it the scan-out
     * does not call remap_func at all: it shifts the counter by incbypow2 and
     * folds the row-scan counter in by ADDING 0x8000 / 0x10000
     * (vid_svga_render.c:844-867).  Cirrus leaves it clear and goes through the
     * remap.  So the two cards genuinely address differently and this is the
     * fork — not something to unify away. */
    const BOOLEAN old_addr = vs.s3.active ? TRUE : FALSE;

    /* forcepacked — the flat addressing an extended packed mode uses.  Upstream
     * it is `combine8bits && (force_old_addr || packed_chain4)`
     * (vid_svga_render.c:768); packed_chain4 is SR07 bit 0 ALONE on Cirrus
     * (vid_cl54xx.c:847).  Not the two-term identity condition: that one governs
     * where a CPU write LANDS (svga_write_common, `chain4 && packed_chain4`),
     * which is a different question from what the shifter does with the bytes.
     * ★The S3 arm was missing, which is why 8bpp on this card was shifting the
     * counter it should have been using flat. */
    const BOOLEAN forcepacked = (combine8 && (old_addr
                                              || (vs.cirrus.active
                                                  && (vs.cirrus.sr[0x07] & 0x01u)))) ? TRUE : FALSE;
    const BOOLEAN highres8    = (combine8 && highres) ? TRUE : FALSE;

    /* incbypow2 — the counter shift the old-address path applies (0 = flat). */
    const BOOLEAN dwordshift = (c14 & 0x40) != 0;
    const BOOLEAN wordshift  = ((c17 & 0x40) == 0) && !dwordshift;
    const UINT32  incbypow2  = forcepacked ? 0u : (dwordshift ? 2u : (wordshift ? 1u : 0u));

    const BOOLEAN dwordload = (sr1 & 0x10) != 0;
    const BOOLEAN wordload  = ((sr1 & 0x04) != 0) && !dwordload;
    const BOOLEAN wordincr  = (c17 & 0x08) != 0;
    const BOOLEAN dwordincr = ((c14 & 0x20) != 0) && !wordincr;
    const UINT32  incevery  = forcepacked ? 1u : (dwordincr ? 4u : (wordincr ? 2u : 1u));
    const UINT32  loadevery = forcepacked ? 1u : (dwordload ? 4u : (wordload ? 2u : 1u));

    /* The pixel format, from GR05 and nothing else (§render-pick-is-GR05). */
    const BOOLEAN shift4bit = (vs.graphics_ctrl.shift_reg >= 2) || highres8;
    const BOOLEAN shift2bit = (vs.graphics_ctrl.shift_reg == 1) && !shift4bit;

    const UINT32 dwshift   = highres ? 0u : 1u;
    const UINT32 dotwidth  = 1u << dwshift;
    const UINT32 charwidth = dotwidth * (combine8 ? 4u : 8u);

    /* §attr-blink, applied to the whole dword at once — every nibble, before the
     * nibbles are split into 4-bit pixels or paired into bytes.  That is why an
     * 8-bit pixel gets the substitution on bits 3 AND 7 (§attr-blink-256). */
    const UINT32 pmask = 0x11111111u * (UINT32)(vs.attribute_ctrl.color_plane_enable & 0x0F);
    const UINT32 bmask = vs.attribute_ctrl.mode_ctrl.blink_intensity ? 0x88888888u : 0u;
    const UINT32 bval  = (bmask && vs.cs_visible) ? 0x88888888u : 0u;

    /* An 8x 3-bit lookup table pre-shifted by 2, which unscrambles the order the
     * planar-to-chunky conversion leaves the pixels in.  OCTAL (86Box's note). */
    const UINT32 shift_values = shift4bit ? (067452301u << 2)
                              : (shift2bit ? (026370415u << 2)
                                           : (002461357u << 2));

    const UINT32 vmask    = cirrus_display_mask();      /* §display-wrap */
    const UINT32 memmask  = vs.memsize ? (vs.memsize - 1u) : 0u;
    const UINT32 rowcount = (UINT32)(vs.CRTC.reg[0x09] & 0x1Fu);
    const BOOLEAN linedbl = (vs.CRTC.reg[0x09] & 0x80) ? TRUE : FALSE;
    /* row_step_shift is the reference's `rowoffset <<= 1` — see §s3-enhanced4bpp.
     * Doubling line_offset is doubling rowoffset: line_offset is rowoffset with
     * the byte/word/dword scaling already folded in. */
    const UINT32 row_step = (vs.line_offset << row_step_shift) * vga_row_ma_scale();

    /* Frame-constant palette folding, same table for both depths: the 4-bit path
     * indexes it with the pixel, the 8-bit path bypasses it (map8 = the DAC). */
    UINT32 lut16[16];
    for (UINT32 i = 0; i < 16u; i++)
        lut16[i] = dac_to_pixel(vga_attr_pal((UINT8)i));

    /* §pan-256 / §half-pixel — the once-per-frame block 86Box runs at
     * vc == vtotal (vid_svga.c:1673).  The 2/4bpp classes take AR13 & 7 and have
     * no half pixel; the 8bpp class clamps to 7, keeps the odd bit as the half
     * pixel, and halves the rest.  Both are then doubled into DOT units when the
     * mode is low-res — for 8bpp on this card that is unconditional, so the two
     * shifts cancel and the pan is simply the clamped value with bit 0 removed. */
    UINT32  pan_dots;
    BOOLEAN half;
    if (combine8) {
        UINT32 sc = (UINT32)pan & 0x0Fu;
        if (sc > 7u) sc = 7u;
        half     = (sc & 1u) ? TRUE : FALSE;
        pan_dots = ((sc & 0x06u) >> 1) << 1;            /* 8bpp is always lowres */
    } else {
        half     = FALSE;
        pan_dots = ((UINT32)pan & 0x07u) << (highres ? 0u : 1u);
    }

    /* §renddbg — latch the numbers this frame is actually drawn from; the print
     * happens at the capture (render.h).  Everything here is a value the loop
     * below consumes, not a re-derivation: a0 is the first address the fetch
     * takes, computed the same way the load does. */
    if (vga_renddbg_on()) {
        vga_renddbg_t *d = &g_renddbg;
        UINT32 ma0 = (ma_latch << 2) & vmask;

        d->frame        = vga_device_render_count();
        d->latch        = ma_latch;
        d->ma0          = ma0;
        d->a0           = old_addr ? (((ma0 & ~3u) << incbypow2) & vmask)
                                   : (vga_scan_remap(ma0, 0) & vmask);
        d->vmask        = vmask;
        d->line_offset  = vs.line_offset;
        d->w            = iWidth;
        d->h            = iHeight;
        d->incbypow2    = incbypow2;
        d->msl          = rowcount;
        d->plane_offset = vs.plane_offset;
        d->combine8     = combine8    ? 1 : 0;
        d->old_addr     = old_addr    ? 1 : 0;
        d->forcepacked  = forcepacked ? 1 : 0;
        d->linedbl      = linedbl     ? 1 : 0;
        d->vbe          = vs.vbe.enabled ? 1 : 0;
        d->vbe_bpp      = (UINT8)vs.vbe.bpp;
        /* §arm-inputs (render.h) — the arguments, not a re-derivation. */
        d->highres        = highres ? 1 : 0;
        d->row_step_shift = (UINT8)row_step_shift;
    }

    K->c17 = c17; K->c14 = c14; K->old_addr = old_addr; K->combine8 = combine8;
    K->packed = vga_store_is_packed();
    K->shift4bit = shift4bit; K->shift2bit = shift2bit; K->half = half;
    K->incbypow2 = incbypow2; K->incevery = incevery; K->loadevery = loadevery;
    K->dwshift = dwshift; K->dotwidth = dotwidth; K->charwidth = charwidth;
    K->pmask = pmask; K->bmask = bmask; K->bval = bval; K->shift_values = shift_values;
    K->vmask = vmask; K->memmask = memmask; K->rowcount = rowcount; K->row_step = row_step;
    K->linedbl = linedbl; K->iWidth = iWidth; K->iHeight = iHeight; K->pan_dots = pan_dots;
    K->forcepacked = forcepacked;   /* §band-snap-idx */
    for (UINT32 i = 0; i < 16u; i++) K->lut16[i] = lut16[i];
}

static void render_indexed_gfx(surface_t *dst, UINT32 iWidth, UINT32 iHeight,
                               UINT32 ma_latch, BOOLEAN highres, BOOLEAN combine8,
                               UINT32 row_step_shift)
{
    idx_consts_t K;
    indexed_prepare(&K, iWidth, iHeight, ma_latch, highres, combine8, row_step_shift,
                    s_eff_pan);
    const UINT32  vmask    = K.vmask;
    const UINT32  rowcount = K.rowcount;
    const UINT32  row_step = K.row_step;
    const BOOLEAN linedbl  = K.linedbl;
    UINT32  pan_dots = K.pan_dots;
    BOOLEAN half     = K.half;

    /* The line state machine (svga_poll).  scanline starts at the preset row
     * scan, not at zero, and the split resets the whole triple. */
    UINT32 scanline    = (UINT32)(vs.CRTC.reg[0x08] & 0x1Fu);
    UINT32 linecountff = 0;
    UINT32 ma_backup   = (ma_latch << 2) & vmask;

    for (UINT32 dl = 0; dl < iHeight; dl++) {
        /* CRTC line compare: the address counter restarts at the raster line
         * AFTER the split (86Box `split = CR18 | bits; split++;` then
         * `if (vc == split)`), and AR10 bit 5 drops panning from there down.
         *
         * Through the §one reader, NOT `vga_line_compare() + 1`: `dl` is a
         * DISPLAY line and the compare is a FIELD line, and under interlace the
         * two differ by a factor of two.  See vga_regs.c — comparing them
         * directly made 1600x1200 repeat its top 432 lines at the bottom. */
        if (dl == vga_split_display_line()) {
            ma_backup   = 0;
            scanline    = 0;
            linecountff = 0;
            if (vs.attribute_ctrl.mode_ctrl.pixel_panning_compat) {
                pan_dots = 0;
                half     = FALSE;
            }
        }

        indexed_line(&K, dst->pixels + (UINTN)dl * dst->stride,
                     ma_backup & vmask, scanline, pan_dots, half);

        /* Advance the row state (svga_poll, the `if (svga->dispon)` block). */
        if (linedbl && !linecountff) {
            linecountff = 1;
        } else if (scanline == rowcount) {
            linecountff = 0;
            scanline    = 0;
            ma_backup   = (ma_backup + row_step) & vmask;
        } else {
            linecountff = 0;
            scanline    = (scanline + 1u) & 0x1Fu;
        }
    }
}

static void indexed_line_gen(const idx_consts_t *K, UINT32 *row, UINT32 memaddr,
                             UINT32 scanline, UINT32 pan_dots, BOOLEAN half);
/* The fetch address of one load — the two address functions of indexed_line. */
static inline UINT32 idx_fetch_addr(const idx_consts_t *K, UINT32 memaddr, UINT32 scanline)
{
    UINT32 a;
    if (K->old_addr) {
        const UINT32 incbypow2 = K->incbypow2;
        const UINT8  c17 = K->c17;
        a = (memaddr & ~3u) << incbypow2;
        if (incbypow2 == 2u) {
            if (memaddr & (4u << 15)) a |= 0x8u;
            if (memaddr & (4u << 14)) a |= 0x4u;
        } else if (incbypow2 == 1u) {
            if (c17 & 0x20) { if (memaddr & (4u << 15)) a |= 0x4u; }
            else            { if (memaddr & (4u << 13)) a |= 0x4u; }
        }
        if (!(c17 & 0x01))
            a = (a & ~0x8000u)  | ((scanline & 1u) ? 0x8000u  : 0u);
        if (!(c17 & 0x02))
            a = (a & ~0x10000u) | ((scanline & 2u) ? 0x10000u : 0u);
        return a & K->vmask;
    }
    return vga_scan_remap_regs(memaddr, scanline, K->c14, K->c17, K->packed) & K->vmask;
}

/* §line8-fast — the 256-colour line without the shifter model.
 *
 * Measured (Win95 Trio64 8 bpp, render worker): after §pal256 the rest of the
 * render was indexed_line itself — per dword the four-byte assemble, the planar
 * unscramble that 8 bpp data does not need (shift4bit: the nibble order the
 * shift table restores is the byte order), the attribute masks, and a bounds
 * test on every dot.  When those are identities the line is: per load, four
 * bytes in VRAM order, each a palette entry `dotwidth` dots wide.
 *
 * Identities required (anything else takes indexed_line's general loop):
 *   combine8 && shift4bit  — bytes are pixels, in order
 *   AR12 = 0xF, AR10 b3 = 0 — no plane mask, no blink substitution
 *   loadevery == 1         — every character clock loads (no edat rotation)
 *   !half                  — no carried nibble
 * The address is the same function, called the same number of times. */
static BOOLEAN idx_line8_fast_ok(const idx_consts_t *K, BOOLEAN half)
{
    return K->combine8 && K->shift4bit && !half && K->loadevery == 1u
        && K->pmask == 0xFFFFFFFFu && K->bmask == 0u;
}

static void indexed_line8_fast(const idx_consts_t *K0, UINT32 *row, UINT32 memaddr,
                               UINT32 scanline, UINT32 pan_dots)
{
    /* The remap arm reads CR14 / CR17 / SR07 LIVE (vga_scan_remap, as the
     * general loop does — 86Box recomputes remap_func on the register write);
     * only the S3 old-address arm uses the frame's c17.  Once per line here. */
    idx_consts_t KL;
    const idx_consts_t *K = K0;
    if (!K0->old_addr) {
        KL = *K0;
        KL.c14 = vs.CRTC.reg[0x14]; KL.c17 = vs.CRTC.reg[0x17];
        KL.packed = vga_store_is_packed();
        K = &KL;
    }
    const UINT32  incevery = K->incevery, dotwidth = K->dotwidth, memmask = K->memmask;
    const UINT32  vmask = K->vmask;
    const INT32   W = (INT32)K->iWidth, cw = (INT32)K->charwidth;
    const UINT8  *mem = VGA_SCAN_MEM();
    const UINT32 *pal = vga_pal256(0u);
    INT32  outx = -(INT32)pan_dots;
    UINT32 incr_counter = 0;

    /* Contiguous: each load reads the 4 bytes after the last (flat address
     * function, the counter steps 4 per load) — the row is one run of VRAM. */
    const BOOLEAN contig = incevery == 1u
        && ((K->old_addr && K->incbypow2 == 0u && (K->c17 & 0x03u) == 0x03u)
            || (!K->old_addr && (K->c17 & 0x03u) == 0x03u
                && ((K->packed && (K->c14 & 0x40u))              /* dword, Cirrus SR07 packed */
                    || (!(K->c14 & 0x40u) && (K->c17 & 0x40u))))); /* byte mode — vga_scan_remap_regs identity */
    if (contig && dotwidth == 1u && pan_dots == 0u) {
        UINT32 a = idx_fetch_addr(K, memaddr, scanline);
        UINT32 n = (UINT32)W;
        if ((a & 3u) == 0u && a + n <= vmask + 1u && a + n <= memmask + 1u) {
            const UINT8 *p = mem + a;
            if (((uintptr_t)row & 15u) == 0u && (n & 3u) == 0u) {   /* §nt-row (vbe_render.c) */
                for (UINT32 x = 0; x < n; x += 4u)
                    _mm_stream_si128((__m128i *)(row + x),
                                     _mm_set_epi32((int)pal[p[x + 3u]], (int)pal[p[x + 2u]], (int)pal[p[x + 1u]], (int)pal[p[x]]));
                _mm_sfence();
                return;
            }
            for (UINT32 x = 0; x < n; x++) row[x] = pal[p[x]];
            return;
        }
    }

    /* §nt-row — not one run (unchained Mode X, dot-doubled, panned): draw the
     * line into a cache-resident buffer and stream it out whole.  The loop
     * writes every dot of [0, W) (it starts left of 0 by the pan and clips). */
    static __thread UINT32 t_l8[4096] __attribute__((aligned(16)));
    UINT32 *const dst_row = row;
    const BOOLEAN stage = W <= 4096 && !(W & 3) && !((uintptr_t)row & 15u);
    if (stage) row = t_l8;
    while (outx < W) {
        const UINT32 a = idx_fetch_addr(K, memaddr, scanline);
        if (++incr_counter >= incevery) { incr_counter = 0; memaddr = (memaddr + 4u) & vmask; }
        const UINT32 p0 = pal[mem[a & memmask]],        p1 = pal[mem[(a + 1u) & memmask]];
        const UINT32 p2 = pal[mem[(a + 2u) & memmask]], p3 = pal[mem[(a + 3u) & memmask]];
        if (outx >= 0 && outx + cw <= W) {
            UINT32 *o = row + outx;
            if (dotwidth == 1u) { o[0] = p0; o[1] = p1; o[2] = p2; o[3] = p3; }
            else if (dotwidth == 2u) {
                o[0] = o[1] = p0; o[2] = o[3] = p1; o[4] = o[5] = p2; o[6] = o[7] = p3;
            } else {
                for (UINT32 s = 0; s < dotwidth; s++) {
                    o[s] = p0; o[dotwidth + s] = p1; o[2u * dotwidth + s] = p2; o[3u * dotwidth + s] = p3;
                }
            }
        } else {
            const UINT32 px[4] = { p0, p1, p2, p3 };
            for (UINT32 k = 0; k < 4u; k++)
                for (UINT32 s = 0; s < dotwidth; s++) {
                    INT32 x = outx + (INT32)(k * dotwidth + s);
                    if (x >= 0 && x < W) row[x] = px[k];
                }
        }
        outx += cw;
    }
    if (stage) {
        for (INT32 x = 0; x < W; x += 4)
            _mm_stream_si128((__m128i *)(dst_row + x), _mm_load_si128((const __m128i *)(t_l8 + x)));
        _mm_sfence();
    }
}

/* §line4-fast — the 16-colour (and CGA 4-colour) line without the per-dot loop.
 *
 * Measured (Win95 Trio64, VGA planar 640x480 desktop, render worker): 92 % in
 * the general loop at IPC 4.1, about 36 instructions a pixel — the `dotwidth`
 * loop and two bounds tests on every dot, the shift table walked a pixel pair
 * at a time.  When the load counter does not rotate the planes (loadevery 1)
 * and there is no half-pixel carry, one load is: four bytes, the planar →
 * chunky unscramble, the attribute masks — all as the general loop does them —
 * then eight lut16 entries, `dotwidth` dots each, stored straight when the
 * character cell lies inside the row (clipped a dot at a time only at the
 * edges).  Same address function (idx_fetch_addr, live CR14/CR17/SR07 on the
 * remap arm as in §line8-fast), same arithmetic, same order. */
static BOOLEAN idx_line4_fast_ok(const idx_consts_t *K, BOOLEAN half)
{
    return !K->combine8 && !K->shift4bit && !half && K->loadevery == 1u && K->dotwidth <= 2u;
}

static void indexed_line4_fast(const idx_consts_t *K0, UINT32 *row, UINT32 memaddr,
                               UINT32 scanline, UINT32 pan_dots)
{
    idx_consts_t KL;
    const idx_consts_t *K = K0;
    if (!K0->old_addr) {
        KL = *K0;
        KL.c14 = vs.CRTC.reg[0x14]; KL.c17 = vs.CRTC.reg[0x17];
        KL.packed = vga_store_is_packed();
        K = &KL;
    }
    const UINT32  incevery = K->incevery, dotwidth = K->dotwidth, memmask = K->memmask;
    const UINT32  vmask = K->vmask, pmask = K->pmask, bmask = K->bmask, bval = K->bval;
    const UINT32  shift_values = K->shift_values;
    const BOOLEAN shift2bit = K->shift2bit;
    const INT32   W = (INT32)K->iWidth, cw = (INT32)K->charwidth;
    const UINT32 *lut16 = K->lut16;
    const UINT8  *mem = VGA_SCAN_MEM();
    INT32  outx = -(INT32)pan_dots;
    UINT32 incr_counter = 0;

    while (outx < W) {
        const UINT32 a = idx_fetch_addr(K, memaddr, scanline), am = a & memmask;
        if (++incr_counter >= incevery) { incr_counter = 0; memaddr = (memaddr + 4u) & vmask; }
        UINT32 edat;
        if (am <= memmask - 3u) __builtin_memcpy(&edat, mem + am, 4);
        else edat = (UINT32)mem[am] | ((UINT32)mem[(a + 1u) & memmask] << 8)
                  | ((UINT32)mem[(a + 2u) & memmask] << 16) | ((UINT32)mem[(a + 3u) & memmask] << 24);
        if (shift2bit) {
            edat = (edat & 0xCCCC3333u) | ((edat << 14) & 0x33330000u) | ((edat >> 14) & 0x0000CCCCu);
        } else {
            edat = (edat & 0xAA55AA55u) | ((edat << 7) & 0x55005500u) | ((edat >> 7) & 0x00AA00AAu);
            edat = (edat & 0xCCCC3333u) | ((edat << 14) & 0x33330000u) | ((edat >> 14) & 0x0000CCCCu);
        }
        const UINT32 out = ((edat & pmask & ~bmask) | ((edat | ~pmask) & bmask & bval)) ^ bmask;
        UINT32 cs = shift_values;
        if (outx >= 0 && outx + cw <= W) {
            /* straight to the row — a px[] array here is stored a dot at a time
             * and read back sixteen bytes at a time (store-forwarding stall,
             * measured the hottest instruction) */
            UINT32 *o = row + outx;
            if (dotwidth == 1u) {
                for (UINT32 j = 0; j < 8u; j++) { o[j] = lut16[(out >> (cs & 0x1Cu)) & 0x0Fu]; cs >>= 3; }
            } else {
                for (UINT32 j = 0; j < 8u; j++) {
                    const UINT32 v = lut16[(out >> (cs & 0x1Cu)) & 0x0Fu]; cs >>= 3;
                    o[2u * j] = v; o[2u * j + 1u] = v;
                }
            }
        } else {
            UINT32 px[8];
            for (UINT32 j = 0; j < 8u; j++) { px[j] = lut16[(out >> (cs & 0x1Cu)) & 0x0Fu]; cs >>= 3; }
            for (UINT32 j = 0; j < 8u; j++)
                for (UINT32 sdot = 0; sdot < dotwidth; sdot++) {
                    INT32 x = outx + (INT32)(j * dotwidth + sdot);
                    if (x >= 0 && x < W) row[x] = px[j];
                }
        }
        outx += cw;
    }
}

/* One scanline: (memaddr, scanline) in, pixels out.  Pure — no CRTC walk here. */
static void indexed_line(const idx_consts_t *K, UINT32 *row, UINT32 memaddr,
                         UINT32 scanline, UINT32 pan_dots, BOOLEAN half)
{
    if (idx_line8_fast_ok(K, half)) {
        indexed_line8_fast(K, row, memaddr, scanline, pan_dots);
        return;
    }
    if (idx_line4_fast_ok(K, half)) {
        indexed_line4_fast(K, row, memaddr, scanline, pan_dots);
        return;
    }
    indexed_line_gen(K, row, memaddr, scanline, pan_dots, half);
}
static void indexed_line_gen(const idx_consts_t *K, UINT32 *row, UINT32 memaddr,
                             UINT32 scanline, UINT32 pan_dots, BOOLEAN half)
{
    const UINT8   c17 = K->c17;
    const BOOLEAN old_addr = K->old_addr, combine8 = K->combine8;
    const BOOLEAN shift4bit = K->shift4bit, shift2bit = K->shift2bit;
    const UINT32  incbypow2 = K->incbypow2, incevery = K->incevery, loadevery = K->loadevery;
    const UINT32  dwshift = K->dwshift, dotwidth = K->dotwidth, charwidth = K->charwidth;
    const UINT32  pmask = K->pmask, bmask = K->bmask, bval = K->bval;
    const UINT32  shift_values = K->shift_values;
    const UINT32  vmask = K->vmask, memmask = K->memmask;
    const UINT32  iWidth = K->iWidth;
    const UINT32 *lut16 = K->lut16;
    const UINT8  *mem = VGA_SCAN_MEM();   /* §band-snap-idx — the row's recorded bytes when there is a record */
    const UINT32 *pal = combine8 ? vga_pal256(0u) : NULL;   /* §pal256 — once per line */
    {
        UINT32  load_counter = 0;
        UINT32  incr_counter = 0;
        UINT32  edat  = 0;
        UINT8   carry = 0;                /* §half-pixel: previous byte's low nibble */
        INT32   outx  = -(INT32)pan_dots;

        while (outx < (INT32)iWidth) {
            if (load_counter == 0) {
                /* §old-addr — the S3's address path (vid_svga_render.c:844).  It
                 * shifts the counter by incbypow2, folds one high counter bit back
                 * down for the word/dword shifts, and then SUBSTITUTES the row-scan
                 * counter into MA13/MA14 the same way the remap does.  Cirrus and
                 * plain VGA keep the remap. */
                UINT32 a;
                if (old_addr) {
                    a = (memaddr & ~3u) << incbypow2;
                    if (incbypow2 == 2u) {
                        if (memaddr & (4u << 15)) a |= 0x8u;
                        if (memaddr & (4u << 14)) a |= 0x4u;
                    } else if (incbypow2 == 1u) {
                        if (c17 & 0x20) { if (memaddr & (4u << 15)) a |= 0x4u; }
                        else            { if (memaddr & (4u << 13)) a |= 0x4u; }
                    }
                    if (!(c17 & 0x01))
                        a = (a & ~0x8000u)  | ((scanline & 1u) ? 0x8000u  : 0u);
                    if (!(c17 & 0x02))
                        a = (a & ~0x10000u) | ((scanline & 2u) ? 0x10000u : 0u);
                    a &= vmask;
                } else {
                    a = vga_scan_remap(memaddr, scanline) & vmask;
                }
                /* §one-representation — four CONSECUTIVE bytes, always.  That
                 * is the reference's own fetch (`*(uint32_t *)&vram[addr]`,
                 * vid_svga_render.c) and it is the whole fetch now that the
                 * legacy store is interleaved too: the four planes of one plane
                 * offset ARE those four bytes.  The plane-separated arm that
                 * stood here (planes 64 KB apart, `a >> 2` per plane) is gone
                 * with the store it read (vga_state.h vga_plane_addr). */
                edat = (UINT32)mem[a & memmask]
                     | ((UINT32)mem[(a + 1u) & memmask] << 8)
                     | ((UINT32)mem[(a + 2u) & memmask] << 16)
                     | ((UINT32)mem[(a + 3u) & memmask] << 24);

                /* EGA/VGA is 4bpp planar natively; 4bpp chunky is what the rest
                 * of the loop wants.  shift4bit data already is chunky. */
                if (!shift4bit) {
                    if (shift2bit) {
                        /* two 2bpp values -> one 4bpp value: this is the step
                         * that makes a CGA mode 16 colours instead of four */
                        edat = (edat & 0xCCCC3333u) | ((edat << 14) & 0x33330000u)
                             | ((edat >> 14) & 0x0000CCCCu);
                    } else {
                        /* four 1bpp planes -> one 4bpp value */
                        edat = (edat & 0xAA55AA55u) | ((edat << 7) & 0x55005500u)
                             | ((edat >> 7) & 0x00AA00AAu);
                        edat = (edat & 0xCCCC3333u) | ((edat << 14) & 0x33330000u)
                             | ((edat >> 14) & 0x0000CCCCu);
                    }
                }
            } else {
                /* All four planes chain in a ring (82C451 datasheet); this is
                 * that rotation in the chunky representation. */
                edat = ((edat >> 1) & 0x77777777u) | ((edat << 3) & 0x88888888u);
            }
            if (++load_counter >= loadevery) load_counter = 0;
            if (++incr_counter >= incevery) {
                incr_counter = 0;
                memaddr = (memaddr + 4u) & vmask;
            }

            UINT32 cur_shift = shift_values;
            UINT32 out = ((edat & pmask & ~bmask)
                          | ((edat | ~pmask) & bmask & bval)) ^ bmask;

            for (UINT32 i = 0; i < 8u; i += 2u) {
                UINT32 c0 = (out >> (cur_shift & 0x1Cu)) & 0x0Fu; cur_shift >>= 3;
                UINT32 c1 = (out >> (cur_shift & 0x1Cu)) & 0x0Fu; cur_shift >>= 3;

                if (combine8) {
                    UINT32 comb = (c0 << 4) | c1;
                    UINT32 p0;
                    if (half) {
                        UINT8 idx = (UINT8)((carry & 0xF0u) | ((comb >> 4) & 0x0Fu));
                        p0    = pal[idx];
                        carry = (UINT8)((comb << 4) & 0xF0u);
                    } else {
                        p0 = pal[(UINT8)comb];
                    }
                    INT32 base = outx + (INT32)((i >> 1) << dwshift);
                    for (UINT32 s = 0; s < dotwidth; s++)
                        if (base + (INT32)s >= 0 && base + (INT32)s < (INT32)iWidth)
                            row[base + (INT32)s] = p0;
                } else {
                    UINT32 p0 = lut16[c0];
                    UINT32 p1 = lut16[c1];
                    INT32  base = outx + (INT32)(i << dwshift);
                    for (UINT32 s = 0; s < dotwidth; s++) {
                        INT32 xa = base + (INT32)s;
                        INT32 xb = base + (INT32)(s + dotwidth);
                        if (xa >= 0 && xa < (INT32)iWidth) row[xa] = p0;
                        if (xb >= 0 && xb < (INT32)iWidth) row[xb] = p1;
                    }
                }
            }
            outx += (INT32)charwidth;
        }

    }
}

/* The three entry points below differ only in the two arguments they pass —
 * exactly as upstream's six do.  `highres` is the character-clock width: SR01
 * bit 3 for the 2/4bpp classes, and for 8bpp on this card it is not consulted at
 * all because gd54xx_recalctimings forces the low-res render whenever GR05 bit 6
 * is set (vid_cl54xx.c:1939). */
/* §8bpp-lowres — see the comment in render_indexed_entry; one reader for both
 * the frame path and the raster path. */
static BOOLEAN indexed_highres(BOOLEAN combine8)
{
    if (combine8) {
        BOOLEAN lowres = vs.attribute_ctrl.mode_ctrl.pixel_clock_select ? TRUE : FALSE;
        if (vs.s3.active && (vs.s3.crtc[0x3a] & 0x10)) lowres = FALSE;
        return vs.cirrus.active ? FALSE : !lowres;
    }
    return (vs.sequencer.reg1 & 0x08) == 0;
}

static void render_indexed_entry(surface_t *dst, BOOLEAN combine8)
{
    if (!dst || !dst->pixels || !vs.memory) return;

    UINT32 iWidth, iHeight;
    determine_screen_dimensions(&iWidth, &iHeight);
    if (iWidth == 0 || iHeight == 0) return;
    if (iWidth > dst->w || iHeight > dst->h) return;

    surface_set_used(dst, iWidth, iHeight);

    UINT32 start_addr;
    vga_effective_scroll(&start_addr, &s_eff_pan);

    /* §8bpp-lowres — WHICH CARD decides, and the two disagree.
     *
     *  Cirrus: gd54xx_recalctimings ends the standard-VGA 256-colour case with
     *          `else if (gdcreg[5] & 0x40) render = svga_render_8bpp_lowres;`
     *          (vid_cl54xx.c:1977) — always the doubled-dot renderer.
     *  S3 / plain VGA: svga_recalctimings picks on `svga->lowres`, which is
     *          AR10 bit 6 (vid_svga.c:841) and which s3_recalctimings narrows
     *          to `AR10 bit6 && !(CR3A bit4)` (vid_s3.c:3773).
     *
     * We hardcoded the Cirrus answer for both cards, so EVERY S3 standard-VGA
     * 256-colour mode was drawn at half the horizontal resolution.  Measured on
     * the frames: vgafuzz-trio64 cases 025 / 0C4 / 0EA — planar640 bases whose
     * GR05 perturbation turned on the 256-colour shift — differed from the
     * reference over 84%, 95% and 84% of their pixels.
     *
     * The 2/4bpp classes keep SR01 bit 3 (86Box svga_recalctimings:885), which
     * is what the else arm is. */
    BOOLEAN highres = indexed_highres(combine8);
    render_indexed_gfx(dst, iWidth, iHeight, start_addr, highres, combine8, 0u);

    surface_dirty_mark(dst, 0, iHeight);
}

/* ================================================================== */
/* §raster — the indexed arm, one scanline at a time (vga_raster.c)    */
/* ================================================================== */

/* Would vga_render_graphics() reach the indexed renderer?  The two S3 arms
 * above it substitute their own frame renderers; those are not line-split
 * yet (R2), so the raster driver draws them frame-at-once from the shadow. */
BOOLEAN vga_render_graphics_is_indexed(void)
{
    if (vs.s3.active && (vs.s3.crtc[0x3a] & 0x10)
        && (vga_s3_is_trio64() || (vs.graphics_ctrl.shift_reg & 0x02))) {
        vga_indexed_raster_set_arm(RASTER_ARM_S3_ENH8);  /* §s3-enh8: indexed, forced 8bpp */
        return TRUE;
    }
    if (vs.s3.active && vs.graphics_ctrl.shift_reg == 1)
        return FALSE;                                   /* §s3-2bpp — own loop */
    vga_indexed_raster_set_arm(RASTER_ARM_LEGACY);
    return TRUE;
}

static idx_consts_t s_raster_K;     /* one raster instance (one CRTC) */
static raster_arm_t s_raster_arm = RASTER_ARM_LEGACY;

void vga_indexed_raster_set_arm(raster_arm_t arm) { s_raster_arm = arm; }

/* §raster-cirrus-svga — the packed-SVGA arm's per-frame state (vbe_render.c
 * vga_cirrus_svga_raster_prepare / _line).  8bpp goes through s_raster_K
 * like every other indexed mode; the direct depths keep their own numbers. */
BOOLEAN vga_cirrus_svga_raster_prepare(surface_t *dst, UINT32 ma_latch, UINT8 pan,
                                       UINT32 *w_out, UINT32 *h_out, BOOLEAN *indexed8);
void    vga_cirrus_svga_raster_line(surface_t *dst, UINT32 dl);
BOOLEAN vga_s3_raster_prepare(surface_t *dst, UINT32 ma_latch, UINT8 pan,
                              UINT32 *w_out, UINT32 *h_out, BOOLEAN *indexed8);
void    vga_s3_raster_line(surface_t *dst, UINT32 dl);
/* the SVGA arms' flat depths: the line is the arm's own fetch, not indexed_line */
static void (*s_raster_direct_line)(surface_t *, UINT32);

void vga_indexed_raster_prepare_8bpp(UINT32 w, UINT32 h, UINT32 ma_latch, BOOLEAN highres, UINT8 pan)
{
    indexed_prepare(&s_raster_K, w, h, ma_latch, highres, TRUE, 0u, pan);
}

/* Frame top (vc == 0): geometry + the register-file constants, pan from the
 * shadow's AR13 as of this instant — that IS the vc == vtotal latch.  Returns
 * FALSE when the mode is not drawable (the caller then leaves the frame). */
BOOLEAN vga_indexed_raster_prepare(surface_t *dst, UINT32 ma_latch, UINT8 pan,
                                   UINT32 *w_out, UINT32 *h_out)
{
    if (!dst || !dst->pixels || !vs.memory) return FALSE;
    s_raster_direct_line = NULL;
    if (s_raster_arm == RASTER_ARM_CIRRUS_SVGA || s_raster_arm == RASTER_ARM_S3_SVGA) {
        BOOLEAN idx8, ok;
        ok = (s_raster_arm == RASTER_ARM_CIRRUS_SVGA)
           ? vga_cirrus_svga_raster_prepare(dst, ma_latch, pan, w_out, h_out, &idx8)
           : vga_s3_raster_prepare(dst, ma_latch, pan, w_out, h_out, &idx8);
        if (!ok) return FALSE;
        if (!idx8) s_raster_direct_line = (s_raster_arm == RASTER_ARM_CIRRUS_SVGA)
                                        ? vga_cirrus_svga_raster_line : vga_s3_raster_line;
        return TRUE;
    }
    UINT32 iWidth, iHeight;
    determine_screen_dimensions(&iWidth, &iHeight);
    if (iWidth == 0 || iHeight == 0) return FALSE;
    if (iWidth > dst->w || iHeight > dst->h) return FALSE;
    surface_set_used(dst, iWidth, iHeight);
    *w_out = iWidth; *h_out = iHeight;

    if (s_raster_arm == RASTER_ARM_S3_ENH8 || s_raster_arm == RASTER_ARM_S3_ENH4) {
        /* s3_render_enhanced8(dst, shift): highres 8bpp, row step << shift */
        indexed_prepare(&s_raster_K, iWidth, iHeight, ma_latch, TRUE, TRUE,
                        (s_raster_arm == RASTER_ARM_S3_ENH4) ? 1u : 0u, pan);
        return TRUE;
    }

    BOOLEAN combine8 = (s_raster_arm == RASTER_ARM_CIRRUS_IL_PACKED) ? TRUE
                     : (s_raster_arm == RASTER_ARM_CIRRUS_IL_PLANAR) ? FALSE
                     : (vs.graphics_ctrl.shift_reg >= 2);
    indexed_prepare(&s_raster_K, iWidth, iHeight, ma_latch,
                    indexed_highres(combine8), combine8, 0u, pan);
    *w_out = iWidth; *h_out = iHeight;
    return TRUE;
}

void vga_indexed_raster_consts(UINT32 *rowcount, BOOLEAN *linedbl, UINT32 *row_step,
                               UINT32 *vmask, UINT32 *pan_dots, BOOLEAN *half)
{
    *rowcount = s_raster_K.rowcount; *linedbl = s_raster_K.linedbl;
    *row_step = s_raster_K.row_step; *vmask   = s_raster_K.vmask;
    *pan_dots = s_raster_K.pan_dots; *half    = s_raster_K.half;
}

/* §retrace-freeze — the VRAM span of display row dl on the direct (flat
 * hi/true-colour) arms; FALSE on the indexed arms (their fetch goes through
 * the CRTC address remap, not one contiguous run per row). */
BOOLEAN vga_cirrus_svga_line_span(UINT32 gy, UINT32 *start, UINT32 *bytes, UINT32 *mask);
BOOLEAN vga_s3_line_span(UINT32 gy, UINT32 *start, UINT32 *bytes, UINT32 *mask);
BOOLEAN vga_raster_line_span(UINT32 dl, UINT32 *start, UINT32 *bytes, UINT32 *mask)
{
    if (s_raster_direct_line == vga_cirrus_svga_raster_line) return vga_cirrus_svga_line_span(dl, start, bytes, mask);
    if (s_raster_direct_line == vga_s3_raster_line)          return vga_s3_line_span(dl, start, bytes, mask);
    return FALSE;
}

BOOLEAN vga_raster_arm_is_s3_flat(void) { return s_raster_direct_line == vga_s3_raster_line; }   /* §band-snap */

/* §frz-std (2026-12-05) — 줄 구간을 못 내는 표준 VGA 인덱스 아암 (평면 · mode X/Y · EGA): 표준 VGA 주소 범위 256 KB (평면 4 × 64 KB)
 *   를 통째로 §retrace-freeze 한다 — memcpy 수십 µs.  SR COMAN · Keen1 (페이지 플립): 귀선을 본 게스트가 방금 내려간 페이지를
 *   덮는 동안 작업자가 그 페이지를 라이브로 그려 섞였다 (RASTER_BANDS=1 에서 드러남).
 *   표준 VGA = 표시 래핑이 256 KB 안 (Cirrus CR1B b1=0 · S3 CR32 b6=1) 이거나, S3 의 표준 모드 (CR31 b3=0 · streams 아님) —
 *   후자는 래핑이 VRAM 전체라 카운터가 256 KB 를 넘으면 사본 밖을 읽는다 (16 비트 시작주소 · ma_ext 0 이면 넘지 않는다). */
BOOLEAN vga_idx_whole_span(UINT32 *mask)
{
    const UINT32 vm = s_raster_K.vmask;
    if (s_raster_direct_line || !vm || !vs.memsize) return FALSE;
    const BOOLEAN std = vm <= 0x3FFFFu ||
                        (vs.s3.active && !(vs.s3.crtc[0x31] & 0x08) && !s3_streams_mode());
    if (!std) return FALSE;
    *mask = (vs.memsize - 1u < 0x3FFFFu) ? vs.memsize - 1u : 0x3FFFFu;
    return TRUE;
}

/* §band-snap-idx — the packed 8 bpp arms (indexed, one byte per pixel) are one
 * contiguous VRAM run per row when the address path has no shift (§old-addr
 * forcepacked) and CR17 b0/b1 keep the row-scan counter out of MA13/MA14 — then
 * the vCPU can record a row's bytes at its band instant like the flat arms'.
 * Mode constants come from the walk's last prepare (they change only with a mode
 * set); the start address is the frame's own latch, passed in. */
BOOLEAN vga_idx_snap_capable(void)
{
    const idx_consts_t *K = &s_raster_K;
    /* The Cirrus packed 8 bpp arm too (SR07 b0 = forcepacked): the same record.  Its fetch goes
     * through vga_scan_remap, which is the identity only in byte mode with CR17 b0/b1 set (hence
     * b6 here, which the S3's old-address path has no use for).  BM98's opening on Cirrus: 1..22
     * black rows swelling at the bottom — the fix that was S3-only (2026-11-08). */
    const BOOLEAN s3 = vs.s3.active && (s_raster_arm == RASTER_ARM_S3_SVGA || s_raster_arm == RASTER_ARM_S3_ENH8) && K->old_addr;
    const BOOLEAN cl = vs.cirrus.active && s_raster_arm == RASTER_ARM_CIRRUS_SVGA && !K->old_addr && (K->c17 & 0x40u);
    return (s3 || cl) && !s_raster_direct_line && K->forcepacked && K->combine8 && K->incbypow2 == 0u
        && (K->c17 & 0x03u) == 0x03u && K->iWidth && K->iHeight && K->row_step;
}
BOOLEAN vga_idx_snap_row(UINT32 sa, UINT32 vc, UINT32 *start, UINT32 *bytes, UINT32 *mask)
{
    const idx_consts_t *K = &s_raster_K;
    UINT32 lpr = (K->rowcount + 1u) * (K->linedbl ? 2u : 1u);
    if (vc >= K->iHeight || vga_split_display_line() <= vc) return FALSE;
    *start = (((sa << 2) & K->vmask) + (vc / lpr) * K->row_step) & K->vmask;
    *bytes = K->iWidth + 4u;                /* + one dword: the pel pan's extra fetch */
    *mask  = K->vmask;
    return TRUE;
}

void vga_indexed_raster_line(surface_t *dst, UINT32 dl, UINT32 memaddr,
                             UINT32 scanline, UINT32 pan_dots, BOOLEAN half)
{
    if (s_raster_direct_line) { s_raster_direct_line(dst, dl); return; }
    if (dl >= s_raster_K.iHeight) return;
    UINT32 *row = dst->pixels + (UINTN)dl * dst->stride;
    const UINT32 w = s_raster_K.iWidth;
    /* §nt-row (vbe_render.c) — the general loop writes the row a pixel at a
     * time (or a cell at a time, §line4-fast); draw it into a line that
     * stays in this core's cache and stream it out whole, so the surface lines
     * the presenter reads are never pulled back here.  The general loop writes
     * every pixel of [0, w) (pan starts it left of 0 and it clips). */
    static __thread UINT32 t_line[4096] __attribute__((aligned(16)));
    if (!idx_line8_fast_ok(&s_raster_K, half) && w <= 4096u && !(w & 3u) && !((uintptr_t)row & 15u)) {
        indexed_line(&s_raster_K, t_line, memaddr, scanline, pan_dots, half);
        for (UINT32 x = 0; x < w; x += 4u)
            _mm_stream_si128((__m128i *)(row + x), _mm_load_si128((const __m128i *)(t_line + x)));
        _mm_sfence();
        return;
    }
    indexed_line(&s_raster_K, row, memaddr, scanline, pan_dots, half);
}

/* ================================================================== */
/* §s3-enhanced4bpp — CR31 bit 3 makes a plain VGA mode scan as 8bpp   */
/* ================================================================== */
/*
 * 86Box s3_recalctimings, the arm taken when CR3A bit 4 (enhanced 8bpp) is
 * CLEAR (vid_s3.c:4728):
 *
 *     if (svga->crtc[0x31] & 0x08) {
 *         if (!(svga->crtc[0x5e] & 0x04)) svga->vblankstart = svga->dispend;
 *         // Enhanced 4bpp mode, just like the 8bpp mode per the spec.
 *         svga->render = svga_render_8bpp_highres;
 *         svga->rowoffset <<= 1;
 *         svga->vram_display_mask = s3->vram_mask;
 *     }
 *
 * So "enhanced mode" is not only a mapping bit: it REPLACES the scan-out with
 * the packed 8bpp high-res one and doubles the pitch, whatever GR05 and the
 * attribute controller say.  We honoured only the display-mask third of it
 * (cirrus_display_mask), so a mode with CR31 bit 3 set was drawn as 4bpp
 * planar at half the stride.
 *
 * MEASURED (vgafuzz-trio64, our axis, per base mode, CR31 bit 3 set vs clear):
 * planar640 56% vs 20% (n=18/65), packed320 33% vs 3%, modeX320 19% vs 9%,
 * text80x25 13% vs 9%.  Same direction in every legacy mode.
 *
 * The `vblankstart = dispend` third is not ported: it only moves the bottom
 * border (vga_vdisplay_end() takes display-end / retrace-start; the blank is
 * painted separately, §blank-active), which no channel here measures.
 */
static void s3_render_enhanced8(surface_t *dst, UINT32 row_step_shift)
{
    if (!dst || !dst->pixels || !vs.memory) return;

    UINT32 iWidth, iHeight;
    determine_screen_dimensions(&iWidth, &iHeight);
    if (iWidth == 0 || iHeight == 0) return;
    if (iWidth > dst->w || iHeight > dst->h) return;

    surface_set_used(dst, iWidth, iHeight);

    UINT32 start_addr;
    vga_effective_scroll(&start_addr, &s_eff_pan);

    /* svga_render_8bpp_highres == svga_render_indexed_gfx(svga, true, true).
     * The two arms differ ONLY in the pitch: the CR31 bit 3 one doubles the
     * row offset, the CR3A bit 4 one does not. */
    render_indexed_gfx(dst, iWidth, iHeight, start_addr, TRUE, TRUE, row_step_shift);

    surface_dirty_mark(dst, 0, iHeight);
}

static void s3_render_enhanced4bpp(surface_t *dst)
{
    s3_render_enhanced8(dst, 1u);
}

/* Is the S3 in the enhanced-mode scan-out override above?  The card's own
 * enhanced-8bpp path (CR3A bit 4) is a different arm and is handled by
 * vga_render_s3 / vbe_render, so it is excluded here.
 *
 * ★TRIO64 ONLY — this arm does not exist on the ViRGE.  86Box keeps the two S3
 * families in two files and they do NOT agree here: `if (crtc[0x31] & 0x08) {
 * render = svga_render_8bpp_highres; rowoffset <<= 1; }` is in
 * s3_recalctimings (vid_s3.c:4768) and has NO counterpart anywhere in
 * s3_virge_recalctimings.  On the ViRGE, CR31 bit 3 reaches only the memory
 * mapping (vid_s3_virge.c:1070) and the display mask (:951) — the scan-out
 * keeps whatever the shared svga_recalctimings picked, and the sole render
 * override that file has is the `(gdcreg[5] & 0x40) && (crtc[0x3a] & 0x10)`
 * one (:917).  This is the same two-files-disagree shape as the enhanced-8bpp
 * GR05 gate; that time the ViRGE had the extra term, here it lacks one.
 *
 * MEASURED (vgafuzz-virge case 01E, base packed320, CR31=0x0E so bit 3 set,
 * GR05=0x40, CR3A bit 4 clear).  Ungated we took this arm, which forces
 * highres: our frame came back at one output pixel per source pixel (159 runs
 * of 4 per row) while the oracle drew the doubled dot AR10 bit 6 asks for
 * (80 runs of 8) — and the first 79 run VALUES agreed 79/79, i.e. the bytes
 * were right and only the dot width and pitch were ours.  The arm also doubles
 * the row step, so lo=1416 where the mode's own pitch is half that.
 *
 * ★WHY THE ARM CHANNEL DID NOT CATCH IT.  Both this arm and the plain graphics
 * arm below it set tr_kind = VGATR_K_VGA_GFX (vga_device.c:761 and :764), so
 * [RENDDBG] printed `arm=vga.gfx` for either one and the renderer looked
 * identified when it was not.  The fields that DO separate them are hr/rss
 * (render.h §arm-inputs), added with this fix. */
BOOLEAN vga_s3_enhanced4bpp(void)
{
    return (vs.s3.active && vga_s3_is_trio64()
                         && (vs.s3.crtc[0x31] & 0x08)
                         && !(vs.s3.crtc[0x3a] & 0x10)) ? TRUE : FALSE;
}

void vga_render_s3_enhanced4bpp(surface_t *dst)
{
    s3_render_enhanced4bpp(dst);
}

/* ================================================================== */
/* §s3-2bpp — the S3 has its OWN 2bpp renderer, not the shared one     */
/* ================================================================== */
/*
 * s3_recalctimings ends with a substitution (86Box vid_s3.c:4754):
 *
 *     if (svga->render == svga_render_2bpp_lowres)  render = svga_render_2bpp_s3_lowres;
 *     else if (render == svga_render_2bpp_highres)  render = svga_render_2bpp_s3_highres;
 *
 * so on this card the CGA 4-colour shift mode (GR05[6:5] == 01) does NOT go
 * through svga_render_indexed_gfx at all.  Two things differ and both are
 * visible:
 *
 *  · FOUR colours, not sixteen.  The reference indexes the attribute palette
 *    with the RAW 2-bit field (`egapal[(dat >> 6) & 3]`); the shared renderer
 *    groups two of them into a 4-bit index first.  That grouping is right for
 *    an IBM VGA and wrong here — which is why our picture came out in bright
 *    16-colour noise where the oracle draws a two-tone dither.
 *  · a DIFFERENT address path: `addr = memaddr << 1` masked to ~7 with one
 *    high counter bit folded into bit 2, not the indexed renderer's
 *    `(memaddr & ~3) << incbypow2`.  And the row advance is 2 or 4 by SR01
 *    bit 2 alone, with no incevery/loadevery counters.
 *
 * MEASURED (vgafuzz-trio64, our axis): over the legacy VGA base modes the
 * cases with GR05[6:5] == 01 failed 27 of 40 (68%) against 24% for every other
 * shift setting — the single strongest term in the whole residual.
 *
 * ★This is a CARD renderer living in the shared file for want of an s3_render.c;
 * it is reached only from the `vs.s3.active` branch of the dispatch below and
 * changes nothing for any other card (§shared-layer).
 */
static void s3_render_2bpp(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.memory) return;

    UINT32 iWidth, iHeight;
    determine_screen_dimensions(&iWidth, &iHeight);
    if (iWidth == 0 || iHeight == 0) return;
    if (iWidth > dst->w || iHeight > dst->h) return;

    surface_set_used(dst, iWidth, iHeight);

    UINT32 ma_latch;
    vga_effective_scroll(&ma_latch, &s_eff_pan);

    const UINT8   sr1  = vs.sequencer.reg1;
    const UINT8   c17  = vs.CRTC.reg[0x17];
    /* Same rule as the 2/4bpp indexed classes: SR01 bit 3 is the low-res
     * (doubled-dot) character clock (86Box svga_recalctimings:885). */
    const BOOLEAN highres = (sr1 & 0x08) == 0;
    const UINT32  dotwidth = highres ? 1u : 2u;
    const UINT32  charwidth = 8u * dotwidth;      /* 8 pixels per two bytes */

    const UINT32 vmask   = cirrus_display_mask();      /* §display-wrap, row step */
    const UINT32 memmask = vs.memsize ? (vs.memsize - 1u) : 0u;  /* the reference
                                                        * masks INSIDE the row
                                                        * with vram_mask, not the
                                                        * display mask */
    const UINT32 rowcount = (UINT32)(vs.CRTC.reg[0x09] & 0x1Fu);
    const BOOLEAN linedbl = (vs.CRTC.reg[0x09] & 0x80) ? TRUE : FALSE;
    const UINT32 row_step = vs.line_offset * vga_row_ma_scale();

    UINT32 lut4[4];
    for (UINT32 i = 0; i < 4u; i++)
        lut4[i] = dac_to_pixel(vga_attr_pal((UINT8)i));

    /* §s3-2bpp-pan — the pel-pan rule keys on the RENDERER IDENTITY, and this
     * card's identity is not the shared one.
     *
     * 86Box picks the pan at the vertical retrace (vid_svga.c:1718-1739):
     *
     *     scrollcache = attrregs[0x13] & 0x0f;
     *     if      (text)                            ...9-dot adjust...
     *     else if (render == svga_render_2bpp_lowres || _2bpp_highres ||
     *              render == svga_render_4bpp_lowres || _4bpp_highres)
     *              { half_pixel = 0; scrollcache &= 0x07; }
     *     else     { if (scrollcache > 7) scrollcache = 7;
     *                half_pixel  = scrollcache & 1;
     *                scrollcache = (scrollcache & 6) >> 1; }
     *     if ((seqregs[1] & 8) || render == svga_render_8bpp_lowres)
     *              scrollcache <<= 1;
     *
     * ★s3_recalctimings has ALREADY substituted svga_render_2bpp_s3_* for the
     * shared 2bpp renderer by the time this runs, so the middle arm's name test
     * MISSES and the S3 takes the else — the 8bpp-shaped pan: clamp to 7, the
     * odd bit becomes half_pixel (which this renderer never consumes) and the
     * pan is HALVED.  Taking the 2/4bpp arm here, as the shared classes rightly
     * do, is what put our picture 3 dots right of the reference's.
     *
     * MEASURED (case 188, both axes): AR13 = 0x08 on both; oracle scrollcache=3
     * half_pixel=1, ours 0.  The frames matched exactly at a +3 shift. */
    UINT32 sc = (UINT32)s_eff_pan & 0x0Fu;
    if (sc > 7u) sc = 7u;
    UINT32 pan_dots = ((sc & 0x06u) >> 1) << (highres ? 0u : 1u);

    UINT32 scanline    = (UINT32)(vs.CRTC.reg[0x08] & 0x1Fu);
    UINT32 linecountff = 0;
    UINT32 ma_backup   = (ma_latch << 2) & vmask;

    for (UINT32 dl = 0; dl < iHeight; dl++) {
        if (dl == vga_split_display_line()) {
            ma_backup   = 0;
            scanline    = 0;
            linecountff = 0;
            if (vs.attribute_ctrl.mode_ctrl.pixel_panning_compat)
                pan_dots = 0;
        }

        UINT32 *row     = dst->pixels + (UINTN)dl * dst->stride;
        UINT32  memaddr = ma_backup & vmask;
        INT32   outx    = -(INT32)pan_dots;

        while (outx < (INT32)iWidth) {
            UINT32 addr = memaddr;

            if (!(c17 & 0x40)) {
                addr = (addr << 1) & memmask;
                addr &= ~7u;
                if ((c17 & 0x20) && (memaddr & 0x20000u))  addr |= 4u;
                if (!(c17 & 0x20) && (memaddr & 0x8000u))  addr |= 4u;
            }
            if (!(c17 & 0x01))
                addr = (addr & ~0x8000u)  | ((scanline & 1u) ? 0x8000u  : 0u);
            if (!(c17 & 0x02))
                addr = (addr & ~0x10000u) | ((scanline & 2u) ? 0x10000u : 0u);

            UINT8 d0 = vs.memory[addr & memmask];
            UINT8 d1 = vs.memory[(addr | 1u) & memmask];

            memaddr = (memaddr + ((sr1 & 0x04) ? 2u : 4u)) & memmask;

            for (UINT32 i = 0; i < 8u; i++) {
                UINT8  src = (i < 4u) ? d0 : d1;
                UINT32 v   = (UINT32)((src >> (6u - 2u * (i & 3u))) & 3u);
                UINT32 col = lut4[v];
                INT32  base = outx + (INT32)(i * dotwidth);
                for (UINT32 s = 0; s < dotwidth; s++) {
                    INT32 xa = base + (INT32)s;
                    if (xa >= 0 && xa < (INT32)iWidth) row[xa] = col;
                }
            }
            outx += (INT32)charwidth;
        }

        if (linedbl && !linecountff) {
            linecountff = 1;
        } else if (scanline == rowcount) {
            linecountff = 0;
            scanline    = 0;
            ma_backup   = (ma_backup + row_step) & vmask;
        } else {
            linecountff = 0;
            scanline    = (scanline + 1u) & 0x1Fu;
        }
    }

    surface_dirty_mark(dst, 0, iHeight);
}

/* 256-colour Cirrus renderer over the engine store (chain-4 or Mode X). */
void vga_render_cirrus_packed_il(surface_t *dst)
{
    render_indexed_entry(dst, TRUE);
}

/* §indexed-one-function, second client — Cirrus PACKED SVGA at 8bpp.
 *
 * Upstream has no separate scan-out for it.  gd54xx_recalctimings, on SR07
 * bit 0, sets `svga->render = svga_render_8bpp_lowres/highres`
 * (vid_cl54xx.c:1932) — the SAME two entry points every other 256-colour mode
 * uses, i.e. svga_render_indexed_gfx.  A dedicated flat `base + y*pitch + x`
 * loop, which is what vbe_render.c had, therefore skips everything that
 * function does to an address on the way to VRAM.
 *
 * What it skipped, in the order the fuzz ranked it: the CRTC address remap
 * (§scan-remap).  Byte / word / dword mode and the CRTC17 bit0/bit1 row-scan
 * substitutions are NOT standard-VGA-only — svga_recalc_remap_func is called
 * for every card that does not set force_old_addr, and the packed renderers go
 * through svga->remap_func exactly like the planar ones.  packed_chain4 (SR07
 * bit 0) enters that function in ONE place only: it turns CRTC14's dword mode
 * into byte mode.  Everything else still applies.
 *
 * Measured, over the 225 fuzz cases with SR07 bit 0 set: 82 differed, and the
 * two strongest single predictors of a difference were CRTC17 bit1 (67% fail
 * clear vs 25% set) and CRTC17 bit0 (68% vs 27%) — the two substitution bits.
 * CRTC17 bit6 and CRTC14 bit6, the two that choose word vs byte vs dword, were
 * next.  The dedicated loop had no reader for any of the four.
 *
 * The geometry stays with the caller: the card's width and height come from its
 * own decode (vga_cirrus_geometry / s3_decode_mode), not from
 * determine_screen_dimensions (which is why this is not render_indexed_entry).
 * The START does NOT — it comes from vga_effective_scroll() → cirrus_start_latch(),
 * which now carries both cards' extension bits, so the two callers agree with the
 * reference on where the page begins as well as how wide it is.
 *
 * ★Card-neutral on purpose (it used to be named for Cirrus).  86Box reaches the
 * identical function from the S3 too — s3_recalctimings sets `svga->render =
 * svga_render_8bpp_highres` (vid_s3.c:4868) and that IS
 * svga_render_indexed_gfx(svga, true, true) (vid_svga_render.c:1034).  The S3's
 * own loop had the same hole this fixed for Cirrus: it walked
 * `m.start + gy * m.stride` flat and read neither the byte/word/dword mode nor
 * the CRTC17 bit0/bit1 row-scan substitutions. */
void vga_render_packed_svga8(surface_t *dst, UINT32 w, UINT32 h,
                                    BOOLEAN highres)
{
    UINT32 start_addr;
    vga_effective_scroll(&start_addr, &s_eff_pan);
    render_indexed_gfx(dst, w, h, start_addr, highres, TRUE, 0u);
}

/* CGA graphics over the engine store.  §indexed-one-function: this is the same
 * function as the planar and 256-colour paths, called with the same arguments as
 * the planar one — which is exactly what upstream does (2bpp and 4bpp both call
 * svga_render_indexed_gfx(svga, highres, false)).  GR05 decides inside which of
 * the two pixel formats comes out.  There is no CGA-specific address arithmetic
 * any more: the 8 KB bank interleave is CR17 bits 0/1 substituting the row-scan
 * counter into MA13/MA14, which vga_scan_remap applies for every mode class. */
void vga_render_cirrus_cga(surface_t *dst)
{
    render_indexed_entry(dst, FALSE);
}

/* Cirrus planar 16-colour over plane-INTERLEAVED VRAM.  §indexed-one-function:
 * the SAME call as the CGA path — upstream's 4bpp and 2bpp renderers take
 * identical arguments and let GR05 decide the format inside.  What used to live
 * here (a per-group loop with its own split, pan and wrap handling, plus a
 * per-pixel fallback for the doubled dot clock) is that one function's body. */
void vga_render_cirrus_planar(surface_t *dst)
{
    render_indexed_entry(dst, FALSE);
}

/* Cirrus GD54xx hardware-cursor overlay (86Box gd54xx_hwcursor_draw,
 * vid_cl54xx.c:2135).  The Win3.1 Cirrus driver draws the desktop mouse pointer
 * with the HARDWARE cursor (SR12 enable + SR10/SR11 position), not a software
 * sprite — so without this overlay the pointer is simply invisible even though
 * the pattern is correctly in VRAM.
 *
 * The bitmap is 2bpp AND/XOR, 32x32 or 64x64.  Plane 0 (AND) and plane 1 (XOR)
 * combine per pixel into comb = b1 | (b0<<1): 0 = transparent (screen shows
 * through), 1 = background colour, 2 = XOR-invert the screen pixel, 3 =
 * foreground colour.  For 32x32 the two planes are 0x80 bytes apart with 4
 * bytes/row; for 64x64 they interleave 8+8 bytes/row.  Drawn AFTER the base
 * scanline render so it composites on top; keyed off vs.cirrus.hwc_* which the
 * SR10-13 handler maintains.
 *
 * fg/bg come from the Cirrus extended palette (86Box extpallook[0x0f] / [0x00]),
 * captured by the SR12-bit1-gated 0x3C9 writes into vs.cirrus.ext_pal.  The
 * driver sets these once at startup; using them makes the pointer render in its
 * intended colours instead of a fixed black. */
static inline UINT32 cirrus_ext_col(int idx)
{
    UINT8 r = vs.cirrus.ext_pal[idx & 0x0F].r;
    UINT8 g = vs.cirrus.ext_pal[idx & 0x0F].g;
    UINT8 b = vs.cirrus.ext_pal[idx & 0x0F].b;
    /* 6-bit → 8-bit (86Box video_6to8). */
    UINT32 R = (UINT32)((r << 2) | (r >> 4));
    UINT32 G = (UINT32)((g << 2) | (g >> 4));
    UINT32 B = (UINT32)((b << 2) | (b >> 4));
    return (R << 16) | (G << 8) | B;
}

/* ================================================================== */
/* GD54xx hardware video window (overlay)                              */
/*                                                                     */
/* The card can scan a SECOND, independently formatted image out of     */
/* off-screen VRAM and composite it over the framebuffer inside a       */
/* rectangle — YUV straight from a video decoder, no CPU colour         */
/* conversion and no GDI blit.  That is not an exotic corner: it is how */
/* Video for Windows actually plays on this card.  Win3.1 + DCI54X6.DRV */
/* (the Cirrus DCI provider) never draws an .avi frame through GDI —    */
/* it writes YUV422 into off-screen VRAM and reprograms CR31-CR3E every */
/* frame.  With the registers stored and nothing reading them the movie */
/* plays with a correct sound track into an empty window.               */
/*                                                                      */
/* Measured, koumei-cirrus + Media Player + I09.AVI (320x240 Cinepak):  */
/*   CR31=00 CR32=00  h/v zoom 256 = 1:1                                */
/*   CR33=06 CR36=00  region1 = 32*6/8   =  24 px  (window X)           */
/*   CR34=50          region2 = 32*80/8  = 320 px  (window width)       */
/*   CR37=2c CR38=1b CR39=04  wvs=44 wve=283 -> 240 rows                */
/*   CR3A/3B/3C=00/00/03  addr 0x030000 <<2 = 0xC0000                   */
/*   CR3D=50          pitch 80, line step (80<<1)<<2 = 640 bytes        */
/*   CR3E=11          format 0 (YUV422), enable 1                       */
/* and a vramdump diff across the playback changes exactly              */
/* 0xC0000..0xE6000 = 240 x 640.  Every number above is what this code  */
/* has to reproduce, so they are the regression test for it.            */
/*                                                                      */
/* Reference: 86Box gd54xx_overlay_draw / gd54xx_update_overlay         */
/* (vid_cl54xx.c).  Two deliberate departures, both noted at the site.  */
/* ================================================================== */

/* 86Box keeps an 8-entry r/g/b FIFO refilled four pixels at a time, because
 * that is the shape of the hardware's sample buffer.  We index the source
 * pixel directly instead: with the zoom accumulator below deciding WHICH
 * source pixel an output pixel comes from, the FIFO is pure bookkeeping and
 * the two agree pixel for pixel.  (The zoom field can only magnify — 0 means
 * 256 and the register is 8 bits, so the source never advances more than one
 * pixel per output pixel and a FIFO can never be asked to skip.) */
typedef struct { UINT8 r, g, b; } cl_ovl_rgb_t;

static inline UINT8 cl_ovl_clamp(INT32 v)
{
    return (UINT8)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* BT.601 (studio range: TRM 9111 «Excess 128 Cr, Cb», «CCIR601»).  The
 * coefficients are the standard 601 set in /256: 1.164 Y, 1.596 Cr→R, 0.392 Cb
 * and 0.813 Cr→G, 2.017 Cb→B.  ★Cr→R was 309 (1.207) — carried over from
 * 86Box, which has every other term right; red came out ~24 % weak and the
 * Cr/Cb balance off (cl46ovl yuv_ratio601).  ★Y is kept in INT32 and
 * clamped, where 86Box stores it in a uint8_t before adding the chroma deltas
 * (vid_cl54xx.c DECODE_YUV422).  (298 * (255-16)) >> 8 is 278, so on that side
 * every pixel brighter than Y=235 wraps to near-black; the sun in this very
 * clip is above it.  A wrap is not what the hardware's clamping converter
 * does, so we clamp. */
static cl_ovl_rgb_t cl_ovl_yuv(INT32 Y, INT32 U, INT32 V)
{
    INT32 y  = (298 * (Y - 16)) >> 8;
    INT32 dR = (409 * V) >> 8;
    INT32 dG = (100 * U + 208 * V) >> 8;
    INT32 dB = (516 * U) >> 8;
    cl_ovl_rgb_t p;
    p.r = cl_ovl_clamp(y + dR);
    p.g = cl_ovl_clamp(y - dG);
    p.b = cl_ovl_clamp(y + dB);
    return p;
}

/* One source pixel of the overlay line.  `line` is the VRAM byte offset of the
 * line's first byte, `sx` the source pixel index within it.  Returns FALSE for
 * a format we do not decode, which is the whole reason the caller checks: an
 * unknown format must leave the framebuffer alone, not paint it with whatever
 * the sample buffer happened to hold.  (86Box's OVERLAY_SAMPLE has no arm for
 * format 1 and falls through with r/g/b uninitialised — the driver here probes
 * formats 4, 1 and 0 before settling on 0, so that arm is reachable.) */
/* CR5B[4:0] — added to Y of every YUV pixel, saturating at 255 (TRM 9698-9704).
 * Set per frame by cirrus_draw_overlay. */
static UINT32 g_cl_ovl_bright;
static inline INT32 cl_ovl_y(INT32 y)
{
    y += (INT32)g_cl_ovl_bright;
    return y > 255 ? 255 : y;
}

/* The video pixel's Y/U/V (or R/G/B) before colour conversion, for the chroma
 * key (TRM 14932-14936: compared before zoom; AccuPak after its YUV expansion).
 * Filled by cl_ovl_sample for the YUV formats. */
static UINT8 g_cl_ovl_key[3];
static BOOLEAN g_cl_ovl_key_ok;

static BOOLEAN cl_ovl_sample(UINT32 line, UINT32 sx, UINT8 fmt, UINT32 mask,
                             cl_ovl_rgb_t *out)
{
    const UINT8 *m = vs.memory;
    g_cl_ovl_key_ok = FALSE;

    switch (fmt) {
    case 0: {   /* YUV 4:2:2 — U Y0 V Y1, one chroma pair per two pixels.
                 * CR3F[4] = 1 (YUV12 planar assist): the dword is U0 V0 Y1 Y0
                 * instead (TRM Figure 9-12 13612-13625, 9180-9182; cl46vap
                 * vap_win_order). */
        UINT32 g = line + (sx >> 1) * 4u;
        BOOLEAN pa = (vs.CRTC.reg[0x3F] & 0x10) != 0;
        INT32  U = (INT32)m[(g + 0) & mask] - 0x80;
        INT32  V = (INT32)m[(g + (pa ? 1u : 2u)) & mask] - 0x80;
        INT32  Y = pa ? (INT32)m[(g + ((sx & 1) ? 2u : 3u)) & mask]
                      : (INT32)m[(g + ((sx & 1) ? 3u : 1u)) & mask];
        g_cl_ovl_key[0] = (UINT8)Y; g_cl_ovl_key[1] = (UINT8)(U + 0x80);
        g_cl_ovl_key[2] = (UINT8)(V + 0x80); g_cl_ovl_key_ok = TRUE;
        *out = cl_ovl_yuv(cl_ovl_y(Y), U, V);
        return TRUE;
    }
    case 1: {   /* AccuPak — one dword per four pixels: [31:27]Y3 [26:22]Y2
                 * [21:17]Y1 [16:12]Y0 [11:6]U [5:0]V (TRM Figure 9-6, 13462-13478).
                 * 5/6 → 8 bit expansion is spec-silent: the high bits are
                 * replicated into the low ones, chroma stays excess-128. */
        UINT32 o = line + (sx >> 2) * 4u;
        UINT32 d = (UINT32)m[o & mask] | ((UINT32)m[(o + 1) & mask] << 8)
                 | ((UINT32)m[(o + 2) & mask] << 16) | ((UINT32)m[(o + 3) & mask] << 24);
        UINT32 y5 = (d >> (12u + 5u * (sx & 3u))) & 0x1Fu;
        UINT32 u6 = (d >> 6) & 0x3Fu, v6 = d & 0x3Fu;
        INT32  Y = (INT32)((y5 << 3) | (y5 >> 2));
        INT32  U = (INT32)((u6 << 2) | (u6 >> 4)) - 0x80;
        INT32  V = (INT32)((v6 << 2) | (v6 >> 4)) - 0x80;
        g_cl_ovl_key[0] = (UINT8)Y; g_cl_ovl_key[1] = (UINT8)(U + 0x80);
        g_cl_ovl_key[2] = (UINT8)(V + 0x80); g_cl_ovl_key_ok = TRUE;
        *out = cl_ovl_yuv(cl_ovl_y(Y), U, V);
        return TRUE;
    }
    case 2: {   /* CLUT — 8bpp through the same DAC the desktop uses */
        UINT32 c = dac_to_pixel(m[(line + sx) & mask]);
        out->r = (UINT8)(c >> 16); out->g = (UINT8)(c >> 8); out->b = (UINT8)c;
        return TRUE;
    }
    case 3: {   /* YUV 2:1:1 — U Y0 Y1 V Y2 Y3, one chroma pair per four */
        UINT32 g = line + (sx >> 2) * 6u;
        INT32  U = (INT32)m[(g + 0) & mask] - 0x80;
        INT32  V = (INT32)m[(g + 3) & mask] - 0x80;
        static const UINT8 yoff[4] = { 1, 2, 4, 5 };
        INT32  Y = (INT32)m[(g + yoff[sx & 3]) & mask];
        *out = cl_ovl_yuv(cl_ovl_y(Y), U, V);
        return TRUE;
    }
    /* RGB 5:5:5 / 5:6:5 — red in the HIGH bits, blue in the low ones (TRM
     * §9.3 pixel formats).  ★The port had them the other way round: 86Box uses
     * the same field macros but packs `r` into the low byte, and only the
     * packing was changed here — so the red and blue of every RGB-16 window
     * pixel were swapped (cl46ovl fmt_rgb555/565). */
    case 4: {   /* RGB 5:5:5 */
        UINT32 o = line + sx * 2u;
        UINT32 d = (UINT32)m[o & mask] | ((UINT32)m[(o + 1) & mask] << 8);
        out->b = (UINT8)(((d & 0x001F) << 3) | ((d & 0x001F) >> 2));
        out->g = (UINT8)(((d & 0x03E0) >> 2) | ((d & 0x03E0) >> 7));
        out->r = (UINT8)(((d & 0x7C00) >> 7) | ((d & 0x7C00) >> 12));
        return TRUE;
    }
    case 5: {   /* RGB 5:6:5 */
        UINT32 o = line + sx * 2u;
        UINT32 d = (UINT32)m[o & mask] | ((UINT32)m[(o + 1) & mask] << 8);
        out->b = (UINT8)(((d & 0x001F) << 3) | ((d & 0x001F) >> 2));
        out->g = (UINT8)(((d & 0x07E0) >> 3) | ((d & 0x07E0) >> 9));
        out->r = (UINT8)(((d & 0xF800) >> 8) | ((d & 0xF800) >> 13));
        return TRUE;
    }
    default:
        return FALSE;
    }
}

void cirrus_draw_overlay(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.cirrus.active) return;
    if (!vs.memory || !vs.memsize) return;

    /* §edge-latch — the window registers as of this frame's top (86Box
     * overlay_latch at vc == vtotal); live when nothing was ever written */
    UINT8 ovl[16];
    const UINT8 *cr = vs.CRTC.reg;
    if (vga_raster_edge(VGA_EDGE_CL_OVL, ovl, sizeof ovl))
        cr = ovl - 0x30;                               /* indexed 0x30..0x3F below */
    if (!(cr[0x3E] & 0x01)) return;                    /* window disabled */

    /* The pixel depth of the UNDERLYING mode, not the overlay's: the region
     * fields are in 32-bit units of the display's own pixels, which is what
     * makes 32*rNsz/bpp a pixel count (86Box gd54xx_update_overlay). */
    cirrus_geom_t g;
    if (!vga_cirrus_geometry(&g) || !g.bpp) return;
    /* §ovl-555 — the region fields count dwords of DISPLAY MEMORY, so the divisor is
     * the pixel's storage width: 5:5:5 «hicolor» is 16 bits per pixel in VRAM, not 15.
     * Dividing by 15 (86Box gd54xx_update_overlay does: svga->bpp = 15) put the window
     * 1/15 too far right and too wide — Win98 Media Player 6 at 1024x768 «16-bit»
     * (= 5:5:5): r1sz 200 · r2sz 160 → x 426 · 341 px instead of 400 · 320, the
     * frame past the right edge of its window. */
    UINT32 bpp = (g.bpp == 15u) ? 16u : g.bpp;

    UINT32 hzoom = cr[0x31] ? (UINT32)cr[0x31] : 256u;
    UINT32 vzoom = cr[0x32] ? (UINT32)cr[0x32] : 256u;
    UINT32 r1sz  = (UINT32)cr[0x33] | (((UINT32)cr[0x36] << 8) & 0x300u);
    UINT32 r2sz  = (UINT32)cr[0x34] | (((UINT32)cr[0x36] << 6) & 0x300u);
    UINT32 wvs   = (UINT32)cr[0x37] | (((UINT32)cr[0x39] << 8) & 0x300u);
    UINT32 wve   = (UINT32)cr[0x38] | (((UINT32)cr[0x39] << 6) & 0x300u);
    /* Display buffer (CR5E[5:4], TRM 9840-9856): 01 = video buffer 2, 11 =
     * the one the last BitBLT completion switched to (cirrus_video_buf2), else
     * buffer 1 (10 needs VREF, which no source here gives).  Buffer 2 =
     * CR58[3:0]:CR5A:CR59 (TRM 9654-9666), both in dwords; CR5D[3:2] are the
     * display buffer's byte bits. */
    const UINT8 *lr = vs.CRTC.reg;                     /* registers outside the latch */
    extern BOOLEAN cirrus_video_buf2(void);
    BOOLEAN buf2 = cirrus_video_buf2();
    UINT32 addr  = buf2 ? ((UINT32)lr[0x59] | ((UINT32)lr[0x5A] << 8)
                           | (((UINT32)lr[0x58] << 16) & 0x0F0000u))
                        : ((UINT32)cr[0x3A] | ((UINT32)cr[0x3B] << 8)
                           | (((UINT32)cr[0x3C] << 16) & 0x0F0000u));
    UINT32 r1adj = (UINT32)lr[0x5D] & 3u, r2adj = ((UINT32)lr[0x5D] >> 4) & 3u;
    UINT32 alo   = ((UINT32)lr[0x5D] >> 2) & 3u;
    UINT32 pitch = (UINT32)cr[0x3D] | (((UINT32)cr[0x3C] & 0x20u) << 3);
    UINT8  fmt   = (UINT8)((cr[0x3E] >> 1) & 7u);

    if (wve < wvs) return;
    /* Equations 9-2/9-3 (TRM 14595-14607): regions are dwords of graphics data
     * plus a byte adjust, which only exists for 8 and 16 bpp. */
    if (bpp != 8 && bpp != 16) r1adj = r2adj = 0;
    UINT32 x0   = (32u * r1sz + 8u * r1adj) / bpp;     /* window X, pixels */
    UINT32 wpx  = (32u * r2sz + 8u * r2adj) / bpp;     /* window width     */
    UINT32 rows = wve - wvs + 1u;
    if (!wpx || !rows) return;

    UINT32 w = dst->used.w ? dst->used.w : dst->w;
    UINT32 h = dst->used.h ? dst->used.h : dst->h;
    if (x0 >= w || wvs >= h) return;

    /* The address field is in 4-byte units on a 5446 and byte units below it
     * (86Box: shift = crtc[0x27] >= CIRRUS_ID_CLGD5446 ? 2 : 0).  ★Ask
     * cirrus_chip_id(), not vs.CRTC.reg[0x27]: CR27 is read-only, its writes
     * are dropped, and the register file therefore holds 0.  Reading it here
     * took the shift-0 arm and the window sampled 0x030000 — inside the
     * DESKTOP — so the first build of this drew the wallpaper as YUV. */
    UINT32 shift = (cirrus_chip_id() >= CIRRUS_ID_CLGD5446) ? 2u : 0u;
    UINT32 mask  = vs.memsize - 1u;
    UINT32 line  = ((addr << shift) | (shift ? alo : 0u)) & mask;
    g_cl_ovl_bright = (UINT32)lr[0x5B] & 0x1Fu;
    UINT32 step  = (pitch << 1) << shift;              /* bytes per source line */

    /* Colour-key occlusion (CR3E bit7): the window shows through only where the
     * UNDERLYING pixel matches the key, which is how an app puts the video
     * behind an irregular window.  CR1D[5:3] picks the comparison; GR0C is the
     * key and GR0D its high byte in 16bpp.
     *
     * ★No scenario in the tree exercises this — the DCI provider leaves bit 7
     * clear — so treat it as ported, not verified.
     * ★Departure from 86Box: when a pixel is occluded it does not advance its
     * output pointer (`*p++` sits inside the `if (!occl)`), so every skipped
     * pixel shifts the rest of the line left.  The destination column is a
     * property of the raster, not of what was drawn, so we always advance. */
    /* CR1D lives outside the CR30-3F latch — read it live (it used to be read
     * through the latch pointer, i.e. 19 bytes before the latch array). */
    UINT8  ckmode  = (UINT8)((lr[0x1D] >> 3) & 7u);   /* b2 chroma · b1 tag · b0 16-bit */
    const UINT8 *gk = vs.cirrus.gr;
    BOOLEAN chroma  = (ckmode & 4u) != 0;              /* CR1D[5] — video vs GRC..GR1F */
    BOOLEAN occl_on = (cr[0x3E] & 0x80u) &&
                      (chroma || (bpp <= 16 && ckmode != 2u));
    UINT32 under_bytes = (bpp + 7u) / 8u;
    UINT32 vmask = cirrus_display_mask();

    UINT32 v_acc = 0;
    for (UINT32 row = 0; row < rows; row++) {
        UINT32 sy = wvs + row;
        if (sy >= h) break;
        UINT32 *out = dst->pixels + (UINTN)sy * dst->stride;

        /* Underlying scan-out line, for the colour-key test only. */
        UINT32 under = g.base + (sy / (g.yrep ? g.yrep : 1u)) * g.pitch;

        UINT32 h_acc = 0, sx = 0;
        for (UINT32 x = 0; x < wpx; x++) {
            UINT32 dx = x0 + x;
            if (dx >= w) break;

            cl_ovl_rgb_t p;
            if (!cl_ovl_sample(line, sx, fmt, mask, &p)) return;   /* unknown format */

            BOOLEAN show = TRUE;
            if (occl_on && chroma) {
                /* Self-keying video (TRM 14932-14964): all three components
                 * inside [min,max] (inclusive) → the graphics pixel shows. */
                if (g_cl_ovl_key_ok)
                    show = !(g_cl_ovl_key[0] >= gk[0x0C] && g_cl_ovl_key[0] <= gk[0x0D] &&
                             g_cl_ovl_key[1] >= gk[0x1C] && g_cl_ovl_key[1] <= gk[0x1D] &&
                             g_cl_ovl_key[2] >= gk[0x1E] && g_cl_ovl_key[2] <= gk[0x1F]);
            } else if (occl_on) {
                /* Colour key on the graphics pixel (TRM §8.22 11740-11750,
                 * 12502-12512): 00 = 8-bit, GRD masks (1 = ignore that bit);
                 * 01 = 16-bit, GRC low / GRD high; 11 = tag, GRD[7] == bit 15. */
                UINT32 uo = (under + dx * under_bytes) & vmask;
                UINT32 uv = vs.memory[uo & mask];
                if (under_bytes == 2)
                    uv |= (UINT32)vs.memory[(uo + 1u) & mask] << 8;
                if ((ckmode & 3u) == 0u)
                    show = (((uv & 0xFFu) ^ gk[0x0C]) & (UINT32)(UINT8)~gk[0x0D]) == 0 &&
                           (under_bytes == 1 || (uv >> 8) == 0);
                else if ((ckmode & 3u) == 1u)
                    show = uv == ((UINT32)gk[0x0C] | ((UINT32)gk[0x0D] << 8));
                else
                    show = ((uv >> 15) & 1u) == ((UINT32)gk[0x0D] >> 7);
            }
            if (show)
                out[dx] = ((UINT32)p.r << 16) | ((UINT32)p.g << 8) | p.b;

            h_acc += hzoom;
            if (h_acc >= 256u) { h_acc -= 256u; sx++; }
        }

        v_acc += vzoom;
        if (v_acc >= 256u) { v_acc -= 256u; line = (line + step) & mask; }
    }

    surface_dirty_mark(dst, wvs, rows);
}

void cirrus_draw_hwcursor(surface_t *dst)
{
    if (!dst || !dst->pixels || !vs.cirrus.active) return;
    /* §edge-latch — position/enable/pattern as of this frame's top (vc == vtotal,
     * 86Box hwcursor_latch); live when nothing was ever written */
    vga_edge_cl_hwc_t hc = { vs.cirrus.hwc_x, vs.cirrus.hwc_y, vs.cirrus.hwc_ena,
                             vs.cirrus.hwc_xsize, cirrus_hwc_addr() };
    (void)vga_raster_edge(VGA_EDGE_CL_HWC, &hc, sizeof hc);
    if (!hc.ena) return;
    { extern void mouse_hwc_drawn(INT32, INT32); mouse_hwc_drawn((INT32)hc.x, (INT32)hc.y); }   /* §mouse-scr · §mouse-ev */
    if (!vs.memory || !vs.memsize) return;

    UINT32 xsize = hc.xsize ? hc.xsize : 32;
    UINT32 mask  = vs.memsize - 1;
    UINT32 w     = dst->used.w ? dst->used.w : dst->w;
    UINT32 h     = dst->used.h ? dst->used.h : dst->h;
    UINT32 fg    = cirrus_ext_col(0x0F);   /* arrow body    */
    UINT32 bg    = cirrus_ext_col(0x00);   /* arrow outline */

    /* Plane-1 byte distance and per-row addr advance (86Box pitch). */
    UINT32 p1_delta  = (xsize == 64) ? 0x08 : 0x80;
    UINT32 row_pitch = (xsize == 64) ? 0x10 : (xsize >> 3);   /* 16 or 4 */

    for (UINT32 row = 0; row < xsize; row++) {
        INT32 sy = (INT32)hc.y + (INT32)row;
        if (sy < 0 || (UINT32)sy >= h) continue;
        UINT32 *line = dst->pixels + (UINTN)sy * dst->stride;
        UINT32  p0   = hc.addr + row * row_pitch;   /* §hwc-base */

        for (UINT32 col = 0; col < xsize; col++) {
            INT32 sx = (INT32)hc.x + (INT32)col;
            if (sx < 0 || (UINT32)sx >= w) continue;

            UINT32 byte = col >> 3;
            UINT8  bit  = (UINT8)(7 - (col & 7));
            UINT8  d0   = vs.memory[(p0 + byte)            & mask];
            UINT8  d1   = vs.memory[(p0 + byte + p1_delta) & mask];
            UINT32 comb = (UINT32)((d1 >> bit) & 1) | (UINT32)(((d0 >> bit) & 1) << 1);

            switch (comb) {
            case 0: break;                          /* transparent */
            case 1: line[sx] = bg;          break;  /* background  */
            case 2: line[sx] ^= 0xFFFFFF;   break;  /* XOR invert  */
            case 3: line[sx] = fg;          break;  /* foreground  */
            }
        }
    }
}

