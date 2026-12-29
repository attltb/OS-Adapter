/*
 * vga_regs.c — VGA register I/O port handlers.
 *
 * Implements all five VGA register groups:
 *   - Attribute Controller (0x3C0-0x3C1)
 *   - Sequencer (0x3C4-0x3C5)
 *   - Graphics Controller (0x3CE-0x3CF)
 *   - CRTC (0x3B4-0x3B5, 0x3D4-0x3D5)
 *   - DAC/PEL (0x3C6-0x3C9)
 *   - Misc Output, Input Status, Feature Control, VGA Enable
 *
 * Translated from Bochs vgacore.cc read()/write() functions.
 */

#include "guest/vga/ddc.h"
#include "tools/timer.h"      /* timer_set_interval */
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/vga/vga_raster.h"   /* §raster — band period · edge latches · scroll pair on the raster thread */
#include <stdlib.h>                 /* getenv — 진단 노브 */
#include "guest/vga/banshee.h"
#include "guest/vga/vga_state.h"
#include "config/setup_cfg.h"   /* §refresh — monitor_refresh */
#include "guest/vga/cirrus_gd54xx.h"   /* §start-latch readers */
#include "guest/vga/vga_device.h"   /* vga_card_is_s3() */
#include "guest/vga/vga_trace.h"    /* activity recorder — verifier scenarios */

#include "guest/vga/vga_fonts.h"
#include "guest/vga/render.h"   /* §vdt-mux */
#include "guest/vga_spec.h"
#include "guest/ioport.h"
#include "render/present.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "tools/debug/host_breakpoint.h"
#include "vm.h"

/* Global VGA state */
vga_state_t vs;


#if DEBUG_S3_TRACE
/* Per-index log budget for the S3 extended-CRTC read trace (config.h). */
static UINT8 s3_crtc_rd_logged[0x100];
#endif

/* DAC write counters — diagnostic for R4 Second Reality fade-phase
 * investigation.  Enabled when DBG_CLS_DAC class is on.  Each 0x3C8
 * write resets the per-burst 0x3C9 counter and emits one log line.
 * Cumulative totals tell us whether ALKU executed the three text
 * fade phases (~513 resets expected) or skipped them (~129 resets). */
static UINT32 dac_resets_total      = 0;
static UINT32 dac_data_total        = 0;
static UINT32 dac_data_since_reset  = 0;

/* Feature Control (write 3BA/3DA, read 3CA) b3.  Host-only, like the other
 * readback-only latches: vs is a serialized raw struct head, and nothing
 * renders from this bit. */
static UINT8 g_feature_ctrl;

/* GD5446 CR22: the graphics data latch the CPU's last read loaded.  The card
 * engine (cirrus_gd54xx.c, 86Box svga core) keeps its own latch for the modes
 * it owns; the legacy VGA path keeps vs.graphics_ctrl.latch. */
BOOLEAN cirrus_engine_owns_mode(void);
static UINT8 cirrus_cpu_latch(UINT32 n)
{
    return cirrus_engine_owns_mode() ? vs.gd54xx.svga.latch.b[n & 3]
                                     : vs.graphics_ctrl.latch[n & 3];
}

/* GD5446 GR17[1:0]:GR16 — the vertical line counter (TRM §8.25 11903-11918),
 * from the same raster phase 0x3DA folds. */
static UINT32 cirrus_line_counter(void)
{
    extern UINT64 g_vga_frame_tsc;
    if (!vs.vtotal_usec || !vs.vtotal_lines) return 0;
    UINT64 since = g_vga_frame_tsc ? tsc_to_us(guest_now() - g_vga_frame_tsc)
                                   : tsc_to_us(guest_now());
    UINT64 ph = since % vs.vtotal_usec;
    return (UINT32)((ph * vs.vtotal_lines) / vs.vtotal_usec) & 0x3FF;
}

/* §cl-sg — GD5446 SR18[0] Signature Generator Enable/Status (TRM 11339-11342):
 * set to 1, the SG starts on the next VSYNC, accumulates one display frame and
 * stops, forcing the bit to 0.  Kept as the guest time it reads 0 again.  The
 * signature (SR19/SR1A) is not computed — Appendix B6 of the TRM gives no
 * polynomial.  Host-only. (cl46res sg_one_frame) */
static UINT64 g_cl_sg_done;
void vga_retrace_window(UINT32 *vtotal, UINT32 *vrstart, UINT32 *vrend);
static void cirrus_sg_start(void)
{
    extern UINT64 g_vga_frame_tsc;
    UINT32 vt, vrs, vre;
    vga_retrace_window(&vt, &vrs, &vre);
    if (!vt) { g_cl_sg_done = 0; return; }
    UINT64 now = guest_now();
    UINT64 ph = (g_vga_frame_tsc ? tsc_to_us(now - g_vga_frame_tsc) : tsc_to_us(now)) % vt;
    UINT64 d  = (vrs > ph) ? vrs - ph : vt - ph + vrs;     /* to the next VSYNC */
    g_cl_sg_done = now + (d + vt) * tsc_per_us;
}
static UINT8 cirrus_sr18_read(void)
{
    UINT8 v = (UINT8)(vs.cirrus.sr[0x18] & ~0x01);
    if (g_cl_sg_done && guest_now() < g_cl_sg_done) v |= 0x01;
    return v;
}
/* §cl-ddc — SR8 DDC2B (SR8[6] = 1, TRM 10728-10805, B8): DDCDAT/DDCCLK are
 * open-collector — SR8[1]/[0] = 0 drive low, 1 releases to the pull-up — and
 * SR8[7]/[2] read the pins, wired-AND with the monitor (ddc.c).  EEPROM
 * configuration: SR8[7] reads 0 while SR8[1] = 0; with SR8[1] = 1 it is the
 * EEDI pin, which nothing drives (read as pulled up — unstated). */
static void cirrus_sr8_written(UINT8 v)
{
    if (v & 0x40) ddc_lines((v & 0x01) != 0, (v & 0x02) != 0);
    else          ddc_lines(TRUE, TRUE);
}
static UINT8 cirrus_sr8_read(void)
{
    UINT8 v = vs.cirrus.sr[0x08];
    if (v & 0x40)
        return (UINT8)((v & 0x7B) | (ddc_sda_in() ? 0x80 : 0) | (ddc_scl_in() ? 0x04 : 0));
    return (UINT8)((v & 0x7F) | ((v & 0x02) ? 0x80 : 0));
}

/* §virge-irq (vbe.c) — the ViRGE vertical-retrace interrupt latch. */
void  s3v_crtc_written(UINT8 idx);
UINT8 s3v_isr0_bit7(void);

/* §virge-locks — the ViRGE/DX register write locks (DB019-B §17 SR8 · §18 CR33
 * CR35 CR38 CR39 · §16 CR11 · AR index PAS; virgectl cases 1-3).  A locked
 * write is dropped, a partly locked one keeps the locked bits.  Reads are not
 * gated: what a locked register reads as is spec-silent (virgectl SILENT rows).
 * Both S3 parts: the Trio64 book (DB014-B) defines the same keys and locks
 * (t64rb), except that its SR8 opens SR9-SR18.  The GD5446 has its own.
 * g_vga_lock_bypass: the snapshot replay (vga_device.c vga_core_replay) writes
 * through the ports to rebuild derived state and must not meet the guest's
 * locks. */
BOOLEAN g_vga_lock_bypass;

static BOOLEAN s3v_locks(void)
{
    return vga_card_is_s3() && !g_vga_lock_bypass;
}

/* Bits of standard CRTC register idx that a port write may not change. */
static UINT8 s3v_std_crtc_lockmask(UINT8 idx)
{
    UINT8 m = 0, c35 = vs.s3.crtc[0x35];
    if (vs.CRTC.write_protect) {        /* CR11 b7: CR0-7 except CR7 b4 */
        if (idx < 7) m = 0xFF;
        else if (idx == 7)              /* CR33 b1 frees CR7 b1/b6 (VDE) */
            m = (vs.s3.crtc[0x33] & 0x02) ? 0xAD : 0xEF;
    }
    if (c35 & 0x10) {                   /* CR35 b4 LOCK VTMG */
        switch (idx) {
        case 0x06: case 0x10: case 0x15: case 0x16: m = 0xFF; break;
        case 0x07: m |= 0xAD; break;    /* bits 7,5,3,2,0 */
        case 0x09: m |= 0x20; break;
        case 0x11: m |= 0x0F; break;
        }
    }
    if (c35 & 0x20) {                   /* CR35 b5 LOCK HTMG */
        if (idx <= 0x05) m = 0xFF;
        else if (idx == 0x17) m |= 0x04;
    }
    return m;
}

/* Extended CRTC keys.  CR38 = 01xx10xx opens CR2D-CR3F, CR39 = 101xxxxx opens
 * CR40-CRFF, and only CR39 = A5 lets CR36 b7-2, CR37 and CR68 be written.  The
 * spec's range tables say CR30-CR3C / CR40-CR6D where the register pages say
 * CR2D-CR3F / CR40-CRFF; the register pages are used (virgectl judges only
 * the indices both agree on).  FALSE = drop; *value may be narrowed. */
static BOOLEAN s3v_ext_crtc_write_ok(UINT8 idx, UINT8 *value)
{
    BOOLEAN k1 = (vs.s3.crtc[0x38] & 0xCC) == 0x48;
    BOOLEAN k2 = (vs.s3.crtc[0x39] & 0xE0) == 0xA0;
    BOOLEAN a5 = vs.s3.crtc[0x39] == 0xA5;
    if (idx == 0x38 || idx == 0x39) return TRUE;
    if (idx >= 0x2D && idx <= 0x3F) {
        if (!k1) return FALSE;
        if (idx == 0x37 && !a5) return FALSE;
        /* CR36: «Bits 1-0 are read only.  The other bits can be written only
         * after 0A5H is written to CR39» (DB019-B / DB014-B 9946). */
        if (idx == 0x36)
            *value = a5 ? (UINT8)((*value & 0xFC) | (vs.s3.crtc[0x36] & 0x03))
                        : vs.s3.crtc[0x36];
        return TRUE;
    }
    if (idx >= 0x40) {
        if (!k2) return FALSE;
        return idx != 0x68 || a5;
    }
    return TRUE;                        /* CR19-CR2C are behind no key */
}

/* §virge-dclk — the DCLK PLL is a LOADED register, not SR12/SR13 themselves
 * (DB019-B SR12/SR13/SR15 · 3C2 b3-2).  Writing SR12/SR13 changes nothing until
 * a load: SR15 b5 (immediate) or SR15 b1 (enabled; with 3C2 b3-2 = 11 it
 * follows every write).  3C2 = 00/01 with SR15 b1 = 1 places the 25.175 /
 * 28.322 MHz PLL values in SR12/SR13 (7541 makes that conditional on b1, 9802
 * does not — the conditional reading is used).  The preset values themselves
 * are spec-silent: 61/28 is what the 86c375 VBIOS programs for 25.175 MHz
 * (docs/ref/vbios/s3virge-vbios-regdump.log, mode 0100), 64/5D is the nearest
 * pair for 28.322 MHz under the same formula (28.34).  Host-only state (vs is
 * a raw snapshot head); a restore takes SR12/SR13 as loaded. */
static UINT8 s3v_dclk12 = 0x61, s3v_dclk13 = 0x28;
static void calculate_retrace_timing(const char *why);

static void s3v_dclk_load(void)
{
    s3v_dclk12 = vs.s3.seq[0x12];
    s3v_dclk13 = vs.s3.seq[0x13];
    calculate_retrace_timing("s3v_dclk_load");
}

void s3v_dclk_snap_loaded(void)
{
    s3v_dclk12 = vs.s3.seq[0x12];
    s3v_dclk13 = vs.s3.seq[0x13];
}

static BOOLEAN s3v_dclk_follows(void)   /* SR15 b1 with 3C2 b3-2 = 11 */
{
    return (vs.s3.seq[0x15] & 0x02) && vs.misc_output.clock_select == 3;
}

/* 0x3DA (Input Status 1) read counter.  Reported as a per-bank-switch delta
 * (vbe.c `d3da=`) to show whether a workload polls retrace and interleaves it
 * with Cirrus banking (GEOM-gated diagnostic — measured 2026-07 that the
 * Win3.1 drag path never polls retrace), and read by §mouse-auto (i8042.c)
 * through vga_stat1_reads() to tell whether moving the mouse makes the guest
 * wait for retrace. */
UINT32 g_dbg_3da_reads = 0;
UINT32 vga_stat1_reads(void) { return __atomic_load_n(&g_dbg_3da_reads, __ATOMIC_RELAXED); }

/* ================================================================== */
/* Retrace timing                                                      */
/* ================================================================== */

/*
 * Simplified retrace timing calculation from Bochs.
 * Uses CRTC registers to compute horizontal/vertical retrace periods.
 */
/* §one reader — "is the screen alphanumeric?".
 *
 * TWO bits say so and both must be clear: GR06 bit 0 (memory map / graphics
 * enable) and AR10 bit 0 (attribute mode control).  We were reading only the
 * first, so a class that cleared GR06 bit 0 while the attribute controller was
 * still in graphics put us into the character generator and 86Box into the
 * 4bpp renderer — vgacase 45 measured that as 92% of the picture differing.
 * The reference applies the pair everywhere it decides a render
 * (vid_svga.c: `!(gdcreg[6] & 1) && !(attrregs[0x10] & 1)`, six sites), and
 * the same pair also decides the 9-dot character clock.
 *
 * One function because the last time this project had one rule in three places
 * the fix went into two of them and the screen did not move (vga_vdisplay_end,
 * below, is here for the same reason). */
BOOLEAN vga_alphanumeric(void)
{
    return !vs.graphics_ctrl.graphics_alpha
        && !vs.attribute_ctrl.mode_ctrl.graphics_alpha;
}

/* Scanlines the CRT actually paints (vga_state.h §one reader).
 *
 * vertical_display_end is where the CRTC would STOP if nothing interrupted it,
 * and the render paths used it as the height directly.  Hardware stops earlier
 * whenever the vertical retrace or the vertical blank begins first: the field
 * is over, and the lines past that point are never scanned no matter what the
 * display-end register says.
 *
 * Not hypothetical, and not a corner: vgamset stream 0A is a recorded BIOS mode
 * set whose CRTC ends with retrace start (CR10 + CR07 overflow) at 260 while
 * display end says 400.  The oracle shows 260 lines; we showed 400, which is a
 * quarter more picture than the CRT ever paints.  86Box gets the blank case
 * from an explicit clamp (vid_svga.c: `if (vblankstart < dispend) dispend =
 * vblankstart`) and the retrace case emergently, because its scan loop ends the
 * field at vsyncstart.  Both are the same rule, so both live here.
 *
 * The three overflow decodes differ per field and are easy to transpose —
 * display end takes CR07 bits 1 and 6, retrace start bits 2 and 7, blank start
 * bit 3 plus CR09 bit 5. */
/* Is the card scanning interlaced? (vga_state.h §one reader)
 *
 * The bit is per-card — Cirrus CR1A bit0 (86Box gd54xx_recalctimings:
 * `svga->interlace = svga->crtc[0x1a] & 0x01`), S3 CR42 bit5
 * (`svga->interlace = svga->crtc[0x42] & 0x20`) — and the generic path leaves
 * it clear (vid_svga.c:843 `svga->interlace = 0`, before the card hook runs).
 * So the DEFINITION belongs to the card and the CONSEQUENCE does not: whatever
 * the bit is called, the CRTC then carries one field's timings and the frame is
 * twice as tall.
 *
 * That split is exactly what went wrong.  The reference applies the
 * consequence in the SHARED scan loop — `svga->displine++` a second time per
 * drawn line when interlaced (vid_svga.c:1490), so `lastline` and therefore the
 * published height double for EVERY renderer — while we had written it into
 * individual geometry functions: the S3 path (vbe_render.c) and the Cirrus
 * PACKED path (cirrus_geom) each carried their own copy, and the legacy path
 * that serves 16-colour planar and text carried none.
 *
 * Measured 2026-07-29: Win3.1 with the Cirrus driver at 1280x1024x16 (native
 * mode 0x6c) scanned out 1280x512 — the bottom half of the desktop simply
 * absent — while 86Box drew all 1024 lines.  Nothing was wrong with the pixels
 * or the pitch; the raster was half as tall because the one path without a copy
 * of the rule was the one path nobody had run at that resolution. */
BOOLEAN vga_interlace(void)
{
    if (vs.s3.active)
        /* The S3 has no text clause — 86Box vid_s3_virge.c:868 assigns
         * `svga->interlace = svga->crtc[0x42] & 0x20` and stops there. */
        return (vs.s3.crtc[0x42] & 0x20) ? TRUE : FALSE;
    if (!vs.cirrus.active)
        return FALSE;

    BOOLEAN il = (vs.CRTC.reg[0x1a] & 0x01) ? TRUE : FALSE;

    /* ★A TEXT MODE IGNORES THE BIT.  86Box vid_cl54xx.c:1896-1899, right after
     * the assignment:
     *
     *     if (!svga->scrblank && svga->attr_palette_enable)
     *         if (!(gdcreg[6] & 1) && !(attrregs[0x10] & 1))  // text
     *             svga->interlace = 0;
     *
     * Left out of the first version of this function, and the 500-case
     * differential fuzz found it in one cycle: rows 196 and 1BF — both
     * `base=text80x25`, both with CR1A bit0 standing from an earlier case —
     * changed CRC against the oracle, one toward it and one away.  A rule that
     * helps one row and hurts another is a rule applied in the wrong place, and
     * the missing clause was the difference.
     *
     * The two guards are the reference's, not decoration: a blanked screen or a
     * disabled attribute palette means the card is not in a state where "is
     * this text?" is answerable, so the CRTC bit stands as written. */
    if (il && !(vs.sequencer.reg1 & 0x20)   /* scrblank = SR01 bit5 (vid_svga.c:329) */
        && vs.attribute_ctrl.video_enabled  /* attr_palette_enable = AR index bit5 */
        && vga_alphanumeric())              /* §one reader — GR06 b0 AND AR10 b0 */
        il = FALSE;
    return il;
}

/* §one reader — THE SPLIT-SCREEN COMPARE LINE, with the card's override.
 *
 * The generic CRTC builds a 10-bit compare out of CR18 + CR07[4] + CR09[6], and
 * every renderer restarts the address counter on the line after it.  The S3 then
 * OVERRIDES that: 86Box vid_s3.c s3_recalctimings, immediately after assembling
 * the same value,
 *
 *     svga->split++;
 *     if (s3->accel.advfunc_cntl & 0x01)
 *         svga->split = 0x7fff;
 *
 * ADVFUNC_CNTL bit 0 (port 0x4AE8) is the enhanced-mode enable, and with it set
 * the card simply does not split.  0x7fff is the reference's own sentinel — a
 * compare no raster reaches — so it is used verbatim rather than inventing a
 * boolean the callers would each have to interpret.
 *
 * Measured 2026-07-31, Win3.1-KR + the S3 OEM driver at 1600x1200x8: our frame
 * carried a SECOND copy of the desktop at rows 816..1151 that 86Box drew as flat
 * background.  A 4 MB VRAM dump off both axes differed in 0.00% of the visible
 * region — the phantom band was one uniform byte (0xf7) on BOTH sides — so the
 * pixels were never the problem; the address generator was.  line_compare read
 * 767 and ADVFUNC_CNTL read 0x03, so we restarted at row 768 and redrew the
 * framebuffer from the top: the window at rows 48..383 landed at 816..1151,
 * which is the differing box to the pixel.
 *
 * ★Why only that one mode, and why the other thirteen are not evidence of
 * anything: a split is invisible unless the raster is TALLER than it.  1024x768
 * compares at 767 and 1280x1024 at 1023 — each its own last line — so both
 * matched the oracle exactly while carrying the identical defect.  1600x1200 is
 * the only mode of the fourteen whose height clears its compare.
 *
 * Known remaining gap, deliberately not added: the S3 also extends the compare
 * to 11 bits with CR5E[6] (86Box `if (crtc[0x5e] & 0x40) split |= 0x400`), and
 * our CRTC masks (0x2FF/0x1FF/0x300) stop at 10.  Every mode measured here left
 * CR5E at 0x00, so implementing it would be widening a field on no evidence
 * about what writes it. */
/* §crtc-ext — the S3's EXTENDED VERTICAL OVERFLOW (CR5E) and EXTENDED
 * HORIZONTAL OVERFLOW (CR5D bit 0), as one table with one reader per field.
 *
 * The standard VGA CRTC carries these counters in 8 bits plus a handful of
 * overflow bits in CR07/CR09, which tops out around 1024 lines and 256
 * character clocks.  Every S3 mode past that width or height puts the missing
 * high bit here instead, and a card that ignores CR5D/CR5E reads a mode set
 * for 1600x1200 as a mode set for something absurd: measured on this driver,
 * CR00=0x01 with CR5D=0x01 is htotal 262, and we read 6.  The whole guest raster
 * follows from those counters — vtotal_usec, and therefore the retrace bit
 * 0x3DA hands the guest — so ignoring them does not merely mis-size the picture,
 * it hands the guest a raster running 43.7x fast.
 *
 * One block, all six fields (86Box vid_s3.c:3775-3796, `chip >= S3_86C928`;
 * both S3 variants we emulate are past that).  They are implemented together
 * on purpose: this defect class is exactly what a half-applied overflow rule
 * produces, and the register that carries htotal's high bit carries the other
 * five too. */
/* The Voodoo3 carries the same high bits in CR1A / CR1B; banshee.c hands them over in
 * this layout, so the decodes below read one table for both cards. */
static UINT8 s3_crtc_ext(UINT8 idx)
{
    if (vga_card_is_banshee()) return idx == 0x5D ? banshee_ovf_h() : idx == 0x5E ? banshee_ovf_v() : 0u;
    return vga_card_is_s3() ? vs.s3.crtc[idx] : 0u;
}

/* §blank-active — blanking that reaches INTO the active display.
 *
 * BLANK forces the pixel output to zero (DB019-B Table 4-6; the same rule on
 * every VGA).  The renderers only draw the display area and the border, so a
 * blank interval that starts before display end, or runs past a total back into
 * the next line/frame, was drawn as picture (both we and 86Box; virgescn/t64scn
 * hb_base/vb_base).  This answers, per display character column and per display
 * line, whether the blank covers it.
 *
 * Start = CR02 (+CR5D b2 = bit 8 on both S3 parts) / CR15 (+CR07 b3, CR09 b5,
 * S3 CR5E b2).  End = the first counter value past the start whose low bits
 * equal the end field: horizontal CR03[4:0] + CR05[7] (6 bits), vertical CR16
 * (8 bits).  The counters wrap at their totals and the compare sees the
 * WRAPPED value (the Trio64 real ROM's 1024x768: vertical start 384, end 00h,
 * total 409 — an unwrapped compare ran the blank a whole frame on and covered
 * the top of the Win95 desktop).
 *
 * Per card:
 *   ViRGE CR5D b3: the register page calls it end bit 6, Table 14-1 (5680-5681)
 *     «extended by 64 DCLKs»; as a 7th compare bit every real-ROM mode (b3 = 0)
 *     would blank past htotal — left unmodelled (virgescn cr5d_b3_ehb6 SILENT).
 *   Trio64 CR5D b3: «BLANK pulse extended by 64 DCLKs» (DB014-B 10904-10906) —
 *     8 more characters at 8 dots/char (t64scn cr5d_b3_ext64).
 *   GD5446 CR1B[5] «Blanking Control»: when set, «the DAC Blanking is controlled
 *     by display enable» and the CRTC blank only drives OVRW# (TRM 8.32) — the
 *     same rule as the S3 CR33 b5 below, so nothing inside the active area
 *     blanks.  The real ROM's SVGA modes all set CR1B=22h.  Without this, the
 *     ROM's 1152x864x8 (mode 7Ch: hblank 72→55 past htotal 93, vblank 864→159
 *     past vtotal 911) blanked columns 0-55 and lines 0-158 of the Win3.1
 *     desktop — the picture showed only its lower-right corner.
 *   GD5446 CR1A[5:4]/[7:6] (blank-end overflow, gated by CR1B[5]/[7]) are not
 *     read: the TRM says they serve «when … the blank counters control OVRW#»
 *     (overlay timing), and the real ROM's SVGA modes set CR1B=22h with CR1A=00
 *     — read as a 10-bit compare they blank most of the screen (measured).
 * The horizontal blank takes effect one character after the counter reaches
 * the start: the Trio64 real ROM's 1024x768 programs CR02 = display end - 1 and
 * its last column is visible on the hardware.  The exact edge is spec-silent
 * (the suites judge with a 4-character margin).
 * Returns 0 when the geometry does not fit the caller's arrays. */
