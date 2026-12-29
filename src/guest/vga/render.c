/*
 * render.c — VGA text mode renderer.
 *
 * §text-one-function — a display-line walk, ported from 86Box
 * svga_render_text_80/_40 and the line state machine svga_poll drives them
 * with.  Renders to a 32bpp RGB888 surface at 1:1 (원점 0,0); integer scaling
 * 과 중앙 정렬은 postfx 가 담당.
 *
 * It replaced a Bochs-shaped character-row walk with a snapshot diff.  Why the
 * shape had to change is written at length above vga_render_text() below — the
 * short version is that CRTC17 bit0/bit1 make consecutive scanlines of ONE
 * character row come from DIFFERENT cells, which a per-row cell pointer cannot
 * express.
 *
 *   - Dynamic cols/rows/fontheight/fontwidth from CRTC/Seq registers
 *   - Address counter + row-scan counter + line-double flip-flop, every fetch
 *     through vga_scan_remap()
 *   - Start address / row step from cirrus_start_latch() / cirrus_rowoffset()
 *   - Hardware cursor with blink (CRTC 0x0A-0x0F), compared against the counter
 *   - Character blink (attribute bit 7, 8 bg colors)
 *   - 9th pixel column (line graphics for C0-DF)
 *   - Pixel panning (horizontal + preset row scan)
 *   - Split screen (line compare)
 *   - VRAM font (plane 2 charmap, 512-character mode)
 *   - Double-width (x_dotclockdiv2)
 *   - Screen blanking checks (done in vga_device.c before calling us)
 */

#include "guest/debug/blkring.h"   /* §prot-watch */
#include "guest/vga/render.h"
#include "guest/vga/vga_raster.h"   /* §edge-latch */
#include "guest/vga/cirrus_gd54xx.h"   /* cirrus_engine_mapped — §one-representation */
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_device.h"   /* vga_describe_mode — §mac-text */
#include "render/surface.h"

/* ================================================================== */
/* DAC palette lookup                                                  */
/* ================================================================== */

static inline UINT32 dac_palette(UINT8 actl_index)
{
    UINT8 dac_idx;
    if (vs.attribute_ctrl.mode_ctrl.internal_palette_size) {
        dac_idx = (actl_index & 0x0F) |
                  (vs.attribute_ctrl.color_select << 4);
    } else {
        dac_idx = (actl_index & 0x3F) |
                  ((vs.attribute_ctrl.color_select & 0x0C) << 4);
    }
    dac_idx &= vs.pel.mask;
    UINT32 r = vga_dac8(vs.pel.data[dac_idx].red);
    UINT32 g = vga_dac8(vs.pel.data[dac_idx].green);
    UINT32 b = vga_dac8(vs.pel.data[dac_idx].blue);
    /* surface 는 RGB888 저장 — GOP swap_rb 변환은 postfx 가 담당 */
    return (r << 16) | (g << 8) | b;
}

/* ================================================================== */
/* Text mode renderer (Bochs sdl2.cc text_update)                      */
/* ================================================================== */

/* The cell/raster geometry the text scan-out derives from the CRTC and the
 * sequencer.  Split out of vga_render_text so the blank path can ask what the
 * raster WOULD be without drawing it (vga_device.c §blank-geometry); the
 * renderer below is the only other caller and keeps using every field, so
 * there is still exactly one copy of these rules. */
void vga_text_geometry(vga_text_geom_t *g)
{
    /* §one reader (vga_regs.c) — this is the geometry the SURFACE is sized
     * from, so it is the one that has to stop where the CRT stops: retrace or
     * blank beginning before the display end shortens the field. */
    UINT32 VDE = vga_vdisplay_end() - 1;
    UINT8  MSL = vs.CRTC.reg[0x09] & 0x1F;
    UINT32 text_cols = (UINT32)vs.CRTC.reg[0x01] + 1;
    if (text_cols == 1 || MSL == 0) { text_cols = 80; MSL = 15; }
    if (MSL == 1 && VDE == 399) MSL = 3;

    UINT32 fontwidth = ((vs.sequencer.reg1 & 0x01) == 1) ? 8 : 9;
    UINT8  dwidth = (fontwidth > 9) ? 1 : 0;   /* double-width mode */
    if (vs.x_dotclockdiv2) { fontwidth <<= 1; dwidth = 1; }

    g->cols       = text_cols;
    g->fontheight = MSL + 1;
    g->fontwidth  = fontwidth;
    g->dwidth     = dwidth;
    g->rows       = (VDE + 1) / g->fontheight;
    g->w          = fontwidth * text_cols;
    g->h          = VDE + 1;
}

