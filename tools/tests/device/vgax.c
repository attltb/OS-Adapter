/*
 * tools/tests/vgax.c
 *
 * OS Adapter Layer 2 scenario S46 — VGA register surface beyond S39
 * vgamode.  Covers four VGA behaviours:
 *
 *   CRTC mono (0x3B4/0x3B5)        — mono/color port routing
 *   4KB page / 64KB bank           — CRTC Start Address Low/High
 *   Panning / scrolling            — Preset Row Scan + Horizontal Pel Pan
 *   Graphics scanline 렌더링        — Line Compare register (split screen)
 *
 * All four are register-level tests.  Visual rendering effects (split
 * screen actually showing, panning shifting display, page flip visible)
 * are NOT verified — those require host-display capture, outside the
 * .COM scope.  This test verifies the register r/w surface that the
 * rendering paths consume.
 *
 * Phase A — CRTC mono port routing.
 *   Default state: color mode (Misc Output bit 0 = 1).  Reading 0x3B4
 *   returns 0xFF.  Toggle to mono mode (clear bit 0), verify CRTC at
 *   0x3B4/0x3B5 responds to r/w roundtrip, and that 0x3D4 reads 0xFF.
 *   Restore color mode.
 *
 * Phase B — 4KB text page support.
 *   CRTC Start Address Low (0x0D) + High (0x0C) select the page-base
 *   offset (in WORDS, so page 1 of 4KB = char offset 0x0800).  Test
 *   roundtrip.  No actual page-flip side effects checked.
 *
 * Phase C — Panning / scrolling.
 *   - CRTC Preset Row Scan (0x08) bits 0-4: vertical pixel pan within
 *     a scan line (0-31).
 *   - Attribute Controller Horizontal Pel Pan (0x13) bits 0-3: 0-15
 *     horizontal pixel shift.  Access via 0x3C0 flip-flop sequence.
 *
 * Phase D — Graphics scanline rendering (Line Compare register).
 *   CRTC Line Compare (0x18) holds bits 0-7.  Bit 8 lives in CRTC
 *   Overflow (0x07) bit 4.  Bit 9 lives in CRTC Maximum Scan Line
 *   (0x09) bit 6.  Together they specify the scanline at which the
 *   display switches from start_addr-scrolled content to fixed-from-0
 *   content (classic VGA split-screen mode).  Test r/w of all 10 bits.
 *
 * All register state is restored at phase end so DOS prompt remains
 * functional after halt_guest.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * VGA register ports
 * =====================================================================
 */

#define VGA_MISC_OUT_W      0x3C2  /* write */
#define VGA_MISC_OUT_R      0x3CC  /* read */
#define VGA_INPUT_STAT1_COL 0x3DA
#define VGA_INPUT_STAT1_MON 0x3BA

#define VGA_ATTR_PORT       0x3C0  /* index + data via flip-flop */
#define VGA_ATTR_DATA_R     0x3C1  /* data read only */

#define VGA_CRTC_IDX_COL    0x3D4
#define VGA_CRTC_DATA_COL   0x3D5
#define VGA_CRTC_IDX_MON    0x3B4
#define VGA_CRTC_DATA_MON   0x3B5

/* CRTC register indices */
#define CRTC_PRESET_ROW     0x08
#define CRTC_MAX_SCANLINE   0x09
#define CRTC_START_ADDR_HI  0x0C
#define CRTC_START_ADDR_LO  0x0D
#define CRTC_OVERFLOW       0x07
#define CRTC_LINE_COMPARE   0x18

/* Attribute Controller register indices */
#define ATTR_HORIZ_PEL_PAN  0x13

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * Helpers
 * =====================================================================
 */

static unsigned char crtc_read(unsigned int idx_port, unsigned char reg)
{
    out_byte(idx_port,        reg);
    return in_byte(idx_port + 1);
}

static void crtc_write(unsigned int idx_port, unsigned char reg, unsigned char val)
{
    out_byte(idx_port,        reg);
    out_byte(idx_port + 1,    val);
}

/* Attribute Controller access — flip-flop sequence:
 *   1. Read 0x3DA (Input Status 1) to reset flip-flop.
 *   2. Write index byte to 0x3C0.
 *   3. Write data byte to 0x3C0.
 * Read data via 0x3C1. */
static void attr_write(unsigned char idx, unsigned char val)
{
    (void)in_byte(VGA_INPUT_STAT1_COL);   /* reset flip-flop */
    out_byte(VGA_ATTR_PORT, idx);
    out_byte(VGA_ATTR_PORT, val);
}