UINT32 vga_blank_active(UINT8 *col, UINT32 ncol, UINT8 *row, UINT32 nrow,
                        UINT32 *out_hdisp, UINT32 *out_vdisp)
{
    const UINT8 *r = vs.CRTC.reg;
    BOOLEAN s3   = vga_card_is_s3();
    BOOLEAN trio = s3 && vga_s3_is_trio64();
    UINT8 c5d = s3_crtc_ext(0x5D), c5e = s3_crtc_ext(0x5E);
    *out_hdisp = 0; *out_vdisp = 0;
    /* A DISPI mode scans out without the VGA CRTC (QEMU vbe: its own geometry) — the rule vga_display_blanked
     * already applies.  bochs-display never programs a CRTC at all: all-zero timings read as «column 0 is in
     * blank», and with one column that was the whole screen (§v2). */
    if (vs.vbe.enabled && vs.vbe.bpp != 4) return 0;
    if (vga_paravirt_scanout()) return 0;        /* §v2 virtio-vga */

    UINT32 htot  = ((UINT32)r[0x00] | ((c5d & 0x01) ? 0x100u : 0u)) + 5u;
    UINT32 hdisp = ((UINT32)r[0x01] | ((c5d & 0x02) ? 0x100u : 0u)) + 1u;
    UINT32 hbs   = (UINT32)r[0x02] | ((c5d & 0x04) ? 0x100u : 0u);
    UINT32 hend  = ((UINT32)r[0x03] & 0x1Fu) | (((UINT32)r[0x05] & 0x80u) >> 2);
    UINT32 hext  = (trio && (c5d & 0x08)) ? 64u / vga_dots_per_clock() : 0u;

    UINT32 vtot  = ((UINT32)r[0x06] | (((UINT32)r[0x07] & 0x01u) << 8)
                  | (((UINT32)r[0x07] & 0x20u) << 4) | ((c5e & 0x01) ? 0x400u : 0u)) + 2u;
    UINT32 vdisp = ((UINT32)r[0x12] | (((UINT32)r[0x07] & 0x02u) << 7)
                  | (((UINT32)r[0x07] & 0x40u) << 3) | ((c5e & 0x02) ? 0x400u : 0u)) + 1u;
    UINT32 vbs   = (UINT32)r[0x15] | (((UINT32)r[0x07] & 0x08u) << 5)
                 | (((UINT32)r[0x09] & 0x20u) << 4) | ((c5e & 0x04) ? 0x400u : 0u);
    UINT32 vend  = (UINT32)r[0x16];

    *out_hdisp = hdisp; *out_vdisp = vdisp;
    if (hdisp > ncol || vdisp > nrow || hdisp > htot || vdisp > vtot) return 0;
    for (UINT32 i = 0; i < hdisp; i++) col[i] = 0;
    for (UINT32 i = 0; i < vdisp; i++) row[i] = 0;
    /* S3 CR33 b5 BDR SEL: «BLANK is active during entire display inactive
     * period (no border)» — CR2/CR3 (and the vertical pair) no longer define it,
     * so nothing inside the active area blanks (DB014-B 9809-9811 · DB019-B;
     * t64res cr33_b5).  The border is painted black (vga_device.c). */
    if (s3 && (vs.s3.crtc[0x33] & 0x20)) return 1;
    /* GD5446 CR1B b5 Blanking Control — the same: DAC blank follows display
     * enable, the CRTC blank goes to OVRW# only (TRM 8.32).  The border is
     * painted black (vga_device.c). */
    if (vs.cirrus.active && (r[0x1B] & 0x20)) return 1;
    /* Voodoo3 video processor on: «no overscan and relying on display end to blank» —
     * 86Box banshee_recalctimings sets vblankstart = dispend and takes hblank from the
     * display end, so nothing inside the active area blanks (the last line of a 768-line
     * desktop whose CR15 is 767 was painted black). */
    if (banshee_vidproc_on()) return 1;

    /* a start the counter never reaches (>= total) never asserts BLANK */
    /* §hblank-start-cmp — the end compare starts AT the start character (86Box
     * svga_recalctimings hblank_sub loop: `dot = hblankstart`, tested before the
     * first increment).  It used to start one character later, so a start whose
     * low bits already equal the end ran a whole 64-character lap: the Trio64
     * Win98 driver's 1024x768 hi-colour (CR02 00 + CR5D b2 = 256, CR03 00, CR05
     * 0f, htotal 317) then wrapped past the total and blanked display column 0 —
     * a 4 px black strip at the left that 86Box does not have (its hdisp stays
     * 1024: hblank_sub = 0).  The edge is spec-silent (above), so the oracle's
     * rule stands.  Counter value c blanks display column c + 1 (the one-
     * character delay); the columns blanked for every other start are unchanged.
     * §hblank-wrap — past the total (the next line's left side):
     *   · the delay does not carry over: a blank that ends exactly at the total (real ROM 800x600x8: start 99, end 0,
     *     total 128) blanks no column — it used to blank column 0.  86Box hblank_sub = 0 there too.
     *   · the +64 DCLK of CR5D b3 stops at the line's end.  The real ROM sets b3 for 800x600x32 (mode 0115h: start 100,
     *     end 128, total 132) — running the 8 characters on into the next line covered the left 40 px of the Win98
     *     desktop.  The databook does not say; a mode the card ships with is taken as visible.  (86Box compares b3 as
     *     end bit 6 here and gets hblank_sub 64 for this mode — not followed.) */
    if (hbs < htot) {
        UINT32 c = hbs, n = 0, extra = 0;
        BOOLEAN ended = FALSE;
        for (; n < htot; c++, n++) {
            if (!ended && ((c % htot) & 0x3Fu) == hend) {
                if (!hext) break;
                ended = TRUE; extra = hext;
            }
            if (ended) { if (extra == 0 || c == htot) break; extra--; }
            UINT32 p = c >= htot ? c - htot : c + 1u;   /* §hblank-wrap */
            if (p < hdisp) col[p] = 1;
        }
    }
    /* §vblank-start — the register holds the line at which BLANK becomes active MINUS ONE (DB014-B · DB019-B CR15; 86Box
     * `vblankstart++`), so the first blanked line is vbs + 1.  Line vbs used to be blanked too: a mode whose CR15 is the last
     * displayed line (Trio64 800x600 · Win 3.1 supervga.drv: CR15 = 599) lost its bottom line to black. */
    if (vbs < vtot)
        for (UINT32 k = vbs + 1u, n = 0; n < vtot; k++, n++) {
            UINT32 p = k % vtot;
            if ((p & 0xFFu) == vend) break;
            if (p < vdisp) row[p] = 1;
        }
    return 1;
}

/* §border-edge — the overscan (border) widths, in raster pixels of a frame whose active image is aw x ah.
 *
 * The border is the visible-but-not-active part of the scan: from the end of BLANK to display start, and from display end to
 * the start of BLANK.  BLANK starts one count AFTER its start register (vertical: DB014-B 8436 · DB019-B 8541 «line - 1») and
 * still covers the count that matches its end register (Voodoo3 spec 1894: end = start line - 1 + width); 86Box
 * svga_recalctimings has the same four edges.  Without the two ones the picture sat one line low and one character right in its
 * border: 640x480 came out 16/0 dots and 9/7 lines instead of 8/8 and 8/8 (vgabord).
 *
 * Asked per frame, not stored by the retrace retune: CR15/CR16 do not retune, so a border moved by them alone stayed old, and a
 * character's width is not known there (the 40-column modes double every dot: 0Dh had half its border).  Scaling by the image
 * the renderer produced covers 8/9/16 dots, double scan and interlace alike.  Degenerate programming (blank before display end,
 * as a mode set walks the registers) clamps to zero. */
void vga_border_geometry(UINT32 aw, UINT32 ah, UINT32 *l, UINT32 *r, UINT32 *t, UINT32 *b)
{
    const UINT8 *c = vs.CRTC.reg;
    UINT8 c5d = s3_crtc_ext(0x5D), c5e = s3_crtc_ext(0x5E);
    *l = *r = *t = *b = 0;
    if (c[0x00] == 0 || c[0x06] == 0) return;                       /* CRTC not programmed */
    if ((vs.vbe.enabled && vs.vbe.bpp != 4) || vga_paravirt_scanout()) return;   /* no CRTC scan-out (vga_blank_active) */

    UINT32 htot  = ((UINT32)c[0x00] | ((c5d & 0x01) ? 0x100u : 0u)) + 5u;
    UINT32 hdisp = ((UINT32)c[0x01] | ((c5d & 0x02) ? 0x100u : 0u)) + 1u;
    UINT32 hbs   = (UINT32)c[0x02] | ((c5d & 0x04) ? 0x100u : 0u);
    UINT32 hbe   = ((UINT32)c[0x03] & 0x1Fu) | (((UINT32)c[0x05] & 0x80u) >> 2);
    hbe = hbs + ((hbe - hbs) & 0x3Fu)
        + ((vga_card_is_s3() && vga_s3_is_trio64() && (c5d & 0x08)) ? 64u / vga_dots_per_clock() : 0u);

    UINT32 vtot  = ((UINT32)c[0x06] | (((UINT32)c[0x07] & 0x01u) << 8)
                  | (((UINT32)c[0x07] & 0x20u) << 4) | ((c5e & 0x01) ? 0x400u : 0u)) + 2u;
    UINT32 vdisp = (vs.vertical_display_end | ((c5e & 0x02) ? 0x400u : 0u)) + 1u;
    UINT32 vbs   = (UINT32)c[0x15] | (((UINT32)c[0x07] & 0x08u) << 5)
                 | (((UINT32)c[0x09] & 0x20u) << 4) | ((c5e & 0x04) ? 0x400u : 0u);
    UINT32 vbe   = vbs + 2u + (((UINT32)c[0x16] - vbs - 2u) & 0x7Fu);   /* first match past the first blank line */

    if (hbs + 1u > hdisp) *r = (hbs + 1u - hdisp) * aw / hdisp;
    if (htot > hbe + 1u)  *l = (htot - hbe - 1u) * aw / hdisp;
    if (vbs + 1u > vdisp) *b = (vbs + 1u - vdisp) * ah / vdisp;
    if (vtot > vbe + 1u)  *t = (vtot - vbe - 1u) * ah / vdisp;
}

UINT32 vga_line_compare(void)
{
    if (vs.s3.active && (vs.s3.accel.advfunc_cntl & 0x01))
        return 0x7FFFu;
    /* §crtc-ext — split bit 10 (CR5E bit 6).  Our CRTC masks stop at 10 bits;
     * this is the eleventh, and it is what a >1024-line split needs. */
    return vs.line_compare | ((s3_crtc_ext(0x5E) & 0x40) ? 0x400u : 0u);
}

/*
 * The DISPLAY line at which the split takes effect (vga_state.h §one reader).
 *
 * ★THE COMPARE IS AGAINST A FIELD LINE, AND OUR LINE INDEX IS NOT ONE.  The
 * reference counts two different things and only one of them doubles under
 * interlace: `svga->vc` steps once per drawn scanline and is what the split is
 * tested against (vid_svga.c:1584-1587 `svga->vc++; if (svga->vc ==
 * svga->split)`), while `svga->displine` is the one incremented a SECOND time
 * per line when interlaced (vid_svga.c:1490).  So the split lives in field
 * lines, alongside `dispend`, and never fires beyond the field.
 *
 * Our renderers walk the DOUBLED height — vga_vdisplay_end() applies the
 * interlace consequence for every path — so comparing that index against the
 * raw compare value tests two different units, and the error only shows up when
 * the split sits between the field height and twice it.
 *
 * MEASURED 2026-08-02, Win3.1-KR on ViRGE at 1600x1200x8: the driver programs
 * CR18=0xFF, CR07=0xE0 (bit 4 clear), CR09=0x60 (bit 6 set), CR5E=0x00, i.e.
 * split = 0x2FF + 1 = 768.  86Box computes the same 768 and never reaches it —
 * its dispend is 600, because this mode is interlaced (CR42 bit 5).  We reached
 * it at display line 768 and restarted the address counter there, so the bottom
 * 432 lines were a PIXEL-EXACT copy of the top 432.  That is the duplicated
 * Program Manager the screenshot shows; the oracle's frame has no such repeat.
 *
 * Returned in display lines so the caller compares like with like.  The
 * "disabled" case (S3 ADVFUNC_CNTL bit 0 forces 0x7FFF) stays far above any
 * height after scaling, and is returned as an explicit sentinel rather than
 * allowed to wrap — a truncated 0x10000 would read as line 0 and split EVERY
 * frame at the top.
 */
UINT32 vga_split_display_line(void)
{
    UINT32 lc = vga_line_compare();
    if (lc >= 0x7FFFu) return 0xFFFFFFFFu;      /* split disabled */
    lc += 1u;
    return vga_interlace() ? (lc << 1) : lc;
}

UINT32 vga_vdisplay_end(void)
{
    UINT8  c5e = s3_crtc_ext(0x5E);

    UINT32 vde = (vs.vertical_display_end | ((c5e & 0x02) ? 0x400u : 0u)) + 1;

    UINT32 vrs = (UINT32)vs.CRTC.reg[0x10]
               | (((UINT32)vs.CRTC.reg[0x07] & 0x04) << 6)
               | (((UINT32)vs.CRTC.reg[0x07] & 0x80) << 2)
               | ((c5e & 0x10) ? 0x400u : 0u);
    vrs++;

    /* ★The blank start does NOT end the display (it used to, as 86Box's
     * `dispend` does).  BLANK and display-enable are separate signals: the line
     * counter keeps going and the lines after the blank's end show picture
     * again (DB019-B Table 4-6; §blank-active paints the blanked ones).  Ending
     * the field at the blank start left those lines undrawn — stale buffer
     * content (virgescn vb_base).  The retrace start still ends it: the raster
     * closes the frame there. */
    if (vrs < vde) vde = vrs;

    /* Interlace doubles the frame, and it does so AFTER the clamp: retrace and
     * blank start are programmed in the same field units the display end is, so
     * the shortening happens within the field and the doubling applies to what
     * survives it. */
    if (vga_interlace()) vde <<= 1;

    /* A mode set walks the CRTC one register at a time, so a caller can land
     * mid-sequence on a chain that says "the field ended before it began".
     * Report one line rather than zero: zero propagates into divisions and
     * surface sizing, and a degenerate frame is still a frame. */
    return vde ? vde : 1;
}

/* Dots one character clock emits (vga_state.h §one reader).
 *
 * The reference has ONE rule for this and applies it before anything mode- or
 * card-specific runs (86Box svga_recalctimings, vid_svga.c:832-843):
 *
 *     text     : SR01 bit3 ? (SR01 bit0 ? 16 : 18) : (SR01 bit0 ? 8 : 9)
 *     graphics : SR01 bit3 ? 16 : 8
 *
 * where "text" is BOTH GR06 bit0 and AR10 bit0 clear — either one set makes it
 * graphics.  SR01 bit0 is the 8/9-dot character clock and bit3 halves the dot
 * clock, which paints every dot twice and so doubles the raster.
 *
 * We had this term three times and none of them was the rule: the legacy path
 * hardcoded 8 and doubled only inside two special-cased branches
 * (vga_render_gfx.c determine_screen_dimensions), the Cirrus/VBE path had
 * 8-or-16 with no 9-dot case (vbe_render.c), and only the text path was right.
 * Measured on the 500-case differential fuzz: 69 `dims` rows, of which 45 were
 * the reference reporting exactly TWICE our width (the missing bit3 doubling)
 * and 18 were 720 against our 640 (80 clocks of 9 dots against 8 — states the
 * reference still counts as text because both alpha bits are clear, while our
 * Cirrus packed path had already stopped asking).
 *
 * Height is not here: that is vga_vdisplay_end(), for the same one-reader
 * reason. */
UINT32 vga_dots_per_clock(void)
{
    BOOLEAN text = !vs.graphics_ctrl.graphics_alpha
                && !vs.attribute_ctrl.mode_ctrl.graphics_alpha;
    UINT32 dots = (text && !(vs.sequencer.reg1 & 0x01)) ? 9u : 8u;
    if (vs.sequencer.reg1 & 0x08) dots <<= 1;
    return dots;
}

/* §one reader — the DOT CLOCK, in Hz.
 *
 * MISC bits 3:2 pick the clock source.  Sources 0 and 1 are the two crystals
 * every VGA has (25.175 / 28.322 MHz) and those two numbers are REAL hardware,
 * which is why every standard-VGA mode has always timed correctly: 720x400 text
 * comes out at 70 Hz and 640x480 at 60 Hz because that is what those crystals
 * produce.  Source 3 does not name a crystal — it means "take the frequency the
 * PROGRAMMABLE PLL was loaded with".  We answered 25.175 MHz there too, so every
 * SVGA mode ran at a fabricated rate, and because a real SVGA dot clock rises
 * with the resolution the error grew with it (measured on this driver:
 * 1152x864 wanted 80.54 MHz = 3.20x, 1024x768i wanted 44.74 MHz = 1.78x).
 *
 * That is not a rendering detail.  vs.vtotal_usec and its siblings computed
 * below are what the 0x3DA Input Status 1 register reports to the GUEST, so a
 * wrong clock hands the guest a wrong raster: measured, the S3 driver's
 * per-cursor-move retrace wait in interlaced modes stretched 11.63 ms -> 20.67 ms
 * and the guest spent over half its instruction budget spinning on 0x3DA.
 *
 * Card-specific by construction (the PLL is an S3 register file, and the two S3
 * generations do not decode it identically), so the branch lives here at the top
 * and the standard-VGA answer below is untouched for every other card. */
/* §hicolor-clock — a hicolour DAC eats TWO clocks per pixel, so the CRTC counts
 * twice as many character clocks for the same picture and the dot clock has to
 * double to keep the monitor timing put.  Measured on this driver at 1024x768:
 * the PLL (44.74 MHz) and vtotal (409) are IDENTICAL at 256 and 64K colours and
 * only htotal moves, 159 -> 317 characters.  Without the doubling that reads as
 * a 43 Hz mode where the guest programmed 86 Hz — and since vtotal_usec is what
 * 0x3DA reports, the driver's per-cursor retrace wait came out twice as long,
 * which is exactly the "8bpp is fine but 32K/64K still lag" report.
 *
 * The selector is CR67's high nibble and the rule is a literal three-case list
 * (86Box vid_s3.c:3835-3846, gated `chip >= S3_TRIO32`; both S3 variants we
 * emulate are past that).  32bpp (nibble 13) is deliberately NOT in it. */
static UINT32 s3_hicolor_clock_mul(UINT32 f)
{
    if (!vga_card_is_s3()) return f;
    switch (vs.s3.crtc[0x67] >> 4) {
    case 3:   /* 15bpp */
    case 5:   /* 16bpp */
    case 7:   /* 24bpp */
        return f * 2u;
    default:
        return f;
    }
}

/* §cirrus-vclk — the Cirrus VCLK PLL:  f = 14.318184 MHz * N / (D * P).
 *
 * clock_select names one of FOUR programmable clocks, and each is a register
 * pair: numerator SR0B..SR0E (bits[6:0] = N) and denominator SR1B..SR1E
 * (bits[5:1] = D, bit0 = post-divide-by-two).  Reference = 86Box
 * vid_cl54xx.c:2096-2119 (gd54xx_recalctimings).  Bochs derives the same
 * value from the same fields (svga_cirrus.cc:2422-2433, which does not mask
 * the two reserved bits off), and the split matches the GD5446 datasheet's
 * VCLK numerator / denominator layout — three lineages, one rule.
 *
 * Without this the card fell through to the crystal below and EVERY Cirrus
 * mode ran at whatever clock_select named on a plain VGA.  That is how VESA
 * 800x600 came out at 37 Hz: the CRTC totals were the correct 1056x628 of the
 * standard 40 MHz timing, but divided by 25.175 MHz.
 */
static UINT32 cirrus_vclk_hz(UINT32 sel)
{
    const UINT8  num = vs.cirrus.sr[0x0B + sel];
    const UINT8  den = vs.cirrus.sr[0x1B + sel];
    const UINT32 n   = (UINT32)(num & 0x7Fu);
    /* Denominator = SR1B-SR1E bits 7:1, SEVEN bits (TRM §8.17 11425-11444).
     * 86Box masks 0x3E (5 bits); a pair with D >= 32 then ran at the wrong
     * clock (cl46scn vclk_d_b5/b6).  The VBIOS modes all use D < 32. */
    const UINT32 d   = (UINT32)(den >> 1);
    const UINT32 m   = (den & 0x01u) ? 2u : 1u;

    /* SR1F[6] — VCLK is MCLK = 14.318 MHz × SR1F[5:0] / 8, halved by SR1E[0]
     * (TRM §8.18, Table 9-38 15783-15785, with the EDCLK# strap at 1). */
    if (vs.cirrus.sr[0x1F] & 0x40) {
        UINT32 mf = (UINT32)(vs.cirrus.sr[0x1F] & 0x3Fu);
        UINT32 f  = (UINT32)(((UINT64)14318184u * mf) / 8u);
        if (vs.cirrus.sr[0x1E] & 0x01u) f /= 2u;
        if (f) return f;
    }

    /* An unloaded pair means this clock was never programmed; the reference
     * answers with the crystal clock_select would name on a plain VGA.  The
     * `!d` term is ours: 86Box tests the whole denominator byte, but 0x01
     * passes that test with D = 0 and would divide by zero here. */
    if (!num || !den || !d)
        return (sel != 0) ? 28322000u : 25175000u;

    UINT32 f = (UINT32)(((UINT64)14318184u * n) / (UINT64)(d * m));

    /* SR07's depth field can halve the dot clock (BPP_16_DOUBLEVCLK: the guest
     * programs twice the clock and the DAC eats two per pixel).  86Box gates
     * the switch on is_5422 and masks with 0x0e once past 5434; the GD5446 we
     * emulate is past both, so of that switch only this case is reachable. */
    if (cirrus_is_5434()) {
        if ((vs.cirrus.sr[0x07] & 0x0Eu) == 0x02u)
            f /= 2u;
    } else {
        /* Below the 5434 the field is SR07[2:1] (86Box mask 6): 01 = 16 bpp on a
         * doubled clock (÷2), 10 = 24 bpp on a tripled clock (÷3). */
        switch (vs.cirrus.sr[0x07] & 0x06u) {
        case 0x02u: f /= 2u; break;
        case 0x04u: f /= 3u; break;
        default: break;
        }
    }

    return f;
}

/* SR15 b4 DCLK/2 (ViRGE).  In the clock-doubled RAMDAC mode (CR67 b7-4 = 0001
 * with SR18 b7, which requires SR15 b4 or b6) the DAC takes two pixels per
 * VCLK, so the halving does not reach the CRTC's pixel rate: the 86c375 VBIOS
 * programs 1280x1024x8 that way with the same PLL and CRTC values as its 4 bpp
 * twin.  Elsewhere the CRTC runs at half the PLL. */
static UINT32 s3v_dclk_div(UINT32 f)
{
    if (!(vs.s3.seq[0x15] & 0x10)) return f;
    if ((vs.s3.crtc[0x67] >> 4) == 0x1 && (vs.s3.seq[0x18] & 0x80)) return f;
    return f / 2u;
}

/* §clk-test — the clock synthesizer counter (DB019-B 3705-3727 · SR14 9853-9892
 * · SR16/17 10002-10040): SR14 b4 clears it, it counts the selected clock (b3 0
 * = DCLK from SR12/13, 1 = MCLK from SR10/11) while b2 = 1, SR16:SR17 read the
 * 16-bit count.  Counted from host time × the PLL frequency (guest time is
 * wall time).  Host-only. */
static UINT64 g_clk_cnt, g_clk_t0;
static BOOLEAN g_clk_on;
static UINT64 s3_pll_hz(UINT8 nr, UINT8 mv)
{
    UINT32 m = (UINT32)(mv & 0x7Fu) + 2u, n = (UINT32)(nr & 0x1Fu) + 2u;
    UINT32 r = ((UINT32)nr >> 5) & (vga_s3_is_trio64() ? 0x03u : 0x07u);
    return ((UINT64)14318184u * m / n) >> r;
}
static UINT64 s3_clk_test_hz(void)
{
    return (vs.s3.seq[0x14] & 0x08) ? s3_pll_hz(vs.s3.seq[0x10], vs.s3.seq[0x11])
                                    : s3_pll_hz(vs.s3.seq[0x12], vs.s3.seq[0x13]);
}
static UINT64 s3_clk_count_now(void)
{
    UINT64 c = g_clk_cnt;
    if (g_clk_on) c += tsc_to_us(guest_now() - g_clk_t0) * s3_clk_test_hz() / 1000000u;
    return c;
}
static void s3_clk_sr14_written(UINT8 prev, UINT8 v)
{
    if (v & 0x10) { g_clk_cnt = 0; g_clk_t0 = guest_now(); }      /* CLR CNT */
    if ((v & 0x04) && !(prev & 0x04)) { g_clk_on = TRUE; g_clk_t0 = guest_now(); }
    else if (!(v & 0x04) && (prev & 0x04)) {
        g_clk_cnt = s3_clk_count_now(); g_clk_on = FALSE;
    }
}

static UINT32 vga_dot_clock(void)
{
    UINT32 sel = vs.misc_output.clock_select & 0x03;

    /* The S3 PLL: freq = 14.318184 MHz * (m + 2) / ((n + 2) * 2^r).
     * Trio64  (86Box vid_s3.c:5112 s3_trio64_getclock): sources 0 and 1 are the
     *         crystals, EVERYTHING else is the PLL; m = SR13, r = SR12[7:5].
     * ViRGE   (86Box vid_s3_virge.c:870): only source 3 is the PLL; m is masked
     *         to 7 bits, and r = SR12[7:5] on the /DX we emulate. */
    if (vga_card_is_s3()) {
        BOOLEAN trio = vga_s3_is_trio64();
        if ((trio && sel >= 2) || (!trio && sel == 3)) {
            /* The loaded PLL, not the registers (§virge-dclk — the Trio64 book
             * gives the same load rules, DB014-B 7630-7673).  Trio64 R is
             * SR12 b6-5, two bits (3775-3778; 86Box reads b7-5 — no VBIOS mode
             * sets b7, docs/ref/vbios/s3trio64-vbios-regdump.log). */
            UINT8  s12 = s3v_dclk12;
            UINT8  s13 = s3v_dclk13;
            /* M = SR13 b6-0 on both parts (DB014-B 7526-7530 «Bit 7 Reserved»;
             * 86Box reads the Trio64's full byte; t64res pll_m_b7). */
            UINT32 m  = (UINT32)(s13 & 0x7Fu) + 2u;
            UINT32 n  = ((UINT32)s12 & 0x1Fu) + 2u;
            UINT32 r  = ((UINT32)s12 >> 5) & (trio ? 0x03u : 0x07u);
            UINT64 f  = ((UINT64)14318184u * m / n) >> r;
            /* A guest that has not loaded the PLL yet leaves SR12/SR13 at 0,
             * which yields 14.3 MHz — a real value, but not one this mode was
             * programmed for.  Rather than invent a floor, fall through to the
             * crystal below only when the divider is degenerate; a loaded PLL
             * is always well outside that. */
            if (f >= 1000000u && f <= (trio ? 300000000u : 340000000u))   /* ViRGE/DX PLL to 340 MHz (delta D17) */
                return s3_hicolor_clock_mul(s3v_dclk_div((UINT32)f));
        }
        return s3_hicolor_clock_mul(s3v_dclk_div((sel == 1) ? 28322000u : 25175000u));
    }

    if (vs.cirrus.active)
        return cirrus_vclk_hz(sel);

    /* Voodoo3: clock select 3 is the video PLL (pllCtrl0 — 86Box banshee_recalctimings). */
    if (vga_card_is_banshee() && sel == 3) {
        UINT32 f = banshee_pll_hz();
        if (f >= 1000000u) return f;
    }

    /* The two crystals.  Sources 2 and 3 are card-defined; for a card whose
     * rule we do not implement, keep the historical answer rather than guess. */
    return s3_hicolor_clock_mul((sel == 1) ? 28322000u : 25175000u);
}

/* Read-only accessor for the DBG_CLASSES=IRQ0 probe (pic.c): the vertical period
 * the guest is being handed through 0x3DA. */
UINT32 vga_debug_vtotal_usec(void) { return vs.vtotal_usec; }

/* §raster-invariant — 「vsync 가 아예 안 오는 상태」를 구조적으로 불가능하게 한다.
 *
 * 실기에는 카운터 사슬이 하나뿐이라 주기와 귀선 창이 서로 어긋날 수가 없다.  우리는
 * 파생 µs 값을 캐시로 들고 0x3DA 에서 `since % vtotal` 로 접어 창과 비교하므로,
 * vrstart >= vtotal 이면 접힌 값이 창에 영원히 도달하지 못한다 — 한 프레임을 잃는
 * 게 아니라 귀선 비트가 다음 재계산까지 계속 0 이다.  게스트가 귀선을 기다리면
 * 그대로 멈춘 것처럼 보이고, 스스로 풀리지 않는다.
 *
 * 계산 경로만 막으면 부족하다: 값이 계산을 거치지 않고 들어오는 경로(스냅샷 복원,
 * 앞으로 생길 카드별 경로)가 남는다.  그래서 **쓰는 자리**에서 검사하고, 자기모순
 * 이면 마지막으로 검증을 통과한 타이밍을 쓴다.  초기값은 리셋 기본값(자기일관적인
 * 720x400 70 Hz 래스터)이라 부팅 첫 순간부터 유효하다. */
typedef struct { UINT32 htotal, vtotal, vblank, vrstart, vrend; } vga_timing_t;
static vga_timing_t g_timing_lkg = { 31, 14285, 31 * 400, 31 * 412, 31 * 414 };

static BOOLEAN vga_timing_ok(UINT32 vt, UINT32 vrs, UINT32 vre)
{
    return vt > 0 && vrs < vt && vre > vrs && vre <= vt;
}

/* 0x3DA 가 쓸 타이밍.  현재 값이 유효하면 그것, 아니면 마지막 정상값. */
void vga_retrace_window(UINT32 *vtotal, UINT32 *vrstart, UINT32 *vrend)
{
    if (vga_timing_ok(vs.vtotal_usec, vs.vrstart_usec, vs.vrend_usec)) {
        *vtotal = vs.vtotal_usec; *vrstart = vs.vrstart_usec; *vrend = vs.vrend_usec;
        return;
    }
    {   static int shown;
        if (shown < 4) { shown++;
            serial_printf("[VGA] ★래스터 자기모순 — 창이 주기 밖이다 "
                          "(vtotal=%d vrstart=%d vrend=%d).  마지막 정상값으로 "
                          "대체한다 (vtotal=%d vrstart=%d vrend=%d)\n",
                          (UINT64)vs.vtotal_usec, (UINT64)vs.vrstart_usec,
                          (UINT64)vs.vrend_usec, (UINT64)g_timing_lkg.vtotal,
                          (UINT64)g_timing_lkg.vrstart, (UINT64)g_timing_lkg.vrend);
        }
    }
    *vtotal = g_timing_lkg.vtotal; *vrstart = g_timing_lkg.vrstart;
    *vrend  = g_timing_lkg.vrend;
}