/* §text-one-function — the display-line walk, ported from 86Box
 * svga_render_text_80/_40 (vid_svga_render.c:145/:230) plus the line state
 * machine svga_poll drives it with (vid_svga.c:1520-1545, :1662-1700).
 *
 * WHAT THIS REPLACED, and why the shape had to change.
 *
 * The old renderer walked CHARACTER ROWS: for each row it took a pointer into a
 * frozen copy of the text page, drew fontheight scanlines of every cell from
 * consecutive font bytes, and skipped cells whose (char, attr) pair matched a
 * 128 KB snapshot of the previous frame.  That is Bochs's text_update, and two
 * of the card's rules cannot be expressed in it at all:
 *
 *   - CRTC17 bit0/bit1, when clear, substitute the ROW-SCAN counter for MA13 /
 *     MA14 inside the address function.  The row scan changes between the font
 *     rows of ONE character row, so consecutive scanlines of the same row come
 *     from DIFFERENT cells.  A per-row cell pointer has nowhere to put that.
 *   - CRTC9 bit7 (line double) draws each display line twice while the row-scan
 *     counter steps once, so a cell is 2*(MSL+1) scanlines tall on the glass and
 *     the font index is not the scanline index.
 *
 * Measured before the change (vgafuzz, 500 cases): 27 of the 48 text-base cases
 * this renderer serves differed, 12 of 28 even at the ordinary CRTC17=A3 timing,
 * and CRTC9 bit7 set failed 11/22 against 16/79 clear.
 *
 * So it now walks DISPLAY LINES, holding exactly the three pieces of state the
 * reference's scan loop holds — the address counter, the row-scan counter, and
 * the line-double flip-flop — and asks vga_scan_remap() for every fetch.  It is
 * the same walk render_indexed_gfx() does; only the per-character-clock work
 * differs (a glyph instead of a pixel group).
 *
 * The snapshot diff is gone with it.  It was an optimisation whose correctness
 * argument ("a cell that did not change need not be redrawn") assumes the cell
 * is the unit of the picture, which the two rules above break.  The cost is
 * bounded and already paid elsewhere: vga_update_text still returns early when
 * nothing dirtied VRAM, so a still screen is not redrawn at all, and a frame
 * that IS drawn now costs what the graphics renderers cost.
 */

/* One byte of the text page, addressed the way the card addresses it: `a` is the
 * output of the address function, i.e. an index into the plane-interleaved store
 * where the low two bits pick the plane.
 *
 * §one-representation — on this card there is exactly ONE array and this is it.
 * Every path that reaches VRAM through the 0xA0000-0xBFFFF window lands in it:
 * the planar engine through svga_decode_addr, the packed one through
 * `addr & banked_mask` + extra_banks, and both are the reference's own
 * `vram[...]`.  So the scan-out reads it unconditionally.
 *
 * It used to pick between two stores on `cirrus_engine_mapped()` — the MAPPING
 * state — and that is the wrong question twice over.  A dead aperture (linear
 * mode) clears the flag without moving a byte, so we read an empty legacy store
 * and drew a black screen where the oracle drew text (8 of the 20 remaining
 * vgafuzz mismatches).  And the legacy store it fell back to only ever had
 * content because vga_update_legacy_window() aliased 0xB0000-0xBFFFF into the
 * middle of VRAM — the other 9.  With that alias gone (cirrus_claim_bwindow)
 * the fallback has nothing to read and no reason to exist.
 *
 * The non-Cirrus arm that used to sit here — plane p at
 * `(p << plane_shift) + plane_offset`, the same address split the other way — is
 * gone with the store it read (vga_state.h vga_plane_addr).  Character and
 * attribute are adjacent bytes of one cell, which is where §chain2 (vga_mem.c)
 * puts them: an even CPU address writes planes 0/2 and an odd one planes 1/3 of
 * the same plane offset.
 *
 * ★The plane offset is WINDOW-RELATIVE and nothing is added to it.  It used to
 * add a GR06[3:2] base (0 / 0 / 0x10000 / 0x18000), which is a store the trapped
 * path never writes: the reference subtracts the window base on the way IN (86Box
 * svga_decode_addr, vid_svga.c:1859 — map 3 does `addr -= 0x18000`), and so does
 * vga_mem_write_byte, so the text page for the 0xB8000 window lives at plane
 * offset 0.  Measured on S3 Trio64 at a DOS prompt (vramdump): the page sat at
 * VRAM 0 (`20 07 31 07 …`) and 0x18000 was all zeros, and the screen was BLACK.
 * The base was compensating for the old EPT alias that mapped guest
 * 0xB0000-0xBFFFF straight at VRAM 0x10000-0x1FFFF; with the B window trapped on
 * both cards (cirrus_claim_bwindow / s3_claim_bwindow) that alias is gone and the
 * compensation is what breaks every text mode on this card. */