static unsigned char attr_read(unsigned char idx)
{
    (void)in_byte(VGA_INPUT_STAT1_COL);
    out_byte(VGA_ATTR_PORT, idx);
    return in_byte(VGA_ATTR_DATA_R);
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[VGAX] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * Phase A — CRTC mono port routing
 * =====================================================================
 */

static void phase_a_crtc_mono(void)
{
    unsigned char saved_misc;
    unsigned char saved_b4_reg, saved_d4_reg;
    unsigned char r_mono_color, r_color_mono, r_mono_mono, r_color_color;

    saved_misc = in_byte(VGA_MISC_OUT_R);

    /* Start in color mode (saved_misc bit 0 = 1).  Read 0x3B5 (mono)
     * — should return 0xFF (mono path gated off). */
    r_mono_color = crtc_read(VGA_CRTC_IDX_MON, CRTC_START_ADDR_HI);
    log_tag("color_mode_mono_read"); log_str("="); log_hex8(r_mono_color);
    log_str(" "); log_pass(r_mono_color == 0xFF); log_nl();

    /* Save current 0x3D5 reg value before switching modes — we want
     * to be able to restore. */
    saved_d4_reg = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI);

    /* Switch to mono mode: clear bit 0.  Also clear bit 1 (enable_ram)?
     * No — keep enable_ram set so VRAM stays functional.  Just toggle
     * bit 0. */
    out_byte(VGA_MISC_OUT_W, (unsigned char)(saved_misc & ~0x01));

    /* Now in mono mode.  Save current 0x3B5 reg value.  Write a test
     * value, read back, restore. */
    saved_b4_reg = crtc_read(VGA_CRTC_IDX_MON, CRTC_START_ADDR_HI);
    crtc_write(VGA_CRTC_IDX_MON, CRTC_START_ADDR_HI, 0x55);
    r_mono_mono = crtc_read(VGA_CRTC_IDX_MON, CRTC_START_ADDR_HI);
    log_tag("mono_mode_mono_read"); log_str("="); log_hex8(r_mono_mono);
    log_str(" "); log_pass(r_mono_mono == 0x55); log_nl();
    crtc_write(VGA_CRTC_IDX_MON, CRTC_START_ADDR_HI, saved_b4_reg);

    /* In mono mode, reading 0x3D5 (color CRTC) should return 0xFF. */
    r_color_mono = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI);
    log_tag("mono_mode_color_read"); log_str("="); log_hex8(r_color_mono);
    log_str(" "); log_pass(r_color_mono == 0xFF); log_nl();

    /* Restore color mode + saved 0x3D5 reg (untouched, but verify). */
    out_byte(VGA_MISC_OUT_W, saved_misc);
    r_color_color = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI);
    log_tag("color_mode_color_read"); log_str("="); log_hex8(r_color_color);
    log_str(" "); log_pass(r_color_color == saved_d4_reg); log_nl();
}

/* =====================================================================
 * Phase B — 4KB page (Start Address)
 * =====================================================================
 */

static void phase_b_text_pages(void)
{
    unsigned char saved_lo, saved_hi;
    unsigned char r_lo, r_hi;

    saved_lo = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_LO);
    saved_hi = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI);

    /* Write Start Address = 0x0800 (page 1 of text-mode 4KB pages).
     * Layout: Start_Hi = 0x08, Start_Lo = 0x00. */
    crtc_write(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI, 0x08);
    crtc_write(VGA_CRTC_IDX_COL, CRTC_START_ADDR_LO, 0x00);

    r_hi = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI);
    r_lo = crtc_read(VGA_CRTC_IDX_COL, CRTC_START_ADDR_LO);

    log_tag("page1_start_hi"); log_str("="); log_hex8(r_hi);
    log_str(" "); log_pass(r_hi == 0x08); log_nl();
    log_tag("page1_start_lo"); log_str("="); log_hex8(r_lo);
    log_str(" "); log_pass(r_lo == 0x00); log_nl();

    /* Restore. */
    crtc_write(VGA_CRTC_IDX_COL, CRTC_START_ADDR_LO, saved_lo);
    crtc_write(VGA_CRTC_IDX_COL, CRTC_START_ADDR_HI, saved_hi);
}

/* =====================================================================
 * Phase C — Panning
 * =====================================================================
 */