/* §dots-not-hertz — 도트 수를 µs 로.  나눗셈과 반올림은 이 한 자리에서만 일어난다.
 *
 * 래스터의 모든 µs 값(주기·귀선·블랭크)이 이 함수를 거친다.  중간에 Hz 를 세우면
 * 절단이 두 번 생기고 그 둘에서 나온 값들이 서로를 부정하기 때문이다 — 자세한
 * 근거와 실측은 아래 calculate_retrace_timing() 의 §dots-not-hertz 주석에.
 * 리셋 시드도 같은 자를 쓴다(손으로 적은 상수는 조용히 서로 어긋난다). */
static UINT32 dots_to_usec(UINT64 dots, UINT32 clock)
{
    if (clock == 0) return 0;
    return (UINT32)((dots * 1000000ULL + (UINT64)(clock / 2)) / (UINT64)clock);
}

/* §retune-after-load — 복원된 CRTC 로부터 타이밍을 «다시 유도» 한다.
 *
 * ★스냅샷 로드는 vs 의 타이밍 필드(vtotal_usec/vrstart_usec …)를 복원하지만,
 * 그로부터 유도되는 호스트측 양 — 렌더 타이머의 주기 — 은 갱신하지 않는다.
 * calculate_retrace_timing 의 호출자는 전부 «레지스터 쓰기» 트리거라, 이미 모드가
 * 잡힌 상태로 재개하는 로드에서는 한 번도 돌지 않는다(실측: 런 전체에서 0 회).
 *
 * 그 결과 렌더 타이머는 시드 주기(14268 us)를 유지하는데 복원된 CRTC 는 14239 us
 * 라고 말한다.  0x3DA 의 귀선 위상은 앵커+vrstart 에서 서고 다음 앵커는 +14268
 * 이므로, 게스트가 보는 vblank 가 1203 us — 있어야 할 Δ(1174 us)보다 29 us 길다.
 * 귀선에 앵커링된 게스트 루프의 스크롤 쌍 쓰기가 그만큼 앞당겨져 프레임 꼭대기의
 * «반대편» 에 떨어지고, 팬은 이번 프레임에 시작주소는 다음 프레임에 들어가
 * 한 프레임 어긋난다 — SR CREDITS 진동의 정체다(36df89bb 의 오라클 대조).
 *
 * 이건 장치 상태 어디에도 안 남는다: 두 스냅샷을 아무리 비교해도 안 보이고,
 * 「복원 후 다시 유도해야 하는 것」의 목록에 없었을 뿐이다. */
void vga_retrace_retune(const char *why);

/* §edge-latch helpers — the cursor location in address-counter units (the
 * same decode render.c uses: CRTC 0E:0F plus 0B bits 6:5, then <<2 — vid_svga.c
 * cursoraddr at vsyncstart) and the Cirrus HW cursor's effective fields. */
/* S3: the start-address extension (CR69, or CR31 b5-4 · CR51 b1-0) also
 * extends the cursor location CRE/CRF (DB014-B 8237-8238, 9715-9716;
 * DB019-B CRE 8347, Table 14-1 5693-5695). (t64scn / virgescn cur_ext) */
UINT32 vga_cursor_addr(void)
{
    UINT32 a = ((UINT32)vs.CRTC.reg[0x0E] << 8) | vs.CRTC.reg[0x0F];
    if (vga_card_is_s3()) a |= (UINT32)vs.s3.ma_ext << 16;
    return (a + (UINT32)((vs.CRTC.reg[0x0B] & 0x60) >> 5)) << 2;
}
void vga_raster_note_cl_hwc(void)
{
    { extern void mouse_ev_note(int, INT32, INT32); mouse_ev_note(2, vs.cirrus.hwc_x, vs.cirrus.hwc_y); }   /* §mouse-ev */
    vga_edge_cl_hwc_t h = { vs.cirrus.hwc_x, vs.cirrus.hwc_y, vs.cirrus.hwc_ena,
                            vs.cirrus.hwc_xsize, cirrus_hwc_addr() };
    vga_raster_note_edge(VGA_EDGE_CL_HWC, &h, sizeof h);
}

/* §raster — the render timer's period: VGA_RASTER_BANDS callbacks per frame,
 * so lines are drawn within a band of the beam passing them (DESIGN-VGA-RASTER
 * §2-e). */
UINT64 vga_render_period_us(void)
{
    UINT64 vt = vs.vtotal_usec ? vs.vtotal_usec : 16667u;
    UINT64 b = vt / vga_raster_bands();
    return b ? b : 1u;
}

static void calculate_retrace_timing(const char *why)
{
    UINT32 htotal, vtotal, vrstart, vrend;
    UINT32 hbstart, hbend;
    UINT32 cwidth, clock, hfreq, vfreq;

    /* Character width: 8 or 9 pixels */
    cwidth = (vs.sequencer.reg1 & 0x01) ? 8 : 9;
    /* Voodoo3 video processor on: «the dots per clock are always 8 or 16, never 9 or
     * 18» (86Box banshee_recalctimings). */
    if (banshee_vidproc_on()) cwidth = 8;

    clock = vga_dot_clock();               /* §one reader, above */
    if (vs.x_dotclockdiv2)
        clock >>= 1;
    /* Voodoo3 2X mode: twice the dots per character clock (86Box dots_per_clock *= 2). */
    if (banshee_2x_mode())
        clock >>= 1;
    /* S3 CR43 b7 HCTR X2 — horizontal CRT parameters doubled (DB019-B / DB014-B
     * CR43): each character takes twice the dots, i.e. the counters run at
     * half rate.  Timing only; 86Box models the same bit as 16/18 dots per
     * character clock. */
    if (vga_card_is_s3() && (vs.s3.crtc[0x43] & 0x80))
        clock >>= 1;
    if (clock == 0)
        return;

    /* §crtc-ext — the S3 high bits (see vga_vdisplay_end).  Applied to the raw
     * counters BEFORE the +5 / +2 the VGA rule adds, which is where the
     * reference applies them too. */
    UINT8 c5d = s3_crtc_ext(0x5D), c5e = s3_crtc_ext(0x5E);

    /* Horizontal total (characters) */
    htotal = ((UINT32)vs.CRTC.reg[0x00] | ((c5d & 0x01) ? 0x100u : 0u)) + 5;

    /* Vertical total (scanlines) */
    vtotal = (UINT32)vs.CRTC.reg[0x06]
           | ((UINT32)(vs.CRTC.reg[0x07] & 0x01) << 8)
           | ((UINT32)(vs.CRTC.reg[0x07] & 0x20) << 4)
           | ((c5e & 0x01) ? 0x400u : 0u);
    vtotal += 2;

    /* ★The CRTC is not programmed yet — derive nothing, keep the previous mode's
     * timing.
     *
     * A VGA BIOS mode set writes Misc Output (0x3C2) and Sequencer 1 FIRST — it
     * has to, those select the dot clock the CRTC counters will be measured
     * against — and only then walks CR00..CR18.  Two of our triggers are exactly
     * those two writes, so they necessarily sample a CRTC that still holds its
     * reset zeros, and the walk itself passes through CR00-set/CR06-still-zero.
     * Both states derive a vertical frequency no CRT ever ran at:
     *     CR00=0 CR06=0 -> htotal 5, vtotal 2   -> 280 kHz -> vtotal_usec 3
     *     CR00=5F CR06=0 -> htotal 100, vtotal 2 -> 14 kHz -> vtotal_usec 71
     * and the installer below only checked `> 0`, so the 3 us landed on the VGA
     * render timer.  That entry then owns the timer wheel's next deadline, and
     * the wheel's deadline is what arms the KVM_RUN preemption signal
     * (host/timer_timerfd.c arm_ns) — measured: 42.5 k preempt exits/s, 93 % of
     * all VM exits, against the ~1.5/ms the registered 1 ms periods should give,
     * plus vga_render running 336 k times a second.
     *
     * On a healthy run the window closes when the CRTC walk reaches CR06 and the
     * next trigger re-derives correctly (measured: 86 retunes per boot, final
     * vtotal_usec 14285 = 70 Hz).  It does NOT close if the guest waits on the
     * retrace bit inside that window — the bit is meaningless at 280 kHz, so the
     * wait misbehaves, the mode set never finishes, and the timing is never
     * corrected.  Skipping the derivation removes the window itself. */
    if (vs.CRTC.reg[0x00] == 0 || vs.CRTC.reg[0x06] == 0) {
        static int shown;
        if (shown < 8) { shown++;
            serial_printf("[VGA] retrace retune skipped (%a): CRTC unprogrammed "
                          "(CR00=%02x CR06=%02x) — keeping vtotal_usec=%d\n",
                          why, (UINT64)vs.CRTC.reg[0x00], (UINT64)vs.CRTC.reg[0x06],
                          (UINT64)vs.vtotal_usec);
        }
        return;
    }

    /* Vertical retrace start */
    vrstart = (UINT32)vs.CRTC.reg[0x10]
            | ((UINT32)(vs.CRTC.reg[0x07] & 0x04) << 6)
            | ((UINT32)(vs.CRTC.reg[0x07] & 0x80) << 2)
            | ((c5e & 0x10) ? 0x400u : 0u);

    /* Vertical retrace end — CR11's low nibble is COMPARED against the line
     * counter's low nibble, it is not a length.  The reference walks that
     * comparison line by line (vid_svga.c: `(svga->displine & 15) ==
     * (svga->crtc[0x11] & 15)` clears the retrace bit), so a delta of 0 means
     * the counter has to wrap all the way round — 16 lines — not zero lines.
     *
     * ★Ours computed the delta and then used it as a length, so a delta of 0
     * collapsed the window to nothing and status-1 bit 3 could never rise.
     * That is not a corner case: an unprogrammed CRTC (every register 0, which
     * is what the machine looks like before the video BIOS sets a mode) lands
     * exactly there.  Measured 2026-08-12 on a real-Award POST, mono side
     * (color_emu=0, CR0=CR6=CR7=0, vblank=vrs=vre=0):
     *
     *     ours    3BA → 01 constant, 131,071 reads   (the BIOS's wait-for-
     *                                                 retrace loop times out)
     *     oracle  3BA → 01 09 09 38 FF FF FF, 7 reads
     */
    vrend = ((vs.CRTC.reg[0x11] & 0x0F) - (UINT8)vrstart) & 0x0F;
    if (vrend == 0)
        vrend = 16;
    vrend += vrstart;

    /* Horizontal blanking start/end */
    /* §crtc-ext — CR5D b2 is the blank start's bit 8 and, on the Trio64, b3
     * extends the blank by 64 DCLKs — the same rule as vga_blank_active
     * (DB014-B 9969-9989 · DB019-B 11291-11307; t64scn / virgescn 3DA rows). */
    hbstart = (UINT32)vs.CRTC.reg[0x02] | ((c5d & 0x04) ? 0x100u : 0u);
    hbend = (vs.CRTC.reg[0x03] & 0x1F) | ((vs.CRTC.reg[0x05] & 0x80) >> 2);
    hbend = hbstart + ((hbend - hbstart) & 0x3F)
          + ((vga_card_is_s3() && vga_s3_is_trio64() && (c5d & 0x08)) ? 64u / vga_dots_per_clock() : 0u);

    /* §window-inside-period — 자기모순인 유도를 되돌리기 위한 직전 값. */
    const UINT32 prev_htotal  = vs.htotal_usec;
    const UINT32 prev_vtotal  = vs.vtotal_usec;
    const UINT32 prev_vblank  = vs.vblank_usec;
    const UINT32 prev_vrstart = vs.vrstart_usec;
    const UINT32 prev_vrend   = vs.vrend_usec;
    const UINT32 prev_vtl     = vs.vtotal_lines;   /* §raster */
    const UINT32 prev_vrl     = vs.vrstart_line;

    /* §dots-not-hertz — 모든 µs 값을 «도트 수» 에서 나눗셈 한 번으로 직접 유도한다.
     *
     * 예전에는 Hz 를 중간에 세웠다: clock → hfreq → htotal_usec, 그리고
     * hfreq → vfreq → vtotal_usec.  정수 절단이 두 번 일어나고, 더 나쁜 것은
     * 프레임 주기와 스캔라인 격자가 **서로 다른 절단**에서 나온다는 점이다.
     * 800×600@60 실측 (clock 39,992,169 · 1056 dots/line · 628 lines):
     *
     *   htotal_usec   26      (참값 26.405)   -1.53%  ← vrstart/vrend/vblank 로 전파
     *   vtotal_usec   16666   (참값 16582.4)  +0.50%
     *   ★vtotal_usec(16666) 과 htotal_usec×vtotal(16328) 이 338 µs = 프레임의 2%
     *     어긋난다 — 귀선 창이 «우리 자신의» 프레임 주기 기준으로도 9 스캔라인
     *     앞당겨진다.  둘 다 이 함수가 낸 값인데 서로를 부정한다.
     *
     * 정본은 이 자리에서 주파수를 아예 만들지 않는다.  86Box 는 도트 1개의
     * «기간» 을 32.32 고정소수로 들고(vid_svga.c:851 svga->clock), 문자클럭
     * (:1140 crtcconst) → 스캔라인 순으로 곱해 나가다 **맨 끝에서 한 번**
     * round 한다(:1210).  아래는 그 구조를 정수로 옮긴 것이다: 곱셈은 도트
     * 단위로 전부 끝내고, 나눗셈과 반올림은 값마다 한 번.  모든 값이 같은
     * 식에서 나오므로 자기모순이 원리상 생길 수 없다.
     *
     * 부동소수는 쓰지 않는다 — 64비트로 충분하다.  최악의 피연산자는
     * line_dots(≤ 256×9) × vtotal(≤ 1024) × 1e6 ≈ 2.4e15 로 UINT64 안이다.
     * (옛 hbstart/hbend 줄은 이미 이 모양이었지만 UINT32 곱이라 1e6×255×9 =
     * 2.3e9 로 상한 가까이 갔고 반올림도 없었다 — 같이 태운다.) */
#define DOTS_TO_USEC(dots) dots_to_usec((dots), clock)

    /* GD5446 CR1C[5:3] Horizontal Total Adjust: −3…+4 VCLKs on one character
     * of every line (TRM 12430-12452; cl46res cr1c_ht_*). */
    static const INT32 CR1C_ADJ[8] = { 0, -3, -2, -1, 1, 2, 3, 4 };
    const UINT64 line_dots = (UINT64)((INT64)htotal * cwidth
                           + (vs.cirrus.active && cirrus_chip_id() >= CIRRUS_ID_CLGD5430   /* 86Box: 5430+ */
                              ? CR1C_ADJ[(vs.CRTC.reg[0x1C] >> 3) & 7] : 0));

    /* 두 주파수는 이제 «퇴화한 지오메트리» 게이트로만 남는다: 0 이면 한 줄
     * (또는 한 프레임) 이 1 초를 넘는다는 뜻이라 유도할 값이 없다. */
    hfreq = clock / (htotal * cwidth);
    if (hfreq == 0) return;
    vfreq = hfreq / vtotal;
    if (vfreq == 0) return;

    /* Timing in microseconds */
    vs.htotal_usec  = DOTS_TO_USEC(line_dots);
    vs.hbstart_usec = DOTS_TO_USEC((UINT64)hbstart * cwidth);
    vs.hbend_usec   = DOTS_TO_USEC((UINT64)hbend * cwidth);
    /* CR17 b2 — the vertical counter is clocked by HSYNC / 2, so every vertical
     * count is in units of two scanlines (GD5446 TRM 6640-6643, DB014-B 8498-
     * 8514, DB019-B 8602-8610; vgastd cr17b2_ratio).  The timing doubles; the
     * renderer still walks the programmed lines once (partial). */
    const UINT64 vmul = (vs.CRTC.reg[0x17] & 0x04) ? 2u : 1u;
    vs.vtotal_usec  = DOTS_TO_USEC(line_dots * vtotal * vmul);
    /* CR12 is the LAST displayed line, so the display spans lines 0..CR12 —
     * end+1 of them.  The border geometry above already counts it that way
     * (`vdend = vs.vertical_display_end + 1`); this line did not, and the
     * missing +1 is the difference between "one line of display" and "no
     * display at all" when the register is 0.  An unprogrammed CRTC sits
     * exactly there, and status-1 bit 0 (display enable) then reads "blanking"
     * forever — measured on a real-Award POST: 131,056 of 131,071 reads of
     * 0x3BA came back 0x01, and the BIOS's wait loop ran to its timeout. */
    vs.vblank_usec  = DOTS_TO_USEC(line_dots * (vs.vertical_display_end + 1) * vmul);
    /* §vr-86box — status-1 bit 3 and the start-address latch, on the reference's line events
     * (vid_svga.c svga_poll):
     *   on  — the display start of line `vsyncstart`, which the reference sets to CR10 + 1
     *         (`svga->vsyncstart++`); the same event loads the address counter from the start
     *         address, so the raster's latch line (vrstart_line) moves with it.
     *   off — the hblank start of the first line k after that whose `displine` — already
     *         incremented for k, i.e. k + 1 — matches CR11[3:0] (`vslines` keeps the «on» line
     *         itself out).
     * Taken literally from the VGA book (on at CR10, off when the counter's nibble reaches
     * CR11) the pulse was 1 + hblank lines longer: CR10 9C / CR11 x4 gave 8 lines (254 µs)
     * against the reference's 6 + hdisp (~216 µs).  Prehistorik 2's menu loop waits for
     * «bit 3 set» (a level, not an edge) and spends ~208 µs per pass on a PPro 150, so with
     * the long pulse it passed a second time inside one retrace — the text it drew for the
     * second start address showed over the first one, a frame of scroll off (2026-10-29). */
    {
        UINT32 vr_on  = vrstart + 1u;
        UINT32 off    = ((vs.CRTC.reg[0x11] & 0x0Fu) - vr_on - 1u) & 0x0Fu;
        UINT32 hdisp  = ((UINT32)vs.CRTC.reg[0x01] | ((c5d & 0x02) ? 0x100u : 0u)) + 1u;   /* chars */
        /* §vr-wrap — off == 0: CR11[3:0] == (CR10 + 2)[3:0], the match falls on the «on» line
         * itself.  The reference skips it (`vslines` guard) and runs 16 lines (~510 µs), but every
         * standard BIOS mode sits exactly here (13h/03h CR10 9C CR11 x E, 12h EA/xC), where the
         * VGA book ends the pulse at line CR10 + 2 — 2 lines, 64 µs.  We keep the reference's
         * start and end the pulse one line on (1 line + hdisp ≈ 57 µs at 400 lines).  PoP1's
         * flash waits for «bit 3 set» twice per game frame around a short redraw; with the
         * 16-line pulse the second wait passed inside the same retrace and the flash never
         * reached a displayed line (2026-11-10). */
        if (off == 0) off = 1u;
        vs.vrstart_usec = DOTS_TO_USEC(line_dots * vr_on * vmul);
        vs.vrend_usec   = DOTS_TO_USEC(line_dots * (vr_on + off) * vmul + (UINT64)hdisp * cwidth);
        vs.vrstart_line = vr_on;
    }
    vs.vtotal_lines = vtotal;               /* §raster — same decode, in lines */
#undef DOTS_TO_USEC

    /* §window-inside-period — 귀선 창은 주기 «안» 에 있어야 한다.
     *
     * 0x3DA 는 위상을 `since % vtotal_usec` 로 접어 창과 비교한다.  그러므로
     * vrstart_usec >= vtotal_usec 이면 접힌 값이 창에 **영원히** 도달하지 못하고,
     * 귀선 비트가 다음 재계산까지 계속 0 이 된다 — 한 프레임의 창이 사라지는 게
     * 아니라 창 자체가 없어진다.  모드 셋은 CRTC 를 한 레지스터씩 쓰므로, CR06
     * (vtotal) 은 이미 새 값인데 CR10/CR07 (vrstart) 은 아직 옛 값인 중간 상태가
     * 실제로 존재하고, 위의 «미프로그램» 게이트(CR00/CR06 == 0)는 그걸 못 막는다.
     *
     * 위 게이트와 같은 처방을 쓴다 — 자기모순인 유도는 커밋하지 않고 직전의
     * 자기일관적인 타이밍을 유지한다.  값을 지어내지 않으므로 래스터를 왜곡하지
     * 않고, 다음 트리거가 온전한 CRTC 로 다시 유도한다. */
    if (vs.vrstart_usec >= vs.vtotal_usec || vs.vrend_usec <= vs.vrstart_usec) {
        static int shown;
        if (shown < 8) { shown++;
            serial_printf("[VGA] retrace retune rejected (%a): 창이 주기 밖 "
                          "(vtotal=%d vrstart=%d vrend=%d) — 직전 타이밍 유지\n",
                          why, (UINT64)vs.vtotal_usec, (UINT64)vs.vrstart_usec,
                          (UINT64)vs.vrend_usec);
        }
        vs.htotal_usec  = prev_htotal;
        vs.vtotal_usec  = prev_vtotal;
        vs.vblank_usec  = prev_vblank;
        vs.vrstart_usec = prev_vrstart;
        vs.vrend_usec   = prev_vrend;
        vs.vtotal_lines = prev_vtl;
        vs.vrstart_line = prev_vrl;
        return;
    }
    /* §raster-invariant — 검증을 통과한 타이밍만 «마지막 정상값» 이 된다. */
    g_timing_lkg.htotal  = vs.htotal_usec;
    g_timing_lkg.vtotal  = vs.vtotal_usec;
    g_timing_lkg.vblank  = vs.vblank_usec;
    g_timing_lkg.vrstart = vs.vrstart_usec;
    g_timing_lkg.vrend   = vs.vrend_usec;

    debug_printf(DBG_CLS_VR,
                 "timing by=%a CRTC[00]=%02x CRTC[06]=%02x clock=%d htotal=%d cwidth=%d vtotal=%d "
                 "-> vtotal_us=%d vrstart_us=%d vrend_us=%d\n",
                 why, (UINT64)vs.CRTC.reg[0x00], (UINT64)vs.CRTC.reg[0x06],
                 (UINT64)clock, (UINT64)htotal, (UINT64)cwidth, (UINT64)vtotal,
                 (UINT64)vs.vtotal_usec, (UINT64)vs.vrstart_usec, (UINT64)vs.vrend_usec);

    /* §contract — vsync belongs to the GUEST side only: it is the agreement
     * between the guest CPU and the emulated video device, so it drives the
     * guest-side scan-out (this timer) and the 3DA status the guest polls.
     * The HOST presenter has no reason to honour it — it just shows the most
     * recent COMPLETED guest frame on its own display cadence.  Pinning
     * present to the guest's vtotal (present_set_vtotal) coupled the two and
     * pushed 70 Hz worth of submits at a 60 Hz display; that coupling is gone. */
    { extern int g_vga_render_timer;
      /* §retune-trace — 「타이머 주기가 vtotal 과 왜 다른가」는 순서를 봐야만 답이
       * 나온다: retune 이 돌았는가, 그때 타이머가 있었는가, 재무장이 먹었는가.
       * DBG_CLASSES=RETUNE */
      if (debug_class_is_on(DBG_CLS_RETUNE))
          serial_printf("[retune] by=%a vtotal_usec=%u vrstart=%u  타이머핸들=%d "
                        "→ %a\n", why, (UINT64)vs.vtotal_usec,
                        (UINT64)vs.vrstart_usec, (INT64)g_vga_render_timer,
                        (g_vga_render_timer >= 0 && vs.vtotal_usec > 0)
                            ? "재무장" : "★재무장 건너뜀");
      if (g_vga_render_timer >= 0 && vs.vtotal_usec > 0)
          timer_set_interval(g_vga_render_timer, vga_render_period_us()); }
}

void vga_retrace_retune(const char *why) { calculate_retrace_timing(why); }

/* ================================================================== */
/* Scroll register latch (commit-on-pan-write)                         */
/* ================================================================== */

/* §scroll-log (DBG_CLASSES=SCROLL) — the guest's scroll-pair writes with their
 * instants, for the [scroll-back] analyses.  The pair itself is the raster
 * walk's (vga_raster.c §edge-latch). */
static BOOLEAN scroll_log_on(void)
{
    return debug_class_is_on(DBG_CLS_SCROLL) ? TRUE : FALSE;
}

/* §start-latch, the pitch half — vs.line_offset is the DECODED row step and its
 * only source of truth is cirrus_rowoffset() (CR13 plus CR1B bit 4), scaled by
 * the CR14 dword / CR17 byte-word bits.
 *
 * This used to be open-coded in the CRTC write switch, with 0x1B listed among
 * its case labels — and that label was dead code: the extended Cirrus registers
 * (index > 0x18) are stored and returned from well above that switch, so a write
 * to CR1B stored the byte and never recomputed anything.  vs.line_offset was
 * therefore a NARROWER reader of the pitch than cirrus_rowoffset(), permanently
 * missing the 9th bit.
 *
 * It stayed invisible while the packed-SVGA renderer computed its own pitch from
 * cirrus_rowoffset() directly.  The moment that renderer became the shared
 * indexed one — which takes its row step from vs.line_offset — it surfaced:
 * of the 15 cases that regressed on that change, 14 had CR1B bit 4 set. */
void vga_recalc_line_offset(void)
{
    UINT32 lo_prev = vs.line_offset;

    /* With DISPI enabled (any depth but 4bpp) the row step belongs to VBE
     * (VIRT_WIDTH × bytes per pixel) and the CRTC offset registers only store
     * their byte — Bochs vga.cc write() keeps them out of the line offset the
     * same way. */
    if (vs.vbe.enabled && vs.vbe.bpp != 4)
        return;

    vs.line_offset = cirrus_rowoffset() << 1;
    if (vs.CRTC.reg[0x14] & 0x40)
        vs.line_offset <<= 2;
    else if ((vs.CRTC.reg[0x17] & 0x40) == 0)
        vs.line_offset <<= 1;

    /* Mode-set sequence trace (GEOM class; `log geom on`) — only on change, so
     * text-mode scroll / steady state stays quiet. */
    if (vs.line_offset != lo_prev)
        debug_printf(DBG_CLS_GEOM, "line_offset %u->%u (CRTC13=%02x 14=%02x "
                     "17=%02x 1B=%02x)\n",
                     (UINT64)lo_prev, (UINT64)vs.line_offset,
                     (UINT64)vs.CRTC.reg[0x13], (UINT64)vs.CRTC.reg[0x14],
                     (UINT64)vs.CRTC.reg[0x17], (UINT64)vs.CRTC.reg[0x1b]);
}

/* ================================================================== */
/* State initialization                                                */
/* ================================================================== */

/* See vga_state.h — decode Sequencer 3 into the two character-map offsets. */

/* Debug accessors so the CPU-side string-op trace can print the VGA state that
 * each glyph MOVSB executes under, without pulling vga_state into the JIT. */
UINT8 vga_dbg_set_reset(void)  { return vs.graphics_ctrl.set_reset; }
UINT8 vga_dbg_write_mode(void) { return vs.graphics_ctrl.write_mode; }

void vga_text_charmap_addrs(UINT32 *map_a, UINT32 *map_b)
{
    UINT8 v = vs.sequencer.char_map_select;
    /* S3: with SR4 b1 = 0 (no extended memory) «character fonts 0 and 4 are
     * available» — only the map's third bit (b4 / b5) counts (DB014-B ·
     * DB014-B SR3 7154-7158 · DB019-B 7837-7841).  The GD5446 TRM states no such rule. */
    if (vga_card_is_s3() && !vs.sequencer.extended_mem) v &= 0x30;
    UINT8 a = v & 0x13;  if (a > 3) a = (UINT8)((a & 3) + 4);
    UINT8 b = (UINT8)((v & 0x2C) >> 2); if (b > 3) b = (UINT8)((b & 3) + 4);
    if (map_a) *map_a = charmap_offset[a];
    if (map_b) *map_b = charmap_offset[b];
}