static inline UINT8 text_vram(UINT32 a, UINT32 memmask)
{
    if (!vs.memory) return 0;
    return vs.memory[a & memmask];
}

void vga_render_text(surface_t *dst, const vga_tminfo_t *tm_info)
{
    if (!dst || !dst->pixels || !vs.memory)
        return;

    vga_text_geom_t tg;
    vga_text_geometry(&tg);
    if (tg.w == 0 || tg.h == 0) return;
    if (tg.w > dst->w || tg.h > dst->h) return;  /* 수용 불가 */

    surface_set_used(dst, tg.w, tg.h);

    /* §prot-watch — 텍스트 화면에 실패 메시지가 뜨는 순간을 잡는다(약 1 초에 한 번). */
    { static UINT32 fr; if ((++fr & 63u) == 0) blkring_screen_check(vs.memory, vs.memsize); }

    const UINT32 iWidth  = tg.w;
    const UINT32 iHeight = tg.h;
    const UINT32 cellw   = tg.fontwidth;         /* dots per character clock */
    const UINT8  dwidth  = tg.dwidth;

    const UINT32 memmask  = vs.memsize ? (vs.memsize - 1u) : 0u;
    const UINT32 vmask    = cirrus_display_mask();       /* §display-wrap */

    /* ---- Palette + font maps, frame-constant ---- */
    UINT32 text_palette[16];
    for (int i = 0; i < 16; i++)
        text_palette[i] = dac_palette(tm_info->actl_palette[i]);

    UINT32 charmap_a = 0, charmap_b = 0;
    vga_text_charmap_addrs(&charmap_a, &charmap_b);
    const BOOLEAN dual_font = (charmap_a != charmap_b);
    /* §one-representation, same reasoning as text_vram(): the glyph bitmap lives
     * in plane 2 of the card's one array, and which window happens to be mapped
     * does not move it.  86Box reads the charset out of vram[] unconditionally. */

    const UINT8 blink_mode  = (tm_info->blink_flags & TEXT_BLINK_MODE)  ? 1 : 0;
    const UINT8 blink_state = (tm_info->blink_flags & TEXT_BLINK_STATE) ? 1 : 0;

    /* ---- The line state machine (svga_poll) ---- */
    const UINT32  rowcount = (UINT32)(vs.CRTC.reg[0x09] & 0x1Fu);
    const BOOLEAN linedbl  = (vs.CRTC.reg[0x09] & 0x80) ? TRUE : FALSE;
    const UINT32  row_step = cirrus_rowoffset() << 3;    /* §start-latch */
    const UINT32  cs_top   = (UINT32)(tm_info->cs_start & 0x1Fu);
    const UINT32  cs_bot   = (UINT32)(tm_info->cs_end   & 0x1Fu);
    const UINT8   cursoron = (tm_info->cs_start & 0x20) ? 0 : 1;

    /* Cursor location, in the same counter units the address counter runs in —
     * CRTC 0x0E:0x0F plus CRTC 0x0B bits 6:5, then <<2 (vid_svga.c:1647). */
    UINT32 cursoraddr = vga_cursor_addr();
    /* §edge-latch — on the raster thread, as of this frame's vertical retrace */
    (void)vga_raster_edge(VGA_EDGE_CURSOR, &cursoraddr, sizeof cursoraddr);

    UINT32 scanline    = (UINT32)tm_info->v_panning & 0x1Fu;   /* preset row scan */
    UINT32 linecountff = 0;
    UINT32 ma_backup   = (cirrus_start_latch() << 2) & vmask;
    /* cursorvisible is a RUNNING flag, not a range test: the reference sets it
     * when the row scan reaches CRTC 0x0A and clears it at CRTC 0x0B or at the
     * end of the character row, which is why a start above the end wraps the
     * cursor around the cell instead of hiding it. */
    UINT32 cursorvis = (scanline == cs_top) ? 1u : 0u;

    /* Horizontal pel pan, in DOTS.  tm_info->h_panning already carries the
     * reference's 9-dot adjustment; the 40-column clock doubles it, the same
     * doubling vga_text_geometry() applied to the cell width. */
    INT32 scroll = (INT32)tm_info->h_panning << (vs.x_dotclockdiv2 ? 1 : 0);

    for (UINT32 dl = 0; dl < iHeight; dl++) {
        /* The split restarts the counter at 0 on the line AFTER the compare,
         * and AR10 bit5 drops panning from there down. */
        if (dl == tm_info->split_line) {
            ma_backup   = 0;
            scanline    = 0;
            linecountff = 0;
            if (tm_info->split_hpanning) scroll = 0;
        }

        UINT32 *row  = dst->pixels + (UINTN)dl * dst->stride;
        UINT32  ma   = ma_backup & vmask;
        INT32   outx = -scroll;
        /* §text-fast — the address function's registers, once per line (they were
         * re-read per cell; the frame is drawn at one instant either way). */
        const UINT8   rc14 = vs.CRTC.reg[0x14], rc17 = vs.CRTC.reg[0x17];
        const BOOLEAN rpk  = (vs.cirrus.active && (vs.cirrus.sr[0x07] & 0x01)) ? TRUE : FALSE;
        const BOOLEAN s3a  = vs.s3.active ? TRUE : FALSE;
        const BOOLEAN ul_on = vs.attribute_ctrl.mode_ctrl.display_type &&
                              scanline == (UINT32)(vs.CRTC.reg[0x14] & 0x1Fu);

        while (outx < (INT32)iWidth) {
            /* §old-addr — the text fetch forks on the card exactly as the graphics
             * one does.  With force_old_addr (every S3, vid_s3.c:10950) the
             * reference reads `vram[(memaddr << 1) & vram_display_mask]` and its
             * +1 neighbour, with NO remap and NO row-scan substitution
             * (vid_svga_render.c:270-276); Cirrus and plain VGA go through
             * remap_func.  The two coincide for an ordinary text page — the
             * counter is a multiple of 4 and the word-mode remap is then just the
             * doubling — which is why this only shows up once CRTC17 bits 0/1 or a
             * start address past 128 KB enter the picture. */
            UINT32 a    = (s3a ? (ma << 1)
                               : vga_scan_remap_regs(ma, scanline, rc14, rc17, rpk)) & vmask;
            UINT8  chr  = text_vram(a,      memmask);
            UINT8  attr = text_vram(a + 1u, memmask);

            UINT32 fg = text_palette[attr & 0x0F];
            UINT32 bg;
            if (blink_mode) {
                bg = text_palette[(attr >> 4) & 0x07];
                if (!blink_state && (attr & 0x80)) fg = bg;
            } else {
                bg = text_palette[(attr >> 4) & 0x0F];
            }

            /* 512-character mode: with two DIFFERENT maps selected, attribute
             * bit 3 is a FONT selector rather than an intensity bit. */
            UINT32 fsel = (dual_font && (attr & 0x08)) ? charmap_b : charmap_a;
            UINT32 foff = fsel + ((UINT32)chr << 5) + scanline;
            /* §one-representation — the glyph bitmap is plane 2 of the one
             * array, on every card and in every mode; 86Box reads the charset
             * out of vram[] unconditionally.  The legacy arm used to read a
             * HOST-SIDE shadow (vs.vga_charmap) unless a second font was
             * selected, which is a second copy of state the guest can change
             * underneath us — and it only existed because the legacy store put
             * plane 2 somewhere else. */
            UINT8  dat  = vs.memory[((foff << 2) | 2u) & memmask];

            /* 9 dots: the last one repeats bit 0 for the line-graphics range,
             * otherwise it is background.
             *
             * §ninth-dot-is-the-character-clock — whether the cell HAS a 9th dot
             * is SR01 bit 0 (the character clock width) and nothing else.  The
             * dot-clock divider (SR01 bit 3) makes each dot twice as wide; it
             * does not remove one.  Upstream says so by having the same rule in
             * both renderers — svga_render_text_80 and svga_render_text_40 each
             * carry `if ((chr & ~0x1f) != 0xc0 || !(attrregs[0x10] & 4)) ... bg;
             * else ... (dat & 1)` under `else` of `if (seqregs[1] & 1)`, and
             * text_40 IS the divided-clock renderer.
             *
             * We gated it on `!x_dotclockdiv2`, which switches it off in exactly
             * the 40-column case that upstream serves with text_40.  Measured on
             * vgafuzz 07B: the ONLY differing pixels in the whole frame were the
             * 9th dot (doubled, so a column PAIR at cell offset 16-17) of the
             * cells in the line-graphics range — 1056 pixels, and every one of
             * them background on our side against foreground on the oracle's. */
            const UINT32 srcbits = dwidth ? (cellw >> 1) : cellw;   /* 8 or 9 */
            UINT16 fr = (UINT16)dat << 1;
            if (srcbits >= 9 && tm_info->line_graphics && ((chr & 0xE0) == 0xC0))
                fr |= (UINT16)(dat & 0x01);

            /* MDA-compatible attributes (AR10 b1): foreground 001 on background
             * 000 — 01h, 09h — underline the cell on scanline CR14[4:0] (GD5446
             * TRM 7421-7445, 6508-6509; vgastd ul_*).  The S3 books state the
             * bit and CR14 but not the attribute rule; the TRM's is the VGA one. */
            if (ul_on && (attr & 0x77) == 0x01)
                fr = 0x1FFu;

            /* The cursor swaps foreground and background for the whole cell, on
             * the scanlines the running flag covers (vid_svga_render.c:266). */
            UINT16 mask = (ma == cursoraddr && cursorvis && cursoron) ? 0x100u : 0u;

            /* §text-fast — a cell wholly on the line: no per-dot bounds test, and
             * the glyph bits read by position instead of shifted per dot.  Dot k
             * shows fr bit (8 - k), or bit (8 - k/2) with the doubled dot clock —
             * the same bits the loop below walks; foreground where the bit
             * differs from the cursor's inversion mask. */
            if (outx >= 0 && outx + (INT32)cellw <= (INT32)iWidth) {
                UINT32 *o = row + outx;
                const UINT32 bits = (UINT32)fr ^ (mask ? 0x1FFu : 0u);
                if (!dwidth) for (UINT32 k = 0; k < cellw; k++) o[k] = ((bits >> (8u - k)) & 1u) ? fg : bg;
                else         for (UINT32 k = 0; k < cellw; k++) o[k] = ((bits >> (8u - (k >> 1))) & 1u) ? fg : bg;
                ma    = (ma + 4u) & vmask;
                outx += (INT32)cellw;
                continue;
            }
            UINT32 fp = cellw;
            INT32  px = outx;
            while (fp > 0) {
                if (px >= 0 && px < (INT32)iWidth)
                    row[px] = ((fr & 0x100u) == mask) ? bg : fg;
                px++;
                if (!dwidth || (fp & 1)) fr = (UINT16)(fr << 1);
                fp--;
            }

            ma    = (ma + 4u) & vmask;
            outx += (INT32)cellw;
        }

        /* End of display line — cursor teardown, then the row advance. */
        if (scanline == cs_bot || scanline == rowcount)
            cursorvis = 0;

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

        if (scanline == cs_top)
            cursorvis = 1;
    }

    surface_dirty_mark(dst, 0, iHeight);
}