static void phase_c_panning(void)
{
    unsigned char saved_preset, saved_pelpan;
    unsigned char r;

    /* CRTC Preset Row Scan (0x08) — vertical pel pan inside scan line.
     * Bits 0-4 are the value (0-31).  Bits 5-6 = byte panning. */
    saved_preset = crtc_read(VGA_CRTC_IDX_COL, CRTC_PRESET_ROW);
    crtc_write(VGA_CRTC_IDX_COL, CRTC_PRESET_ROW, 0x05);
    r = crtc_read(VGA_CRTC_IDX_COL, CRTC_PRESET_ROW);
    log_tag("preset_row_scan"); log_str("="); log_hex8(r);
    log_str(" "); log_pass((r & 0x1F) == 0x05); log_nl();
    crtc_write(VGA_CRTC_IDX_COL, CRTC_PRESET_ROW, saved_preset);

    /* Attribute Controller Horizontal Pel Pan (0x13).  Bits 0-3 = pan
     * value (0-15 for VGA, 0-7 for text mode 9-dot).  Access requires
     * flip-flop reset + index/data sequence. */
    saved_pelpan = attr_read(ATTR_HORIZ_PEL_PAN);
    attr_write(ATTR_HORIZ_PEL_PAN, 0x07);
    r = attr_read(ATTR_HORIZ_PEL_PAN);
    log_tag("horiz_pel_pan"); log_str("="); log_hex8(r);
    log_str(" "); log_pass((r & 0x0F) == 0x07); log_nl();
    attr_write(ATTR_HORIZ_PEL_PAN, saved_pelpan);
}

/* =====================================================================
 * Phase D — Graphics scanline (Line Compare register)
 * =====================================================================
 */

static void phase_d_line_compare(void)
{
    unsigned char saved_lc, saved_ov, saved_msl;
    unsigned char lc, ov, msl;
    unsigned int  effective_lc;

    saved_lc  = crtc_read(VGA_CRTC_IDX_COL, CRTC_LINE_COMPARE);
    saved_ov  = crtc_read(VGA_CRTC_IDX_COL, CRTC_OVERFLOW);
    saved_msl = crtc_read(VGA_CRTC_IDX_COL, CRTC_MAX_SCANLINE);

    /* Write LC = 0x3FF (max 10-bit value):
     *   bits 0-7 (= 0xFF)  → CRTC 0x18
     *   bit 8 (= 1)         → CRTC 0x07 bit 4 (OR into existing OV)
     *   bit 9 (= 1)         → CRTC 0x09 bit 6 (OR into existing MSL) */
    crtc_write(VGA_CRTC_IDX_COL, CRTC_LINE_COMPARE, 0xFF);
    crtc_write(VGA_CRTC_IDX_COL, CRTC_OVERFLOW,
        (unsigned char)((saved_ov  & ~0x10) | 0x10));
    crtc_write(VGA_CRTC_IDX_COL, CRTC_MAX_SCANLINE,
        (unsigned char)((saved_msl & ~0x40) | 0x40));

    lc  = crtc_read(VGA_CRTC_IDX_COL, CRTC_LINE_COMPARE);
    ov  = crtc_read(VGA_CRTC_IDX_COL, CRTC_OVERFLOW);
    msl = crtc_read(VGA_CRTC_IDX_COL, CRTC_MAX_SCANLINE);

    effective_lc = (unsigned int)lc
                 | ((unsigned int)(ov  & 0x10) << 4)   /* bit 8 */
                 | ((unsigned int)(msl & 0x40) << 3);  /* bit 9 */

    log_tag("line_compare_lo"); log_str("="); log_hex8(lc);
    log_str(" "); log_pass(lc == 0xFF); log_nl();
    log_tag("line_compare_ov_bit4"); log_str("="); log_dec((ov & 0x10) >> 4);
    log_str(" "); log_pass(ov & 0x10); log_nl();
    log_tag("line_compare_msl_bit6"); log_str("="); log_dec((msl & 0x40) >> 6);
    log_str(" "); log_pass(msl & 0x40); log_nl();
    log_tag("line_compare_effective"); log_str("="); log_hex16(effective_lc);
    log_str(" "); log_pass(effective_lc == 0x3FF); log_nl();

    /* Restore. */
    crtc_write(VGA_CRTC_IDX_COL, CRTC_LINE_COMPARE, saved_lc);
    crtc_write(VGA_CRTC_IDX_COL, CRTC_OVERFLOW,     saved_ov);
    crtc_write(VGA_CRTC_IDX_COL, CRTC_MAX_SCANLINE, saved_msl);
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    phase_a_crtc_mono();
    phase_b_text_pages();
    phase_c_panning();
    phase_d_line_compare();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