void vga_state_init(void)
{
    /* Clear everything first */
    UINT8  *saved_mem   = vs.memory;
    UINT32  saved_size  = vs.memsize;

    /* Zero all register state */
    for (UINTN i = 0; i < sizeof(vs); i++)
        ((UINT8 *)&vs)[i] = 0;
    vga_raster_request_resync();     /* §raster — the live file changed behind the log */

    /* Restore pointers */
    vs.memory       = saved_mem;
    vs.memsize      = saved_size;

    /* Misc output defaults — §miscout-poweron.
     *
     * ZERO, which is what the reference powers on with (86Box `svga->miscout`
     * is never initialised, so it is the zeroed struct) and what 0x3CC reads
     * back before any firmware writes it.  We used to power on at 0xC3
     * (colour + RAM-enable + both sync polarities), and the S3 Trio64 VBIOS
     * READS 0x3CC as its very first act and branches on it: with byte-aligned
     * POST traces from both machines, `portr cc 00` vs `portr cc c3` is the
     * FIRST divergent line, two instructions in, and everything downstream —
     * including the CR40/CR5C residue this was chased from — follows it.
     *
     * The fields are not free-standing preferences: colour_emulation=0 means
     * the CRTC answers at 0x3B4 until the BIOS says otherwise, which is
     * exactly what real hardware does at power-on.  Every VGA BIOS writes
     * MISC in its first few instructions, so nothing that gets as far as a
     * mode set can observe the difference (enable_ram gates CPU access to
     * display memory — vga_dispmem_on — and every BIOS sets it before it
     * touches VRAM). */
    vs.misc_output.color_emulation = 0;
    vs.misc_output.enable_ram      = 0;
    vs.misc_output.horiz_sync_pol  = 0;
    vs.misc_output.vert_sync_pol   = 0;

    /* Attribute controller */
    vs.attribute_ctrl.mode_ctrl.enable_line_graphics = 1;
    vs.attribute_ctrl.video_enabled      = 1;
    vs.attribute_ctrl.color_plane_enable = 0x0F;

    /* Display */
    vs.line_offset          = 80;
    vs.line_compare         = 1023;
    vs.vertical_display_end = 399;

    /* DAC */
    vs.pel.dac_state = 0x01;
    vs.pel.mask      = 0xFF;

    /* Graphics controller */
    vs.graphics_ctrl.memory_mapping = 2;    /* monochrome text mode */

    /* Sequencer */
    vs.sequencer.reset1       = 1;
    vs.sequencer.reset2       = 1;
    vs.sequencer.extended_mem = 1;
    vs.sequencer.odd_even     = 1;

    /* VGA enable */
    vs.vga_enabled = 1;

    /* Extensions */
    vs.dac_shift   = 2;
    vs.last_bpp    = 8;

    /* §mmio-sentinel — the "not registered" value for EVERY card's MMIO handle
     * fields, set here and NOT in the per-card branches below.
     *
     * `vs` is zero-init and mmio_register() returns 0 for the first free slot,
     * so 0 is a VALID slot index: a field left at its zero-init value is
     * indistinguishable from "I own slot 0".  The per-card branches used to set
     * the sentinel only for the card that exists, which left the OTHER card's
     * fields reading as a claim on slot 0 forever.
     *
     * That is not dormant, because §load-mmio-teardown (vga_device.c) reads all
     * three UNCONDITIONALLY — it has to: it is releasing the machine being
     * replaced, and cannot ask the incoming state which card that was.  So on
     * an S3 machine the load called mmio_unregister(vs.cirrus.mmio_blt_handle)
     * = mmio_unregister(0), which deactivated whatever genuinely held slot 0.
     *
     * MEASURED (2026-08-17, experiments/dosrepro-trio64.ini, boot auto-load):
     * slot 0 was the i440fx PAM region for 0xF0000-0xFFFFF.  Freeing it let
     * s3_claim_bwindow() take slot 0 for 0xB0000-0xBFFFF; the PAM module's own
     * load_stream then re-derived its regions, unregistered its stale handle 0
     * — now the S3 B window — and re-registered PAM there.  0xB0000-0xBFFFF was
     * left with perm=0 and NO owning region, so mmio_is_mmio() said "plain RAM"
     * and every text write fell through mem_write8() into the raw linear VRAM
     * alias at vs.memory+0x18000, which the plane-interleaved renderer never
     * reads.  Symptom: the screen freezes at the loaded image with only the
     * (host-side) text cursor blinking, while the guest runs normally.
     * Cirrus hid the same theft because its interleaved engine registers
     * 0xA0000-0xBFFFF — one region covering both windows — so losing the
     * B-window claim left a second owner behind.  A same-session load hid it
     * too: the B window is already claimed there, so the claim is a no-op and
     * never lands in the freed slot. */
    vs.s3.mmio_old_handle     = -1;
    vs.s3.mmio_new_handle     = -1;
    vs.cirrus.mmio_blt_handle = -1;

    /* Cirrus Logic GD5446 SVGA power-on state.
     * SR06 locked (reads 0x0F until clext cirrus_check unlocks with 0x12).
     * SR0F encodes DRAM band width: bits[4:3]=11 + bit7 make
     * cirrus_get_memsize() report 4MB (the Cirrus BIOS ceiling; our modes
     * fit well under it).  TODO(P1): confirm SR0F/SR17 against the QEMU
     * `-vga cirrus` oracle for driver-side memory probes. */
    if (vga_card_is_s3()) {
        /* S3 ViRGE/DX — SVGA extensions live in the s3 sub-state; leave
         * cirrus inactive so its register handlers don't also fire. */
        vs.s3.active = 1;
        /* Power-on extended-CRTC defaults (86Box s3_virge_init, the
         * S3_VIRGEDX branch our PCI 5333:8A01 selects).  The Windows 3.1
         * S3VIRGE.DRV reads these during its chip probe; left at 0 it
         * refuses the part ("does not support current graphics chip").
         *
         * CR36 = memory config.  86Box encodes 4 MB as 2|(0<<2)|(1<<4)|(0<<5)
         * and that is what virge_dx_pci defaults to — the configuration the
         * Korean-driver oracle was demonstrated working on, so we advertise
         * the same.  Our VRAM is actually 8 MB (VBE_DISPI_TOTAL_VIDEO_MEMORY_MB);
         * over-provisioning is harmless, the driver simply uses less. */
        vs.s3.crtc[0x36] = 2 | (0 << 2) | (1 << 4) | (0 << 5);  /* 4 MB */
        vs.s3.crtc[0x37] = 1 | (7 << 5) | 0x04;   /* ViRGE/DX CR37_2 = 1 on power-up (delta 2060-2061) */
        { extern void s3v_subsys_sync(void); s3v_subsys_sync(); }
        /* §trio64-strap — the Trio64 is a DIFFERENT reference file and a
         * different strap.  86Box builds CR36 as `2 | (3 << 2) | (1 << 4)`
         * for a PCI card plus `vram_sizes[MB] << 5` (0 for 4MB), and CR37
         * gains 0x04 for chip >= 86C928 (vid_s3.c:10940-10955) — where the
         * ViRGE's own init, which the two lines above mirror, uses 0 in the
         * bus field and no 0x04.  Ours had been handing the Trio64 the
         * ViRGE's bytes, and the REAL ROM reads them: measured against the
         * 86Box oracle, it programmed CR40 and CR5C differently on the two
         * machines purely because of this. */
        if (vga_s3_is_trio64()) {
            vs.s3.crtc[0x36] = (vga_card_is_vlb() ? 1 : 2) | (3 << 2) | (1 << 4) | (0 << 5);  /* PCI|VLB, 4 MB (86Box s3_init) */
            vs.s3.crtc[0x37] = 1 | (7 << 5) | 0x04;
        }
        /* SR12/SR13 power on as the 25.175 MHz pair, loaded (§virge-dclk). */
        vs.s3.seq[0x12] = 0x61; vs.s3.seq[0x13] = 0x28;
        s3v_dclk_snap_loaded();
        /* CR53 power-on: the ViRGE's new MMIO on (0x08, DB019-B «Default for
         * PCI»); on the Trio64 b3 is RESERVED and the default is 00h (DB014-B
         * 10610-10620) — 0x08 opened a phantom register window at BAR0+16MB
         * from power-on until the first mode set. */
        vs.s3.crtc[0x53] = vga_s3_is_trio64() ? 0x00 : 0x08;
        if (vga_s3_is_trio64())     /* Trio64 power-on: CR40 30H (10191), CR59-5A 0000H (10830) */
            vs.s3.crtc[0x40] = 0x30;
        /* §refresh — the board's refresh setup in the BIOS's refresh-select
         * registers (setup_cfg.h monitor_refresh).  Per resolution the index
         * the 86c764 VBIOS reads (c000:10c9): 640 = CR52[6:4] · 800 =
         * CR52[7] | CR41[1:0]<<1 · 1024 = CR41[4:2] · 1280 = CR41[7:5].
         * Measured per index under the real ROM (s3trio64-vbios-regdump.log
         * rset): 60 → 59.7/60.7/59.9/60.3 Hz · 70 → 73.1/72.2/69.7/72.2 ·
         * 75 → 75.3/75.0/75.3/74.9.  The real ROM's POST zeroes both. */
        if (vga_s3_is_trio64()) {
            const setup_cfg_t *rc = setup_cfg_get();
            UINT8 hz = rc ? rc->monitor_refresh : 60;
            vs.s3.crtc[0x41] = hz == 60 ? 0x88 : hz == 70 ? 0xAD : hz == 75 ? 0xD1 : 0x00;
            vs.s3.crtc[0x52] = hz == 60 ? 0x80 : hz == 70 ? 0x10 : hz == 75 ? 0xA0 : 0x00;
        }
        vs.s3.crtc[0x59] = vga_s3_is_trio64() ? 0x00 : 0x70;   /* linear-FB base high — the aperture
                                    * itself is still increment 3 (CR58/59/5A
                                    * decode); this is only the reset value. */
        vs.s3.crtc[0x6c] = vga_s3_is_trio64() ? 0x00 : 0x01;   /* Trio64 CR6C power-on 00H (11229) */
        /* MMIO handle sentinels: §mmio-sentinel above, for BOTH cards. */
    } else if (!vga_card_is_std() && !vga_card_is_banshee()) {   /* the Voodoo3 has no Cirrus file */
        vs.cirrus.active     = 1;
        vs.cirrus.sr[0x06]   = 0x0F;
        vs.cirrus.sr[0x0F]   = 0x98;
        /* SR15 is a BIOS scratch pad (TRM §8.11), plain R/W.  The Cirrus BIOS
         * leaves the installed-VRAM code there at POST and the Win3.1 driver
         * sizes memory from it (543x+: 2 = 1 MB, 3 = 2 MB, 4 = 4 MB; 86Box
         * forces it on every read).  Seeded here so a VBIOS that does not
         * write it (the open one) still hands the driver a size. */
        switch (vs.memsize >> 20) {
        case 1: vs.cirrus.sr[0x15] = 0x02; break;
        case 2: vs.cirrus.sr[0x15] = 0x03; break;
        case 4: vs.cirrus.sr[0x15] = 0x04; break;
        default: break;
        }
        /* §cirrus-vclk — the four PLL pairs come up LOADED, not zeroed.  86Box
         * seeds exactly these at reset for id >= CLGD5420 (vid_cl54xx.c:4515),
         * which is every chip we can be; the pre-5420 set it uses otherwise is
         * the one Bochs hardcodes.  They decode to ~25.2 / 28.3 / 41.2 / 36.1
         * MHz — the VGA pair plus the two the VBIOS reprograms per mode.  Left
         * at zero the helper above would read "never programmed" and answer
         * with a crystal for any mode set that trusts the defaults. */
        vs.cirrus.sr[0x0B] = 0x66;  vs.cirrus.sr[0x1B] = 0x3B;   /* VCLK0 25.180 MHz — TRM reset table 10877 */
        vs.cirrus.gr[0x0C] = 0xFF;                                  /* GRC reset FFh (TRM 11722-11729) */
        vs.cirrus.sr[0x0C] = 0x5B;  vs.cirrus.sr[0x1C] = 0x2F;   /* VCLK1 */
        vs.cirrus.sr[0x0D] = 0x45;  vs.cirrus.sr[0x1D] = 0x30;   /* VCLK2 */
        vs.cirrus.sr[0x0E] = 0x7E;  vs.cirrus.sr[0x1E] = 0x33;   /* VCLK3 */
    }

    /* VBE defaults */
    /* §v2 bochs-display: QEMU resets its ID to ID5 — its VBIOS (bochsdisplay.c) checks for ID5 without the
     * ID0→ID5 probe bochsvga.c writes through the ports. */
    vs.vbe.cur_dispi    = vga_card_is_bdisp() ? VBE_DISPI_ID5 : VBE_DISPI_ID0;
    vs.vbe.xres         = 640;
    vs.vbe.yres         = 480;
    vs.vbe.bpp          = 8;
    vs.vbe.max_xres     = vga_dispi_max_x();     /* §std-16m — per card */
    vs.vbe.max_yres     = vga_dispi_max_y();
    vs.vbe.max_bpp      = VBE_DISPI_MAX_BPP;
    vs.vbe.base_address = VBE_DISPI_LFB_PHYSICAL_ADDRESS;

    /* Retrace timing — the power-on raster.
     *
     * ★All five fields, not just the two totals.  A raster with vblank /
     * vrstart / vrend left at 0 is a DEAD one: status-1 bit 0 (display enable)
     * then reads "blanking" forever and bit 3 never rises, and the recalc below
     * deliberately bails while the CRTC is unprogrammed (CR00/CR06 == 0), so
     * those zeros survive until the guest programs a mode.  The reference has
     * no such state — 86Box's scan runs off a timer that toggles cgastat line
     * by line whatever the CRTC holds (vid_svga.c svga_poll).
     *
     * It bites in the first thing that runs: the GD5446 VBIOS waits for the
     * display-enable bit to move before touching the CRTC —
     *
     *     12EB  mov cx, 0xFFFF        ; 5446bv.vbi, the ROM both axes run
     *     12EE  in  al, dx
     *     12EF  test al, 1
     *     12F1  loope 12EE            ; spin while bit 0 stays clear
     *
     * — and with a dead raster both of its loops burn the full 65535, which is
     * exactly the 131,071 reads of 0x3BA measured on a real-Award POST against
     * the oracle's 7.
     *
     * The values below are the 720x400 70 Hz text raster these two totals
     * already describe (449 lines: 400 displayed, retrace at 412-414), so the
     * default state is self-consistent rather than half-filled.
     *
     * ★§dots-not-hertz — 그 «자기일관» 은 손으로 적었을 때 지켜지지 않았다.
     * 옛 값은 `htotal 31 · vtotal 14285` 였는데 31 × 449 = 13,919 로 vtotal 과
     * 366 µs (프레임의 2.6%) 어긋나 있었다: 줄 기간은 31.777 을 버림한 31 이고
     * 프레임 기간은 1000000/70 이라, 둘이 다른 자에서 나왔던 것이다.  같은 함수가
     * 모드셋 때 쓰는 자로 유도하면 그 어긋남이 원리상 없어진다 — 900 dots/line
     * (100 chars × 9) 을 28.322 MHz 크리스털로 나눈 것이 이 래스터다. */
    {
        const UINT32 seed_clock = 28322000u;   /* 720x400 텍스트의 크리스털 */
        const UINT64 seed_line  = 900u;        /* htotal 100 chars × cwidth 9 */
        vs.htotal_usec  = dots_to_usec(seed_line,        seed_clock);  /*    32 */
        vs.vtotal_usec  = dots_to_usec(seed_line * 449u, seed_clock);  /* 14268 = 70.09 Hz */
        vs.vblank_usec  = dots_to_usec(seed_line * 400u, seed_clock);  /* 12711 */
        vs.vrstart_usec = dots_to_usec(seed_line * 412u, seed_clock);  /* 13092 */
        vs.vrend_usec   = dots_to_usec(seed_line * 414u, seed_clock);  /* 13156 */
    }

    /* Blink / cursor */
    vs.blink_counter = 16;  /* ~1.875 Hz at 60 Hz update */
    vs.cs_counter    = 16;
    vs.cs_visible    = 0;

    /* Initialize charmap from built-in 8x16 font (32 bytes/char stride) */
    for (unsigned ch = 0; ch < 256; ch++) {
        for (unsigned row = 0; row < 16; row++)
            vs.vga_charmap[(ch << 5) + row] = vgafont16[ch * 16 + row];
        for (unsigned row = 16; row < 32; row++)
            vs.vga_charmap[(ch << 5) + row] = 0;
    }

    serial_print("[VGA] State initialized to defaults\n");
}

/* ================================================================== */
/* I/O read handler                                                    */
/* ================================================================== */

/* §vsync-first-line — is the beam on the ONE scanline that starts vertical
 * retrace?
 *
 * 0x3DA bit 3 below answers the wider question ("anywhere inside the retrace
 * window").  The 8514/A DISP_STAT bit at 0x02E8 is narrower: the reference
 * tests `svga->vc == svga->vsyncstart` (vid_s3.c, case 0x2e8) — exactly one
 * scanline, because its renderer counts scanlines.  Our scanout is time-based,
 * so that same line is [vrstart, vrstart + htotal).
 *
 * ★Lives here, next to the 3DA path, so both read the same §scanout-cadence
 * anchor.  A second copy of this phase arithmetic in the S3 module would drift
 * from this one the first time the anchor changes. */
BOOLEAN vga_in_vsync_first_line(void)
{
    extern UINT64 g_vga_frame_tsc;

    if (vs.vtotal_usec == 0 || vs.htotal_usec == 0)
        return FALSE;

    UINT64 since = g_vga_frame_tsc ? tsc_to_us(guest_now() - g_vga_frame_tsc)
                                   : tsc_to_us(guest_now());
    UINT64 display_usec = since % vs.vtotal_usec;
    return display_usec >= vs.vrstart_usec &&
           display_usec <  vs.vrstart_usec + vs.htotal_usec;
}

static BOOLEAN g_vga_io_bypass;   /* vga_port_read/write — see there */
/* The beam's place in the frame, µs since the start of the frame we are producing.
 * §scanout-cadence: phase measured from the frame we are actually producing
 * (vga_render's anchor), not a free-running clock. */
extern UINT64 g_vga_frame_tsc;   /* vga_render's frame anchor */
static UINT64 vga_beam_phase_us(UINT32 vtotal)
{
    UINT64 since = g_vga_frame_tsc ? tsc_to_us(guest_now() - g_vga_frame_tsc)
                                   : tsc_to_us(guest_now());
    return since % vtotal;
}

/* In vertical retrace now — the 3DA bit 3 rule, without the read's side effects
 * (a card status register that mirrors it: Banshee status bit 6). */
BOOLEAN vga_vretrace_now(void)
{
    UINT32 vt, vrs, vre;
    vga_retrace_window(&vt, &vrs, &vre);
    if (!vt) return FALSE;
    UINT64 d = vga_beam_phase_us(vt);
    return d >= vrs && d <= vre;
}

void vga_retime(const char *why) { calculate_retrace_timing(why); }