/* §vdt-mux — the attribute controller's colour output P7-P0 at one raster
 * position in an alphanumeric mode, for Input Status 1 b5-4 (AR12 b5-4 picks
 * two of the eight, DB019-B 9300-9310 · 7646-7650).  The same walk as
 * vga_render_text — address counter, row scan, line doubling — taken to one
 * cell, then the glyph bit, the colour plane enable (AR12 b3-0) and the palette
 * (AR10 b7 / AR14).  Outside the active area the output is the overscan
 * colour.  Blink phase, the cursor, split screen and pel panning are not
 * modelled (the beam position is only microsecond-exact anyway).  FALSE when the
 * attribute controller is in graphics mode. */
BOOLEAN vga_text_attr_out(UINT32 line, UINT32 dot, UINT8 *out)
{
    if (vs.attribute_ctrl.mode_ctrl.graphics_alpha || !vs.memory || !vs.memsize)
        return FALSE;
    vga_text_geom_t tg;
    vga_text_geometry(&tg);
    if (!tg.w || !tg.h) return FALSE;
    if (line >= tg.h || dot >= tg.w) { *out = vs.attribute_ctrl.overscan_color; return TRUE; }

    const UINT32 memmask  = vs.memsize - 1u;
    const UINT32 vmask    = cirrus_display_mask();
    const UINT32 rowcount = (UINT32)(vs.CRTC.reg[0x09] & 0x1Fu) + 1u;
    const UINT32 dl       = (vs.CRTC.reg[0x09] & 0x80) ? (line >> 1) : line;
    const UINT32 scan     = dl % rowcount;
    UINT32 ma = ((cirrus_start_latch() << 2) + (dl / rowcount) * (cirrus_rowoffset() << 3)
                 + (dot / tg.fontwidth) * 4u) & vmask;
    UINT32 a  = (vs.s3.active ? (ma << 1) : vga_scan_remap(ma, scan)) & vmask;
    UINT8 chr  = vs.memory[a & memmask];
    UINT8 attr = vs.memory[(a + 1u) & memmask];

    UINT32 map_a = 0, map_b = 0;
    vga_text_charmap_addrs(&map_a, &map_b);
    UINT32 fsel = (map_a != map_b && (attr & 0x08)) ? map_b : map_a;
    UINT8  dat  = vs.memory[(((fsel + ((UINT32)chr << 5) + scan) << 2) | 2u) & memmask];
    UINT32 cx   = dot % tg.fontwidth;
    if (tg.dwidth) cx >>= 1;
    UINT32 bit  = cx < 8u ? (dat >> (7u - cx)) & 1u
                : ((vs.attribute_ctrl.mode_ctrl.enable_line_graphics && (chr & 0xE0) == 0xC0)
                   ? (dat & 1u) : 0u);
    UINT8 idx = bit ? (UINT8)(attr & 0x0F)
                    : (UINT8)(vs.attribute_ctrl.mode_ctrl.blink_intensity ? (attr >> 4) & 7 : attr >> 4);
    idx &= (UINT8)(vs.attribute_ctrl.color_plane_enable & 0x0F);

    UINT8 p = vs.attribute_ctrl.palette_reg[idx];
    UINT8 c = (UINT8)(p & 0x3F);
    if (vs.attribute_ctrl.mode_ctrl.internal_palette_size)
        c = (UINT8)((c & 0x0F) | ((vs.attribute_ctrl.color_select & 0x03) << 4));
    c = (UINT8)(c | ((vs.attribute_ctrl.color_select & 0x0C) << 4));
    *out = c;
    return TRUE;
}