static UINT8 vga_io_read_inner(UINT16 port)
{
    if (!g_vga_io_bypass && !vga_pci_io_on()) return 0xFF;   /* PCI04 b0: I/O not decoded */
    UINT8 retval;

    /*
     * Mono/color emulation filtering:
     * If in color mode, reads from 0x3B0-0x3BF return 0xFF.
     * If in mono mode, reads from 0x3D0-0x3DF return 0xFF.
     */
    if ((port >= 0x03B0) && (port <= 0x03BF) &&
        vs.misc_output.color_emulation)
        return 0xFF;
    if ((port >= 0x03D0) && (port <= 0x03DF) &&
        !vs.misc_output.color_emulation)
        return 0xFF;

    switch (port) {

    /* ---- Input Status 1 ---- */
    case 0x03BA:    /* monochrome */
    case 0x03DA:    /* color */
    {
        /*
         * bit 3: Vertical Retrace (1 = in vretrace)
         * bit 0: Display Enable  (1 = in blanking)
         *
         * Reading resets attribute controller flip-flop.
         *
         * bit 2: both S3 parts read it as 1 ("Reserved = 1", DB019-B 3?AH txt
         * 7626; DB014-B the same — virgerb, t64rb).  Standard VGA has the
         * light-pen switch there; the GD5446 is judged by its own suite.
         */
        retval = vga_card_is_s3() ? 0x04 : 0;
        g_dbg_3da_reads++;   /* for vbe.c d3da= bank-switch correlation */
        if (g_vgatr_on) vgatr_poll(port);
        UINT32 rw_vtotal, rw_vrstart, rw_vrend;
        UINT64 beam_usec = (UINT64)-1;          /* §vdt-mux — frame phase, if known */
        vga_retrace_window(&rw_vtotal, &rw_vrstart, &rw_vrend);   /* §raster-invariant */
        if (rw_vtotal > 0) {
            UINT64 display_usec = vga_beam_phase_us(rw_vtotal);
            beam_usec = display_usec;
            /* CR17 b7 = 0: «Vertical and horizontal retrace pulses always
             * inactive» on both S3 parts (DB014-B 8539-8543, DB019-B 8642-8645;
             * vgastd cr17b7_stop). */
            if (display_usec >= rw_vrstart &&
                display_usec <= rw_vrend &&
                !(vga_card_is_s3() && !(vs.CRTC.reg[0x17] & 0x80)))
                retval |= 0x08;
            {   extern int g_rp_on; extern void row_probe(char, UINT32, UINT32, UINT32);   /* §row-probe */
                static UINT8 vr_prev;
                if ((retval & 0x08) && !vr_prev) {
                    if (__builtin_expect(g_rp_on > 0, 0)) row_probe('R', (UINT32)display_usec, 0, 0);
                }
                /* §retrace-freeze — the first read once vertical sync has BEGUN, whether or not the pulse is still up: it lasts
                 * two lines (~60 µs), and in HYBRID the guest's wait loop may change engines across it (a 0.2–0.5 ms gap in the
                 * reads).  Such a guest goes on without having read bit 3 and draws over the page just shown (DX-Ball, Win98
                 * Trio64 · 2026-12-29: that frame came out as the one after next). */
                if (display_usec >= rw_vrstart) vga_raster_retrace_seen();
                vr_prev = retval & 0x08; }
            /* §vr-served — 「게스트에게 귀선이라고 «답한» 횟수」.
             * 창이 열리는지(VR-RATE)와 폴이 창에 드는지(VR-PROBE)는 이미 재는데,
             * 정작 대기 루프가 빠져나오는 근거는 이 반환값이다.  창이 열리고
             * 폴이 들어가도 이 수가 프레임률과 같으면 대기는 «본 대로» 끝난 것이고,
             * 크게 크면 게스트가 보고도 안 나간 것이다 — 그 둘은 고칠 자리가 다르다.
             * DBG_CLASSES=VR 로 켠다(1초에 한 줄). */
            {
                static UINT64 served, reads, rep_us;
                if (debug_class_is_on(DBG_CLS_VR)) {
                    reads++;
                    if (retval & 0x08) served++;
                    UINT64 nu = tsc_to_us(guest_now());
                    /* 폴 사이 간격이 짧으면 «대기 루프 안» 이다 — 그 합이 대기가
                     * 먹는 벽시계다.  긴 간격(50 us 초과)은 루프 밖 = 데모의 몫. */
                    static UINT64 prev_us, in_loop_us, out_us;
                    if (prev_us) {
                        UINT64 g = nu - prev_us;
                        if (g <= 50) in_loop_us += g; else out_us += g;
                    }
                    /* §vr-phase — 「대기에 «들어설 때» 빔이 어디 있나」.
                     * 200 us 넘는 간격 뒤의 첫 읽기 = 새 대기 진입.  그 순간의 위상을
                     * vtotal 을 8등분한 통에 넣는다.  실기라면 ISR 이 귀선 «직전» 에
                     * 떨어져 마지막 통에 몰려야 하고, 앞쪽 통에 몰리면 매 진입마다
                     * 프레임 하나를 통째로 기다린다는 뜻이다. */
                    static UINT64 ph_bucket[8], ph_entries, ph_wait_sum, ph_wait_n, ph_entry_us;
                    if (!prev_us || nu - prev_us > 200) {
                        ph_entries++;
                        ph_entry_us = nu;
                        ph_bucket[(display_usec * 8) / (rw_vtotal ? rw_vtotal : 1)]++;
                    }
                    if ((retval & 0x08) && ph_entry_us) {
                        ph_wait_sum += nu - ph_entry_us; ph_wait_n++; ph_entry_us = 0;
                    }
                    prev_us = nu;
                    if (!rep_us) rep_us = nu;
                    else if (nu - rep_us >= 1000000ULL) {
                        UINT64 tot = in_loop_us + out_us;
                        serial_printf("[vr-phase] 진입 %u/s  평균대기 %u us  "
                                      "| 위상통(vtotal %u us, vrstart %u us): "
                                      "%u %u %u %u %u %u %u %u\n",
                                      (UINT64)ph_entries, (UINT64)(ph_wait_n ? ph_wait_sum / ph_wait_n : 0),
                                      (UINT64)rw_vtotal, (UINT64)rw_vrstart,
                                      ph_bucket[0], ph_bucket[1], ph_bucket[2], ph_bucket[3],
                                      ph_bucket[4], ph_bucket[5], ph_bucket[6], ph_bucket[7]);
                        for (int q = 0; q < 8; q++) ph_bucket[q] = 0;
                        ph_entries = ph_wait_sum = ph_wait_n = 0;
                        serial_printf("[vr-served] 읽기 %u/s  중 귀선응답 %u/s  "
                                      "| 대기루프 %u ms/s (%u%%)  데모몫 %u ms/s\n",
                                      (UINT64)reads, (UINT64)served,
                                      (UINT64)(in_loop_us / 1000),
                                      (UINT64)(tot ? in_loop_us * 100 / tot : 0),
                                      (UINT64)(out_us / 1000));
                        reads = served = 0; in_loop_us = out_us = 0; rep_us = nu;
                    }
                }
            }
#if DEBUG_VGA_VR
        /* DBG_CLASSES=VR — does the guest's poll ever LAND in the retrace
             * window?  Everything upstream measures correct (render 70/s, window
             * 62 us at 0.43% duty, exactly like the real part) yet the guest sees
             * rising edges at 35/s.  A loop polling every 0.14 us cannot miss a
             * 62 us window unless it stops polling for longer than that — so the
             * quantity is the READ-TO-READ GAP that straddles the window. */
            {
                static UINT64 rep_us, prev_us, anchor_seen, gap_max, straddle_max;
                static UINT32 frames, hits, misses;
                static UINT8  hit_this_frame;
                static UINT32 prev_disp;
                if (debug_class_is_on(DBG_CLS_VR) && vs.vtotal_usec) {
                    UINT64 nu = tsc_to_us(guest_now());
                    UINT32 disp = (UINT32)display_usec;

                    if (g_vga_frame_tsc != anchor_seen) {      /* new frame */
                        if (anchor_seen) { frames++; if (hit_this_frame) hits++; else misses++; }
                        anchor_seen = g_vga_frame_tsc;
                        hit_this_frame = 0;
                    }
                    if (disp >= vs.vrstart_usec && disp <= vs.vrend_usec)
                        hit_this_frame = 1;

                    if (prev_us) {
                        UINT64 gap = nu - prev_us;
                        if (gap > gap_max) gap_max = gap;
                        /* A gap that JUMPED OVER the window: previous read before
                         * it, this one after. */
                        if (prev_disp < vs.vrstart_usec && disp > vs.vrend_usec
                            && gap > straddle_max)
                            straddle_max = gap;
                    }
                    prev_us = nu; prev_disp = disp;

                    if (!rep_us) rep_us = nu;
                    else if (nu - rep_us >= 2000000ULL) {
                        UINT64 dt = nu - rep_us;
                        serial_printf("[VGA-VR] frames=%d/s  window HIT=%d/s  MISS=%d/s"
                                      "  max read-gap=%d us  max straddle=%d us\n",
                                      (INT64)(frames * 1000000ULL / dt),
                                      (INT64)(hits * 1000000ULL / dt),
                                      (INT64)(misses * 1000000ULL / dt),
                                      (INT64)gap_max, (INT64)straddle_max);
                        frames = hits = misses = 0; gap_max = straddle_max = 0; rep_us = nu;
                    }
                }
            }
#endif /* DEBUG_VGA_VR */
            /* vertical half = display end, all three cards.  GD5446 TRM 4869-4870
             * names b0 «Display Enable» but describes it as «blanking active»;
             * the CR15/CR16 window breaks SR CREDITS' start/pan pair (vgastd
             * cr16_b7_3da is SILENT for it). */
            if (display_usec >= vs.vblank_usec) {
                retval |= 0x01;
            } else if (vs.htotal_usec > 0) {
                UINT64 line_usec = display_usec % vs.htotal_usec;
                if (line_usec >= vs.hbstart_usec &&
                    line_usec <= vs.hbend_usec)
                    retval |= 0x01;
            }
        }

        /* ---- bits 5:4: diagnostic video feedback ----
         * Graphics modes: the READ itself drives them.  Reference (vid_svga.c,
         * case 0x3da):
         *
         *     if (svga->cgastat & 0x01) svga->cgastat &= ~0x30;
         *     else                      svga->cgastat ^= 0x30;
         *
         * i.e. they clear while bit 0 (blanking) is set and otherwise flip on
         * every read.  We returned 0 for both forever; the oracle's 0x38 in a
         * real-Award POST is exactly these two bits riding along with the
         * retrace bit.  The state has to persist between reads, so it lives
         * here rather than being recomputed. */
        /* §vdt-mux — in an alphanumeric mode the two bits are what the spec
         * says they are: the colour outputs AR12 b5-4 selects (00 = P2,P0 ·
         * 01 = P5,P4 · 10 = P3,P1 · 11 = P7,P6; DB019-B 9300-9310 · 7646-7650),
         * taken at the beam position (virgemix isr1_vdt_mux*); the same in a
         * standard 16-colour planar mode (vgastd isr1_mux_gfx*) and mode 13h
         * (isr1_mux_256).  The cards' extended modes keep the reference's toggle — the per-pixel attribute output of
         * every graphics path is not computed here, and the Win3.1 386-enh VDD
         * polls these bits on the desktop and needs them to CHANGE while the
         * display is active (without it it takes a different, flat fill path);
         * live pixel data does that on the card, the toggle stands in for it. */
        {
            static UINT8 stat1_diag;      /* bits 5:4 only */
            UINT8 c;
            UINT32 bl = 0, bd = 0;
            if (beam_usec != (UINT64)-1 && vs.htotal_usec) {
                bl = (UINT32)(beam_usec / vs.htotal_usec);
                bd = (UINT32)((beam_usec % vs.htotal_usec)
                              * (((UINT64)vs.CRTC.reg[0x00] + 5u)
                                 * (((vs.sequencer.reg1 & 1) ? 8u : 9u)
                                    << (vs.x_dotclockdiv2 ? 1 : 0)))
                              / vs.htotal_usec);
            }
            if (!(retval & 0x01) && beam_usec != (UINT64)-1 && vs.htotal_usec &&
                (vga_text_attr_out(bl, bd, &c) || vga_gfx_attr_out(bl, bd, &c))) {
                static const UINT8 HI[4] = { 2, 5, 3, 7 }, LO[4] = { 0, 4, 1, 6 };
                UINT8 m = (UINT8)((vs.attribute_ctrl.color_plane_enable >> 4) & 3);
                stat1_diag = (UINT8)((((c >> HI[m]) & 1) << 5) | (((c >> LO[m]) & 1) << 4));
            } else if (retval & 0x01) stat1_diag = 0;
            else                      stat1_diag ^= 0x30;
            retval |= stat1_diag;
        }

        /* Vretrace OFF→ON edge instrumentation.  Guest detects retrace
         * start by polling bit 3 — the FIRST read where bit 3 transitions
         * is the host TSC the demo will see as the retrace start.  Log
         * the host TSC + guest TSC on each such transition so jitter
         * between consecutive frames can be computed offline.
         *
         * Used to diagnose SR's `syncronize` failures: that routine
         * measures the elapsed PIT count between two vretrace starts
         * twice and requires the two measurements to agree within ±32
         * ticks (~27 µs).  If frame-to-frame jitter exceeds that, all 32
         * retries fail and frametime stays 0, breaking the copper system. */
        {
            static UINT8 prev_bit3 = 0;
            UINT8 cur_bit3 = (retval >> 3) & 1;
            /* §scroll-probe — the same question in the scroll timeline: does the
             * guest actually POLL for retrace, and what period does it observe?
             * A guest that paces on our vretrace must see edges exactly one
             * render period apart, because the 3DA phase is anchored to
             * vga_render's own frame anchor.  If the observed period differs
             * from the render period, we are advertising a retrace we do not
             * produce; if the guest never reads 0x3DA at all, it is not
             * retrace-paced and the whole vsync line of inquiry is closed. */
            if (scroll_log_on()) {
                static UINT32 reads_since;
                static UINT64 last_rd, run_start;   /* §frame-split — a poll run = reads < 300 µs apart */
                UINT64 now_us = tsc_to_us(guest_now());
                if (now_us - last_rd > 300) run_start = now_us;
                last_rd = now_us;
                reads_since++;
                if (cur_bit3 && !prev_bit3) {
                    serial_printf("[scrollv] vr_on t=%llu polls=%u vtotal=%llu wait=%llu\n",
                                  now_us,
                                  (UINT64)reads_since, (UINT64)vs.vtotal_usec,
                                  now_us - run_start);
                    reads_since = 0;
                }
            }
            if (cur_bit3 && !prev_bit3) {
                debug_printf(DBG_CLS_VR,
                    "vr_on guest_us=%d host_us=%d vtotal_us=%d vrstart_us=%d vrend_us=%d\n",
                    (UINT64)tsc_to_us(guest_now()),
                    (UINT64)(tsc_rdtsc() / (UINT64)tsc_per_us),
                    (UINT64)vs.vtotal_usec,
                    (UINT64)vs.vrstart_usec,
                    (UINT64)vs.vrend_usec);
            }
            prev_bit3 = cur_bit3;
        }


        vs.attribute_ctrl.flip_flop = 0;
        /* GD5446 GRE[3] Static Clock: «VCLK and MCLK are gated off» (TRM 11853-
         * 11856) — the CRTC stops, so the status bits hold (cl46res
         * gre_b3_static). */
        {
            static UINT8 s_held;
            if (vs.cirrus.active && (cirrus_gre() & 0x08)) return s_held;
            s_held = retval;
        }
        /* 진단 노브 (12-10 · 대조 벤치 H7): `VGA_3DA_QEMU=1` — QEMU std VGA 처럼 읽을 때마다 비트 0 · 3 을 뒤집어 돌려준다
         *   (QEMU vga_ioport_read: st01 ^= ST01_V_RETRACE | ST01_DISP_ENABLE — 실기 타이밍이 아님).  게임의 귀선 기다림 고리가
         *   대조군에서 짧아지는지 가르기 위한 것.  제품 경로 아님. */
        {
            static int q3da = -1; static UINT8 q3da_st;
            if (q3da < 0) { const char *e = getenv("VGA_3DA_QEMU"); q3da = (e && e[0] == '1'); }
            if (q3da) { q3da_st ^= 0x09; retval = (UINT8)((retval & ~0x09) | q3da_st); }
        }
        return retval;
    }

    /* ---- Attribute Controller ---- */
    case 0x03C0:
        /* S3: the index reads at 3C0 whatever the AFF state (DB019-B, DB014-B
         * 9096-9100; reads do not toggle it). */
        if (vs.attribute_ctrl.flip_flop == 0 || vga_card_is_s3()) {
            return (vs.attribute_ctrl.video_enabled << 5) |
                   vs.attribute_ctrl.address;
        }
        return 0;

    case 0x03C1:
        switch (vs.attribute_ctrl.address) {
        case 0x00: case 0x01: case 0x02: case 0x03:
        case 0x04: case 0x05: case 0x06: case 0x07:
        case 0x08: case 0x09: case 0x0A: case 0x0B:
        case 0x0C: case 0x0D: case 0x0E: case 0x0F:
            return vs.attribute_ctrl.palette_reg[vs.attribute_ctrl.address];
        case 0x10:
            return (vs.attribute_ctrl.mode_ctrl.graphics_alpha << 0) |
                   (vs.attribute_ctrl.mode_ctrl.display_type << 1) |
                   (vs.attribute_ctrl.mode_ctrl.enable_line_graphics << 2) |
                   (vs.attribute_ctrl.mode_ctrl.blink_intensity << 3) |
                   (vs.attribute_ctrl.mode_ctrl.pixel_panning_compat << 5) |
                   (vs.attribute_ctrl.mode_ctrl.pixel_clock_select << 6) |
                   (vs.attribute_ctrl.mode_ctrl.internal_palette_size << 7);
        case 0x11:
            return vs.attribute_ctrl.overscan_color;
        case 0x12:
            return vs.attribute_ctrl.color_plane_enable;
        case 0x13:
            return vs.attribute_ctrl.horiz_pel_panning;
        case 0x14:
            return vs.attribute_ctrl.color_select;
        default:
            return 0;
        }

    /* ---- Input Status 0 ---- */
    /* ---- Input Status 0 ---- */
    case 0x03C2:
        /* §dac-sense — bit4 is the DAC COMPARATOR, not a constant.  Real VGA
         * feeds palette entry 0 into a comparator and reports whether the beam
         * is above threshold; the reference models it as "sum of entry 0's
         * R+G+B >= 0x4e -> 0, else 0x10" with a monitor cable attached
         * (86Box vid_svga.c:594-599, cable_connected defaults to 1 at :1823).
         *
         * This is the monitor/DAC sense every VGA BIOS probes at POST, and
         * returning a constant 0 made ours answer "bright" where the reference
         * answers "dark".  Measured: the S3 Trio64 VBIOS branches on it and
         * left CR40 bit5 and CR5C bit6 set on our machine and clear on the
         * oracle — the whole residue of the vbiosreg-trio64 axis.
         *
         * Shared VGA, deliberately: this is vid_svga.c's own arm, not a card
         * extension, and every card in the reference inherits it. */
        {
            UINT32 sum = (UINT32)vs.pel.data[0].red
                       + (UINT32)vs.pel.data[0].green
                       + (UINT32)vs.pel.data[0].blue;
            /* bit 7: ViRGE vertical-retrace interrupt pending (vbe.c §virge-irq) */
            if (vga_card_is_banshee()) return banshee_isr0();   /* its own sense threshold (banshee.c) */
            return (UINT8)((sum >= 0x4E ? 0x00 : 0x10) | s3v_isr0_bit7());
        }

    /* ---- VGA Enable ---- */
    case 0x03C3:
        return vs.vga_enabled;

    /* ---- Sequencer ---- */
    case 0x03C4:
        /* GD5446: after writing index 10h/30h/…/F0h (11h/31h/…) to 3C4, a read
         * of 3C4 returns the three stored low cursor bits in b7-5 (TRM 10998-
         * 11002, 11040-11041; cl46res sr10_lo_rd / sr11_lo_rd). */
        if (vs.cirrus.active && (vs.sequencer.index & 0x1F) == 0x10)
            return (UINT8)(0x10 | ((vs.cirrus.hwc_x & 7) << 5));
        if (vs.cirrus.active && (vs.sequencer.index & 0x1F) == 0x11)
            return (UINT8)(0x11 | ((vs.cirrus.hwc_y & 7) << 5));
        return vs.sequencer.index;

    case 0x03C5:
        switch (vs.sequencer.index) {
        case 0:     /* Reset */
            return vs.sequencer.reset1 | (vs.sequencer.reset2 << 1);
        case 1:     /* Clocking Mode */
            return vs.sequencer.reg1;
        case 2:     /* Map Mask */
            return vs.sequencer.map_mask;
        case 3:     /* Character Map Select */
            return vs.sequencer.char_map_select;
        case 4:     /* Memory Mode */
            /* Decoded bits from the fields (they also move on internal paths
             * like a VBE mode set, which never touch seq4_raw); everything the
             * register does not decode comes back as the guest wrote it. */
            return (vs.sequencer.seq4_raw & ~0x0Eu) |
                   (vs.sequencer.extended_mem << 1) |
                   (vs.sequencer.odd_even << 2) |
                   (vs.sequencer.chain_four << 3);
        default:
            /* S3: sequencer indices 5, 6 and 7 DO NOT EXIST and read back 0xFF
             * (86Box vid_s3.c:3484 — `if ((seqaddr >= 5) && (seqaddr < 8))
             * return 0xff;`).  We returned the stored byte instead, which the
             * Trio64 differential fuzz caught on 500 of 500 cases: oracle FF,
             * ours 00, on the SR07 column alone.  Gated on the card, above the
             * Cirrus branch — on Cirrus these same indices are real registers
             * (SR06 unlock, SR07 mode) and that path is untouched. */
            if (vga_card_is_s3() && vs.sequencer.index >= 0x05 &&
                vs.sequencer.index <= 0x07)
                return 0xFF;
            /* S3 extended sequencer 0x10-0x1F reads back what was written
             * (86Box vid_s3.c:3470).  The write arm stores it; without the
             * matching read a driver that verifies its own PLL programming sees
             * zeros. */
            if (vga_card_is_s3() && vs.sequencer.index >= 0x08 &&
                vs.sequencer.index <= 0x1F) {
                if (vs.sequencer.index == 0x16) return (UINT8)(s3_clk_count_now() >> 8);   /* §clk-test */
                if (vs.sequencer.index == 0x17) return (UINT8)s3_clk_count_now();
                return vs.s3.seq[vs.sequencer.index];   /* §s3-seq-low */
            }
            /* Cirrus extended sequencer (SR06 unlock state, SR07 mode,
             * SR0F DRAM size, VCLK, etc.).  clext cirrus_check() writes
             * SR06=0x92 and expects to read back 0x12 (unlocked). */
            if (vs.cirrus.active && vs.sequencer.index >= 0x05 &&
                vs.sequencer.index <= 0x1F) {
                /* GD5428: past SR6 the file reads FFh until SR6 holds the 12h key
                 * (86Box gd54xx_in 0x3c5 — `seqaddr > 6 && !unlocked`). */
                if (vs.sequencer.index > 6 && cirrus_locked()) return 0xFF;
                UINT8 v = vs.cirrus.sr[vs.sequencer.index];
                /* GD5428 memory / bus readbacks (86Box gd54xx_in 0x3c5): SR0A b4-3 and
                 * SR0F b4-3 = the installed VRAM (2 MB → 11b, 1 MB → 10b, 512 KB → 01b),
                 * SR0F b7 only for 4 MB; SR15 is a plain scratch pad below the 5430;
                 * SR17 b5-3 = the GD5428's own bus code (VESA = 6). */
                if (cirrus_chip_id() < CIRRUS_ID_CLGD5429) {
                    UINT8 mb = vs.memsize >= (2u << 20) ? 0x18 : vs.memsize >= (1u << 20) ? 0x10 : 0x08;
                    if (vs.sequencer.index == 0x0A) return (UINT8)((v & ~0x1Au) | mb);
                    if (vs.sequencer.index == 0x0F) return (UINT8)((v & ~0x98u) | mb);
                    if (vs.sequencer.index == 0x17)
                        return (UINT8)((v & ~0x38u) | (6u << 3));   /* CL_GD5428_SYSTEM_BUS_VESA */
                    if (vs.sequencer.index == 0x15) return (UINT8)(v & 0xF0u);   /* size code is 5430+ */
                }
                /* SR17 Configuration Readback: bits 5:3 are the SYSTEM BUS TYPE,
                 * reported by hardware (not the raw stored byte).  The GD5446 Win3.1
                 * driver (CL-GD5436/46) reads SR17 to decide whether a linear
                 * framebuffer aperture is available: PCI → linear, else the banked
                 * 0xA0000 window.  We emulate a PCI GD5446, so insert PCI (0x20 =
                 * CL_GD543X_SYSTEM_BUS_PCI<<3).  Without this the driver saw bus=0,
                 * fell back to the window, and only the top half rendered.  (86Box
                 * vid_cl54xx.c gd54xx_in case 0x17.) */
                if (vs.sequencer.index == 0x17)
                    v = (UINT8)((v & ~0x38u) | 0x20u);
                if (vs.sequencer.index == 0x08 && cirrus_is_5434()) v = cirrus_sr8_read();    /* §cl-ddc (86Box: DDC on 5434+) */
                if (vs.sequencer.index == 0x18) v = cirrus_sr18_read();   /* §cl-sg */
                return v;
            }
            return 0;
        }

    /* ---- DAC / PEL ---- */
    case 0x03C6:    /* PEL Mask / Cirrus hidden DAC */
        if (vs.cirrus.active && !cirrus_locked()) {
            /* TRM 12646-12649 / 13297-13299: four reads of the pixel mask arm
             * the HDR; «the next write or read» accesses it and disarms, so a
             * pel-mask restore written after reading the HDR lands on the mask
             * (the driver's blank-then-restore during a palette reload).  The
             * four arming reads return the pixel mask (86Box returns the HDR on
             * the 4th). */
            UINT8 v;
            if (vs.cirrus.hidden_dac_lockidx == 4) {
                /* «CL-GD 5428 does not lock the register when it's read» (86Box
                 * gd54xx_in 0x3c6) — it stays armed; the 5446 disarms. */
                if (cirrus_chip_id() != CIRRUS_ID_CLGD5428)
                    vs.cirrus.hidden_dac_lockidx = 0;
                v = vs.cirrus.hidden_dac;
            } else {
                vs.cirrus.hidden_dac_lockidx++;
                v = vs.pel.mask;
            }
            return v;
        }
        return vs.pel.mask;

    case 0x03C7:    /* DAC State */
        if (vs.cirrus.active) vs.cirrus.hidden_dac_lockidx = 0;   /* 86Box: PEL-index access resets HDR arm */
        return vs.pel.dac_state;

    case 0x03C8:    /* PEL Address Write Mode */
        if (vs.cirrus.active) vs.cirrus.hidden_dac_lockidx = 0;
        return vs.pel.write_data_register;

    case 0x03C9:    /* PEL Data Register */
        if (vs.cirrus.active) vs.cirrus.hidden_dac_lockidx = 0;
        /* GD5446 SR12[1]: the DAC data port reads the extended LUT too (entries
         * 256+, TRM 11087-11092; cl46res extlut_rd), the same 3-cycle walk. */
        if (vs.cirrus.active && (vs.cirrus.sr[0x12] & 0x02) && vs.pel.dac_state == 0x03) {
            UINT8 xi = (UINT8)(vs.pel.read_data_register & 0x0F);
            retval = vs.pel.read_data_cycle == 0 ? vs.cirrus.ext_pal[xi].r
                   : vs.pel.read_data_cycle == 1 ? vs.cirrus.ext_pal[xi].g
                                                 : vs.cirrus.ext_pal[xi].b;
            if (++vs.pel.read_data_cycle >= 3) {
                vs.pel.read_data_cycle = 0;
                vs.pel.read_data_register++;
            }
            return retval;
        }
        if (vs.pel.dac_state == 0x03) {
            switch (vs.pel.read_data_cycle) {
            case 0:
                retval = vs.pel.data[vs.pel.read_data_register].red;
                break;
            case 1:
                retval = vs.pel.data[vs.pel.read_data_register].green;
                break;
            case 2:
                retval = vs.pel.data[vs.pel.read_data_register].blue;
                break;
            default:
                retval = 0;
            }
            vs.pel.read_data_cycle++;
            if (vs.pel.read_data_cycle >= 3) {
                vs.pel.read_data_cycle = 0;
                vs.pel.read_data_register++;
            }
        } else {
            retval = 0x3F;
        }
        return retval;

    /* ---- Feature Control (read) ---- */
    case 0x03CA:
        return g_feature_ctrl;

    /* ---- Misc Output (read) ---- */
    case 0x03CC:
        return ((vs.misc_output.color_emulation  & 0x01) << 0) |
               ((vs.misc_output.enable_ram       & 0x01) << 1) |
               ((vs.misc_output.clock_select     & 0x03) << 2) |
               ((vs.misc_output.select_high_bank & 0x01) << 5) |
               ((vs.misc_output.horiz_sync_pol   & 0x01) << 6) |
               ((vs.misc_output.vert_sync_pol    & 0x01) << 7);

    /* ---- Graphics Controller ---- */
    case 0x03CE:
        return vs.graphics_ctrl.index;

    case 0x03CF:
        switch (vs.graphics_ctrl.index) {
        /* Cirrus GRB[2] extends GR0/GR1 to 8 bits (TRM 11691-11692). */
        case 0: return (vs.cirrus.active && (vs.cirrus.gr[0x0B] & 0x04))
                       ? vs.cirrus.gr[0x00] : vs.graphics_ctrl.set_reset;
        case 1: return (vs.cirrus.active && (vs.cirrus.gr[0x0B] & 0x04))
                       ? vs.cirrus.gr[0x01] : vs.graphics_ctrl.enable_set_reset;
        case 2: return vs.graphics_ctrl.color_compare;
        case 3:
            return ((vs.graphics_ctrl.raster_op & 0x03) << 3) |
                   ((vs.graphics_ctrl.data_rotate & 0x07) << 0);
        case 4: return vs.graphics_ctrl.read_map_select;
        case 5:
            /* ★§gr05-raw — read back the byte the guest WROTE, not a byte
             * reassembled from the decoded fields.
             *
             * Cirrus overloads GR05's write-mode field to THREE bits (extended
             * write modes 4/5 = colour expand, gated by GR0B bit2 EXT_WRITE), and
             * the reassembly above put back only `write_mode & 0x03` — so bit 2
             * was written by the guest, stored, honoured by the write path
             * (vga_mem.c reads `vs.cirrus.gr[0x05] & 7`), and then **lost on
             * read-back**.  The reference has no such seam: 86Box's 0x3CF read is
             * `ret = svga->gdcreg[gdcaddr]`, the raw file.
             *
             * ★What that cost, measured 2026-08-15 on the Win95 first-boot dialog:
             * the driver writes GR05=0x44 (ext write mode 4), reads it back, gets
             * 0x40, concludes the card did not take the extended mode — and skips
             * the drawing call.  The caption ✕ button was simply never drawn, and
             * NOTHING in the video path looked wrong, because nothing in the video
             * path ever ran.  Both axes' guest-read streams were identical across
             * 128 reads except this one byte (`p3cf05=44` vs `=40`).
             *
             * gr[0x05] is written by the ONE GR05 writer below, which also decodes
             * the fields — so this is the §one-reader form, not a second store.
             * (GRB[2] 1→0 also clears bit 2 — an extended-mode bit no decoded
             * field carries.) */
            return vs.cirrus.gr[0x05];
        case 6:
            return ((vs.graphics_ctrl.memory_mapping & 0x03) << 2) |
                   ((vs.graphics_ctrl.chain_odd_even & 0x01) << 1) |
                   ((vs.graphics_ctrl.graphics_alpha & 0x01) << 0);
        case 7: return vs.graphics_ctrl.color_dont_care;
        case 8: return vs.graphics_ctrl.bitmask;
        default:
            /* Cirrus extended graphics: bank selects (0x09/0x0A/0x0B),
             * BLT color/mask extension (0x10-0x15), BitBLT engine
             * (0x20-0x3F).  GR 0x16-0x1F are RESERVED on the GD5446 —
             * the real ROM (and 86Box) leave an unhandled extended index
             * at the read default of 0xFF rather than reading back a
             * stored byte.  We were returning cirrus.gr[] for the whole
             * 0x09-0x3F span, so GR 0x18 read back a stale 0x04 instead of
             * 0xFF; match the hardware and return 0xFF for the reserved
             * gap. */
            /* GR16-GR1F are defined on the GD5446 (TRM §8.25-8.29, §6.28):
             * GR17[1:0]:GR16 the running vertical line counter, GR17[4] the
             * V-Port status (no capture source → 0), the rest stored. */
            /* GD5428 locked: GR10 and up read FFh (86Box gd54xx_in 0x3cf). */
            if (vs.cirrus.active && vs.graphics_ctrl.index >= 0x10 && cirrus_locked())
                return 0xFF;
            if (vs.cirrus.active && (vs.graphics_ctrl.index == 0x16 ||
                                     vs.graphics_ctrl.index == 0x17)) {
                UINT32 line = cirrus_line_counter();
                if (vs.graphics_ctrl.index == 0x16) return (UINT8)line;
                return (UINT8)((vs.cirrus.gr[0x17] & 0xEC) | ((line >> 8) & 0x03));
            }
            if (vs.cirrus.active && vs.graphics_ctrl.index >= 0x09 &&
                vs.graphics_ctrl.index <= 0x3F)
                return vs.cirrus.gr[vs.graphics_ctrl.index];
            /* S3: GDC 0x09-0x0F are not a card extension, they are the top of
             * the ordinary index space, and the shared 86Box path stores them
             * for any card that does not claim them (vid_svga.c:
             * gdcreg[gdcaddr & 0xf]; vid_s3.c has no 0x3cf case at all).  The
             * Trio64 fuzz caught this on GR0B: oracle echoed the write, we
             * returned 0, on 378 of 500 cases — the 122 that agreed are the
             * ones whose masked value happened to be 0.
             * Indices above 0x0F are left unmodelled rather than guessed: the
             * reference masks the index to 4 bits there, which would alias them
             * onto the standard registers, and nothing exercises it yet. */
            if (vga_card_is_s3() && vs.graphics_ctrl.index >= 0x09 &&
                vs.graphics_ctrl.index <= 0x0F)
                return vs.s3.gr[vs.graphics_ctrl.index];
            return 0;
        }

    /* ---- CRTC ---- */
    case 0x03B4:    /* monochrome */
    case 0x03D4:    /* color */
        return vs.CRTC.address;

    case 0x03B5:    /* monochrome */
    case 0x03D5:    /* color */
        /* Cirrus chip-ID register (read-only): clext_101280 / clext_101282
         * read CRTC 0x27 to identify the part.  GD5446 = 0xB8. */
        /* GD5428 locked: the extended CRTC bytes 19/1A/1B/1D/25/27 read FFh
         * (86Box gd54xx_in 0x3d5). */
        if (vs.cirrus.active && cirrus_locked() &&
            (vs.CRTC.address == 0x19 || vs.CRTC.address == 0x1A || vs.CRTC.address == 0x1B ||
             vs.CRTC.address == 0x1D || vs.CRTC.address == 0x25 || vs.CRTC.address == 0x27))
            return 0xFF;
        if (vs.cirrus.active && vs.CRTC.address == 0x27)
            return cirrus_chip_id();      /* §chip-id — one source */
        /* S3 extended CRTC (0x19-0x6F) lives in the s3 sub-state; reading it
         * from vs.CRTC.reg[] would both alias and overflow (reg[] is 0x80). */
        if (vga_card_is_s3() && vs.CRTC.address > 0x18) {
            UINT8 s3_idx = vs.CRTC.address;
            UINT8 s3_val;
            /* Read-only chip identity (86Box vid_s3_virge.c s3_virge_in; the
             * S3_VIRGEDX branch, matching our PCI 5333:8A01).  Hardwired on
             * real silicon, so they must NOT come from the raw readback bank:
             * S3VIRGE.DRV probes CR30 by writing 0x55 and reading back, and a
             * bank that echoes the write tells it the part is not an S3. */
            switch (s3_idx) {
            /* Per chip.  86Box vid_s3.c:3538-3550 (Trio64: CR2D=0x88, CR2E=
             * id_ext=0x11, CR2F=0x00) and vid_s3_virge.c:746-752 (ViRGE reads
             * virge_id_high/low = 0x8A/0x01).  CR30 below is 0xE1 on both. */
            case 0x2d: s3_val = vga_s3_is_trio64() ? 0x88 : 0x8A; break;  /* Extended chip ID */
            case 0x2e: s3_val = vga_s3_is_trio64() ? 0x11 : 0x01; break;  /* New chip ID */
            case 0x2f: s3_val = 0x00; break;   /* Revision */
            case 0x45:                          /* reading CR45 resets the
                                                 * cursor colour stack (86Box) */
                vs.s3.hwc_col_stack_pos = 0;
                s3_val = vs.s3.crtc[0x45];
                break;
            /* §virge-scn — DB019-B CR22 (8684-8690): the CPU latch of the
             * plane GR4 b1-0 selects; CR24/CR26 (8694-8716): b7 AFF, b5 ENV
             * (3C0 b5), b4-0 attribute index.  The DX delta (2522-2535)
             * redefines CR26 as a reserved read-only register — answered as
             * CR24 here, the row is SILENT. */
            case 0x22:
                s3_val = vs.graphics_ctrl.latch[vs.graphics_ctrl.read_map_select & 3];
                break;
            case 0x24: case 0x26:
                s3_val = (UINT8)((vs.attribute_ctrl.flip_flop ? 0x80 : 0x00)
                               | (vs.attribute_ctrl.video_enabled << 5)
                               | (vs.attribute_ctrl.address & 0x1F));
                break;
            case 0x30:                          /* Chip ID, behind the CR38 unlock */
                s3_val = ((vs.s3.crtc[0x38] & 0xCC) != 0x48) ? 0xFF : 0xE1;
                break;
            /* ma_ext-backed readback (86Box s3_virge_in): the three registers
             * that feed the display-start extension read the LATCH back, not
             * their raw bytes, so mixed-style writers stay coherent. */
            /* CR31 · CR51 · CR69 and CR35 · CR6A are plain R/W registers; the
             * bank and the display-start extension are COMPUTED from them
             * (s3_bank_recompute — the reference reads its latches back instead;
             * virgeres cr31_b54_rw / cr51_b10_rw · t64res cr6a_*). */
            /* CR33 bit 2 reads back SET no matter what was stored — ViRGE only.
             * vid_s3_virge.c:762 `ret = (svga->crtc[0x33] | 0x04);`, and the
             * Trio64's CRTC read path (vid_s3.c) has no 0x33 case at all, so the
             * two families genuinely differ here (§two-files).
             *
             * MEASURED: vbiosreg-virge differed on ALL 31 rows in exactly two
             * columns, and this was one of them — every row read 0x04 on the
             * oracle and 0x00 from us.  A register whose readback is wrong on
             * every mode is a register a driver can branch on wrongly on every
             * mode, which is why it is worth matching even without a symptom
             * pinned to it. */
            case 0x6e:                       /* ViRGE RAMDAC signature (§ramdac-sig) */
                if (vga_s3_is_trio64()) { s3_val = vs.s3.crtc[0x6e]; break; }
                { extern UINT8 g_s3v_sig_q[3], g_s3v_sig_sel;
                  s3_val = (UINT8)~g_s3v_sig_q[g_s3v_sig_sel % 3u]; }
                break;
            case 0x33:
                s3_val = vga_s3_is_trio64() ? vs.s3.crtc[0x33]
                                            : (UINT8)(vs.s3.crtc[0x33] | 0x04);
                break;
            /* CR5C (General Output Port, «user definable» R/W, DB014-B 10868-
             * 10880) and CR6B/CR6C (BIOS flag registers, R/W, 11213-11235) read
             * back what was written.  86Box answers the sensed clock select in
             * CR5C b3-0 and mirrors CR59/5A in CR6B/6C («Phoenix S3 BIOSes seem
             * to expect …», its own guess); the real Trio64 ROM then writes
             * different bytes there than on the oracle, which is not a defect
             * by the book (t64rb CR5C/CR6B/CR6C). */
            default:   s3_val = vs.s3.crtc[s3_idx]; break;
            }
#if DEBUG_S3_TRACE
            if (s3_crtc_rd_logged[s3_idx] < 4) {
                s3_crtc_rd_logged[s3_idx]++;
                serial_printf("[S3RD] CR%02x -> %02x  (CR38=%02x CR39=%02x)\n",
                              (UINT64)s3_idx, (UINT64)s3_val,
                              (UINT64)vs.s3.crtc[0x38], (UINT64)vs.s3.crtc[0x39]);
            }
#endif
            return s3_val;
        }
        /* GD5446 read-only readbacks (TRM §4.46-4.48): CR22 = the graphics
         * data latch GR4[1:0] selects, CR24 b7 = attribute toggle (1 = data
         * next), CR26 = display enable + attribute index. */
        if (vs.cirrus.active) {
            switch (vs.CRTC.address) {
            case 0x22: return cirrus_cpu_latch(vs.graphics_ctrl.read_map_select & 3);
            case 0x24: return vs.attribute_ctrl.flip_flop ? 0x80 : 0x00;
            case 0x26: return (UINT8)((vs.attribute_ctrl.video_enabled << 5)
                                      | (vs.attribute_ctrl.address & 0x1F));
            /* CR3 b7 = 0: «CR10 and CR11 are write-only» (TRM 5659-5660) — the
             * read does not return them (cl46res cr3b7_*).  Value unstated. */
            case 0x10: case 0x11:
                if (!(vs.CRTC.reg[0x03] & 0x80)) return 0x00;
                break;
            /* CR25 Part Status: read-only, b7 = 0 · b6 = 1 (TRM 12556-12566). */
            case 0x25: return 0x40;
            }
        }
        /* CRTC index is 7-bit on the GD5446 (masked at write, §crtc-index-width)
         * so reg[0x80] always covers it — 0x19-0x1F/0x22-0x26 hold Cirrus
         * extended CRTC state and 0x50-0x5E the video-capture file. */
        return vs.CRTC.reg[vs.CRTC.address];

    default:
        return 0xFF;
    }
}