/* §mac-text (docs/host/DESIGN-MACRO.md §5.2) — the characters of the text page the screen shows now, row by row
 * (cols × rows bytes into chars · attrs may be NULL), for the macro engine's text triggers.  The same address walk
 * as vga_text_attr_out (start latch · row step · the CRTC address function) at row scan 0.  Read off another thread
 * without the device lock: a cell the guest is writing at that instant may come out old or new — a text trigger
 * looks again a moment later.  FALSE = not an alphanumeric mode (graphics · VBE · an SVGA mode · no VGA). */
BOOLEAN vga_text_read(UINT8 *chars, UINT8 *attrs, UINT32 cap, UINT32 *cols, UINT32 *rows)
{
    if (!chars || !cols || !rows || !vs.memory || !vs.memsize) return FALSE;
    vga_mode_info_t mi;
    vga_describe_mode(&mi);
    if (mi.kind != VGA_MODE_KIND_VGA_TXT || vs.attribute_ctrl.mode_ctrl.graphics_alpha) return FALSE;
    vga_text_geom_t tg;
    vga_text_geometry(&tg);
    UINT32 nc = tg.cols, nr = tg.rows;
    if (vs.CRTC.reg[0x09] & 0x80) nr >>= 1;                  /* line doubling — each row drawn twice */
    if (!nc || !nr || nc > 256) return FALSE;
    if (nc * nr > cap) nr = cap / nc;
    const UINT32 memmask = vs.memsize - 1u;
    const UINT32 vmask   = cirrus_display_mask();
    const UINT32 base    = cirrus_start_latch() << 2;
    const UINT32 step    = cirrus_rowoffset() << 3;
    for (UINT32 r = 0; r < nr; r++)
        for (UINT32 c = 0; c < nc; c++) {
            UINT32 ma = (base + r * step + c * 4u) & vmask;
            UINT32 a  = (vs.s3.active ? (ma << 1) : vga_scan_remap(ma, 0)) & vmask;
            chars[r * nc + c] = vs.memory[a & memmask];
            if (attrs) attrs[r * nc + c] = vs.memory[(a + 1u) & memmask];
        }
    *cols = nc; *rows = nr;
    return TRUE;
}

/* §vdt-mux — the same for a standard 16-colour planar graphics mode (AR10 b0 = 1,
 * b6 = 0): the four plane bits of the pixel under the beam form the index, then
 * the colour plane enable and the palette as in text (GD5446 TRM 4847-4859,
 * DB014-B 9233-9242, DB019-B 9301-9310; vgastd isr1_mux_gfx*).  The address is
 * the CRTC walk (start latch, row step, MSL / line doubling, 8 dots per
 * character clock) through vga_scan_remap.  The 256-colour mode 13h path too
 * (below).  FALSE for the cards' extended (packed SVGA / enhanced) modes. */
BOOLEAN vga_gfx_attr_out(UINT32 line, UINT32 dot, UINT8 *out)
{
    if (!vs.attribute_ctrl.mode_ctrl.graphics_alpha || !vs.memory || !vs.memsize)
        return FALSE;
    if (vs.cirrus.active && (vs.cirrus.sr[0x07] & 0x01)) return FALSE;    /* packed SVGA */
    if (vs.s3.active && ((vs.s3.crtc[0x3a] & 0x10) || (vs.s3.crtc[0x31] & 0x08)))
        return FALSE;                                                      /* enhanced */
    UINT32 w = ((UINT32)vs.CRTC.reg[0x01] + 1u) * 8u;
    UINT32 h = vga_vdisplay_end();
    if (!w || !h) return FALSE;
    if (line >= h || dot >= w) { *out = vs.attribute_ctrl.overscan_color; return TRUE; }

    const UINT32 memmask = vs.memsize - 1u;
    const UINT32 vmask   = cirrus_display_mask();
    const UINT32 rows    = (UINT32)(vs.CRTC.reg[0x09] & 0x1Fu) + 1u;
    const UINT32 dl      = (vs.CRTC.reg[0x09] & 0x80) ? (line >> 1) : line;
    UINT32 ma = ((cirrus_start_latch() << 2) + (dl / rows) * (cirrus_rowoffset() << 3)
                 + (dot / 8u) * 4u) & vmask;
    UINT32 a;
    if (vs.s3.active && vs.attribute_ctrl.mode_ctrl.pixel_clock_select) {
        /* the S3 256-colour scan-out counts flat (§old-addr / forcepacked in
         * vga_render_gfx.c) — only the CR17 b0/b1 row-scan substitution */
        UINT32 sl = dl % rows;
        UINT8 c17 = vs.CRTC.reg[0x17];
        a = ma & vmask;
        if (!(c17 & 0x01)) a = (a & ~0x8000u)  | ((sl & 1u) ? 0x8000u  : 0u);
        if (!(c17 & 0x02)) a = (a & ~0x10000u) | ((sl & 2u) ? 0x10000u : 0u);
        a &= vmask;
    } else
        a = vga_scan_remap(ma, dl % rows) & vmask;
    /* 256 colours (AR10 b6): pixels are clocked every other dot and «the
     * Palette registers, AR0–ARF, are bypassed» (GD5446 TRM 7388-7390) — the
     * attribute output is the pixel byte; a character clock (8 dots) spans the
     * four consecutive plane bytes. (vgastd isr1_mux_256) */
    if (vs.attribute_ctrl.mode_ctrl.pixel_clock_select) {
        *out = vs.memory[(a + ((dot & 7u) >> 1)) & memmask];
        return TRUE;
    }
    UINT32 bit = 7u - (dot & 7u);
    UINT8 idx = 0;
    for (UINT32 p = 0; p < 4; p++)
        idx |= (UINT8)(((vs.memory[(a + p) & memmask] >> bit) & 1u) << p);
    idx &= (UINT8)(vs.attribute_ctrl.color_plane_enable & 0x0F);

    UINT8 c = (UINT8)(vs.attribute_ctrl.palette_reg[idx] & 0x3F);
    if (vs.attribute_ctrl.mode_ctrl.internal_palette_size)
        c = (UINT8)((c & 0x0F) | ((vs.attribute_ctrl.color_select & 0x03) << 4));
    c = (UINT8)(c | ((vs.attribute_ctrl.color_select & 0x0C) << 4));
    *out = c;
    return TRUE;
}