/* §read-ring wrapper — the ring must sit on the ONE dispatch point, not on a
 * convenience wrapper: vga_port_read() is only used by a few internal helpers,
 * so a probe there records almost nothing and reads as "the guest never polled"
 * (measured: an empty ring next to the oracle's 128 entries). */
static UINT8 vga_io_read(UINT16 port)
{
    UINT8 v = vga_io_read_inner(port);
    if (port != 0x3DA && port != 0x3BA)
        osa_rd_push('p', (port == 0x3CF) ? (0x3CF00u | vs.graphics_ctrl.index)
                       : (port == 0x3C5) ? (0x3C500u | vs.sequencer.index) : port, v);
    return v;
}


/* ================================================================== */
/* I/O write handler                                                   */
/* ================================================================== */

/* §bank-compose — the S3 bank (64K page of the A0000 window) and the
 * display-start extension, from the registers that hold them (DB014-B / DB019-B):
 *   page  = CR6A b5-0 when non-zero, else CR35 b3-0 | CR51 b3-2 << 4
 *           (CR35 9884-9894, CR51 10558-10566, CR6A 11186-11196);
 *   start = CR69 b3-0 when non-zero, else CR31 b5-4 | CR51 b1-0 << 2 (CR69).
 * The registers themselves read back as written. */
static void s3_bank_recompute(void)
{
    UINT8 c6a = (UINT8)(vs.s3.crtc[0x6a] & 0x3F), c69 = (UINT8)(vs.s3.crtc[0x69] & 0x0F);
    vs.s3.bank   = c6a ? c6a : (UINT8)((vs.s3.crtc[0x35] & 0x0F) | ((vs.s3.crtc[0x51] & 0x0C) << 2));
    vs.s3.ma_ext = c69 ? c69 : (UINT8)(((vs.s3.crtc[0x31] >> 4) & 0x03) | ((vs.s3.crtc[0x51] & 0x03) << 2));
}

static void vga_io_write_body(UINT16 port, UINT8 value);

/* §edge-latch (vga_raster.h) — noted AFTER the handler, for every CRTC data
 * write whichever branch took it (standard, Cirrus extended, S3 extended —
 * they return separately).  The 2026-08-25 §push-coherent lesson: a hook on a
 * subset of the inputs fails silently when a card's page crosses into the
 * extension bits (Duke3D 800x600 wrapped by 2^17/2^18 — CR1B lives in the
 * Cirrus branch).  So the start address is re-derived by its one reader and
 * noted only when it changed; the other CRTC-derived edges likewise. */
static void vga_io_write(UINT16 port, UINT8 value)
{
    /* Trio64 CR65 b2 = 1: 3C3 is the setup register and answers even while the
     * decoders are off (it is how they come back on). */
    if (port == 0x3C3 && vga_s3_is_trio64() && (vs.s3.crtc[0x65] & 0x04)) {
        extern UINT8 g_trio_3c3_setup;
        g_trio_3c3_setup = value;
        vga_mem_ept_update(); vbe_lfb_reeval();
        return;
    }
    if (!g_vga_io_bypass && !vga_pci_io_on()) return;   /* PCI04 b0 / Trio64 setup: I/O not decoded */
    gd54xx_mark_sync_dirty();                    /* §sync-dirty — 어느 VGA 포트든 쓰면 엔진 상태가 낡는다 */
    vga_io_write_body(port, value);
    cirrus_shadow_recheck();                     /* §cl-shadow — 모양·은행이 바뀌었으면 내보내고 덫으로 (값이 들어간 뒤) */
    if (port == 0x3C0 || port == 0x3C5 || port == 0x3D5 || port == 0x3B5)
        vga_raster_note_blank();                 /* §blank-line: AR PAS / SR01 / CR17 */
    if (port == 0x3D5 || port == 0x3B5) {
        static UINT32 last_sa = 0xFFFFFFFFu;
        UINT32 sa = cirrus_start_latch();
        if (sa != last_sa) { last_sa = sa; vga_raster_note_sa(sa); }
        UINT8 idx = vs.CRTC.address;
        if (idx == 0x0B || idx == 0x0E || idx == 0x0F) {
            UINT32 ca = vga_cursor_addr();
            vga_raster_note_edge(VGA_EDGE_CURSOR, &ca, sizeof ca);
        }
        if (vs.cirrus.active && idx >= 0x30 && idx <= 0x3F)
            vga_raster_note_edge(VGA_EDGE_CL_OVL, &vs.CRTC.reg[0x30], 16u);
        if (vs.s3.active && idx >= 0x45 && idx <= 0x4F) {
            vga_edge_s3_hwc_t h = { vs.s3.hwc_ena, vs.s3.hwc_xoff, vs.s3.hwc_yoff, 0,
                                    vs.s3.hwc_x, vs.s3.hwc_y, vs.s3.hwc_addr,
                                    vs.s3.hwc_fg_col, vs.s3.hwc_bg_col };
            vga_raster_note_edge(VGA_EDGE_S3_HWC, &h, sizeof h);
        }
    }
}

static void vga_io_write_body(UINT16 port, UINT8 value)
{
    UINT32 charmap1, charmap2;

    debug_printf(DBG_CLS_VGA, "io_write port=%x val=%x\n",
                 (UINT64)port, (UINT64)value);

    /* Recorder: before the write, while the index registers still name the
     * target of this data byte (vga_trace.h). */
    if (g_vgatr_on) vgatr_regw(port, value);

    /*
     * Mono/color emulation filtering:
     * If in color mode, writes to 0x3B0-0x3BF are ignored.
     * If in mono mode, writes to 0x3D0-0x3DF are ignored.
     */
    if ((port >= 0x03B0) && (port <= 0x03BF) &&
        vs.misc_output.color_emulation)
        return;
    if ((port >= 0x03D0) && (port <= 0x03DF) &&
        !vs.misc_output.color_emulation)
        return;

    switch (port) {

    /* ---- Feature Control (mono/color) ---- */
    case 0x03BA:
    case 0x03DA:
        /* Feature control: only b3 (VSSL) is defined, and it reads back at
         * 0x3CA.  It selects nothing we model — kept for the readback. */
        g_feature_ctrl = value & 0x08;
        break;

    /* ---- Attribute Controller ---- */
    case 0x03C0:
        if (vs.attribute_ctrl.flip_flop == 0) {
            /* Address mode */
            vs.attribute_ctrl.video_enabled = (value >> 5) & 0x01;
            vs.attribute_ctrl.address = value & 0x1F;
        } else {
            /* Data-write mode */
            switch (vs.attribute_ctrl.address) {
            case 0x00: case 0x01: case 0x02: case 0x03:
            case 0x04: case 0x05: case 0x06: case 0x07:
            case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x0C: case 0x0D: case 0x0E: case 0x0F:
                /* §virge-locks — palette registers take writes only while the
                 * index's ENB PLT (b5) is 0 — «effective only in 8-bit PA mode
                 * (CR67_4 = 0)» — and not under CR33 b6. */
                if (s3v_locks() && ((vs.attribute_ctrl.video_enabled &&
                                     !(vs.s3.crtc[0x67] & 0x10)) ||
                                    (vs.s3.crtc[0x33] & 0x40)))
                    break;
                if (value != vs.attribute_ctrl.palette_reg[vs.attribute_ctrl.address]) {
                    vs.attribute_ctrl.palette_reg[vs.attribute_ctrl.address] = value;
                }
                break;
            case 0x10:  /* Mode Control */
                vs.attribute_ctrl.mode_ctrl.graphics_alpha =
                    (value >> 0) & 0x01;
                vs.attribute_ctrl.mode_ctrl.display_type =
                    (value >> 1) & 0x01;
                vs.attribute_ctrl.mode_ctrl.enable_line_graphics =
                    (value >> 2) & 0x01;
                vs.attribute_ctrl.mode_ctrl.blink_intensity =
                    (value >> 3) & 0x01;
                vs.attribute_ctrl.mode_ctrl.pixel_panning_compat =
                    (value >> 5) & 0x01;
                vs.attribute_ctrl.mode_ctrl.pixel_clock_select =
                    (value >> 6) & 0x01;
                vs.attribute_ctrl.mode_ctrl.internal_palette_size =
                    (value >> 7) & 0x01;
                break;
            case 0x11:  /* Overscan Color — all 8 bits (DB019-B AR11; virgerb) */
                if (s3v_locks() && (vs.s3.crtc[0x33] & 0x40))
                    break;                              /* CR33 b6 border lock */
                vs.attribute_ctrl.overscan_color = value;
                break;
            case 0x12:  /* Color Plane Enable — b3-0 planes, b5-4 video status
                         * mux select (R/W, only feeds ISR1's diagnostic bits);
                         * the plane consumer masks to b3-0. */
                vs.attribute_ctrl.color_plane_enable = value & 0x3F;
                break;
            case 0x13:  /* Horizontal Pixel Panning */
                if (scroll_log_on())
                    serial_printf("[scrollw] AR13=%02x t=%llu\n",
                                  (UINT64)(value & 0x0F), (UINT64)tsc_to_us(guest_now()));
                vs.attribute_ctrl.horiz_pel_panning = value & 0x0F;
                vga_raster_note_pan(value & 0x0F);      /* §edge-latch — sampled at vc == vtotal */
                break;
            case 0x14:  /* Color Select */
                vs.attribute_ctrl.color_select = value & 0x0F;
                break;
            default:
                break;
            }
        }
        vs.attribute_ctrl.flip_flop = !vs.attribute_ctrl.flip_flop;
        break;

    /* ---- Misc Output Register ---- */
    case 0x03C2:
        vs.misc_output.color_emulation  = (value >> 0) & 0x01;
        {   UINT8 was = vs.misc_output.enable_ram;
            vs.misc_output.enable_ram   = (value >> 1) & 0x01;
            if (was != vs.misc_output.enable_ram) { vga_mem_ept_update(); vbe_lfb_reeval(); }   /* §dispmem */
        }
        vs.misc_output.clock_select     = (value >> 2) & 0x03;
        vs.misc_output.select_high_bank = (value >> 5) & 0x01;
        vs.misc_output.horiz_sync_pol   = (value >> 6) & 0x01;
        vs.misc_output.vert_sync_pol    = (value >> 7) & 0x01;
        /* §virge-dclk — 00/01 place the VGA clock's PLL values in SR12/SR13
         * (with SR15 b1); 11 with SR15 b1 loads them. */
        if (vga_card_is_s3() && !g_vga_lock_bypass &&
            (vs.s3.seq[0x15] & 0x02)) {
            if (vs.misc_output.clock_select == 0) {
                vs.s3.seq[0x12] = 0x61; vs.s3.seq[0x13] = 0x28;
            } else if (vs.misc_output.clock_select == 1) {
                vs.s3.seq[0x12] = 0x64; vs.s3.seq[0x13] = 0x5D;
            } else if (vs.misc_output.clock_select == 3) {
                s3v_dclk_load();
                break;
            }
        }
        calculate_retrace_timing("misc_output_3C2");
        break;

    /* ---- VGA Enable ---- */
    case 0x03C3:
        /* GD5446 on PCI: 3C3 is «not accessible» (TRM 4569-4570) — VL-Bus only,
         * which is exactly where the GD5428 VLB card sits. */
        if (vs.cirrus.active && !vga_card_is_vlb()) break;
        vs.vga_enabled = value & 0x01;
        break;

    /* ---- Sequencer Index ---- */
    case 0x03C4:
        vs.sequencer.index = value;
        break;

    /* ---- Sequencer Data ---- */
    case 0x03C5:
        switch (vs.sequencer.index) {
        case 0:     /* Reset */
            /* S3: SR0 b0/b1 «have no function» (DB019-B 7740-7748; DB014-B the same). */
            if (vs.sequencer.reset1 && ((value & 0x01) == 0) &&
                !vga_card_is_s3()) {
                vs.sequencer.char_map_select = 0;
                vs.charmap_address = 0;
            }
            vs.sequencer.reset1 = (value >> 0) & 0x01;
            vs.sequencer.reset2 = (value >> 1) & 0x01;
            break;
        case 1:     /* Clocking Mode */
            if ((value ^ vs.sequencer.reg1) & 0x29) {
                vs.x_dotclockdiv2 = ((value & 0x08) > 0);
                vs.sequencer.clear_screen = ((value & 0x20) > 0);
                calculate_retrace_timing("seq1_clocking");
            }
            vs.sequencer.reg1 = value & 0x3D;
            break;
        case 2: {    /* Map Mask */
            vs.sequencer.map_mask = value & 0x0F;
            vs.sequencer.seq2_raw = value;   /* full 8-bit — Cirrus ADDR_BY8 write-mask */
            vga_wpipe_recalc();
            /* ★No mapping update here.  Neither owner of 0xA0000 reads map_mask to
             *   decide the mapping (vga_mem_ept_update's trap/read-trap terms and the
             *   Cirrus engine's §sync-dirty bridge); the write datapath reads it live.
             *   Mode X changes it per column, so a mapping re-run here (16 page-perm
             *   writes + the B-window claim) would be paid per column. */
            break;
        }
        case 3:     /* Character Map Select */
            vs.sequencer.char_map_select = value & 0x3F;
            vga_text_charmap_addrs(&charmap1, &charmap2);   /* map A / map B */
            (void)charmap2;                                  /* render-time selector */
            if (vs.CRTC.reg[0x09] > 0) {
                vs.charmap_address = (UINT16)charmap1;
                /* Reload the charmap shadow from plane 2 of the one array
                 * (§one-representation).  The text renderer reads plane 2
                 * directly now, as the reference does; this shadow is what the
                 * BIOS-font fallback and vga_mem.c's plane-2 tracking still
                 * carry, so it is kept coherent rather than left addressing a
                 * store that no longer exists. */
                for (UINTN ci = 0; ci < 0x2000; ci++)
                    vs.vga_charmap[ci] =
                        vs.memory[vga_plane_addr((UINT32)(vs.charmap_address + ci), 2)
                                  % vs.memsize];
            }
            break;
        case 4:     /* Memory Mode */
        {
            UINT8 prev_chain4 = vs.sequencer.chain_four;
            UINT8 prev_oe     = vs.sequencer.odd_even;
            UINT8 prev_em     = vs.sequencer.extended_mem;
            vs.sequencer.seq4_raw     = value;
            vs.sequencer.extended_mem = (value >> 1) & 0x01;
            vs.sequencer.odd_even    = (value >> 2) & 0x01;
            vs.sequencer.chain_four  = (value >> 3) & 0x01;
            /* §layout-SSOT: bit 2 is the write half of chain-2 (vga_mem.c §chain2),
             * which moves the byte to another plane at another plane offset — an
             * EPT-direct page can do neither, so the trap decision has to be
             * re-settled here too, not only on a chain-4 transition. */
            if (prev_chain4 != vs.sequencer.chain_four || prev_oe != vs.sequencer.odd_even ||
                prev_em != vs.sequencer.extended_mem)      /* b1: §uvga window limit */
                vga_mem_ept_update();
            /* R4 SR debugging — chain4-off is ALKU tw_opengraph() entry,
             * very close to ALKU main() start.  Snapshot here.  Caller
             * enables the host breakpoint just before pressing the key
             * that lets ALKU load; CHECKPOINT itself no-ops until hbp on. */
            if (prev_chain4 && !vs.sequencer.chain_four)
                CHECKPOINT(HBP_VGA, 0x10, "alku_chain4_off");
            break;
        }
        default:
            /* Cirrus GD54xx hardware cursor position (86Box vid_cl54xx.c:797).
             * SR10 = cursor X, SR11 = cursor Y — but the low 3 position bits
             * ride the UPPER 3 bits of the 0x3C4 index, so the guest writes
             * index 0x10/0x30/0x50/.../0xf0 (X) and 0x11/.../0xf1 (Y).  Match on
             * the base index and recover the sub-8-pixel offset from index>>5;
             * without this the pointer quantises to 8-pixel steps.  Handled
             * before the 0x05-0x1F gate because the high-bit index variants fall
             * outside that range. */
            /* S3 extended sequencer, indices 0x10-0x1F (86Box vid_s3.c:3079).
             * This is the register file the programmable PLL lives in — SR12 =
             * (n | r<<5), SR13 = m — and until now an S3 write here matched
             * neither arm below (both require vs.cirrus.active) and was DROPPED,
             * so vs.s3.seq[] stayed zero and vga_dot_clock() had nothing to read.
             * The reference recalculates timings on 0x12/0x13 and returns; the
             * other indices in the range are stored and nothing else. */
            /* §virge-locks — SR08 = xxxx0110 opens SR9-SR1C. */
            if (s3v_locks() && vs.sequencer.index >= 0x09 &&
                vs.sequencer.index <= (vga_s3_is_trio64() ? 0x18 : 0x1C) &&
                (vs.s3.seq[0x08] & 0x0F) != 0x06)
                break;
            if (vga_card_is_s3() && vs.sequencer.index >= 0x10 &&
                vs.sequencer.index <= 0x1F) {
                UINT8 idx = vs.sequencer.index;
                UINT8 prev_seq = vs.s3.seq[idx];
                vs.s3.seq[idx] = value;
                if (idx == 0x14) s3_clk_sr14_written(prev_seq, value);   /* §clk-test */
                if (idx == 0x18 && !vga_s3_is_trio64()) {                /* §ramdac-sig */
                    extern UINT8 g_s3v_sig_q[3], g_s3v_sig_sel;
                    UINT8 fall = (UINT8)(prev_seq & ~value);              /* high → low */
                    /* b0 opens / closes the clocking window the raster
                     * scan-out folds frames into (vbe.c §ramdac-sig) */
                    extern UINT64 g_s3v_sig_on, g_s3v_sig_off;
                    if ((value & 0x01) && !(prev_seq & 0x01)) { g_s3v_sig_on = guest_now(); g_s3v_sig_off = ~0ULL; }
                    if (fall & 0x01) {   /* the frames already scanned are folded before the read */
                        extern void vga_raster_wait_past(UINT64 T);
                        g_s3v_sig_off = guest_now();
                        vga_raster_wait_past(g_s3v_sig_off);
                    }
                    if (fall & 0x02) g_s3v_sig_q[0] = g_s3v_sig_q[1] = g_s3v_sig_q[2] = 0;
                    if (fall & 0x04) g_s3v_sig_sel = 0;
                    if (fall & 0x08) g_s3v_sig_sel = 1;
                    if (fall & 0x10) g_s3v_sig_sel = 2;
                }
                /* §virge-dclk — loads: SR15 b5, or SR15 b1 with 3C2 = 11
                 * (both S3 parts). */
                if (((idx == 0x12 || idx == 0x13 || idx == 0x15) && s3v_dclk_follows()) ||
                    (idx == 0x15 && (value & 0x20)))
                    s3v_dclk_load();
                else if (idx == 0x15 || idx == 0x18)  /* SR15 b4 · SR18 b7 (DCLK/2) */
                    calculate_retrace_timing("s3v_seq_15_18");
                break;
            }
            /* §s3-seq-low — SR08-0F are REAL registers on this chip, several of
             * them masked (86Box vid_s3.c:3103-3120 + the generic store in
             * vid_svga.c).  We used to match no arm here at all and drop them,
             * then answer 0 on read — and the VBIOS reads them back and
             * BRANCHES: measured, it writes SR0A=0x80, reads it back as 0, and
             * takes a different path that left CR40 bit5 and CR5C bit6 set on
             * our machine where the oracle has them clear.  That was the entire
             * residue of the vbiosreg-trio64 axis.
             *   SR08 = val & 0x0f   (the extension lock; 0x06 unlocks)
             *   SR09 = val & 0x80   (the reference also re-registers the
             *                        enhanced I/O handlers here, which for a
             *                        Trio64 re-registers the same set — no-op)
             *   SR0A = val & 0x80   (ours: Trio64 all eight bits, DB014-B 7279-7320;
             *                        ViRGE b7-5, DB019-B 9612-9632)
             *   SR0D = stored only while SR08 == 0x06.  Its DPMS bits (b4 · b6
             *          sync off) blank the display — vga_display_blanked
             *          §s3-dpms, the 86Box rule.
             *   rest = plain storage, like the shared VGA path. */
            if (vga_card_is_s3() && vs.sequencer.index >= 0x08 &&
                vs.sequencer.index <= 0x0F) {
                UINT8 idx = vs.sequencer.index;
                if (idx == 0x08)      vs.s3.seq[idx] = value & 0x0F;
                else if (idx == 0x09) vs.s3.seq[idx] = value & 0x80;
                else if (idx == 0x0A)   /* ViRGE: b7 2MCLK · b6 P50 SEL · b5 PD-NTRI (DB019-B 9612-9632) */
                    vs.s3.seq[idx] = value & (vga_s3_is_trio64() ? 0xFF : 0xE0);   /* Trio64: b7-5 + P b4-0 (7279-7320) */
                else if (idx == 0x0D) { if (vs.s3.seq[0x08] == 0x06)
                                            vs.s3.seq[idx] = value; }
                else                  vs.s3.seq[idx] = value;
                break;
            }
            /* GD5428 locked: writes past SR6 are dropped (86Box gd54xx_out 0x3c5). */
            if (vs.cirrus.active && vs.sequencer.index > 6 && cirrus_locked())
                break;
            if (vs.cirrus.active && (vs.sequencer.index & 0x1F) == 0x10) {
                vs.cirrus.sr[0x10]  = value;
                vs.cirrus.hwc_x     = ((UINT16)value << 3) | (vs.sequencer.index >> 5);
                { extern void mouse_lat_note_cursor(void); mouse_lat_note_cursor(); }   /* §mouse-lat */
                vga_raster_note_cl_hwc();                    /* §edge-latch */
                break;
            }
            if (vs.cirrus.active && (vs.sequencer.index & 0x1F) == 0x11) {
                vs.cirrus.sr[0x11]  = value;
                vs.cirrus.hwc_y     = ((UINT16)value << 3) | (vs.sequencer.index >> 5);
                { extern void mouse_phase_guest(INT32 y); mouse_phase_guest(vs.cirrus.hwc_y); }   /* §mouse-phase */
                vga_raster_note_cl_hwc();                    /* §edge-latch */
                break;
            }
            /* Cirrus extended sequencer (idx 0x05-0x1F). */
            if (vs.cirrus.active && vs.sequencer.index >= 0x05 &&
                vs.sequencer.index <= 0x1F) {
                if (vs.sequencer.index == 0x06) {
                    /* SR6 key: loaded with 12h it reads 12h, anything else 0Fh
                     * (QEMU/86Box; the TRM table's reset state).
                     * ★DELIBERATE DEVIATION from the TRM text (§8.1 10617: «any
                     * other value … returns FFh»; cl46rb SR6 stays FAIL).
                     * Measured 2026-10-07: answering FFh, the Win95 Cirrus driver
                     * on both firmwares reported «display adapter not configured»
                     * and the Win3.1 real-ROM CLMODE refused its mode — they
                     * detect the part by the locked 0Fh. */
                    vs.cirrus.sr[0x06] =
                        ((value & 0x17) == 0x12) ? 0x12 : 0x0F;
                } else {
                    UINT8 prev = vs.cirrus.sr[vs.sequencer.index];
                    /* SRF b2 reports the CF[9] strap — read only (TRM 10904). */
                    if (vs.sequencer.index == 0x0F)
                        value = (UINT8)((value & ~0x04) | (prev & 0x04));
                    vs.cirrus.sr[vs.sequencer.index] = value;
                    if (vs.sequencer.index == 0x08 && cirrus_is_5434()) cirrus_sr8_written(value);   /* §cl-ddc */
                    if (vs.sequencer.index == 0x18) {           /* §cl-sg */
                        if ((value & 0x01) && !(value & 0x02)) cirrus_sg_start();
                        else g_cl_sg_done = 0;
                    }
                    /* SR12 (control) drives the HW cursor enable/size.
                     * SR12 bit0 = show, bit2 = 64x64 (else 32x32).
                     * ★The pattern ADDRESS is deliberately not computed here:
                     * its base depends on the CURRENT MODE, which moves
                     * independently of these registers, so it is answered at
                     * draw time by cirrus_hwc_addr() (§hwc-base).  Computing it
                     * on the SR12/SR13 write is what made this a 4 MB-top
                     * constant and hid the 16-colour rule. */
                    if (vs.sequencer.index == 0x12) {
                        UINT8 s12 = vs.cirrus.sr[0x12];
                        vs.cirrus.hwc_ena   = s12 & 0x01;         /* CIRRUS_CURSOR_SHOW  */
                        vs.cirrus.hwc_xsize = (s12 & 0x04) ? 64 : 32; /* CIRRUS_CURSOR_LARGE */
                    }
                    if (vs.sequencer.index == 0x12 || vs.sequencer.index == 0x13)
                        vga_raster_note_cl_hwc();                /* §edge-latch */
                    /* SR07 selects the packed/direct pixel mode (bit0 =
                     * extended-mode enable, bits[3:1] = bpp) — geometry
                     * and depth change, so force a full redraw.  It also
                     * flips whether the 0xA0000 window is a packed/direct
                     * linear aperture (bit0 set) or the planar pipeline,
                     * so re-evaluate the VRAM write-trap: without this the
                     * planar trap stays armed and packed 256-color writes get
                     * scattered across the VGA planes instead of landing
                     * linearly.  cirrus_update_bank re-asserts the direct
                     * bank mapping for the newly-entered/left mode. */
                    if (vs.sequencer.index == 0x07 && prev != value) {
                        debug_printf(DBG_CLS_GEOM, "SR07 %02x->%02x (ext=%u)\n",
                                     (UINT64)prev, (UINT64)value,
                                     (UINT64)(value & 0x01));
                        vga_mem_ept_update();
                        cirrus_update_bank();
                        if (vga_card_is_vlb()) vbe_lfb_reeval();   /* GD5428 VLB: SR07[7:4] IS the window */
                    }
                    /* SR17 bit2 (MMIO_ENABLE) / bit6 (USE_PCIADDR) gate the
                     * 0xB8000 BitBLT MMIO window.  The store above does not
                     * settle it — the 256-colour driver enables MMIO here and
                     * then drives the whole desktop through 0xB8000, so the
                     * window must be trapped the moment this bit flips. */
                    if (vs.sequencer.index == 0x17 && prev != value)
                        cirrus_update_mmio();
                    /* §cirrus-vclk — the VCLK pairs feed vga_dot_clock(), and
                     * vs.vtotal_usec is a CACHE of that derivation.  86Box gets
                     * away with storing them silently because svga_recalctimings
                     * runs on the CRTC writes that always close a mode set; a
                     * guest that retunes the PLL alone would leave our cache
                     * lying until something else happened to retrigger it, and
                     * on the wire a new PLL value is in effect at once. */
                    if (prev != value &&
                        ((vs.sequencer.index >= 0x0B && vs.sequencer.index <= 0x0E) ||
                         (vs.sequencer.index >= 0x1B && vs.sequencer.index <= 0x1F)))
                        calculate_retrace_timing("cirrus_vclk");
                }
            }
            break;
        }
        break;

    /* ---- PEL Mask / Cirrus hidden DAC (0x3C6) ---- */
    case 0x03C6:
        if (s3v_locks() && (vs.s3.crtc[0x33] & 0x10)) break;   /* §virge-locks CR33 b4 */
        /* On Cirrus the pel-mask port doubles as the gateway to the
         * hidden DAC (pixel-format) register: four consecutive reads of
         * 0x3C6 arm it, then the next access targets the hidden register.
         * Any write resets the arming counter. */
        if (vs.cirrus.active && vs.cirrus.hidden_dac_lockidx >= 4 && !cirrus_locked()) {
            vs.cirrus.hidden_dac = value;
            vga_raster_note_blank();                 /* DAC power-down is a blank */
            vs.cirrus.hidden_dac_lockidx = 0;
            break;
        }
        vs.pel.mask = value;
        vs.cirrus.hidden_dac_lockidx = 0;
        break;

    /* ---- PEL Address Read Mode ---- */
    case 0x03C7:
        if (s3v_locks() && (vs.s3.crtc[0x33] & 0x10)) break;   /* §virge-locks CR33 b4 */
        if (vs.cirrus.active) vs.cirrus.hidden_dac_lockidx = 0;   /* 86Box: PEL-index access resets HDR arm */
        vs.pel.read_data_register = value;
        vs.pel.read_data_cycle    = 0;
        vs.pel.dac_state = 0x03;
        break;

    /* ---- PEL Address Write Mode ---- */
    case 0x03C8:
        if (s3v_locks() && (vs.s3.crtc[0x33] & 0x10)) break;   /* §virge-locks CR33 b4 */
        if (vs.cirrus.active) vs.cirrus.hidden_dac_lockidx = 0;
        vs.pel.write_data_register = value;
        vs.pel.write_data_cycle    = 0;
        vs.pel.dac_state = 0x00;
        dac_resets_total++;
        if (debug_class_is_on(DBG_CLS_DAC)) {
            /* Checksum + sample the palette the PREVIOUS burst left in the
             * DAC, so a frozen fade (chk constant; entries stuck at 3f3f3f =
             * white) is distinguishable from a live-but-garbage ramp (chk
             * moves).  R4 first-plasma diagnosis: the copper (cs:ip 37af:..)
             * uploads 768 B/frame nonstop — this shows WHAT it uploads. */
            UINT32 chk = 0;
            for (int i = 0; i < 256; i++)
                chk = chk * 131u + vs.pel.data[i].red
                          + vs.pel.data[i].green * 7u
                          + vs.pel.data[i].blue  * 53u;
            debug_printf(DBG_CLS_DAC,
                     "reset #%d idx=%x cs:ip=%x:%x prev_data=%d total_data=%d "
                     "chk=%08x e01=%02x%02x%02x e80=%02x%02x%02x\n",
                     (UINT64)dac_resets_total,
                     (UINT64)value,
                     (UINT64)vcpu_seg_sel(vcpu, VM_SEG_CS),
                     (UINT64)(vcpu_rip(vcpu) & 0xFFFF),
                     (UINT64)dac_data_since_reset,
                     (UINT64)dac_data_total,
                     (UINT64)chk,
                     (UINT64)vs.pel.data[0x01].red,
                     (UINT64)vs.pel.data[0x01].green,
                     (UINT64)vs.pel.data[0x01].blue,
                     (UINT64)vs.pel.data[0x80].red,
                     (UINT64)vs.pel.data[0x80].green,
                     (UINT64)vs.pel.data[0x80].blue);
        }
        dac_data_since_reset = 0;
        break;

    /* ---- PEL Data ---- */
    case 0x03C9: {
        if (s3v_locks() && (vs.s3.crtc[0x33] & 0x10)) break;   /* §virge-locks CR33 b4 */
        if (vs.cirrus.active) vs.cirrus.hidden_dac_lockidx = 0;   /* 86Box: PEL-data access resets HDR arm */
        /* The VGA RAMDAC palette RAM is 6 bits per channel: a write to PEL
         * Data latches only bits 5:0 — bits 7:6 are ignored by real hardware.
         * Demos rely on this.  Second Reality's plasma fade drives its 16-bit
         * fade accumulator's high byte through 0x40..0xFF and depends on the
         * DAC folding it to 0x00..0x3F; without the mask render.c's
         * (value << dac_shift==2) overshoots 255 and the clamp pins every such
         * entry to full white → the first-plasma fade stays stuck white for
         * seconds until the value finally drops below 0x40.  In 8-bit DAC mode
         * (VBE, dac_shift==0) all 8 bits are significant, so mask only then. */
        UINT8 v = vs.dac_shift ? (UINT8)(value & 0x3F) : value;
        /* Cirrus HW-cursor / extended palette: with SR12 bit1 set, the DAC data
         * port targets the 16-entry extended palette (cursor bg = index 0,
         * fg = index 0x0F) instead of the main RAMDAC — 86Box gd54xx_out case
         * 0x3C9 (seqregs[0x12] & 2).  Same 3-cycle r/g/b + auto-increment, but
         * always 6-bit (video_6to8) regardless of the 8-bit-DAC mode. */
        if (vs.cirrus.active && (vs.cirrus.sr[0x12] & 0x02)) {
            UINT8 idx = (UINT8)(vs.pel.write_data_register & 0x0F);
            UINT8 c6  = (UINT8)(value & 0x3F);
            switch (vs.pel.write_data_cycle) {
            case 0: vs.cirrus.ext_pal[idx].r = c6; break;
            case 1: vs.cirrus.ext_pal[idx].g = c6; break;
            case 2: vs.cirrus.ext_pal[idx].b = c6; break;
            }
            vs.pel.write_data_cycle++;
            if (vs.pel.write_data_cycle >= 3) {
                vs.pel.write_data_cycle = 0;
                vs.pel.write_data_register++;
            }
            dac_data_total++;
            dac_data_since_reset++;
            break;
        }
        switch (vs.pel.write_data_cycle) {
        case 0:
            vs.pel.data[vs.pel.write_data_register].red = v;
            break;
        case 1:
            vs.pel.data[vs.pel.write_data_register].green = v;
            break;
        case 2:
            vs.pel.data[vs.pel.write_data_register].blue = v;
            break;
        }
        vs.pel.write_data_cycle++;
        if (vs.pel.write_data_cycle >= 3) {
            vs.pel.write_data_cycle = 0;
            if (vga_card_is_banshee()) banshee_pel_written(vs.pel.write_data_register);
            vs.pel.write_data_register++;
        }
        dac_data_total++;
        dac_data_since_reset++;
        break;
    }

    /* ---- EGA compatibility (ignored) ---- */
    case 0x03CA:
    case 0x03CC:
    case 0x03CD:
        break;

    /* ---- Graphics Controller Index ---- */
    case 0x03CE:
        vs.graphics_ctrl.index = value;
        break;

    /* ---- Graphics Controller Data ---- */
    case 0x03CF:
        switch (vs.graphics_ctrl.index) {
        case 0:     /* Set/Reset (Cirrus color-expand: 8-bit background colour) */
            vs.graphics_ctrl.set_reset = value & 0x0F;
            vs.cirrus.gr[0x00] = value;   /* raw 8-bit — bg_col for write mode 5 */
            vga_wpipe_recalc();
            break;
        case 1:     /* Enable Set/Reset (Cirrus color-expand: 8-bit foreground colour) */
            vs.graphics_ctrl.enable_set_reset = value & 0x0F;
            vs.cirrus.gr[0x01] = value;   /* raw 8-bit — fg_col for write modes 4/5 */
            vga_wpipe_recalc();
            break;
        case 2:     /* Color Compare */
            vs.graphics_ctrl.color_compare = value & 0x0F;
            break;
        case 3:     /* Data Rotate */
            vs.graphics_ctrl.data_rotate = value & 0x07;
            vs.graphics_ctrl.raster_op   = (value >> 3) & 0x03;
            vga_wpipe_recalc();
            break;
        case 4:     /* Read Map Select */
            vs.graphics_ctrl.read_map_select = value & 0x03;
            break;
        case 5:     /* Mode */
        {
            /* GEOM diag: raw GR05 (`log geom on`).  We keep only wmode bits 0-1;
             * Cirrus GD54xx overloads GR05 for extended write modes (val 0x04/0x05
             * = 8bpp/16bpp color-expand) — if the drag-copy driver writes those,
             * masking to &0x03 silently drops them (drag-corruption candidate). */
            static UINT8 last_gr05 = 0xFF;
            if (value != last_gr05) {
                debug_printf(DBG_CLS_GEOM, "GR05 write=%02x (wmode=%u rmode=%u oe=%u shift=%u)\n",
                             (UINT64)value, (UINT64)(value & 0x03), (UINT64)((value >> 3) & 0x01),
                             (UINT64)((value >> 4) & 0x01), (UINT64)((value >> 5) & 0x03));
                last_gr05 = value;
            }
            extern UINT32 cirrus_scaled_ashift(void);
            UINT32 ash_before = vs.cirrus.active ? cirrus_scaled_ashift() : 0u;
            vs.cirrus.gr[0x05] = value;   /* raw — Cirrus overloads wm bits 0-2 (ext wm 4/5) */
            /* The extended write modes 4/5 change the window's address scale (vga_mem.c
             * cirrus_scaled_ashift_write) — re-settle trap vs EPT-direct when it moves,
             * not only on the next GR0B / bank write. */
            if (vs.cirrus.active && cirrus_scaled_ashift() != ash_before)
                cirrus_update_bank();
            vs.graphics_ctrl.write_mode = value & 0x03;
            vs.graphics_ctrl.read_mode  = (value >> 3) & 0x01;
            vga_wpipe_recalc();
            {
                UINT8 prev_shift = vs.graphics_ctrl.shift_reg;
                UINT8 prev_oe    = vs.graphics_ctrl.odd_even;
                vs.graphics_ctrl.odd_even   = (value >> 4) & 0x01;
                vs.graphics_ctrl.shift_reg  = (value >> 5) & 0x03;
                /* §layout-SSOT: shift_reg is one of the inputs that decides which
                 * VRAM representation the A0000 datapath uses, so the mapping has
                 * to be re-settled here — otherwise the renderer flips layout while
                 * the trap stays where the previous mode left it.  Bit 4 is the read
                 * half of chain-2 (vga_mem.c §chain2) and substitutes the read
                 * plane, which an EPT-direct page cannot do either. */
                if (prev_shift != vs.graphics_ctrl.shift_reg || prev_oe != vs.graphics_ctrl.odd_even)
                    vga_mem_ept_update();
            }
            break;
        }
        case 6:     /* Miscellaneous */
        {
            UINT8 prev_mapping = vs.graphics_ctrl.memory_mapping;
            UINT8 prev_ga      = vs.graphics_ctrl.graphics_alpha;
            vs.graphics_ctrl.graphics_alpha = value & 0x01;
            vs.graphics_ctrl.chain_odd_even = (value >> 1) & 0x01;
            vs.graphics_ctrl.memory_mapping = (value >> 2) & 0x03;
            if (prev_mapping != vs.graphics_ctrl.memory_mapping ||
                prev_ga != vs.graphics_ctrl.graphics_alpha) {
                /* GEOM diag: memory-map mode change (`log geom on`).  86Box's
                 * gd543x_recalc_mapping picks window base/size per this field
                 * (0=128K@A0000, 1=64K@A0000, 2=32K@B0000, 3=32K@B8000); our
                 * cirrus packed path hardcodes 64K@A0000 — a mode!=1 here during
                 * the drag copy is the window-config divergence candidate. */
                debug_printf(DBG_CLS_GEOM, "GR06 write=%02x (map=%u->%u ga=%u->%u)\n",
                             (UINT64)value,
                             (UINT64)prev_mapping, (UINT64)vs.graphics_ctrl.memory_mapping,
                             (UINT64)prev_ga, (UINT64)vs.graphics_ctrl.graphics_alpha);
                vga_mem_ept_update();
                vga_update_legacy_window();  /* B0000-BFFFF backing per new GR06 window */
            }
            break;
        }
        case 7:     /* Color Don't Care */
            vs.graphics_ctrl.color_dont_care = value & 0x0F;
            break;
        case 8:     /* Bit Mask */
            vs.graphics_ctrl.bitmask = value;
            vga_wpipe_recalc();
            break;
        default:
            /* S3: store GDC 0x09-0x0F.  See the matching read branch — these
             * are ordinary index-space registers that the reference keeps for
             * any card with no claim on them, and gating the store on
             * vs.cirrus.active silently dropped every write on this card.
             * No side effects: unlike the Cirrus bank registers below, nothing
             * on an S3 acts on them. */
            if (vga_card_is_s3() && vs.graphics_ctrl.index >= 0x09 &&
                vs.graphics_ctrl.index <= 0x0F) {
                vs.s3.gr[vs.graphics_ctrl.index] = value;
                break;
            }
            /* Cirrus extended graphics registers. */
            static UINT8 old_gr09_0b[3];        /* §bank-writes trace state */
            /* GD5428 locked: writes past GR8 are dropped (86Box gd54xx_out 0x3cf). */
            if (vs.cirrus.active && cirrus_locked()) break;
            if (vs.cirrus.active && vs.graphics_ctrl.index >= 0x09 &&
                vs.graphics_ctrl.index <= 0x3F) {
                UINT8 old_gr31 = vs.cirrus.gr[0x31];
                { extern BOOLEAN cirrus_gr33_writable(void);
                  if (vs.graphics_ctrl.index == 0x33 && !cirrus_gr33_writable()) break; }
                UINT8 old_gre = vs.cirrus.gr[0x0E];
                UINT8 old_grb = vs.cirrus.gr[0x0B];
                vs.cirrus.gr[vs.graphics_ctrl.index] = value;
                /* GRB[2] 1→0 (a GR0B write only — not GR09/GR0A, which share the
                 * switch arm below) clears GR0[7:4] and GR1[7:4] (TRM 11694-11695)
                 * and GR5[2] (86Box gd54xx_out; the TRM is silent).  Win3.1's
                 * SVGA256.DRV reads GR05 back and changes only bits 1-0 for a latch
                 * copy: with GR5[2] left set, «write mode 1» came out as extended
                 * mode 5 and every scroll painted black. */
                if (vs.graphics_ctrl.index == 0x0B && (old_grb & 0x04) && !(value & 0x04)) {
                    vs.cirrus.gr[0x00] &= 0x0F;
                    vs.cirrus.gr[0x01] &= 0x0F;
                    vs.cirrus.gr[0x05] &= (UINT8)~0x04;
                }
                if (vs.graphics_ctrl.index == 0x17) {   /* GR17[2] INTR# enable */
                    extern void vga_vint_update(void);
                    vga_vint_update();
                }
                if (vs.graphics_ctrl.index >= 0x2C && vs.graphics_ctrl.index <= 0x30 &&
                    vs.graphics_ctrl.index != 0x2F) {
                    extern void cirrus_blt_patcache_invalidate(void);
                    cirrus_blt_patcache_invalidate();    /* §cl-patcache */
                }
                if (vs.graphics_ctrl.index == 0x0E) {
                    vga_raster_note_blank();             /* GRE[1]/[2]/[4] blank */
                    if ((old_gre ^ value) & 0x18) { vga_mem_ept_update(); vbe_lfb_reeval(); }   /* GRE[4]/[3] host access */
                }
                switch (vs.graphics_ctrl.index) {
                case 0x09:  /* Offset register 0 (bank A) */
                case 0x0A:  /* Offset register 1 (bank B) */
                case 0x0B:  /* GC mode ext: dual-bank + 16KB granularity */
                    /* §bank-writes — every write, not just the ones that MOVE the
                     * bank.  cirrus_update_bank's own trace fires on a change, so
                     * a driver that never asks for a bank and a driver whose ask
                     * we drop look identical there (both: silence). */
                    if (vs.graphics_ctrl.index == 0x0B && value == 0x2E)
                        osa_rd_dump("landmark GR0B<-2e");
                    debug_printf(DBG_CLS_GEOM, "GR%02x <- %02x (was %02x)\n",
                                 (UINT64)vs.graphics_ctrl.index, (UINT64)value,
                                 (UINT64)old_gr09_0b[vs.graphics_ctrl.index - 0x09]);
                    old_gr09_0b[vs.graphics_ctrl.index - 0x09] = value;
                    cirrus_update_bank();
                    if (vs.graphics_ctrl.index == 0x0B && vga_card_is_vlb())
                        vbe_lfb_reeval();                    /* GD5428 VLB: GR0B[5] sizes the window */
                    break;
                case 0x31:  /* BitBLT status/start — bit1 = START, bit2 = RESET */
                    /* 86Box gd54xx_out routes GR31 straight into the MMIO 0x40
                     * handler (vid_cl54xx.c:1115) — one implementation, so the
                     * §blt-busy edge/interlock applies to both fronts.  The
                     * store above is redundant but harmless: the handler reads
                     * the OLD value first, so pass it the pre-write byte. */
                    vs.cirrus.gr[0x31] = old_gr31;
                    cirrus_blt_status_write(value);
                    break;
                default:
                    /* 0x10-0x1F HW cursor, other 0x20-0x3F BitBLT regs: store
                     * only (latched into gr[] above; consumed by cirrus_blt_start
                     * on the GR31 START write). */
                    break;
                }
            }
            break;
        }
        break;

    /* ---- CRTC Index ---- */
    case 0x03B4:    /* monochrome */
    case 0x03D4:    /* color */
        /* §crtc-index-width — the index width is PER CHIP, and the two S3
         * families disagree.  86Box vid_s3.c:3178 masks the Trio64 line to
         * 7 bits (`(chip == S3_TRIO64V2) ? val : (val & 0x7f)`), while
         * vid_s3_virge.c:532 does not mask the ViRGE at all — `svga->crtcreg
         * = val`, a full 8 bits.  Both sides store crtc[256], so the width is
         * the only thing that decides where a write lands.
         *
         * Measured 2026-08-02: the Win3.1 S3VIRGE.DRV programs indices 0x92
         * and 0x93 when the media player opens its overlay.  Under a 7-bit
         * mask those fold onto CR12 (Vertical Display End) and CR13 (Offset)
         * — the pitch drops 1024 -> 640, and the whole desktop shears the
         * moment CR67 leaves streams mode.  This is the same class of bug the
         * plain 6-bit VGA mask used to cause here — an S3 CR53 landing on CR13
         * and blanking text — so widening it to 7 fixed one bit too few.
         *
         * ★AND THE CIRRUS WAS THE SAME BUG, ONE CARD OVER.  "Non-S3 keeps the
         * 6-bit VGA/Cirrus mask" stood here as an assertion with no source
         * behind it, and the CL-GD5446 Technical Reference Manual (Cirrus
         * Logic, Nov 1996) says otherwise: §6.15-6.24 document a CRTC VIDEO
         * CAPTURE file at indices 50h-5Eh on port 3D5h — CR50 Video Capture
         * Control, CR51 Video Capture Data Format, ... CR5E Double-Buffer
         * Control.  An index of 5Eh does not fit in six bits.  (The manual's
         * own CRX page, §4.20, still calls bits 7:6 "Reserved" and the index
         * "[5:0]" — it is the inherited IBM-VGA page, and its NOTE says so:
         * "Registers above 18 were never documented by IBM".  The register
         * chapter is the one that describes THIS part.)  86Box agrees and is
         * chip-gated about it: vid_cl54xx.c gives crtcreg_mask = 0x7f from
         * CIRRUS_ID_CLGD5446 up and 0x3f below, which is exactly where the
         * capture block appears.  We are always a GD5446 (cirrus_init sets
         * CR27 = 0xB8), so ours is 7 bits.
         *
         * What the 6-bit mask did: every capture-file write landed 40h lower.
         * CR51 -> CR11 (vertical retrace end — and its bit 7 is the CRTC
         * WRITE PROTECT), CR53 -> CR13 (offset/pitch), CR57 -> CR17 (mode
         * control).  A guest that touched the capture registers would have had
         * its display timing rewritten underneath it.  No app in the recorded
         * catalogue does — 786 Cirrus CRTC writes, top index 0x1D, none above
         * 0x3F — which is why it stayed latent and why nothing on the read
         * side but a probe ever saw it (reading index 51h returned CR11).
         *
         * 50h-5Eh are stored raw and nothing consumes them: video CAPTURE is
         * the input path (not the video WINDOW at CR31-CR3E, which we do
         * render).  Raw storage is the whole fix — it stops the aliasing. */
        /* GD5428: a 6-bit index (86Box crtcreg_mask = 0x3f below the 5446) — no
         * capture file at 50h-5Eh to reach. */
        /* Banshee/Voodoo3: 6 bits (86Box banshee_out `crtcreg = val & 0x3f`). */
        vs.CRTC.address = value & (vga_card_is_s3()
                                       ? 0xFF
                                   : ((vs.cirrus.active && cirrus_chip_id() < CIRRUS_ID_CLGD5446) ||
                                      vga_card_is_banshee())
                                       ? 0x3F
                                       : 0x7F);
        break;

    /* ---- CRTC Data ---- */
    case 0x03B5:    /* monochrome */
    case 0x03D5:    /* color */
        if (vs.CRTC.address > 0x18) {
            /* S3 extended CRTC (0x19-0x6F): store in the s3 sub-state, NOT
             * vs.CRTC.reg[] (sized 0x80, and shared with the standard file
             * — aliasing there is exactly the CR53→CR13 bug).  Raw store is
             * enough for text: the standard CR13 Offset the VBIOS set stays
             * intact.  Mode-set semantics (linear FB, pixel format) layer on
             * later. */
            if (vga_card_is_s3()) {
                if (s3v_locks() && !s3v_ext_crtc_write_ok(vs.CRTC.address, &value))
                    return;                                     /* §virge-locks */
                /* ViRGE/DX: CR3F Process ID is Read Only; CR23 takes a write
                 * only after A5H is in CR39 (delta 2504-2513, 2544-2556;
                 * virgeres d13_cr3f_ro · d27_cr23_a5_gate). */
                if (!vga_s3_is_trio64() &&
                    (vs.CRTC.address == 0x3F ||
                     (vs.CRTC.address == 0x23 && vs.s3.crtc[0x39] != 0xA5)))
                    return;
                if (!vga_s3_is_trio64() && (vs.CRTC.address == 0x37 ||
                    (vs.CRTC.address >= 0x81 && vs.CRTC.address <= 0x84))) {
                    extern void s3v_subsys_sync(void);
                    vs.s3.crtc[vs.CRTC.address] = value;
                    s3v_subsys_sync();                     /* PCI 2Ch mirror */
                }
                UINT8 s3_prev = vs.s3.crtc[vs.CRTC.address];
                vs.s3.crtc[vs.CRTC.address] = value;
                if (vs.CRTC.address == 0x32) s3v_crtc_written(0x32);   /* §virge-irq gate */
                if (vs.CRTC.address == 0x66 && !vga_s3_is_trio64() &&
                    (value & 0x02) && !(s3_prev & 0x02)) {         /* CR66 b1 RST = MM8504 15-14 10b */
                    extern void s3v_engine_reset(void);
                    s3v_engine_reset();
                }

                /* §virge-enh8-pair — the ViRGE forces GR05 bit 6 on when CR3A
                 * bit 4 goes in (86Box vid_s3_virge.c:586, its own comment
                 * calls it a "Horrible cheat").  It is NOT free-standing: the
                 * same file's enhanced-8bpp gate READS that bit
                 * (`(gdcreg[5] & 0x40) && (crtc[0x3a] & 0x10)`, :917), so the
                 * two are one mechanism.  Implementing either half alone leaves
                 * us matching neither axis — see s3_decode_mode().
                 *
                 * ★AND IT HAS TO LAND IN THE REGISTER, not just in the decoded
                 * field.  The reference sets `svga->gdcreg[5] |= 0x40` — one
                 * store, which is both the render input AND what port 0x3CF
                 * reads back.  We keep two (the raw byte §gr05-raw + the decoded
                 * fields), so setting only the field left the read-back saying
                 * 0x00 while the renderer said 256-colour.
                 *
                 * MEASURED (win95-virge-modeset repro, 2026-08-22): the Win95
                 * S3 driver read-modify-writes GR05 right after the VBIOS mode
                 * set — `outb(3CE,05); in(3CF); outb(3CF,·)` at the same VxD
                 * offset on both axes (ours 28:52cf ↔ oracle 0028:C00452CF).
                 * The oracle read 0x40 and wrote 0x40 back; we read the raw
                 * 0x00 and wrote 0x00, which cleared the field too.  Enhanced
                 * 8bpp then failed its own gate and the 1024x768 desktop was
                 * scanned out as 4bpp planar — 2 lit pixels per 8, the whole
                 * screen striped.  Same shape as the Cirrus seam §gr05-raw
                 * documents above: two stores for one register. */
                if (!vga_s3_is_trio64() && vs.CRTC.address == 0x3a && (value & 0x10)) {
                    vs.cirrus.gr[0x05]         |= 0x40u;   /* read-back store */
                    vs.graphics_ctrl.shift_reg |= 0x02u;   /* decoded field   */
                }

                /* §crtc-ext / §hicolor-clock — the raster now DEPENDS on three
                 * extended registers, so a write to one has to re-derive it.
                 * The reference recalculates on ANY changed CRTC index except
                 * 0x0E-0x10 (vid_s3.c:3404-3413); we cover the ones our timing
                 * actually reads, because a store with no recalc leaves
                 * vtotal_usec describing the PREVIOUS mode — and vtotal_usec is
                 * what 0x3DA hands the guest.  A driver that writes CR67 last
                 * would otherwise run the whole mode on stale timing. */
                if (value != s3_prev &&
                    (vs.CRTC.address == 0x5D || vs.CRTC.address == 0x5E ||
                     vs.CRTC.address == 0x67 || vs.CRTC.address == 0x43))
                    calculate_retrace_timing("s3_crtc_5D_5E_67");
#if DEBUG_S3_TRACE
                /* Unlock writes gate the identity registers (86Box reads CR30
                 * as 0xFF unless (CR38 & 0xCC) == 0x48), so trace them all. */
                if (vs.CRTC.address == 0x38 || vs.CRTC.address == 0x39)
                    serial_printf("[S3LOCK] CR%02x <- %02x\n",
                                  (UINT64)vs.CRTC.address, (UINT64)value);
#endif
                /* Composite 0xA0000 bank (86Box vid_s3_virge.c): CR6A sets
                 * the full bank; CR35 sets bits[3:0]; CR51[3:2] -> bits[5:4].
                 * A VGA mode-set writes CR35=0, clearing the low bits and thus
                 * undoing a prior enhanced-mode CR6A — that reset is why the
                 * window returns to bank 0 and a subsequent 0xA0000 graphics
                 * mode (e.g. the Korean-DOS Hangul screen) isn't corrupted. */
                switch (vs.CRTC.address) {
                case 0x35: s3_bank_recompute(); s3_update_bank(); break;
                case 0x51: s3_bank_recompute();
                           s3_update_bank();
                           /* §start-latch — CR51[5:4] are the row offset's bits
                            * 9:8 and cirrus_rowoffset() already reads them, but
                            * vs.line_offset is a CACHE of that reader and only
                            * the standard CR13/CR14/CR17 writes refreshed it.
                            * So a mode that set its pitch and THEN moved CR51
                            * scanned at the old stride.  Exactly the CR1B bug
                            * this file already documents, on the other card.
                            * Measured on vgafuzz-trio64: over the legacy VGA
                            * base modes, cases with CR51 bit 4 set disagreed
                            * with the reference 52% of the time against 27%
                            * with it clear. */
                           vga_recalc_line_offset(); break;
                case 0x43: /* CR43[2] is the other 0x100 row-offset source in
                            * the same reader; same staleness, same fix. */
                           vga_recalc_line_offset(); break;
                case 0x6a: s3_bank_recompute();
                           { extern void bankwin_note_cr6a(UINT8 v); bankwin_note_cr6a(value); }
                           s3_update_bank();
                           { extern void vbe_lfb_law64_note(void); vbe_lfb_law64_note(); }   /* §law64 page */
                           break;
                case 0x69: /* display-start bits 19-16 (the open VBIOS's 4F07
                            * SetDisplayStart writes here) */
                           s3_bank_recompute();
                           break;
                case 0x31: /* CR31[5:4] = ma_ext bits 1:0 (86Box).  CR31[3]
                            * enhanced-mode toggle gates the legacy window:
                            * enhanced → 0xB8000 excluded (0xFF hole, not
                            * framebuffer). */
                           s3_bank_recompute();
                           vga_update_legacy_window();
                           /* CR31[3] (enhanced mapping) and CR31[0] (bank enable,
                            * s3_effective_bank) are inputs of the aperture decision
                            * and of the planar bank vga_mem_ept_update freezes (§uvga). */
                           vga_mem_ept_update();
                           { extern void vbe_lfb_law64_note(void); vbe_lfb_law64_note(); }   /* §law64 CR31 b0 */
                           break;
                case 0x3a: /* CR3A[4] — the Trio64 bank-enable term of
                            * s3_effective_bank; same freeze (§uvga). */
                           vga_mem_ept_update(); break;
                /* CR53 (MMIO enables) / CR58 (linear window) / CR59-5A (linear
                 * base) all feed s3_virge_updatemapping in 86Box — re-evaluate
                 * both MMIO windows and the framebuffer aperture on each. */
                case 0x59: case 0x5a:
                           { extern void vga_s3_cr59_5a_to_bar0(void);
                             vga_s3_cr59_5a_to_bar0(); }       /* CR59/5A = BAR0 */
                           /* fallthrough */
                case 0x53: case 0x58:
                           s3_update_mapping();
                           if (vs.CRTC.address == 0x58 || vs.CRTC.address == 0x53)
                               vbe_lfb_reeval();               /* §lfb-gate · §nbl */
                           break;
                /* Hardware cursor (86Box case 0x45 / 0x46-0x4F / 0x4A / 0x4B). */
                case 0x45:
#if DEBUG_S3_TRACE
                    { static UINT32 n45;
                      if (n45 < 200) { n45++;
                        serial_printf("[S3HWC] CR45 <- %02x (ena %d->%d)\n",
                                      (UINT64)value, (UINT64)vs.s3.hwc_ena,
                                      (UINT64)(value & 1)); } }
#endif
                    vs.s3.hwc_ena = value & 1; break;
                case 0x46: case 0x47: case 0x48: case 0x49:
                case 0x4c: case 0x4d: case 0x4e: case 0x4f: {
                    /* ViRGE: «The cursor X, Y position is registered upon
                     * writing HWGC ORG Y (H)» — CR48 (DB019-B 10864). */
                    if (vs.CRTC.address == 0x48) {
                    vs.s3.hwc_x    = (UINT16)((((UINT32)vs.s3.crtc[0x46] << 8)
                                             |  (UINT32)vs.s3.crtc[0x47]) & 0x7FF);
                    vs.s3.hwc_y    = (UINT16)((((UINT32)vs.s3.crtc[0x48] << 8)
                                             |  (UINT32)vs.s3.crtc[0x49]) & 0x7FF);
                    }
                    vs.s3.hwc_xoff = vs.s3.crtc[0x4e] & 0x3F;
                    vs.s3.hwc_yoff = vs.s3.crtc[0x4f] & 0x3F;
                    /* The address field width follows the VRAM size; we
                     * advertise 4 MB in CR36, matching 86Box's 0x0fff. */
                    UINT32 camask = 0x0FFF;
                    UINT32 newaddr = (((((UINT32)vs.s3.crtc[0x4c] << 8)
                                      |  (UINT32)vs.s3.crtc[0x4d]) & camask) * 1024)
                                   + (UINT32)vs.s3.hwc_yoff * 16;
#if DEBUG_S3_TRACE
                    { static UINT32 nad;
                      if (nad < 200 && newaddr != vs.s3.hwc_addr) { nad++;
                        serial_printf("[S3HWC] CR%02x<-%02x addr %x->%x xy=(%d,%d)\n",
                                      (UINT64)vs.CRTC.address, (UINT64)value,
                                      (UINT64)vs.s3.hwc_addr, (UINT64)newaddr,
                                      (UINT64)vs.s3.hwc_x, (UINT64)vs.s3.hwc_y); } }
#endif
                    vs.s3.hwc_addr = newaddr;
                    break;
                }
                case 0x4a:      /* fg colour stack — one byte per write */
                    switch (vs.s3.hwc_col_stack_pos) {
                    case 0: vs.s3.hwc_fg_col = (vs.s3.hwc_fg_col & 0xFFFF00) | value; break;
                    case 1: vs.s3.hwc_fg_col = (vs.s3.hwc_fg_col & 0xFF00FF) | ((UINT32)value << 8); break;
                    case 2: vs.s3.hwc_fg_col = (vs.s3.hwc_fg_col & 0x00FFFF) | ((UINT32)value << 16); break;
                    }
                    vs.s3.hwc_col_stack_pos = (vs.s3.hwc_col_stack_pos + 1) & 3;
                    break;
                case 0x4b:      /* bg colour stack */
                    switch (vs.s3.hwc_col_stack_pos) {
                    case 0: vs.s3.hwc_bg_col = (vs.s3.hwc_bg_col & 0xFFFF00) | value; break;
                    case 1: vs.s3.hwc_bg_col = (vs.s3.hwc_bg_col & 0xFF00FF) | ((UINT32)value << 8); break;
                    case 2: vs.s3.hwc_bg_col = (vs.s3.hwc_bg_col & 0x00FFFF) | ((UINT32)value << 16); break;
                    }
                    vs.s3.hwc_col_stack_pos = (vs.s3.hwc_col_stack_pos + 1) & 3;
                    break;
                }
                return;
            }
            /* Banshee/Voodoo3 extended CRTC (CR19-CR3F): stored raw (86Box keeps them in
             * svga->crtc[]).  CR1A / CR1B carry bit 8 / bit 10 of the horizontal / vertical
             * timing — their decode is DESIGN-P4-CLASS §4 V2; a change re-times now. */
            if (vga_card_is_banshee()) {
                if (value != vs.CRTC.reg[vs.CRTC.address]) {
                    vs.CRTC.reg[vs.CRTC.address] = value;
                    if (vs.CRTC.address == 0x1A || vs.CRTC.address == 0x1B)
                        calculate_retrace_timing("banshee_cr1a_1b");
                }
                return;
            }
            /* Cirrus extended CRTC (0x19-0x27): store raw.  0x27 is the
             * read-only chip ID — ignore writes.  These carry the high
             * bits of the display start / line offset used by the packed
             * renderer (clext_set_displaystart / clext_set_linelength),
             * so redraw on change. */
            /* GD5428 locked: CR19/1A/1B/1D writes are dropped (86Box gd54xx_out 0x3d5). */
            if (vs.cirrus.active && cirrus_locked() &&
                (vs.CRTC.address == 0x19 || vs.CRTC.address == 0x1A ||
                 vs.CRTC.address == 0x1B || vs.CRTC.address == 0x1D))
                return;
            if (vs.cirrus.active && vs.CRTC.address != 0x27 &&
                vs.CRTC.address != 0x22 && vs.CRTC.address != 0x24 &&
                vs.CRTC.address != 0x25 && vs.CRTC.address != 0x26 &&   /* read only (TRM §4.46-4.48, §8.40) */
                value != vs.CRTC.reg[vs.CRTC.address]) {
                /* CR3F b7 VREF state · b6 field ID · b2 current capture buffer
                 * are read-only status of the V-Port (TRM 9163-9168, 9197-9205),
                 * which has no input here — they stay 0. (cl46res cr3f_ro) */
                if (vs.CRTC.address == 0x3F) value = (UINT8)(value & ~0xC4u);
                vs.CRTC.reg[vs.CRTC.address] = value;
                /* CR1B bit 4 is the pitch's 9th bit, so it moves the decoded row
                 * step exactly as CR13 does — and this early return is why the
                 * `case 0x1B:` that used to sit beside `case 0x13:` below never
                 * ran (§start-latch, vga_recalc_line_offset). */
                if (vs.CRTC.address == 0x1B)
                    vga_recalc_line_offset();
                if (vs.CRTC.address == 0x1C)                 /* CR1C[5:3] HT adjust */
                    calculate_retrace_timing("cl_cr1c");
                if (vs.CRTC.address == 0x3F) {               /* CR3F[5] INTR# source */
                    extern void vga_vint_update(void);
                    vga_vint_update();
                }
            }
            return;
        }

        /* §virge-locks — CR11 b7 · CR33 b1 · CR35 b4/b5 as one mask; the
         * generic CR11 rule below would undo CR33 b1's CR7 exemption. */
        if (s3v_locks()) {
            UINT8 lk = s3v_std_crtc_lockmask(vs.CRTC.address);
            if (lk == 0xFF) return;
            value = (UINT8)((vs.CRTC.reg[vs.CRTC.address] & lk) | (value & ~lk));
        } else
        /* Write protect: CRTC regs 0-7 protected when bit set */
        if (vs.CRTC.write_protect && (vs.CRTC.address < 0x08)) {
            if (vs.CRTC.address == 0x07) {
                /* Only bit 4 (line_compare bit 8) writable when protected */
                vs.CRTC.reg[0x07] &= ~0x10;
                vs.CRTC.reg[0x07] |= (value & 0x10);
                vs.line_compare &= 0x2FF;
                if (vs.CRTC.reg[0x07] & 0x10)
                    vs.line_compare |= 0x100;
                break;
            }
            return;     /* other regs 0-6 not writable */
        }

        if (value != vs.CRTC.reg[vs.CRTC.address]) {
            vs.CRTC.reg[vs.CRTC.address] = value;

            switch (vs.CRTC.address) {
            case 0x00:
            case 0x02:
            case 0x03:
            case 0x05:
            case 0x06:
            case 0x10:
                calculate_retrace_timing("crtc_00_02_03_05_06_10");
                break;
            case 0x07:
                vs.vertical_display_end &= 0xFF;
                if (vs.CRTC.reg[0x07] & 0x02)
                    vs.vertical_display_end |= 0x100;
                if (vs.CRTC.reg[0x07] & 0x40)
                    vs.vertical_display_end |= 0x200;
                vs.line_compare &= 0x2FF;
                if (vs.CRTC.reg[0x07] & 0x10)
                    vs.line_compare |= 0x100;
                calculate_retrace_timing("crtc_07_overflow");
                break;
            case 0x08:
                /* Vertical pel panning */
                break;
            case 0x09:
                vs.y_doublescan = ((value & 0x9F) > 0);
                vs.line_compare &= 0x1FF;
                if (vs.CRTC.reg[0x09] & 0x40)
                    vs.line_compare |= 0x200;
                break;
            case 0x0A:
            case 0x0B:
            case 0x0E:
            case 0x0F:
                /* Cursor size / location */
                break;
            case 0x0C:
            case 0x0D:
                /* Start address */
                /* §flip-rate — 「초당 몇 프레임을 실제로 내보냈나」.
                 * 더블버퍼 게스트는 프레임마다 start address 를 바꾼다(CR0C 상위
                 * 바이트).  ★이 수치가 필요한 이유: instr/s 는 스핀 대기를 «일» 로
                 * 세기 때문에 프레임 동기 루프가 있는 게스트에서는 속도의 척도가
                 * 아니다 — 폴이 싸질수록 명령 수만 늘고 화면은 그대로일 수 있다.
                 * 실제로 내보낸 프레임은 그런 착시가 없다.
                 * FLIP_LOG=<N> 로 켠다(N 플립마다 한 줄, 기본 꺼짐). */
                if (vs.CRTC.address == 0x0C) {
                    static UINT64 fl_n, fl_t0;
                    static UINT64 fl_iv = (UINT64)-1;
                    if (fl_iv == (UINT64)-1) {
                        const char *e = getenv("FLIP_LOG");
                        fl_iv = (e && *e) ? (UINT64)strtoull(e, NULL, 0) : 0;
                    }
                    if (fl_iv) {
                        UINT64 now = guest_now();
                        if (!fl_t0) fl_t0 = now;
                        if (++fl_n % fl_iv == 0) {
                            UINT64 ms = tsc_to_us(now - fl_t0) / 1000;
                            serial_printf("[flip] %u 프레임 / %u ms = %u.%u fps\n",
                                          (UINT64)fl_n, (UINT64)ms,
                                          (UINT64)(ms ? fl_n * 1000 / ms : 0),
                                          (UINT64)(ms ? (fl_n * 10000 / ms) % 10 : 0));
                        }
                    }
                }
                if (scroll_log_on())
                    serial_printf("[scrollw] CR%02x=%02x t=%llu\n",
                                  (UINT64)vs.CRTC.address,
                                  (UINT64)vs.CRTC.reg[vs.CRTC.address],
                                  (UINT64)tsc_to_us(guest_now()));
                break;
            case 0x11:
                vs.CRTC.write_protect =
                    ((vs.CRTC.reg[0x11] & 0x80) > 0);
                calculate_retrace_timing("crtc_11_a");
                s3v_crtc_written(0x11);          /* §virge-irq: b4 clear/arm, b5 enable */
                break;
            case 0x12:
                vs.vertical_display_end &= 0x300;
                vs.vertical_display_end |= vs.CRTC.reg[0x12];
                calculate_retrace_timing("crtc_11_b");
                break;
            case 0x13:
            case 0x14:
            case 0x17:
                /* §layout-SSOT: CRTC17 bit0 gates the interleaved-engine mapping;
                 * re-settle the A0000 representation on every change of it. */
                if (vs.CRTC.address == 0x17) {
                    vga_mem_ept_update();
                    calculate_retrace_timing("crtc_17");   /* b2 vertical ×2 */
                }
                vga_recalc_line_offset();
                break;
            case 0x18:
                vs.line_compare &= 0x300;
                vs.line_compare |= vs.CRTC.reg[0x18];
                break;
            }
        }
        break;

    /* ---- Attribute Controller Reset (read-only port) ---- */
    /* case 0x03C1: writes ignored */
    default:
        break;
    }
}

/* ================================================================== */
/* Port registration                                                   */
/* ================================================================== */

/* ================================================================== */
/* 16-bit wrappers for index/data pair ports                           */
/*                                                                     */
/* Real VGA drivers and BIOSes routinely use outw(val, 0x3D4) to set   */
/* the CRTC index + data in one instruction (low byte = index,         */
/* high byte = data).  The ISA bus actually splits the outw into two   */
/* sequential byte cycles — so we expose that explicitly here rather   */
/* than letting the dispatch layer silently do it.  Same idiom is used */
/* on 0x3B4 (mono CRTC), 0x3C4 (sequencer), and 0x3CE (GC).           */
/* ================================================================== */

static UINT16 vga_io_read16(UINT16 port)
{
    UINT8 lo = vga_io_read(port);
    UINT8 hi = vga_io_read((UINT16)(port + 1));
    return (UINT16)lo | ((UINT16)hi << 8);
}

static void vga_io_write16(UINT16 port, UINT16 val)
{
    vga_io_write(port,              (UINT8)(val & 0xFF));
    vga_io_write((UINT16)(port + 1), (UINT8)(val >> 8));
}

/* The S3 MMIO window aliases the VGA port range at offset 0x83B0-0x83DF
 * (86Box s3_virge_mmio_read/write: s3_virge_in/out(addr & 0x3ff)).  Once the
 * old-MMIO window takes 0xA0000 the driver reaches VGA through that alias, so
 * the port handlers have to be callable from the MMIO path (vbe.c). */
/* The MMIO alias (83B0-83DF) and internal helpers reach the VGA ports here —
 * not an I/O cycle, so the PCI04 b0 / CR37 b0 I/O gate does not apply (the
 * ViRGE/DX guest turns I/O back on through 83D4/83D5; virgeres d8_cr37_io_gate). */
UINT8 vga_port_read(UINT16 port)
{ g_vga_io_bypass = TRUE; UINT8 v = vga_io_read(port); g_vga_io_bypass = FALSE; return v; }
void  vga_port_write(UINT16 port, UINT8 val)
{ g_vga_io_bypass = TRUE; vga_io_write(port, val); g_vga_io_bypass = FALSE; }

/* ================================================================== */
/* Port registration                                                   */
/* ================================================================== */

/* VGA port access reference (IBM VGA / Bochs vga.cc):
 *
 *   0x3B4/0x3D4  CRTC index          byte rw (+ word rw idiom)
 *   0x3B5/0x3D5  CRTC data           byte rw
 *   0x3BA/0x3DA  read = input status 1, write = feature control
 *                (read-only/write-only split per direction)
 *   0x3C0        attribute ctrl index + flip-flop  byte rw
 *   0x3C1        attribute ctrl data read           byte r
 *   0x3C2        misc output                        byte write-only
 *   0x3C3        video subsystem enable             byte rw
 *   0x3C4        sequencer index                    byte rw (+ word rw)
 *   0x3C5        sequencer data                     byte rw
 *   0x3C6        DAC PEL mask                       byte rw
 *   0x3C7        read = DAC state, write = DAC read index
 *   0x3C8        DAC write index                    byte rw
 *   0x3C9        DAC data                           byte rw
 *   0x3CA        feature control read               byte r
 *   0x3CC        misc output read                   byte r
 *   0x3CE        graphics ctrl index                byte rw (+ word rw)
 *   0x3CF        graphics ctrl data                 byte rw
 *
 * We register read8+write8 across the whole VGA I/O surface and let
 * vga_io_read/vga_io_write branch per port internally — the handler
 * already honors direction constraints by ignoring writes to read-only
 * regs and returning 0xFF for reads from write-only regs. */
void vga_regs_init(void)
{
    for (UINT16 p = 0x03B4; p <= 0x03B5; p++) {
        ioport_set_read8 (p, vga_io_read);
        ioport_set_write8(p, vga_io_write);
    }
    ioport_set_read16 (0x03B4, vga_io_read16);
    ioport_set_write16(0x03B4, vga_io_write16);

    ioport_set_read8 (0x03BA, vga_io_read);
    ioport_set_write8(0x03BA, vga_io_write);

    for (UINT16 p = 0x03C0; p <= 0x03CF; p++) {
        ioport_set_read8 (p, vga_io_read);
        ioport_set_write8(p, vga_io_write);
    }
    ioport_set_read16 (0x03C4, vga_io_read16);   /* sequencer idx/data */
    ioport_set_write16(0x03C4, vga_io_write16);
    ioport_set_read16 (0x03CE, vga_io_read16);   /* graphics ctrl idx/data */
    ioport_set_write16(0x03CE, vga_io_write16);

    for (UINT16 p = 0x03D4; p <= 0x03D5; p++) {
        ioport_set_read8 (p, vga_io_read);
        ioport_set_write8(p, vga_io_write);
    }
    ioport_set_read16 (0x03D4, vga_io_read16);   /* color CRTC idx/data */
    ioport_set_write16(0x03D4, vga_io_write16);

    ioport_set_read8 (0x03DA, vga_io_read);
    ioport_set_write8(0x03DA, vga_io_write);

    /* PCI video card: legacy VGA decode rides the PCI bus, not ISA. */
    ioport_set_bus(0x03B0, 0x30, TRUE);

    /* Input-status-1 (0x3DA color / 0x3BA mono) — 귀선/디스플레이-인에이블 폴.
     *
     * ★여기 있던 판단(「비트는 디스플레이 클럭으로 뒤집히니 대기 루프의 타이밍은
     * 장치가 정하지 I/O 횟수가 정하지 않는다 → 페이싱 0」)은 **무한 대기 루프에만**
     * 참이다.  펌웨어는 «횟수로 시간을 재는» 유한 루프도 쓴다 —
     *
     *   S3 Trio64 VBIOS c02c9:  xor cx,cx / in al,dx / test al,8 / loope
     *                           → 65536 회 안에 귀선을 못 보면 그대로 실패 판정,
     *                             c1531 에서 긴 톤 1 + 짧은 톤 3 (부팅 중 4회 비프)
     *
     * 실측 2026-08-18: 페이싱 0 이면 우리 폴 1회가 **57–60 ns**(JIT 가 더워진 뒤)라
     * 65536 회가 3.9 ms — 프레임(14285 us)의 0.27 밖에 못 덮는다.  62 us 짜리 귀선
     * 창을 통째로 지나치는 부팅이 나오고, 그게 8회 중 1회꼴 비프의 정체였다.
     * (콜드일 때는 9.6 us/폴이라 항상 걸린다 → 간헐성.)
     *
     * 정본은 이 문제가 없다.  86Box 는 래스터 타이머가 **에뮬레이트된 TSC**(실행한
     * 명령의 사이클) 로 뛰므로 게스트 실행과 래스터가 한 시계다 → 루프 진입 위상이
     * 매 부팅 같은 상수다.  우리는 래스터가 호스트 벽시계 타이머로 돌아 위상이
     * 부팅마다 달라진다.  실측: 정본은 c02c9 에 도달하지만(마크 발화) 타임아웃 복귀
     * c02f2 에는 한 번도 안 간다 — 같은 세션이 Win95 까지 정상 진행하면서.
     *
     * 그래서 페이싱을 실기 사이클 크기로 되돌린다.  조건은 두 방향에서 온다:
     *   하한  65536 * pace >= vtotal(14285 us)  ->  pace >= 218 ns
     *         (S3 자신의 VBIOS 가 실기에서 통과하려면 성립해야 하는 값)
     *   상한  pace < 창 폭 62 us  (아니면 창을 건너뛴다)
     * 실기 legacy VGA 상태 읽기가 대략 0.5~1 us 이므로 그 중앙인 750 ns 를 쓴다
     * → 65536 회 = 49 ms = 3.4 프레임, 위상과 무관하게 항상 창을 포함한다.
     *
     * 클래스(ISA 1300 / PCI 200)로는 표현이 안 된다: 200 ns 는 하한 218 ns 에
     * 못 미쳐 여전히 실패하고, 이 구간은 PCI 로 분류돼 있다. */
    /* §stat-pace-knob — 이 값은 하중을 받는다(위 계산).  그런데 레트레이스를
     * 폴링하는 게스트는 이 spin 을 «프레임마다 수천 번» 문다: 실측 2026-08-24,
     * Second Reality 파도 장면이 18 초 런에서 3DA 접근 800만 회로 6.5 초를 태웠다.
     * 원인을 인과로 못박으려면 끄고 돌려 봐야 하므로 노브를 둔다 — 기본값은 750
     * 그대로이고, VGA_STAT_PACE_NS 로만 바뀐다(0 = 페이싱 없음). */
    {
        const char *e = getenv("VGA_STAT_PACE_NS");
        UINT32 ns = (e && *e) ? (UINT32)strtoul(e, NULL, 0) : 750;
        if (e && *e)
            serial_printf("[VGA] §stat-pace-knob: 0x3DA/0x3BA 페이싱 %u ns (기본 750)\n",
                          (UINT64)ns);
        /* ★§pacer — 스핀 덮어쓰기다(버스 사실이 아니다): 페이서가 켜지면 장부는 카드 버스의 표값을 청구한다. */
        ioport_set_spin_ns(0x03DA, (UINT16)ns);
        ioport_set_spin_ns(0x03BA, (UINT16)ns);
    }

    serial_print("[VGA] I/O port handlers registered (0x3B4-0x3DA)\n");
}
