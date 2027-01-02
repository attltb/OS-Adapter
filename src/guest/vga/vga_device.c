/*
 * vga_device.c — Virtual VGA card.
 *
 * Emulates the autonomous scan-out behavior of a real VGA card: reads
 * VRAM at ~60 Hz and writes the decoded image into guest_surface.  Does
 * NOT touch the GOP framebuffer — that is the presenter's job
 * (src/render/present.c), which runs on the host clock and composites
 * guest_surface with hypervisor_surface.
 *
 * The VGA device owns 8MB of VRAM.  The legacy window (0xA0000-0xBFFFF)
 * is EPT-mapped to the first 128KB of this VRAM.  The VBE linear
 * framebuffer (0xE0000000) maps the full 8MB when VBE is active.
 *
 * Text mode update logic follows Bochs vgacore.cc update() closely:
 *   skip_update checks → blink counter → tm_info preparation →
 *   dimension calculation → cursor position → fb_render_text().
 *
 * Uses the APIC timer service (GUEST clock) for periodic rendering, so
 * updates pause when the guest is paused — matching a real VGA card
 * which stops producing new frames when the CPU halts it.
 */

#include "guest/mmio.h"       /* mmio_unregister / mmio_dump_regions */
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include <stdlib.h>          /* getenv */
#include "guest/pci/i845.h"   /* P1 — the AGP slot */
#include <string.h>          /* memset — §vram-prot */
#include <signal.h>          /* sigaction — §vram-prot */
#include <execinfo.h>        /* backtrace — §vram-prot */
#include <sys/mman.h>        /* mprotect — §vram-prot */
#include "guest/cpu/x86/cpu_clock.h"
#include "guest/vga/vga_device.h"
#include "guest/vga/vga_raster.h"   /* §raster — scanline scan-out */
#include "guest/vga/vga_trace.h"
#include "guest/vga/vga_state.h"
#include "guest/vga/s3_accel.h"
#include "guest/vga/s3_virge_snap.h"
#include "guest/vga/render.h"
#include "guest/pci/pci_emu.h"
#include "guest/command.h"
#include "guest/quiesce.h"   /* §quiesce — 정숙 ack 게이트 */
#include "vm.h"
#include "kvm.h"   /* §cl-blt-order */
#include "tools/pmm.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "tools/snapshot.h"
#include "fs/meta.h"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t vga_snap_ops;

/* §dual-head (DESIGN-DUAL-HEAD §5) — each card's snapshot names: card 1 (Video #2)
 * is module 'VGA1' and owns the page kinds 'VGR1' (VRAM) and 'VGS1' (its ROM); it
 * has no legacy-window hole (it never maps A0000-BFFFF, vga_card_shim.h).  An old
 * one-card save has no 'VGA1' and loads as before. */
#if VGA_CARD_IDX == 0
#define VGA_SNAP_NAME   "vga"
#define VGA_SNAP_MAGIC  0x20414756U         /* 'VGA ' */
#define VGA_EPT_VRAM    EPT_KIND_VGAR
#define VGA_EPT_ROM     EPT_KIND_VBIOS
#else
#define VGA_SNAP_NAME   "vga1"
#define VGA_SNAP_MAGIC  0x31414756U         /* 'VGA1' */
#define VGA_EPT_VRAM    EPT_KIND_VGAR1
#define VGA_EPT_ROM     EPT_KIND_VBIOS1
#endif
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"   /* DBG_CLS_GEOM — per-frame path trace */
#include "render/fb.h"
#include "render/render_ctx.h"
#include "render/present.h"
#include "guest/vga/voodoo.h"
#include "guest/glidept/glidept.h"   /* X2 G3 */
#include "tools/vidcap.h"       /* §vidcap */
#include "render/surface.h"

/* SeaVGABIOS ROM image — built from third_party/seabios/vgasrc with the
 * VGA_BOCHS_STDVGA profile (VID 0x1234 / DID 0x1111 matches this
 * device) and padded to 64KB.  Defines
 *   static const unsigned char seavgabios_blob[65536]  (4KB-aligned)
 *   static const unsigned int  seavgabios_blob_len;
 */
#include "../../../build/seavgabios.inc"
/* Real GD5446 ROM, selectable per-run (ini video.bios = real).  Zero-length
 * stub when the dev-only 86Box rom set was not present at build time. */
#include "../../../build/cirrusreal.inc"

/* S3 ViRGE/DX VBIOS — our open implementation (vgasrc/s3virge.c backend on
 * the SeaVGABIOS frame; Makefile S3VBIOS rule), padded to 64KB.  Same blob
 * contract as seavgabios.inc.  `make S3VBIOS_REAL=1` swaps in the real
 * 86c375 ROM (gitignored 86Box set) for A/B comparison on dev boxes. */
#include "config/setup_cfg.h"
#include <stdio.h>   /* card ROM file */
#include "../../../build/s3vbios.inc"
/* ...and the real 86c375 ROM as the per-run A/B alternative (ini
 * video.bios = real), so the firmware constant can be flipped without a
 * rebuild.  Zero-length stub when the dev-only 86Box rom set was absent. */
#include "../../../build/virgereal.inc"
/* 3dfx Voodoo3 2000 — our open VBIOS (vgasrc/banshee.c · DESIGN-P4-CLASS V8) by default;
 * `video_bios = real` takes the ROM 86Box's voodoo3_2k_pci runs (2k11sd, dev box) or the
 * ROM File picked in Setup. */
#include "../../../build/v3real.inc"
#include "../../../build/bnsvbios.inc"
#include "guest/vga/banshee.h"
/* S3 Trio64 VBIOS — our open implementation (vgasrc/s3trio64.c, Makefile
 * TRIO64VBIOS rule) plus the real 86c764 ROM as the per-run A/B alternative
 * (ini video.bios = real), the same pair Cirrus has.  The real one is a
 * zero-length stub when the dev-only 86Box rom set was absent at build time. */
#include "../../../build/trio64vbios.inc"
#include "../../../build/trio64real.inc"
/* The basic card's VBIOS — SeaVGABIOS built with CONFIG_VGA_BOCHS
 * (.config-vga-bochs, Makefile STDVBIOS rule): VBE 3.0 + LFB on the DISPI
 * interface.  Same blob contract as seavgabios.inc. */
#include "../../../build/stdvbios.inc"
#include "../../../build/dispvbios.inc"   /* §v2 bochs-display */
#include "../../../build/viovbios.inc"    /* §v2 virtio-vga */
#include "../../../build/vmsvbios.inc"    /* §x3 VMware SVGA II */
#include "guest/vga/vmsvga.h"
#include "guest/virtio/virtio_gpu.h"     /* §v2 virtio-vga — the GPU half */
#include "guest/vga/ddc.h"                /* §v2 — the EDID window at BAR2 + 0 */
static pci_device_t *g_vga_pci_dev;
static void bdisp_bar2_changed(void);
/* The same card's ISA ROM (no PCI · no VBE) for boards without PCI — Makefile isavbios.inc. */
#include "guest/machine.h"      /* system ROM — SeaBIOS takes the ISA VGA ROM from fw_cfg */
#include "guest/fw_cfg/fw_cfg.h"
#include "../../../build/isavbios.inc"
#include "../../../build/isavgareal.inc"   /* IBM VGA ROM (vga · video_bios = real) */
/* Cirrus GD5428 (VLB) — our open Cirrus VBIOS built without PCI (Makefile clisavbios.inc)
 * and the card's own ROM («CL-GD542X VGA BIOS 1.41», 86Box's Generic GD5428 VLB BIOS) for
 * `video_bios = real` (zero-length stub when the dev-only 86Box rom set was absent). */
#include "../../../build/clisavbios.inc"
#include "../../../build/cl5428real.inc"

#define SEAVGABIOS_ROM_SIZE  65536

#if VGA_CARD_IDX == 0
BOOLEAN vga_card_rom_builtin(UINT8 dev)
{
    switch (dev) {
    case DEV_CIRRUS_GD5446:     return cirrusreal_blob_len == SEAVGABIOS_ROM_SIZE;
    case DEV_S3_TRIO64:
    case DEV_S3_TRIO64_VLB:     return trio64real_blob_len == SEAVGABIOS_ROM_SIZE;
    case DEV_S3_VIRGE_DX:       return virgereal_blob_len == SEAVGABIOS_ROM_SIZE;
    case DEV_VOODOO3_2K_PCI:    return v3real_blob_len == SEAVGABIOS_ROM_SIZE;
    case DEV_VGA:               return isavgareal_blob_len != 0;
    case DEV_CIRRUS_GD5428_VLB: return cl5428real_blob_len != 0;
    default:                    return FALSE;
    }
}
#endif

/* ~60 Hz refresh → ~16667 us per frame */
#define REFRESH_INTERVAL_US  16667ULL

/* VGA legacy window */
#define VGA_VRAM_BASE   0xA0000
#define VGA_TEXT_BASE   0xB8000

/* VGA VRAM: 8MB for VBE support */
#define VGA_VRAM_SIZE   VBE_DISPI_TOTAL_VIDEO_MEMORY_BYTES

/* Legacy window: 128KB mapped at 0xA0000-0xBFFFF */
#define VGA_LEGACY_SIZE     (128U * 1024)
#define VGA_LEGACY_PAGES    (VGA_LEGACY_SIZE / GUEST_PAGE_SIZE)

/* 0xFF-filled "hole" page.  Legacy-window regions OUTSIDE the active CPU window
 * (e.g. 0xB8000 while the S3 is in enhanced/64k-at-A0000 graphics mode) map here
 * instead of live framebuffer VRAM — matching real-HW "reads from an unmapped
 * window return 0xFF (floating bus)".  A resident TSR (Korean HBIOS) polling
 * 0xB8000 as a text buffer then sees a STABLE value, not changing graphics pixels
 * Mapped direct (not trapped), so both JIT and HV
 * read it at full speed with no per-access VMEXIT. */
static UINT64 g_vga_hole_hpa = 0;

static volatile UINT32 render_count;
static volatile int rendering;   /* re-entrancy guard */

/* ================================================================== */
/* Skip update (Bochs vgacore.cc skip_update)                         */
/* ================================================================== */

/* §blank-line — the display-off signals (SR01 bit5 / CRTC17 bit7 / AR PAS)
 * are not consulted here.  The scan-out walk (vga_raster.c blank_at) asks, per
 * line, whether they were asserted at that line's instant and blanks it,
 * for every arm — 86Box's rule (svga_recalctimings selects svga_render_blank,
 * applied per scanline by svga_poll).  A gate at the frame top, which this
 * file used to have for the Cirrus legacy arms, turned a microsecond window
 * that happened to cover vc == 0 into a whole black frame and missed every
 * other one; the text path's frame skip (vga_skip_update) left the previous
 * frame on screen instead of blank.  Both are gone. */
/* §scanout-cadence — the frame-production timer and the instant the current
 * frame started.  The 3DA display-enable / vretrace status the guest polls is
 * derived from THIS anchor (vga_regs.c), so what we advertise and what we draw
 * come from one state instead of two free-running clocks. */
int    g_vga_render_timer = -1;
UINT64 g_vga_frame_tsc;



/* ================================================================== */
/* Text mode update (Bochs vgacore.cc update() text path)             */
/* ================================================================== */

static void vga_update_text(surface_t *dst)
{
    UINT8 cs_toggle = 0;

    /* ---- Blink counter (Bochs cs_counter logic) ---- */
    if (vs.cs_counter > 0)
        vs.cs_counter--;

    /* No VRAM-dirty skip: the frame is drawn every tick (there is no dirty tracking in the render
     * path — EPT-direct writes would never set one anyway). */
    if (vs.cs_counter == 0) {
        vs.cs_counter = vs.blink_counter;
        if (!vs.graphics_ctrl.graphics_alpha ||
            vs.attribute_ctrl.mode_ctrl.blink_intensity) {
            cs_toggle = 1;
            vs.cs_visible = !vs.cs_visible;
        } else {
            cs_toggle = 0;
            vs.cs_visible = 0;
        }
    }

    /* ---- Prepare tm_info (Bochs vgacore.cc:1642-1670) ---- */
    vga_tminfo_t tm_info;

    /* §start-latch / §one reader — the display start and the row step, in the
     * SAME decode every other renderer uses.  These two lines read CRTC 0x0C:0D
     * and 0x13 raw, which is narrower than the card in three ways: CR1B's four
     * display-start extension bits, CR1B bit 4's 9th pitch bit, and CR08's byte
     * panning.  The graphics renderers stopped reading them raw in 4375f38; the
     * text path was the last one left.
     *
     * The units line up exactly.  Upstream's counter starts at memaddr_latch<<2,
     * advances 4 per CELL and rowoffset<<3 per row, so the first cell of row r is
     * `latch + r*(rowoffset<<1)` — and this model counts CPU bytes, two per cell,
     * so the same numbers are `2*latch` and `rowoffset<<2`.
     *
     * Measured on vgafuzz: of the 27 text-base mismatches, the 11 that sit at the
     * ordinary MSL=15 / no-double-scan / CR17=A3 timing differ from a passing
     * case only in CR0C:0D, CR1B or CR13 — i.e. in exactly these two values.
     *
     * §text-one-function: both values now live in the renderer, which needs them
     * in COUNTER units, not CPU-byte units.  What is left here is the state that
     * has to be sampled once per frame (blink phase, palette) rather than
     * re-read per scanline.
     *
     * The `line_offset == 0` bail that stood here is gone with them.  It guarded
     * a Bochs-shaped failure — a transient CRTC13=0 during a mode set made the
     * row pointer repeat one row 25 times AND skipped the snapshot copy, leaving
     * the dirty-diff anchor stale for good.  There is no snapshot to leave stale
     * now, and a pitch of zero simply draws the same memory row down the screen
     * for one frame, which is what the card does. */
    tm_info.cs_start = vs.CRTC.reg[0x0A] & 0x3F;
    if (!vs.cs_visible)
        tm_info.cs_start |= 0x20;      /* bit 5 = hide cursor */
    tm_info.cs_end = vs.CRTC.reg[0x0B] & 0x1F;
    tm_info.split_line = vga_split_display_line();
    tm_info.h_panning = vs.attribute_ctrl.horiz_pel_panning & 0x0F;
    tm_info.v_panning = vs.CRTC.reg[0x08] & 0x1F;
    tm_info.line_graphics = vs.attribute_ctrl.mode_ctrl.enable_line_graphics;
    tm_info.split_hpanning = vs.attribute_ctrl.mode_ctrl.pixel_panning_compat;

    /* Blink flags */
    tm_info.blink_flags = 0;
    if (vs.attribute_ctrl.mode_ctrl.blink_intensity) {
        tm_info.blink_flags |= TEXT_BLINK_MODE;
        if (cs_toggle)
            tm_info.blink_flags |= TEXT_BLINK_TOGGLE;
        if (vs.cs_visible)
            tm_info.blink_flags |= TEXT_BLINK_STATE;
    }

    /* Horizontal panning adjustment (8-dot vs 9-dot) */
    if ((vs.sequencer.reg1 & 0x01) == 0) {
        /* 9-dot mode */
        if (tm_info.h_panning >= 8)
            tm_info.h_panning = 0;
        else
            tm_info.h_panning++;
    } else {
        /* 8-dot mode */
        tm_info.h_panning &= 0x07;
    }

    /* Attribute controller palette snapshot */
    for (int i = 0; i < 16; i++)
        tm_info.actl_palette[i] = vs.attribute_ctrl.palette_reg[i];

    /* ---- Dimension calculation (Bochs vgacore.cc:1676-1696) ---- */
    /* §one reader (vga_regs.c): retrace or blank starting before the display
     * end shortens the field, and the text path has to stop at the same line
     * the graphics path does — they read one timing chain.  Kept as "last
     * displayed scanline" here because the arithmetic below is written that
     * way (VDE + 1 rows, and the CGA 160x100 probe compares against 399). */
    UINT32 VDE = vga_vdisplay_end() - 1;
    UINT8  MSL = vs.CRTC.reg[0x09] & 0x1F;
    UINT32 cols = (UINT32)vs.CRTC.reg[0x01] + 1;

    /* Workaround for update() calls before VGABIOS init */
    if (cols == 1 || MSL == 0) {
        cols = 80;
        MSL = 15;
    }
    /* CGA 160x100x16 emulation */
    if (MSL == 1 && VDE == 399)
        MSL = 3;

    /* The "rows * line_offset > 128 KB -> give up" guard that stood here was a
     * bound on the SNAPSHOT buffer, not on the card: a wide pitch made the copy
     * overrun, so the frame was dropped.  The renderer wraps at the display mask
     * now (§display-wrap) and copies nothing, so a wide pitch is just a wide
     * pitch. */
    UINT32 cWidth = ((vs.sequencer.reg1 & 0x01) == 1) ? 8 : 9;
    if (vs.x_dotclockdiv2)
        cWidth <<= 1;

    UINT32 iWidth  = cWidth * cols;
    UINT32 iHeight = VDE + 1;

    /* Dimension change detection (for scale recalc) */
    if (iWidth  != vs.last_xres || iHeight != vs.last_yres ||
        cWidth  != vs.last_fw   || (MSL + 1) != vs.last_fh ||
        vs.last_bpp > 8) {
        vs.last_xres = (UINT16)iWidth;
        vs.last_yres = (UINT16)iHeight;
        vs.last_fw   = (UINT8)cWidth;
        vs.last_fh   = (UINT8)(MSL + 1);
        vs.last_bpp  = 8;
    }

    /* §text-one-function — the renderer now walks display lines and fetches each
     * cell through the card's own address function (vga_scan_remap), so there is
     * no frozen copy, no cell-level snapshot diff, and no cursor cell to compute
     * here.  The three things that stood here went with it:
     *
     *   - the de-interleave / flat copy of the text page.  Which store the bytes
     *     live in is a per-FETCH question now (render.c text_vram), because the
     *     address function can send consecutive scanlines of one character row to
     *     different cells and a linear copy cannot express that.
     *   - the cursor's (x, y).  86Box compares the address COUNTER against the
     *     cursor location register (`memaddr == cursoraddr`), which needs no
     *     division and no "cursor before start address" special case.
     *   - the read-race freeze.  It existed to keep the surface and the snapshot
     *     mirroring the same bytes; with no snapshot, a torn cell is just one
     *     frame's tear and the next frame draws it right — the same guarantee
     *     every graphics renderer here already gives.
     */
    vga_render_text(dst, &tm_info);

}

/* ================================================================== */
/* Render dispatch — VRAM → guest_surface only.                        */
/* ================================================================== */

BOOLEAN vga_render_try_lock(void)
{
    return __sync_lock_test_and_set(&rendering, 1) == 0;
}

void vga_render_unlock(void)
{
    __sync_lock_release(&rendering);
}

/* ================================================================== */
/* Overscan (border)                                                   */
/* ================================================================== */

/* Where the active image sits inside guest_surface.used, for anyone who
 * needs to tell the image apart from the border around it (the 86Box unit
 * tester protocol reports both). */
static rect_t active_image;

void vga_active_image(rect_t *out)
{
    if (out) *out = active_image;
}

/* ---- Mode-change settling ----
 *
 * For a few frames after the raster geometry changes, the presenter shows
 * black instead of the guest image.
 *
 * A mode set switches the CRTC over well before the guest has put anything
 * in video memory for the new mode, so those first frames decode whatever
 * the previous mode left behind -- captured on Commander Keen, the frame
 * right after 720x400 text becomes 640x400 graphics is the DOS boot text's
 * character and attribute bytes read as planar pixels, and the frame after
 * that is the same thing half erased as the game clears VRAM.  Real
 * hardware has that window too, but a monitor loses lock when the timings
 * change and blanks through it; we would otherwise render it as a stable,
 * perfectly legible garbage frame.
 *
 * Deliberately blanks the PRESENTED frame, not guest_surface: the text
 * renderer only repaints changed cells, so clearing the surface underneath
 * it would leave every unchanged cell black until something else forced a
 * full repaint. */
#define VGA_MODE_SETTLE_FRAMES 4
static UINT32 settle_frames;

BOOLEAN vga_mode_settling(void)
{
    return settle_frames > 0;
}

/*
 * Border widths to use this frame, in surface pixels.
 *
 * vga_border_geometry comes straight off the CRTC blanking timings, which is right
 * for a settled mode and nonsense in the middle of a mode set: while the
 * BIOS walks the registers the half-programmed state has produced borders
 * of 900 dots and 193 scanlines in measurement.  Real hardware shows
 * garbage during a mode set too, but a border that large would push the
 * active image off the surface entirely, so it is clamped -- to what the
 * surface can hold, and to a quarter of the active area, which no real
 * mode comes close to (mode 13h's is 16 dots against 640).
 */
static void border_for_frame(UINT32 aw, UINT32 ah,
                             UINT32 *l, UINT32 *r, UINT32 *t, UINT32 *b)
{
    /* Off by default.  The border is part of the raster a real card scans,
     * but putting it on screen is a display choice, and it is not free: the
     * presenter picks its integer scale from guest_surface.used, so a 16-dot
     * border turns a clean 2x of 640x400 into 1x on a 1280x800 panel, and any
     * frame-to-frame wobble in the border moves the whole picture a scale step.
     * 86Box makes it opt-in for the same reason (enable_overscan, default 0).
     * Off here means byte-for-byte the geometry we had before the border
     * existed; verification work turns it on (vgabord). */
    const setup_cfg_t *cfg = setup_cfg_get();
    if (!cfg || !cfg->overscan_enabled) {
        *l = *r = *t = *b = 0;
        return;
    }

    UINT32 bl, br, bt, bb;
    vga_border_geometry(aw, ah, &bl, &br, &bt, &bb);

    UINT32 hmax = aw / 4, vmax = ah / 4;
    if (bl > hmax) bl = hmax;
    if (br > hmax) br = hmax;
    if (bt > vmax) bt = vmax;
    if (bb > vmax) bb = vmax;

    if (aw + bl + br > guest_surface.w) { bl = 0; br = 0; }
    if (ah + bt + bb > guest_surface.h) { bt = 0; bb = 0; }

    *l = bl; *r = br; *t = bt; *b = bb;
}

/* The border colour: attribute controller index 0x11, looked up in the DAC
 * directly rather than through the attribute palette -- that is what the
 * hardware does with this one register, and what 86Box does
 * (pallook[attrregs[0x11]]). */
static UINT32 border_pixel(void)
{
    /* GD5446 CR1B b5: «The DAC is blanked during the time when the border is
     * normally displayed» (TRM 8.32) — ahead of SR12[7], which picks the colour
     * the DAC would otherwise put out there. */
    if (vs.cirrus.active && (vs.CRTC.reg[0x1B] & 0x20))
        return 0;
    /* GD5446 SR12[7]: the border takes extended-LUT entry 258 (index 2), not
     * palette[AR11] (TRM 11076-11080; cl46res sr12b7_border). */
    if (vs.cirrus.active && (vs.cirrus.sr[0x12] & 0x80))
        return (vga_dac8(vs.cirrus.ext_pal[2].r) << 16)
             | (vga_dac8(vs.cirrus.ext_pal[2].g) <<  8)
             |  vga_dac8(vs.cirrus.ext_pal[2].b);
    if (vga_card_is_s3() && (vs.s3.crtc[0x33] & 0x20))
        return 0;                       /* CR33 b5: BLANK over the whole border */
    UINT8 idx = (UINT8)(vs.attribute_ctrl.overscan_color & vs.pel.mask);
    return (vga_dac8(vs.pel.data[idx].red)   << 16)
         | (vga_dac8(vs.pel.data[idx].green) <<  8)
         |  vga_dac8(vs.pel.data[idx].blue);
}

/* Paint the four bands around the active image.  Only when the buffer being drawn does not hold them yet: nothing else writes
 * those pixels (there is no per-frame surface clear), so a repaint every frame would be pure cost, and the dirty mark that has
 * to accompany a repaint would defeat the compositor's dirty-rect optimisation for every frame of every game.
 *
 * §border-color — what each buffer holds is kept PER BUFFER.  Frames are published by swapping (render_ctx.c, three buffers) and
 * a changed border used to be painted for three frames running; while the presenter keeps hold of one buffer the other two
 * alternate, so the third came back later with the old border (vgabord still_m13: 3 of 24 colour changes). */
static void paint_border(UINT32 ix, UINT32 iy, UINT32 iw, UINT32 ih,
                         UINT32 ow, UINT32 oh)
{
    typedef struct { UINT32 ix, iy, iw, ih, ow, oh, col; } band_t;
    static struct { const UINT32 *pixels; band_t b; } held[4];     /* the swap pool is 3 */
    static UINT32 next;
    const band_t now = { ix, iy, iw, ih, ow, oh, border_pixel() };
    UINT32 k = 0;

    while (k < 4u && held[k].pixels != guest_surface.pixels) k++;
    if (k < 4u) {
        if (__builtin_memcmp(&held[k].b, &now, sizeof now) == 0) return;
    } else {
        k = next; next = (next + 1u) & 3u;
        held[k].pixels = guest_surface.pixels;
    }
    held[k].b = now;
    const UINT32 col = now.col;

    if (ix == 0 && iy == 0 && iw == ow && ih == oh)
        return;                                  /* no border in this mode */

    for (UINT32 y = 0; y < oh; y++) {
        UINT32 *row = guest_surface.pixels + (UINTN)y * guest_surface.stride;
        if (y < iy || y >= iy + ih) {
            for (UINT32 x = 0; x < ow; x++) row[x] = col;   /* top / bottom */
        } else {
            for (UINT32 x = 0; x < ix; x++)        row[x] = col;   /* left  */
            for (UINT32 x = ix + iw; x < ow; x++)  row[x] = col;   /* right */
        }
    }

    surface_dirty_mark(&guest_surface, 0, oh);
}

static void vram_prot_rearm(void);   /* §vram-prot, defined below */

static void vga_render_quiesceable(void *arg, UINT64 sched);

/* §raster (DESIGN-VGA-RASTER.md) — vga_render is three pieces so the raster
 * driver can run them at their own instants: frame_begin at the frame top
 * (vc == 0), frame_dispatch either probing which arm this frame takes or
 * drawing the arms that are not line-split yet, and frame_end at vertical
 * retrace start.  Today's path (vga_render) is begin → dispatch(DRAW) → end. */

/* The legacy-graphics arm.  In the raster path the indexed renderer is drawn
 * one line at a time by the driver, so this arm only PROBES (is it indexed?)
 * or draws the S3 substitutes that are still frame-at-once. */
static void gfx_arm(surface_t *inner, frame_mode_t mode, BOOLEAN *indexed)
{
    BOOLEAN idx = vga_render_graphics_is_indexed();   /* sets the arm (LEGACY / S3_ENH8) */
    if (indexed) *indexed = idx;
    if (mode == FRAME_PROBE) return;
    if (mode == FRAME_DRAW_NON_INDEXED && idx) return;
    vga_render_graphics(inner);
}

/* §raster-cirrus-il — the Cirrus engine-mapped legacy arms.  They are the same
 * indexed renderer as gfx_arm's (render_indexed_entry), so the raster driver
 * draws them one line at a time too; only combine8 is the card's decision
 * (cirrus_render_mode), not GR05's.  The overlay and hardware cursor go on
 * after the lines (vga_frame_indexed_finish), as they did after the frame.
 * Frame-at-once on the shadow, they read the DAC and VRAM once for the ~300
 * lines after a mode set's unblank (SR ENDSCRL→ENDPIC on the GD5446: the
 * old glyphs under the new palette, or nothing, by the worker's phase). */
static void cirrus_il_arm(surface_t *inner, frame_mode_t mode, BOOLEAN *indexed,
                          raster_arm_t arm, void (*draw)(surface_t *))
{
    if (indexed) *indexed = TRUE;
    vga_indexed_raster_set_arm(arm);
    if (mode == FRAME_PROBE || mode == FRAME_DRAW_NON_INDEXED) return;
    draw(inner);
    cirrus_draw_overlay(inner);
    cirrus_draw_hwcursor(inner);
}

void vga_s3_raster_finish(surface_t *dst);       /* vbe_render.c §raster-s3-svga */

void vga_frame_indexed_finish(vga_frame_t *f, UINT8 tr_kind)
{
    if (tr_kind == VGATR_K_S3) {
        surface_t inner = f->inner;
        vga_s3_raster_finish(&inner);
        f->inner = inner;
        return;
    }
    if (tr_kind == VGATR_K_CL_PACKED_VGA_IL || tr_kind == VGATR_K_CL_PLANAR16_IL
        || tr_kind == VGATR_K_CL_PACKED_SVGA) {
        surface_t inner = f->inner;
        cirrus_draw_overlay(&inner);
        cirrus_draw_hwcursor(&inner);
        f->inner = inner;
    }
}

void vga_frame_begin(vga_frame_t *f)
{
    render_count++;

    /* §swap — 이번 프레임을 그릴 버퍼를 확보한다.  ★반드시 `inner` 파생 전:
     * inner 는 guest_surface.pixels 를 복사해 가므로 그 뒤에 회전하면 렌더러가
     * 옛 버퍼에 그린다. */
    guest_present_rotate();

        /* Per-frame render-path + key geometry (GEOM class; `log geom on`), logged
     * on change so mode-set transitions + steady state show once each.  Covers
     * all three broken cases in one run: Cirrus packed (Duke3D), VBE-DISPI, and
     * standard-VGA planar / Mode X (Second Reality, which uses no VBE). */
    {
        static UINT32 last_sig;
        UINT32 path = (vs.vbe.enabled && vs.vbe.bpp != 4) ? 1
                    : (vs.cirrus.active && vs.graphics_ctrl.graphics_alpha &&
                       (vs.cirrus.sr[0x07] & 0x01)) ? 2
                    : vs.graphics_ctrl.graphics_alpha ? 3 : 0;
        UINT32 sig = (path << 28) ^ (vs.line_offset & 0xffff)
                   ^ ((UINT32)vs.vbe.xres << 4) ^ ((UINT32)vs.vbe.yres << 16)
                   ^ (UINT32)vs.CRTC.reg[0x01] ^ ((UINT32)vs.cirrus.sr[0x07] << 8)
                   ^ ((UINT32)vs.graphics_ctrl.shift_reg << 22);
        if (sig != last_sig) {
            last_sig = sig;
            static const char *const pn[4] = { "TEXT", "VBE", "CIRRUS", "VGA-PLANAR" };
            debug_printf(DBG_CLS_GEOM, "path=%s line_off=%u vbe=%ux%u@%u crtc01=%02x "
                         "sr07=%02x shift_reg=%u chain4=%u gfx=%u\n",
                         pn[path], (UINT64)vs.line_offset, (UINT64)vs.vbe.xres,
                         (UINT64)vs.vbe.yres, (UINT64)vs.vbe.bpp,
                         (UINT64)vs.CRTC.reg[0x01], (UINT64)vs.cirrus.sr[0x07],
                         (UINT64)vs.graphics_ctrl.shift_reg,
                         (UINT64)vs.sequencer.chain_four,
                         (UINT64)vs.graphics_ctrl.graphics_alpha);
        }
    }

    /*
     * Dispatch based on current VGA mode.  All paths write the decoded
     * image into guest_surface; composition and fb blit happen later in
     * the presenter.
     */
    /*
     * The renderers all draw their image from (0,0) of whatever surface they
     * are given.  Rather than teach nine separate pixel-addressing sites
     * about a border offset, hand them a shadow surface whose base pointer
     * is already biased into the inset -- same stride, so every existing
     * address calculation lands in the right place -- and reconcile
     * guest_surface afterwards.  When there is no border (every SVGA/VBE
     * mode so far) the shadow is identical to guest_surface and this costs
     * a struct copy.
     *
     * The shadow starts with an empty dirty rect so the renderer's mark can
     * be translated and unioned back; copying guest_surface's dirty in would
     * shift marks the compositor has not consumed yet a second time.
     */
    /* Clamp basis is the previous frame's ACTIVE image, not used.w -- used.w
     * already includes last frame's border, so feeding it back would make the
     * cap depend on its own output. */
    UINT32 bl, br, bt, bb;   /* → f */
    border_for_frame(active_image.w ? active_image.w : guest_surface.w,
                     active_image.h ? active_image.h : guest_surface.h,
                     &bl, &br, &bt, &bb);

    surface_t inner = guest_surface;
    inner.pixels += (UINTN)bt * inner.stride + bl;
    inner.w      -= (bl + br);
    inner.h      -= (bt + bb);
    inner.dirty.x = inner.dirty.y = inner.dirty.w = inner.dirty.h = 0;

    /* Which scan-out path actually ran this frame.  Recorded (on change) for
     * the activity trace: a scenario has to be able to assert the mode it
     * believes it set, and the render path is the only honest statement of
     * what the device decided.  Set in the branch, never re-derived. */
    f->bl = bl; f->br = br; f->bt = bt; f->bb = bb;
    f->inner = inner;
}

UINT8 vga_frame_dispatch(vga_frame_t *f, frame_mode_t mode, BOOLEAN *indexed)
{
    surface_t inner = f->inner;
    UINT8 tr_kind = 0;
    if (indexed) *indexed = FALSE;

    if (vga_paravirt_scanout()) {
        /* §v2 virtio-vga: the GPU's scanout 0 replaces the VGA picture (QEMU) — a whole frame */
        if (mode != FRAME_PROBE) virtio_gpu_render(&inner);
        tr_kind = VGATR_K_VBE;
    } else if (banshee_desktop_on()) {
        /* Voodoo3: the video processor's desktop (vbe_render.c) — a whole frame. */
        if (mode != FRAME_PROBE) vga_render_banshee(&inner);
        tr_kind = VGATR_K_VBE;
    } else if (vga_s3_svga_active()) {
        /* S3 ViRGE/DX enhanced mode — geometry from CRTC + S3 extended
         * registers (vs.s3.crtc[]), not DISPI.  Standard VGA/text on the S3
         * card falls through to the paths below. */
        if (indexed) *indexed = TRUE;                     /* §raster-s3-svga */
        vga_indexed_raster_set_arm(RASTER_ARM_S3_SVGA);
        if (mode == FRAME_DRAW) vga_render_s3(&inner);
        tr_kind = VGATR_K_S3;
    } else if (vs.vbe.enabled && vs.vbe.bpp != 4) {
        if (mode != FRAME_PROBE) vga_render_vbe(&inner);
        tr_kind = VGATR_K_VBE;
    } else if (vs.cirrus.active) {
        /* §one-decision: ONE function decides how the scan-out is read, evaluated
         * once here per frame; the switch below only consumes it.  (Deciding it
         * only when the A0000 mapping settled left it stale on mode changes that
         * do not move the mapping — the mapping is unconditional for Cirrus now,
         * so there is nothing to keep it in step with.)
         * Nothing is re-derived from registers here — that is what let one app's
         * fix steal another app's mode (Duke3D's packed VESA vs mode 13h). */
        cirrus_recalctimings();
        switch (cirrus_render_mode()) {
        case CIRRUS_RENDER_PACKED_SVGA:
            /* §raster-cirrus-svga — line-split (vbe_render.c); the legacy
             * path still draws the frame here. */
            if (indexed) *indexed = TRUE;
            vga_indexed_raster_set_arm(RASTER_ARM_CIRRUS_SVGA);
            if (mode == FRAME_DRAW) {
                vga_render_cirrus(&inner);        /* Cirrus pitch/start extensions */
                cirrus_draw_overlay(&inner);
                cirrus_draw_hwcursor(&inner);
            }
            tr_kind = VGATR_K_CL_PACKED_SVGA;
            break;
        case CIRRUS_RENDER_PACKED_VGA:
            /* Standard-VGA 256-colour.  The engine owns the aperture only in the
             * modes cirrus_engine_owns_mode() covers (16-colour planar); anything
             * else is still the legacy plane-separated pair, so read it that way. */
            if (cirrus_engine_mapped()) {
                cirrus_il_arm(&inner, mode, indexed, RASTER_ARM_CIRRUS_IL_PACKED, vga_render_cirrus_packed_il);
                tr_kind = VGATR_K_CL_PACKED_VGA_IL;
            } else {
                gfx_arm(&inner, mode, indexed);
                tr_kind = VGATR_K_CL_PACKED_VGA_LEG;
            }
            break;
        case CIRRUS_RENDER_PLANAR16:
            if (cirrus_engine_mapped()) {
                cirrus_il_arm(&inner, mode, indexed, RASTER_ARM_CIRRUS_IL_PLANAR, vga_render_cirrus_planar);
                tr_kind = VGATR_K_CL_PLANAR16_IL;
            } else {
                gfx_arm(&inner, mode, indexed);
                tr_kind = VGATR_K_CL_PLANAR16_LEG;
            }
            break;
        case CIRRUS_RENDER_CGA:
            if (cirrus_engine_mapped()) {
                if (indexed) *indexed = TRUE;                 /* §raster-cirrus-il */
                vga_indexed_raster_set_arm(RASTER_ARM_CIRRUS_IL_PLANAR);
                if (mode == FRAME_DRAW) vga_render_cirrus_cga(&inner);
                tr_kind = VGATR_K_CL_CGA_IL;
            } else {
                gfx_arm(&inner, mode, indexed);
                tr_kind = VGATR_K_CL_CGA_LEG;
            }
            break;
        case CIRRUS_RENDER_TEXT:
        default:
            /* FRAME_PROBE only names the arm (the plain-VGA text arm below and
             * every other Cirrus arm draw on FRAME_DRAW* only).  Drawing here as
             * well rendered every Cirrus text frame twice — the raster's frame
             * top probes, then draws (measured: 128 text renders/s at 70 Hz,
             * §render-cost). */
            if (mode != FRAME_PROBE) vga_update_text(&inner);   /* de-interleaves only when engine-mapped */
            tr_kind = VGATR_K_CL_TEXT;
            break;
        }
    } else if (vga_s3_enhanced4bpp()) {
        /* §s3-enhanced4bpp — upstream overrides svga->render AFTER the
         * text/graphics choice, so this bit takes a TEXT mode to the packed
         * 8bpp scan-out as well.  That is why the branch sits above the
         * alphanumeric test rather than inside vga_render_graphics. */
        if (indexed) *indexed = TRUE;
        vga_indexed_raster_set_arm(RASTER_ARM_S3_ENH4);
        if (mode == FRAME_DRAW) vga_render_s3_enhanced4bpp(&inner);
        tr_kind = VGATR_K_VGA_GFX;
    } else if (!vga_alphanumeric()) {     /* §one reader — GR06 bit0 AND AR10 bit0 */
        gfx_arm(&inner, mode, indexed);
        tr_kind = VGATR_K_VGA_GFX;
    } else {
        if (mode != FRAME_PROBE) vga_update_text(&inner);
        tr_kind = VGATR_K_VGA_TEXT;
    }

    /* §renddbg — which arm drew THIS frame, so the capture-time print can say
     * whether the latched scan-out numbers belong to the image it captured. */
    f->inner = inner;          /* used / dirty came back through the copy */
    return tr_kind;
}

/* §blank-active (vga_regs.c) — the display columns/lines the blank interval
 * covers are painted black as each line is drawn (BLANK forces the output to
 * zero).  Per LINE, not once at the frame end: the raster draws lines as the
 * beam passes and a capture can land mid-frame — painting the whole frame at
 * vsync left a buffer whose upper rows were this frame's and lower rows still
 * carried the previous blank (virgescn vb_base).  Columns are scaled from
 * character columns to the line's pixels proportionally, so char width,
 * dot-clock halving and double scan need no case of their own. */
UINT32 vga_blank_active(UINT8 *col, UINT32 ncol, UINT8 *row, UINT32 nrow,
                        UINT32 *out_hdisp, UINT32 *out_vdisp);
static UINT8   g_bk_col[512], g_bk_row[4096];
static UINT32  g_bk_hd, g_bk_vd;
static BOOLEAN g_bk_any, g_bk_changed, g_bk_anycol;

void vga_blank_frame_begin(surface_t *s)
{
    static UINT32 last_sig;              /* blank pattern of the previous frame */
    UINT32 sig = 0;
    g_bk_any = FALSE; g_bk_anycol = FALSE;
    if (vga_blank_active(g_bk_col, sizeof g_bk_col, g_bk_row, sizeof g_bk_row,
                         &g_bk_hd, &g_bk_vd)) {
        for (UINT32 i = 0; i < g_bk_hd; i++) if (g_bk_col[i]) { g_bk_any = g_bk_anycol = TRUE; sig = sig * 31u + i + 1u; }
        for (UINT32 i = 0; i < g_bk_vd; i++) if (g_bk_row[i]) { g_bk_any = TRUE; sig = sig * 37u + i + 0x10001u; }
    }
    /* The compositor publishes dirty rows only: when the pattern changes — and
     * when it goes away — every row has to be re-published (marked by
     * vga_blank_all, when the frame's size is known). */
    (void)s;
    if (sig != last_sig) { last_sig = sig; g_bk_changed = TRUE; }
}

void vga_blank_line(surface_t *s, UINT32 y, UINT32 w, UINT32 vline)
{
    if (!g_bk_any || !s->pixels || !w || y >= s->h) return;
    UINT32 *line = s->pixels + (UINTN)y * s->stride;
    if (vline < g_bk_vd && g_bk_row[vline]) {
        for (UINT32 x = 0; x < w; x++) line[x] = 0;
        return;
    }
    /* Pixel x shows character column floor(x * hd / w); column c therefore
     * covers x in [ceil(c*w/hd), ceil((c+1)*w/hd)).  Per blanked column, not a
     * 64-bit divide per pixel (§render-cost). */
    if (!g_bk_anycol || !g_bk_hd) return;
    const UINT64 hd = g_bk_hd;
    for (UINT32 c = 0; c < g_bk_hd; c++) {
        if (!g_bk_col[c]) continue;
        UINT64 x0 = ((UINT64)c * w + hd - 1u) / hd, x1 = ((UINT64)(c + 1u) * w + hd - 1u) / hd;
        if (x1 > w) x1 = w;
        for (UINT64 x = x0; x < x1; x++) line[x] = 0;
    }
}

void vga_blank_all(surface_t *s)
{
    if (g_bk_changed && s->used.h) { g_bk_changed = FALSE; surface_dirty_mark(s, 0, s->used.h); }
    if (!g_bk_any || !s->used.w || !s->used.h) return;
    for (UINT32 y = 0; y < s->used.h; y++)
        vga_blank_line(s, y, s->used.w, (UINT32)((UINT64)y * g_bk_vd / s->used.h));
}

/* §passthru-owns — a pass-through card (Voodoo · X2 Glide PT) owns monitor 1: its picture replaces the frame at
 * vga_frame_end, and the raster does not draw the VGA picture under it.  As the card's relay does: the VGA signal is
 * not on the monitor at all.  Drawing it anyway put the 2D picture into the frame buffer first and the 3D one over it at
 * the frame's end — a reader that caught the buffer in between (a screenshot holding a slot the compositor's read
 * marker no longer covered) showed desktop rows in the 3D picture (UT on Glide PT, 12-04). */
BOOLEAN vga_passthru_owns(void)
{
    return VGA_CARD_IDX == 0 && (voodoo_shown() || glidept_shown());
}

void vga_frame_end(vga_frame_t *f, UINT8 tr_kind)
{
    surface_t inner = f->inner;
    UINT32 bl = f->bl, br = f->br, bt = f->bt, bb = f->bb;
    /* A Voodoo with its pass-through on owns the monitor. */
    if (VGA_CARD_IDX == 0) {
        /* §pt-hold — the display mode the guest has programmed, for the OpenGL pass-through's «did the program
         * switch the mode · has it switched back» (SPEC-GLIDE-PT §8): raster geometry · row pitch (CR13 · Cirrus
         * CR1B) · VBE DISPI.  A few register reads a frame. */
        UINT32 gw = 0, gh = 0;
        vga_gfx_geometry(&gw, &gh);
        glidept_vga_mode(((UINT64)gw << 48) ^ ((UINT64)gh << 32) ^ ((UINT64)vs.CRTC.reg[0x13] << 24)
                         ^ ((UINT64)vs.CRTC.reg[0x1B] << 16) ^ ((UINT64)vs.vbe.enabled << 15)
                         ^ ((UINT64)vs.vbe.xres * 31u + (UINT64)vs.vbe.yres * 7u + vs.vbe.bpp));
    }
    if (VGA_CARD_IDX == 0 && (voodoo_scanout(&inner) || glidept_scanout(&inner)))   /* §dual-head — the Voodoo (or X2 Glide PT) passes through to monitor 1 */
        bl = br = bt = bb = 0;
    if (VGA_CARD_IDX == 0) glidept_vbl();
    vga_renddbg_kind(tr_kind);

    if (g_vgatr_on)
        /* A blanked frame has no scan-out path, so it has no geometry either —
         * report 0x0 rather than whatever `used` happens to hold.
         *
         * The blank branch sets `used` to the whole surface because that is the
         * area it has to clear, and that value was going out as if it were the
         * guest's mode: traces came back claiming a 1600x1200 mode, which is the
         * HOST surface.  Worse, the number depended on the PREVIOUS frame — the
         * same blank record read 0x0 in one recording and 1600x1200 in another,
         * so identical events looked like different modes and the catalogue
         * counted seven of them as real. */
        vgatr_mode(tr_kind == VGATR_K_NONE ? 0u : (UINT16)inner.used.w,
                   tr_kind == VGATR_K_NONE ? 0u : (UINT16)inner.used.h,
                   (UINT8)(vs.vbe.enabled ? vs.vbe.bpp : 0), tr_kind,
                   (UINT16)((vs.sequencer.chain_four      ? 0x0001u : 0u) |
                            (vs.sequencer.odd_even        ? 0x0002u : 0u) |
                            (vs.graphics_ctrl.chain_odd_even ? 0x0004u : 0u) |
                            ((UINT16)(vs.graphics_ctrl.shift_reg & 3u) << 3) |
                            ((UINT16)(vs.CRTC.reg[0x17] & 0x63u) << 8)),
                   vs.vtotal_usec);

    /* Reconcile: used grows to the overscanned area, the image is recorded
     * at its inset, and the renderer's dirty rows shift down by the top
     * border.  used stays anchored at (0,0) so no consumer of guest_surface
     * has to learn about a nonzero origin. */
    active_image.x = bl;
    active_image.y = bt;
    active_image.w = inner.used.w;
    active_image.h = inner.used.h;

    UINT32 ow = inner.used.w + bl + br;
    UINT32 oh = inner.used.h + bt + bb;
    {
        static UINT32 last_ow, last_oh;
        if ((ow != last_ow || oh != last_oh) && last_ow && last_oh)
            settle_frames = VGA_MODE_SETTLE_FRAMES;
        else if (settle_frames)
            settle_frames--;
        last_ow = ow;
        last_oh = oh;
    }
    surface_set_used(&guest_surface, ow, oh);

    /* §swap — 「이번 프레임에 렌더러가 그렸나」.  게시/회전의 판정 기준이고,
     * guest_surface.dirty 로 대신할 수 없다 (ui.c 가 다른 스레드에서 찍는
     * 강제 재도색 마크가 섞인다 — render_ctx.c 의 publish 주석 참조). */
    BOOLEAN drew = (inner.dirty.h != 0);

    if (drew)
        surface_dirty_mark(&guest_surface, inner.dirty.y + bt, inner.dirty.h);

    paint_border(bl, bt, inner.used.w, inner.used.h, ow, oh);

    /* Publish this complete frame (framebuffer + cursor + border) for the
     * presenter.  Inside the lock window so guest_surface is stable during the
     * copy; the presenter reads the OTHER publish buffer meanwhile. */
    guest_present_publish(drew);

    /* §vidcap — the frame just published, at the G its scan-out began (DESIGN-VIDEO-CAPTURE §4.1).
     * Only frames the renderer drew: a still screen publishes nothing, the video holds. */
    if (drew && __builtin_expect(g_vidcap_on, 0)) {
        extern UINT64 g_vga_close_g;
        surface_t pub = guest_present_peek(NULL);
        vidcap_frame(VGA_CARD_IDX, &pub, g_vga_close_g, vga_mode_settling());
    }
}

static void vga_render(void *arg, UINT64 sched)
{
    (void)arg;
    vram_prot_rearm();             /* §vram-prot — re-protect after a caught write */
#if VGA_CARD_IDX == 0
    {   extern void cirrus_shadow_flush(void); cirrus_shadow_flush(); }   /* §cl-shadow — 이 띠가 읽을 VRAM 을 그림자에서 */
#endif
    /* §raster (DESIGN-VGA-RASTER.md) — the scanline scan-out.  The timer runs
     * at a BAND period (vtotal / VGA_RASTER_BANDS); the walk owns the frame
     * anchor and hands it to 0x3DA.  The frame-at-once path this replaced is
     * in git history (≤ 24fda980). */
    vga_raster_tick(sched ? sched : guest_now());
}

/* §quiesce — 스냅샷이 「정숙 ack」을 받을 수 있게 렌더 전체를 게이트로 감싼다
 * (guest/quiesce.h).  ★본문이 아니라 **등록 지점**을 감싸는 이유: vga_render 는
 * 이른 return 이 여러 개라 본문에 넣으면 한 곳만 빠뜨려도 게이트가 영원히 열린
 * 채 남는다.  래퍼는 출구가 하나다.
 * ★게이트는 장치 락 «바깥» 이어야 한다 — 안쪽에 두면 워커가 장치 락을 쥔 채
 * 게이트에서 잠들고, 그 락을 원하는 정지자와 맞물려 교착이 된다. */
static void vga_render_quiesceable(void *arg, UINT64 sched)
{
    guest_dev_enter();
    vga_render(arg, sched);
    guest_dev_leave();
}

/* The walk, up to guest time `sched`, on its worker — vga_raster_wait_past under JIT_PACE=4. */
void vga_render_kick(UINT64 sched)
{
    if (timer_hw_dispatch(vga_render_quiesceable, NULL, sched) != 0)
        vga_render_quiesceable(NULL, sched);
}

UINT32 vga_device_render_count(void) { return render_count; }

UINT8 *vga_device_get_vram(void) { return vs.memory; }
UINT32 vga_device_get_vram_size(void) { return vs.memsize; }

/* ================================================================== */
/* Mode descriptor                                                      */
/* ================================================================== */
/*
 * 분류 기준은 vga_render() dispatch 와 동일:
 *   - VBE.enabled && bpp != 4   → VBE
 *   - graphics_ctrl.graphics_alpha → VGA graphics
 *   - 그 외                       → VGA text
 *
 * BPP:
 *   VBE       : vs.vbe.bpp (8/15/16/24/32)
 *   VGA gfx   : shift_reg==2 → 8 bpp (chain-4 / Mode 13h), 아니면 4 bpp planar
 *   Text      : 0 (N/A)
 *
 * 텍스트 모드 W/H 는 CRTC reg[1] (horizontal display end +1, columns) /
 * vertical_display_end÷fontheight (rows) — render.c text 경로와 동일 계산.
 */
void vga_describe_mode(vga_mode_info_t *out)
{
    if (!out) return;
    out->kind = VGA_MODE_KIND_UNKNOWN;
    out->bpp  = 0;
    out->w    = 0;
    out->h    = 0;

    if (vs.vbe.enabled && vs.vbe.bpp != 4) {
        out->kind = VGA_MODE_KIND_VBE;
        out->bpp  = (UINT8)vs.vbe.bpp;
        out->w    = vs.vbe.xres;
        out->h    = vs.vbe.yres;
        return;
    }
    {
        /* Cirrus SVGA extended mode — reported as a VBE-class hi-res mode. */
        cirrus_geom_t g;
        if (vs.cirrus.active && vga_cirrus_geometry(&g)) {
            out->kind = VGA_MODE_KIND_VBE;
            out->bpp  = g.bpp;
            out->w    = (UINT16)g.w;
            out->h    = (UINT16)g.h;
            return;
        }
    }
    if (!vga_alphanumeric()) {            /* §one reader — GR06 bit0 AND AR10 bit0 */
        out->kind = VGA_MODE_KIND_VGA_GFX;
        out->bpp  = (vs.graphics_ctrl.shift_reg == 2) ? 8 : 4;
        out->w    = vs.last_xres;
        out->h    = vs.last_yres;
        return;
    }
    /* Text mode — replicate render.c 의 dimension 계산 */
    {
        UINT32 VDE = vga_vdisplay_end() - 1;   /* §one reader (vga_regs.c) */
        UINT8  MSL = vs.CRTC.reg[0x09] & 0x1F;
        UINT32 cols = (UINT32)vs.CRTC.reg[0x01] + 1;
        if (cols == 1 || MSL == 0) { cols = 80; MSL = 15; }
        if (MSL == 1 && VDE == 399) MSL = 3;
        UINT32 fontheight = MSL + 1;
        UINT32 rows = (VDE + 1) / fontheight;
        if (cols > 0xFFFF) cols = 0xFFFF;
        if (rows > 0xFFFF) rows = 0xFFFF;
        out->kind = VGA_MODE_KIND_VGA_TXT;
        out->bpp  = 0;
        out->w    = (UINT16)cols;
        out->h    = (UINT16)rows;
    }
}

/* ================================================================== */
/* PCI registration — Device 0:2.0 (Bochs VBE VGA)                    */
/* ================================================================== */

/* Config-write hook: BAR0 (0x10-0x13) relocation and COMMAND.MEMORY
 * (0x04) toggles both change whether/where the VBE LFB decodes, so
 * re-evaluate the dedicated LFB slot after either.  Other registers are
 * irrelevant to the mapping. */
/* §pci-loaded — the end of the PCI module's snapshot load (pci_emu.h on_config_loaded).  The VGA module
 * loads BEFORE it (snapshot_register prepends: the later registration loads first), so what vga's own load
 * re-derived from BAR0 / Command — the linear window and the Cirrus linear MMIO page inside it (vbe_lfb_reeval),
 * the A0000 gate (Command.MEM), the dual-head decode predicate — was computed from this process's firmware
 * values.  They matched until now only because a new process's SeaBIOS hands out the same BARs; an OS that
 * moved one (XP moved the Voodoo3's, 11-30) left the window behind.  Same work as a guest BAR / Command write. */
static void vga_pci_config_loaded(pci_device_t *d)
{
    (void)d;
    if (vga_card_is_banshee()) banshee_config_loaded();   /* register space · its own linear-window carve */
    vbe_lfb_reeval();
    vga_mem_ept_update();
    gd54xx_mark_sync_dirty();
    vga_card_decode_changed();
    bdisp_bar2_changed();   /* §v2 */
}

static void vga_pci_write_cb(pci_device_t *d, UINT8 reg,
                             UINT8 old_val, UINT8 new_val)
{
    (void)old_val; (void)new_val;
    /* S3: CR59/CR5A ARE the BAR0 base bits — a BAR write shows there at once,
     * decode on or off (DB014-B 10850-10854, 12802-12805; t64rb BAR2CR; 86Box
     * s3_pci_write 0x12/0x13).  Trio64 decodes 8 MB (b31-23: CR5A b7), the
     * ViRGE 64 MB (b31-26). */
    if (vga_card_is_s3() && (reg == PCI_BAR0 + 2 || reg == PCI_BAR0 + 3)) {
        UINT8 b2 = d->config[PCI_BAR0 + 2], b3 = d->config[PCI_BAR0 + 3];
        vs.s3.crtc[0x59] = b3;
        if (vga_s3_is_trio64())
            vs.s3.crtc[0x5a] = (UINT8)((vs.s3.crtc[0x5a] & 0x7F) | (b2 & 0x80));
    }
    if ((reg >= PCI_BAR0 && reg < PCI_BAR0 + 4) || reg == PCI_COMMAND ||
        (vga_card_is_vmsvga() && reg >= PCI_BAR1 && reg < PCI_BAR1 + 4))   /* §x3 VMware: the LFB is BAR1 */
        vbe_lfb_reeval();
    if ((reg >= PCI_BAR2 && reg < PCI_BAR2 + 4) || reg == PCI_COMMAND)
        bdisp_bar2_changed();   /* §v2 bochs-display registers */
    if (vga_card_is_banshee()) banshee_pci_written(d, reg);
    if (vga_card_dual() && (reg == PCI_BAR0 + 3 || reg == PCI_ROM_ADDRESS + 3 || reg == PCI_ROM_ADDRESS))
        serial_printf("[VGA%u] BAR0 %x ROM %x\n", (UINT64)VGA_CARD_IDX,
                      (UINT64)pci_cfg_read32(d->config, PCI_BAR0), (UINT64)pci_cfg_read32(d->config, PCI_ROM_ADDRESS));
    if (reg == PCI_COMMAND) {
        extern void s3v_cmd_dma_run(void);
        if (vga_card_dual() && old_val != new_val)   /* §dual-head — who turns whose decode on/off, and when */
            serial_printf("[VGA%u] PCI COMMAND %x -> %x\n", (UINT64)VGA_CARD_IDX, (UINT64)old_val, (UINT64)new_val);
        vga_mem_ept_update();       /* b1 gates the A0000 window (vga_pci_mem_on) */
        gd54xx_mark_sync_dirty();   /* §sync-dirty — b1 is a fast-write shape gate (gd54xx_fw_shape_of) */
        s3v_cmd_dma_run();          /* b2 lets a pending command DMA go (vbe.c §cmd-dma) */
        vga_card_decode_changed();  /* §dual-head — b1 is the MMIO decode predicate (vga_route.c) */
    }
}

/* Resolved-once "is the guest running the S3 card?" — set in pci_init (which
 * runs before vga_state_init), read by vga_regs.c's power-on gate. */
static BOOLEAN g_vga_is_s3 = FALSE;
BOOLEAN vga_card_is_s3(void) { return g_vga_is_s3; }

/* The basic card (VIDEO_CARD_STD): plain VGA + the Bochs DISPI interface, no
 * vendor extension file — neither vs.cirrus nor vs.s3 ever goes active.  It is
 * the only card whose VBIOS promises VBE 3.0 + LFB; the three period cards
 * report what their real ROMs report (VBE 1.2, banked).  docs/device/VBE-ROM-DIFF.md */
static BOOLEAN g_vga_is_std = FALSE;
/* §std-16m — the std card itself (`video = std`) and bochs-display (12-31 user: the second monitor at 1600 × 1200 in 32-bit
 * colour), not the other cards built on it (virtio-vga · VMware SVGA II): 16 MB and DISPI up to 2560 × 1600, as QEMU's
 * std VGA (2026-12-06 user) */
static BOOLEAN g_vga_std_big = FALSE;
/* The card sits on the VL-Bus (486 boards): no PCI function — CR36 says VLB and the
 * linear window comes from CR59/CR5A (vbe.c vbe_lfb_reeval). */
static BOOLEAN g_vga_vlb = FALSE;
/* The card's installed VRAM — what vs.memsize is.  4 MB on the PCI cards; the GD5428
 * VLB card is 2 MB (86Box gd5428_vlb_config memory default).
 * The host allocation is the larger of that and VGA_VRAM_SIZE: every card that has
 * at most 4 MB keeps the 4 MB allocation (and the legacy aperture path's 4 MB wrap,
 * g_vga_vram_mask) it always had; a bigger card (Voodoo3 16 MB · DESIGN-P4-CLASS §4)
 * gets its own size.  The snapshot carries vs.memsize bytes of it. */
static UINT32 g_vga_vram_size  = VGA_VRAM_SIZE;
static UINT32 g_vga_vram_alloc = VGA_VRAM_SIZE;
UINT32        g_vga_vram_mask  = VGA_VRAM_SIZE - 1u;   /* vga_mem.c VGA_VRAM_MASK */
static void vga_vram_size_set(UINT32 card_bytes)
{
    g_vga_vram_size  = card_bytes;
    g_vga_vram_alloc = card_bytes > VGA_VRAM_SIZE ? card_bytes : VGA_VRAM_SIZE;
    g_vga_vram_mask  = g_vga_vram_alloc - 1u;
}
/* The host VRAM allocation in MB — the snapshot header's vga_vram_mb (card 0). */
UINT32 vga_vram_alloc_mb(void) { return g_vga_vram_alloc >> 20; }
BOOLEAN vga_card_is_vlb(void) { return g_vga_vlb; }
BOOLEAN vga_card_is_std(void) { return g_vga_is_std; }
/* §std-16m — DISPI's limits on this card: the largest mode (GETCAPS) and the memory VIDEO_MEMORY_64K reports */
UINT16 vga_dispi_max_x(void)   { return g_vga_std_big ? VBE_DISPI_STD_MAX_XRES : VBE_DISPI_MAX_XRES; }
UINT16 vga_dispi_max_y(void)   { return g_vga_std_big ? VBE_DISPI_STD_MAX_YRES : VBE_DISPI_MAX_YRES; }
UINT32 vga_dispi_vram_kb(void) { return g_vga_std_big ? VBE_DISPI_STD_VIDEO_MEMORY_MB * 1024u : VBE_DISPI_TOTAL_VIDEO_MEMORY_KB; }

/* §v2 (DESIGN-PARAVIRT-DEVICES V2) — QEMU's bochs-display: the basic card's DISPI framebuffer with no legacy VGA.
 * PCI 1234:1111 class 0380h (display, not VGA — SeaBIOS runs its ROM as «other display» only when no VGA is
 * there), BAR0 = the framebuffer (always decoded), BAR2 = 4 KB of registers (QEMU hw/display/bochs-display.c):
 *   0x000  EDID (read-only)            0x400  VGA port mirror 3C0h+ (only the unblank write — ignored)
 *   0x500  DISPI, u16 per index        0x600  QEMU extension: size (8) · byte order (little)
 * The VBIOS (vgasrc/bochsdisplay.c) draws text into the framebuffer; Linux drives it with `bochs` DRM. */
static BOOLEAN g_vga_is_bdisp = FALSE;
BOOLEAN vga_card_is_bdisp(void) { return g_vga_is_bdisp; }
/* §v2 virtio-vga (V2b): the basic card (VGA + DISPI on the ports, its VBIOS = SeaVGABIOS CONFIG_VGA_BOCHS_VIRTIO) whose
 * PCI function is ALSO a modern virtio-gpu (virtio_gpu.c): 1AF4:1050 · BAR0 = the framebuffer · BAR2 = VGA MMIO 4 KB +
 * the virtio registers · BAR4 = MSI-X.  While the GPU has a resource on scanout 0 the screen is the GPU's. */
static BOOLEAN g_vga_is_vvga = FALSE;
/* §x3 VMware SVGA II (vmsvga.c): the basic card with VMware's identity · register file (BAR0 I/O) · VRAM at BAR1 ·
 * the command FIFO at BAR2.  Card 0 only. */
static BOOLEAN g_vga_is_vmsvga = FALSE;
BOOLEAN vga_card_is_vmsvga(void) { return g_vga_is_vmsvga; }
BOOLEAN vga_paravirt_scanout(void) { return g_vga_is_vvga && virtio_gpu_scanout_on(); }
extern UINT16 vbe_dispi_reg_read(UINT16 idx);
extern void   vbe_dispi_reg_write(UINT16 idx, UINT16 val);
#define BDISP_MMIO_SIZE 0x1000u
static int    g_bdisp_mmio = -1;
static UINT32 g_bdisp_mmio_base;
static UINT32 JIT_ABI bdisp_mmio_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    UINT32 r = 0;
    for (UINT32 k = 0; k < size; k++) {
        UINT32 a = addr + k, v = 0;
        /* EDID — std 카드도 QEMU 처럼 보인다.  (12-03 에 «보이면 한글 Win98 SE 가 멈춘다» 며 잠깐 숨겼으나 표본이 작아 틀렸다:
         *   멈춤은 EDID 와 무관하게 나는 IRQ 유실이었다 — kvm.c §emul-defer.) */
        if (a < 0x400)                    v = ddc_edid_byte(a);
        else if (a < 0x420 && !g_vga_is_bdisp) v = vga_port_read((UINT16)(0x3C0 + (a - 0x400)));   /* §x1 std: VGA ports 3C0h+ */
        else if (a >= 0x500 && a < 0x600) v = (vbe_dispi_reg_read((UINT16)((a - 0x500) >> 1)) >> (8 * (a & 1))) & 0xFF;
        else if (a >= 0x600 && a < 0x604) v = (8u >> (8 * (a - 0x600))) & 0xFF;          /* QEXT size */
        else if (a >= 0x604 && a < 0x608) v = 0x1e;                                       /* byte order: little */
        r |= v << (8 * k);
    }
    return r;
}
static void JIT_ABI bdisp_mmio_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    if (addr >= 0x400 && addr < 0x420 && !g_vga_is_bdisp) {           /* §x1 std: VGA ports 3C0h+ (bytes, as QEMU vga.mmio) */
        for (UINT32 k = 0; k < size && addr + k < 0x420; k++) vga_port_write((UINT16)(0x3C0 + (addr + k - 0x400)), (UINT8)(val >> (8 * k)));
        return;
    }
    if (addr >= 0x500 && addr < 0x600) {
        UINT16 idx = (UINT16)((addr - 0x500) >> 1);
        if (size >= 2 && !(addr & 1)) { vbe_dispi_reg_write(idx, (UINT16)val); return; }
        UINT16 cur = vbe_dispi_reg_read(idx);   /* a byte of the register (read-modify-write, as QEMU's 2-byte impl) */
        UINT32 sh = 8 * (addr & 1);
        vbe_dispi_reg_write(idx, (UINT16)((cur & ~(0xFFu << sh)) | ((val & 0xFF) << sh)));
    }
    /* 0x400 VGA mirror (unblank) · 0x604 byte order (little only) — nothing to keep */
}
/* §x1 — which cards carry the 4 KB register BAR2: bochs-display (V2) and the basic card itself, as QEMU's std VGA
 *   (hw/display/vga-pci.c «vga.mmio»: EDID · VGA ports 3C0h+ at 0x400 · DISPI at 0x500 · qext at 0x600).  The basic card
 *   needs it where port 1CEh does not reach it — behind the i845's AGP bridge an ordinary I/O port is outside the
 *   bridge's I/O window (XP: code 12 on the 1CEh legacy range, 12-03).  virtio-vga's BAR2 belongs to its virtio function. */
static BOOLEAN vga_bar2_regs(void) { return g_vga_is_bdisp || (g_vga_is_std && !g_vga_is_vvga && !g_vga_is_vmsvga); }
/* BAR2 follows Command.Memory and the BAR (as virtio_pci bar4_changed). */
static void bdisp_bar2_changed(void)
{
    if (!vga_bar2_regs() || !g_vga_pci_dev) return;
    const UINT8 *c = g_vga_pci_dev->config;
    UINT32 base = pci_cfg_read32(c, PCI_BAR2) & ~0xFu;
    BOOLEAN on = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && base && base < 0xFFFFF000u;   /* not the sizing probe */
    if (on && g_bdisp_mmio >= 0 && base == g_bdisp_mmio_base) return;
    if (g_bdisp_mmio >= 0) { mmio_unregister(g_bdisp_mmio); g_bdisp_mmio = -1; }
    if (!on) return;
    g_bdisp_mmio = mmio_register(base, BDISP_MMIO_SIZE, 0, NULL, bdisp_mmio_read, bdisp_mmio_write);
    g_bdisp_mmio_base = base;
    serial_printf("[VGA] %s: registers @%x\n", g_vga_is_bdisp ? "bochs-display" : "std", (UINT64)base);
}

/* Which S3, once vga_card_is_s3() has said "an S3".  The two share this whole
 * layer — the ViRGE's 2D core is a Trio64 derivative — so the split is a chip
 * IDENTITY question, not a second code path, and it stays a predicate rather
 * than a fork until something actually diverges. */
static BOOLEAN g_vga_s3_trio64 = FALSE;
BOOLEAN vga_s3_is_trio64(void) { return g_vga_s3_trio64; }
BOOLEAN s3_streams_mode(void)
{ return !g_vga_s3_trio64 && (vs.s3.crtc[0x67] & 0x0c) == 0x0c; }

/* The other direction: a CR59/CR5A write moves BAR0 (t64rb CR2BAR).  Only the
 * BAR bits the card decodes (the writable mask) follow. */
void vga_s3_cr59_5a_to_bar0(void)
{
    pci_device_t *d = vga_device_pci();
    if (!d || !vga_card_is_s3()) return;
    d->config[PCI_BAR0 + 3] = vga_s3_is_trio64() ? vs.s3.crtc[0x59]
                                                 : (UINT8)(vs.s3.crtc[0x59] & 0xFC);
    if (vga_s3_is_trio64())
        d->config[PCI_BAR0 + 2] = (UINT8)((d->config[PCI_BAR0 + 2] & 0x7F) | (vs.s3.crtc[0x5a] & 0x80));
    vbe_lfb_reeval();
}

/* ---- Card-ops dispatch seam (Cirrus 86Box-model rewrite) --------------
 * A single vtable resolved once from setup_cfg->video_card, so the per-card
 * divergence the rewrite introduces lives in one place instead of if(cirrus)
 * sprinkled across call sites.  P0 wires only the boundary that changes hands
 * now — PCI identity (Cirrus -> the new cirrus_gd54xx module).  The memory-
 * engine / renderer / mem-map slots don't exist yet: the legacy vga_mem.c
 * path still serves BOTH cards.  P1/P2 grow this struct and convert those
 * boundaries into thin `slot ? slot() : legacy` dispatchers exactly where
 * they begin to diverge.  See the Cirrus-rewrite plan. */
typedef struct vga_card_ops {
    void    (*pci_init)(pci_device_t *d);   /* card-specific PCI vendor/device IDs   */
    BOOLEAN (*mem_ept_update)(void);        /* P1: A0000 trap (Cirrus); TRUE=handled */
} vga_card_ops_t;

static void s3_pci_init(pci_device_t *d)
{
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x5333);   /* S3 Inc.               */
    /* 86Box vid_s3.c:11317 — Trio64 is id 0xE1 with id_ext/id_ext_pci 0x11,
     * i.e. PCI 5333:8811; the ViRGE/DX branch is 5333:8A01. */
    pci_cfg_write16(c, PCI_DEVICE_ID,
                    vga_s3_is_trio64() ? 0x8811 : 0x8a01);

    /* Subsystem ID — the ViRGE has one, the Trio64 does not.
     *
     * 86Box vid_s3_virge.c:5370 answers 0x2C/0x2D with 0x33/0x53 and 0x2E/0x2F
     * with virge_id_low/high (0x01/0x8A on the DX we model), i.e. 5333:8A01 —
     * the subsystem pair mirrors vendor:device.  There is no 0x2C case in its
     * write handler, so it is read-only silicon; ours is too, because
     * writable[] stays 0 unless a module opens it (pci_emu.c:51).
     *
     * The Trio64 (vid_s3.c) and the CL-GD5446 (vid_cl54xx.c) have no 0x2C-0x2F
     * case at all and read back 0 — which is what we already did for every
     * card.  So this is a ViRGE-only gap, not a missing default.
     *
     * Measured 2026-08-20 on win95-virge-cdboot (both axes resumed from one
     * snapshot, Win95 Setup): of 8541 PCI config accesses the ONLY value
     * difference on this device was 00:09.0 reg 0x2C — ours 0x00000000 against
     * the oracle's 0x8A015333.  It reaches the guest as the PnP hardware ID:
     * SUBSYS_8A015333 versus SUBSYS_00000000.
     *
     * Same shape as `fix(ne2k)` 14b46c25, which gave the RTL8029AS the pair its
     * EEPROM supplies — see the ro[] list in pci_emu.c, which exists so a
     * snapshot taken before a fix like this cannot import the old 0 back over
     * it. */
    /* ViRGE/DX: the pair now comes from CR81-84 / the ROM (s3v_subsys_sync). */
}

/* S3 keeps the legacy vga_mem.c EPT logic for 0xA0000 — its hook returns FALSE
 * so the legacy body still runs.  The hook is not a no-op though: it claims the
 * 0xB0000-0xBFFFF trap, which nobody held on this card (vbe.c s3_claim_bwindow
 * has the measurement).  Cirrus routes A0000 to the new full-trap engine. */
static const vga_card_ops_t s3_card_ops     = { .pci_init = s3_pci_init,
                                                 .mem_ept_update = s3_mem_ept_update };
static const vga_card_ops_t cirrus_card_ops = { .pci_init = cirrus_pci_init,
                                                 .mem_ept_update = cirrus_mem_mapping_update };
/* The basic card: Bochs std-VGA identity (1234:1111, what the CONFIG_VGA_BOCHS
 * VBIOS looks for), and no aperture hook — the legacy vga_mem.c body runs. */
static void std_pci_init(pci_device_t *d)
{
    pci_cfg_write16(d->config, PCI_VENDOR_ID, 0x1234);
    pci_cfg_write16(d->config, PCI_DEVICE_ID, 0x1111);
}
static const vga_card_ops_t std_card_ops    = { .pci_init = std_pci_init,
                                                 .mem_ept_update = NULL };
/* Voodoo3: identity and BARs come from banshee_pci_setup (it rewrites the header). */
static void banshee_pci_init(pci_device_t *d)
{
    pci_cfg_write16(d->config, PCI_VENDOR_ID, 0x121A);
    pci_cfg_write16(d->config, PCI_DEVICE_ID, 0x0005);
}
static const vga_card_ops_t banshee_card_ops = { .pci_init = banshee_pci_init,
                                                  .mem_ept_update = NULL };
static const vga_card_ops_t *g_vga_ops      = &cirrus_card_ops;

/* §hv-coalesce (kvm.c) — 카드 0 이 Cirrus 인가.  Cirrus 는 GR 쓰기 (GR31 BLT 시작 · GR09/0A 은행) 가 RAM 매핑 (LFB 덫 · 은행 창)
 *   을 바꾸므로 3CE/3CF 를 coalesce 하면 뒤따르는 직접 쓰기가 옛 매핑으로 간다 (cirrus-real Win98 드라이버가 1024×768 에 못 올라섰다). */
BOOLEAN vga_card_is_cirrus(void) { return g_vga_ops == &cirrus_card_ops; }

/* Card-ops A0000 dispatch: if the active card owns the aperture mapping
 * (Cirrus new engine), run its updater and report handled so the legacy
 * vga_mem.c body is skipped.  Returns FALSE for S3 → legacy path runs. */
BOOLEAN vga_card_try_mem_ept(void)
{
    if (g_vga_ops->mem_ept_update)
        return g_vga_ops->mem_ept_update();   /* TRUE only if it took the aperture */
    return FALSE;
}

/* The card's PCI device, remembered at registration.  ★Ask this instead of
 * looking the card up by bus/dev/func: a hardcoded BDF is a second copy of a
 * fact this file owns, and when the card moved (dev 2 -> 9) that copy silently
 * returned NULL rather than failing. */
static pci_device_t *g_vga_pci_dev;

pci_device_t *vga_device_pci(void) { return g_vga_pci_dev; }

/* ViRGE/DX PCI 2Ch-2Fh Subsystem ID (delta §3.9 2045-2085): read-only, it
 * reflects CR81-CR84.  With CR37_2 = 1 (the power-on value) a read fetches the
 * video ROM's bytes 40h-43h and copies them into CR81-84; the VBIOS then clears
 * CR37_2.  There is no config-read hook here, so the copy is made whenever the
 * inputs change — CR37_2 set, a CR81-84 write, the ROM installed.  The real
 * 86C375 ROM carries 33 53 01 8A there (5333:8A01, the PnP ID); our open VBIOS
 * writes the same into CR81-84 itself.  (virgeres d9_* · d10_*) */
static const UINT8 *g_vga_rom;
void s3v_subsys_sync(void)
{
    if (!g_vga_pci_dev || !vga_card_is_s3() || vga_s3_is_trio64()) return;
    if ((vs.s3.crtc[0x37] & 0x04) && g_vga_rom)
        for (int i = 0; i < 4; i++) vs.s3.crtc[0x81 + i] = g_vga_rom[0x40 + i];
    for (int i = 0; i < 4; i++) g_vga_pci_dev->config[0x2C + i] = vs.s3.crtc[0x81 + i];
}
/* PCI04 b0 / b1 — the card answers I/O / memory cycles only while they are set
 * (PCI 2.1 §6.2.2; GD5446 TRM 10094-10101; DB019-B 16792-16798).  Covers the
 * legacy VGA ports and windows too.  TRUE when there is no PCI function yet. */
/* Trio64 Video Subsystem Enable (46E8, or 3C3 when CR65 b2 = 1): b3 AD DEC
 * turns the video I/O and memory decoders on, b4 EN SUP is setup mode, in
 * which only port 102 answers (DB014-B 9355-9406, 11010-11018; t64res se46e8_*,
 * cr65_*).  Power-on 00H — the VBIOS enables it.  Host-only (vs is a raw
 * snapshot head). */
UINT8 g_trio_3c3_setup = 0x08;
/* Setup Option Select 102H b0 SLP MODE (DB014-B 9343-9365): 0 = the chip does
 * not respond (power-on), 1 = it does.  Reachable only in setup mode, where
 * 102H is the one address answered.  Host-only; a restored snapshot was a
 * running machine, so the snapshot path sets it awake (s3_accel_snap_apply). */
UINT8 g_trio_slp;
static UINT8 trio_setup_reg(void)
{
    return (vs.s3.crtc[0x65] & 0x04) ? g_trio_3c3_setup : (UINT8)vs.s3.accel.setup_md;
}
static BOOLEAN trio_decode_on(void)
{
    if (!vga_s3_is_trio64()) return TRUE;
    UINT8 su = trio_setup_reg();
    return (su & 0x08) && !(su & 0x10) && (g_trio_slp & 0x01);
}
UINT8 trio_102_read8(UINT16 port)
{
    (void)port;
    return (trio_setup_reg() & 0x10) ? (UINT8)(g_trio_slp & 0x01) : 0xFF;
}
void trio_102_write8(UINT16 port, UINT8 v)
{
    (void)port;
    if (!vga_pci_cmd_io()) return;                 /* PCI04 b0 off: no I/O cycle reaches the card */
    if (!(trio_setup_reg() & 0x10)) return;        /* ignored in the enabled mode */
    g_trio_slp = (UINT8)(v & 0x01);
    vga_mem_ept_update(); vbe_lfb_reeval();
}
/* PCI04 b0 alone — the bus-level I/O decode.  A PCI device with it clear sees no
 * I/O cycle at all, the setup ports (46E8, 102) included: those can re-enable
 * the card's own decoders, not the bus's.  86Box drops its 46E8 handler with
 * the rest (vid_s3.c s3_io_remove).  Measured 2026-11-20 (§dual-head): Win98
 * POSTs the secondary card's ROM with the primary's PCI04 b0 off; the ROM's
 * 46E8 writes reached a Trio64 primary anyway and put it to sleep — every port
 * then read 0xFF and its display driver spun on 9AE8 forever. */
BOOLEAN vga_pci_cmd_io(void)
{ return !g_vga_pci_dev || (pci_cfg_read16(g_vga_pci_dev->config, PCI_COMMAND) & PCI_CMD_IO); }
BOOLEAN vga_pci_io_on(void)
{ /* ViRGE/DX: «If CR37_0 AND PCI04_0 = 0, I/O accesses are disabled» (delta
   * 2167-2169; virgeres d8_cr37_io_gate). */
  if (vga_card_is_s3() && !vga_s3_is_trio64() && !(vs.s3.crtc[0x37] & 0x01)) return FALSE;
  if (g_vga_is_bdisp) return FALSE;   /* §v2 bochs-display: no VGA ports */
  return trio_decode_on() &&
         (!g_vga_pci_dev || (pci_cfg_read16(g_vga_pci_dev->config, PCI_COMMAND) & PCI_CMD_IO)); }
BOOLEAN vga_pci_mem_on(void)
{ return trio_decode_on() &&
         (!g_vga_pci_dev || (pci_cfg_read16(g_vga_pci_dev->config, PCI_COMMAND) & PCI_CMD_MEMORY)); }
/* CPU access to DISPLAY MEMORY (not the register windows): the memory decode
 * above, and MISC b1 «Enable Display Memory … 0 = does not respond to any
 * access to display memory» (GD5446 TRM 4731-4733; DB014-B 6861 · DB019-B
 * 7523-7525), and on the GD5446 GRE[4] «host access to the display memory is
 * disabled (see MISC[1])» (11819-11823). (vgastd misc_b1_* · cl46res) */
BOOLEAN vga_dispmem_on(void)
{
    if (g_vga_is_bdisp) return FALSE;   /* §v2 bochs-display: no A0000 window */
    if (!vga_pci_mem_on() || !vs.misc_output.enable_ram) return FALSE;
    if (vs.cirrus.active && (cirrus_gre() & 0x10)) return FALSE;
    return TRUE;
}

/* ★§pacer — VRAM 창(A0000·B0000·선형 창 — 전부 `vs` 문맥)의 접근 한 번 버스 시간.  86Box 의 카드 표(PCI 클럭 수,
 *   `video_timings_t` — vid_cl54xx.c timing_gd54xx_pci · vid_s3.c timing_s3_trio64_pci · vid_s3_virge.c timing_virge_dx_pci)
 *   × PCI 클럭 한 주기.  [카드][1 · 2 · 4 바이트].
 *   PCI 클럭은 86Box cpu_set_pci_speed 대로 FSB 에서 유도한다 (40 MHz 미만 = FSB · 84 미만 = /2 · 120 미만 = /3 · 그 위 /4)
 *   — 33.3 MHz 로 박아 두었더니 60 MHz 버스(PPro 150/180)에서 쓰기 한 번이 18 사이클(86Box 20)이라 VRAM 을 많이 쓰는 루프가
 *   10 % 빨랐다: Prehistorik 2 메뉴 루프가 귀선 펄스 안에 끝나 한 프레임에 두 바퀴 돌고 글자가 출렁였다 (2026-10-29). */
/* ★§cl-bus-real — GD5446 행은 86Box 표가 아니라 실기 측정이다 (사용자 결정 2026-11-02).
 *   86Box timing_gd54xx_pci (쓰기 4·4·8 · 읽기 10·10·20, 비고속 경로는 바이트로 쪼갬) 는 Video Speed 3.10 으로 VGA 13h
 *   쓰기 7.7 · 읽기 3.1 · MODEX 7.7 MB/s 를 낸다 (우리도 같은 값이었다).  같은 도구로 잰 실기 GD5446 (OS/2 Museum
 *   «Fast Unaccelerated VGA?» — GA-586HX i430HX · K5-PR133 · PCI 33 MHz): VGA 쓰기 42.8 · 읽기 7.9 · MODEX 22.7 MB/s
 *   (다른 판 56.8 · 9.0 · 25.0).  데이터시트도 «PCI burst … greater than 55 Mbytes per second» · «write buffer …
 *   TRDY# as soon as it has recorded the address and data» (TRM 1346-1347 · 3170-3180).
 *   ∴ 체인-4 (VGA 13h · 패킹 SVGA · LFB): 쓰기 3 클럭 (42.8 MB/s 를 dword 로 = 3.1) · 읽기 17 클럭 (7.9 MB/s = 16.9) —
 *   폭과 무관 (PCI 트랜잭션 하나가 값이다; 쓰기 버퍼가 카드 안 처리를 버스에서 감춘다).  그래픽 컨트롤러 경로 (평면 ·
 *   ROP · set/reset · 비트마스크 — gd54xx_bus_split_update 의 «쪼갬»): 쓰기 6 클럭 (MODEX 22.7 MB/s = 5.9) · 읽기 17.
 *   ★가정: 실측의 폭은 기록에 없다 — 32 비트로 읽었다 (8·16 비트 실측은 없다). */
/* 카드 3 = GD5428 (VLB) — 86Box timing_gd54xx_vlb (쓰기 4·4·8 · 읽기 10·10·20) 그대로 (실측 없음).  VIDEO_BUS 라
 *   클럭은 VL 버스 = 로컬 버스 클럭 (vga_pci_clocks_to_ns 의 40 MHz 미만 = FSB 갈래). */
static const UINT8 g_vga_bus_rd[4][3] = { { 17, 17, 17 }, { 25, 25, 40 }, { 28, 28, 45 }, { 10, 10, 20 } };   /* GD5446 (실측) · Trio64 · ViRGE/DX · GD5428 VLB */
static const UINT8 g_vga_bus_wr[4][3] = { {  3,  3,  3 }, {  3,  2,  4 }, {  2,  2,  3 }, {  4,  4,  8 } };
/* §cl-bus-real (11-02 밤 · 다듬음) — GD5446 은 ns 로 적는다 [읽기·쓰기][1·2·4 B] (PCI 33.3 MHz 기준 · 반 클럭 해상도).
 *   더블워드: 쓰기 90 ns (3 클럭 = VGA 42.8 MB/s) · 읽기 510 ns (17 클럭 = 7.9 MB/s).
 *   바이트 · 워드 쓰기 45 ns (1.5 클럭): Doom 1.9 셰어웨어 demo3 (Mode X · 열 그리기 = 줄 간격 80 의 바이트 쓰기 —
 *   호스트 브리지가 합칠 수 없다) 에서 역산.  같은 방법이 Trio64 에 맞는다 — 우리 CPU 몫 ~0.87 M 사이클/프레임 +
 *   바이트 ~6~7 만 × 90 ns 로 P100 을 예측하면 66~71 fps, 실기 thandor P100 + Trio64 68.65 fps.  Cirrus 실기 K5-PR133 +
 *   GD5446 724 realtics (103 fps) 는 CPU 몫 ~6.5 ms 를 빼면 버스 ~3.2 ms/프레임 = 바이트당 ~46~53 ns.  데이터시트의
 *   «sustained zero-wait-state bursts» 와 같은 방향이고, MODEX 22.7 MB/s 가 8 비트 측정이라면 바이트당 44 ns 로 맞는다.
 *   그래픽 컨트롤러 경로 (쪼갬) 는 더블워드만 두 배 (MODEX 0.53 비율 · §planar-dword). */
static const UINT16 g_cl_bus_ns[2][3] = { { 510, 510, 510 }, { 45, 45, 90 } };
/* ★§planar-dword — 평면 경로의 값은 더블워드에만 붙는다 (바이트 · 워드는 체인-4 와 같다).  처음엔 폭과 무관하게 붙였더니
 *   Doom 1.9 셰어웨어 demo3 (Mode X · 바이트 쓰기) 이 PII 300 에서 Cirrus 1105 · Trio64 1079 realtics — 실기 K5-PR133 + GD5446
 *   724 (OS/2 Museum) · P100 + Trio64 1088 (thandor fps 68.65) 보다 느렸다.  K5 의 103 fps 는 바이트 쓰기 + CPU 일이 150 ns
 *   안이라는 뜻이다.  MODEX 0.5 비율의 실측 (Video Speed 32 비트 · V2 mode 12h 32 비트) 은 둘 다 더블워드다. */
static UINT8 g_vga_bus_card;   /* 0 GD5446 · 1 Trio64 · 2 ViRGE/DX · 3 GD5428 VLB */

/* ★§s3-banked-real — S3 (Trio64 · ViRGE/DX) SVGA 뱅크 창 (A0000 · 확장 사상 CR31 b3 / CR3A b4) 의 실측 대역폭.
 *   실기는 VGA 13h 보다 이 창이 느리다 — 우리 (86Box 표) 는 둘이 같았다.
 *   근거 (2026-11-02 · 사용자 위임 «웹 실측에 맞춰라»):
 *     thandor.net (Pentium 100 PCI): X-Vesa 640x480x8 쓰기 Trio64 21.0~21.5 · ViRGE/DX 18.4~18.7, 읽기 2.30~2.35 ·
 *     2.13~2.24 (단위 표기 없음 — MB/s 로 읽었다).  같은 판 Vidspeed 4.0 «L» (VGA 13h 16 비트 쓰기 B/ms) Trio64 26727 ·
 *     ViRGE/DX 25801 — 우리 (86Box 표) 27306 · 27306 으로 이미 맞다.
 *     perchrh/trio64-vbios-tools README (Trio64V2 · 486 · 순정 BIOS 2.04.11 · VIDSPEED 32 비트): 640x480x256 뱅크 쓰기
 *     23103 · 읽기 2585 B/ms (같은 판 VGA 13h 44043 · 4476).
 *   X-Vesa 의 접근 폭이 기록에 없어 «16 · 32 비트가 같은 대역폭» 으로 둔다 (dword = word 의 두 배 시간 · byte = word 시간) —
 *   어느 폭이었든 같은 MB/s 가 나온다.  값 = 목표 MB/s 의 접근 시간 − 우리 루프 몫 (~13 ns, 13h «L» 실측에서).
 *   ns 로 적는다 (반 클럭 해상도가 필요했다).  [카드 1 Trio64 · 2 ViRGE][읽기·쓰기][1·2·4 B]. */
static const UINT16 g_s3_banked_ns[3][2][3] = {
    { {   0,   0,    0 }, {  0,  0,   0 } },
    { { 856, 856, 1712 }, { 81, 81, 162 } },     /* Trio64: 쓰기 21.3 · 읽기 2.3 MB/s 목표 */
    { { 895, 895, 1790 }, { 95, 95, 190 } },     /* ViRGE/DX: 쓰기 18.5 · 읽기 2.2 MB/s 목표 */
};
/* §win-pace 영역의 문맥 — 창 표를 &vs 와 따로 둔다 (S3 뱅크 SVGA 는 값이 다르다).  창 영역 핸들러가 접근마다
 *   vga_bus_win_check() 로 모드를 보고, 바뀌었을 때만 표를 다시 단다. */
static UINT8  g_win_bus_ctx;
static int    g_win_bus_banked = -1;
static UINT16 g_vs_bus_r[3], g_vs_bus_w[3];
void *vga_bus_win_ctx(void) { return &g_win_bus_ctx; }
void vga_bus_win_check(void)
{
    int b = (g_vga_bus_card != 0) && vs.s3.active && ((vs.s3.crtc[0x31] & 0x08) || (vs.s3.crtc[0x3a] & 0x10));
    if (b == g_win_bus_banked) return;
    g_win_bus_banked = b;
    if (b) mmio_set_ctx_bus_ns(&g_win_bus_ctx, g_s3_banked_ns[g_vga_bus_card][0], g_s3_banked_ns[g_vga_bus_card][1]);
    else   mmio_set_ctx_bus_ns(&g_win_bus_ctx, g_vs_bus_r, g_vs_bus_w);
}

/* PCI 클럭 수 → ns (반올림).  mmio.c 가 다시 모델 클럭 사이클로 바꾼다. */
static UINT16 vga_pci_clocks_to_ns(UINT32 clocks)
{
    UINT32 bus = cpu_clock()->bus_khz ? cpu_clock()->bus_khz : 66667u;
    UINT32 div = bus < 40000u ? 1u : bus < 84000u ? 2u : bus < 120000u ? 3u : 4u;
    return (UINT16)(((UINT64)clocks * div * 1000000u + bus / 2u) / bus);
}

/* `byte_split` — 카드가 «빠른 경로» 가 아니다: 86Box 는 그때 2·4 바이트 접근을 바이트 접근으로 쪼개 바이트 비용을 그만큼 뺀다
 *   (vid_svga.c svga_writel_common · svga_readl_common 의 `!svga->fast` 갈래).  레거시 VGA 코어(그래픽 컨트롤러)는 8 비트
 *   평면이라 실기도 카드 안에서 바이트 단위로 처리한다 — 그 비용을 따른다. */
void vga_bus_timing_update(BOOLEAN byte_split)
{
    static int last = -1;
    if (g_vga_bus_card == 2) {
        /* §s3d-busy — ViRGE/DX register reads on the new MMIO window cost a PCI read like the frame buffer's
         * (86Box s3_virge_mmio_read_b/w/l charge video_timing_read_b/w/l: 28 · 28 · 45 PCI clocks); writes are
         * posted and not charged (86Box charges none).  A driver waiting for the 2D engine polls MM8504. */
        extern void *vbe_s3_newmmio_ctx(void);
        static const UINT16 zero[3] = { 0, 0, 0 };
        UINT16 rr[3] = { vga_pci_clocks_to_ns(g_vga_bus_rd[2][0]), vga_pci_clocks_to_ns(g_vga_bus_rd[2][1]),
                         vga_pci_clocks_to_ns(g_vga_bus_rd[2][2]) };
        mmio_set_ctx_bus_ns(vbe_s3_newmmio_ctx(), rr, zero);
    }
    const UINT8 *rd = g_vga_bus_rd[g_vga_bus_card], *wr = g_vga_bus_wr[g_vga_bus_card];
    UINT16 r[3], w[3];
    if (last == (int)byte_split) return;
    last = (int)byte_split;
    if (g_vga_bus_card == 0) {   /* §cl-bus-real — 실측 값 (ns) · 쪼갬 = 그래픽 컨트롤러 경로 (더블워드만 두 배) */
        (void)rd; (void)wr;
        for (int k = 0; k < 3; k++) {
            r[k] = (UINT16)(byte_split && k == 2 ? 2u * g_cl_bus_ns[0][k] : g_cl_bus_ns[0][k]);
            w[k] = (UINT16)(byte_split && k == 2 ? 2u * g_cl_bus_ns[1][k] : g_cl_bus_ns[1][k]);
        }
    } else if (g_vga_bus_card == 3) {
        /* GD5428 VLB — 86Box 그대로: 빠른 경로가 아니면 2·4 바이트 접근을 바이트로 쪼갠다 (svga_writel_common 의
         *   `!svga->fast` 갈래 → 바이트 값 × 폭).  빠름 판정은 gd54xx_bus_split_update (5428 = SR07 패킹도 요구). */
        for (int k = 0; k < 3; k++) {
            r[k] = vga_pci_clocks_to_ns(byte_split ? (UINT32)rd[0] << k : rd[k]);
            w[k] = vga_pci_clocks_to_ns(byte_split ? (UINT32)wr[0] << k : wr[k]);
        }
    } else {
        /* ★§s3-planar-real — S3 의 «쪼갬» (평면 · 그래픽 컨트롤러 경로, vga_s3_bus_split_update) = 더블워드만 체인-4 값의
         *   두 배 (바이트 · 워드는 같다 — 아래 §planar-dword).
         *   86Box 는 바이트로 쪼개 폭만큼 곱한다 (Video Speed MODEX 32 비트 10.2 MB/s).  실기 근거 둘이 같은 비율이다:
         *   Trio64V2 (perchrh/trio64-vbios-tools, 순정 BIOS) mode 12h 32 비트 쓰기 21991 · 13h 44043 B/ms (0.50) ·
         *   Cirrus GD5446 (OS/2 Museum) MODEX 22.7 · VGA 42.8 MB/s (0.53).  읽기도 같은 배수 (V2 mode 12h 2580 · 13h 4476). */
        for (int k = 0; k < 3; k++) {
            r[k] = vga_pci_clocks_to_ns(byte_split && k == 2 ? 2u * rd[k] : rd[k]);
            w[k] = vga_pci_clocks_to_ns(byte_split && k == 2 ? 2u * wr[k] : wr[k]);
        }
    }
    mmio_set_ctx_bus_ns(&vs, r, w);
    for (int k = 0; k < 3; k++) { g_vs_bus_r[k] = r[k]; g_vs_bus_w[k] = w[k]; }
    g_win_bus_banked = -1; vga_bus_win_check();   /* §s3-banked-real — 창 표도 (뱅크 SVGA 가 아니면 &vs 와 같은 값) */
}

/* §s3-planar-real — S3 의 경로 판정 (Cirrus 는 gd54xx_bus_split_update).  체인-4 이고 그래픽 컨트롤러가 바이트를 안
 *   만지면 빠른 경로.  vga_mem_ept_update 가 모드·체인-4·Map Mask 가 바뀔 때마다 부른다 — 값이 같으면 바로 돌아간다. */
void vga_s3_bus_split_update(void)
{
    if (g_vga_bus_card == 0 || !vs.s3.active) return;
    BOOLEAN fast = vs.graphics_ctrl.bitmask == 0xff && !vs.graphics_ctrl.raster_op &&
                   !vs.graphics_ctrl.enable_set_reset && vs.sequencer.chain_four;
    vga_bus_timing_update((BOOLEAN)!fast);
}

/* 486 Class (no PCI): the basic card on the ISA bus — no configuration space, its
 * ROM an ISA option ROM in the C0000 window that the system BIOS finds by scanning
 * (docs/device/DESIGN-486-CLASS.md §2).  Before shadow_init(): the ROM bytes are
 * written into the guest page at C0000 so the shadow engine captures them as that
 * window's ROM backing.  VLB cards (Cirrus · Trio64) are step 5. */
void vga_device_isa_init(void)
{
    const setup_cfg_t *scfg = setup_cfg_get();
    const UINT8 vdev = scfg ? devcfg_dev(&scfg->devs, devcfg_slot_of_class(&scfg->devs, DEVCLS_VIDEO, VGA_CARD_IDX)) : 0;
    const BOOLEAN trio_vlb = scfg && vdev == DEV_S3_TRIO64_VLB && trio64vbios_blob_len == SEAVGABIOS_ROM_SIZE;
    /* The GD5428 on the VL-Bus (86Box cl_gd5428_migrated_vlb): a Cirrus — the whole
     * Cirrus layer, with the chip identity 0x98 deciding where the 5428 differs from
     * the 5446 (cirrus_chip_id) — 2 MB, no PCI function. */
    const BOOLEAN cl_vlb = scfg && vdev == DEV_CIRRUS_GD5428_VLB;
    g_vga_vlb       = trio_vlb || cl_vlb;
    g_vga_is_s3     = trio_vlb;
    g_vga_s3_trio64 = trio_vlb;
    g_vga_bus_card  = trio_vlb ? 1 : cl_vlb ? 3 : 0;
    g_vga_is_std    = !trio_vlb && !cl_vlb;
    g_vga_std_big   = FALSE;
    g_vga_ops       = trio_vlb ? &s3_card_ops : cl_vlb ? &cirrus_card_ops : &std_card_ops;
    cirrus_set_model(cl_vlb ? CIRRUS_ID_CLGD5428 : CIRRUS_ID_CLGD5446);
    vga_vram_size_set(cl_vlb ? 2u * 1024 * 1024 : VGA_VRAM_SIZE);
    vga_bus_timing_update(FALSE);
    /* `vga` + video_bios = real → 86Box's IBM VGA ROM (the instrument board's oracle
     * card): a ROM File picked in Setup first, else the dev-box embed.  Otherwise our
     * SeaVGABIOS ISA build.  ★The Award ROM of the 486 instrument board does not
     * re-run SeaVGABIOS on its warm restart after Setup's Save & Exit (BDA mode 7,
     * black screen) while it does re-run the IBM ROM — measured 2026-11-20; the
     * product board runs SeaBIOS, so the open ROM stays its default. */
    const unsigned char *rom = trio_vlb ? trio64vbios_blob : cl_vlb ? clisavbios_blob : isavbios_blob;
    unsigned int rom_len = trio_vlb ? trio64vbios_blob_len : cl_vlb ? clisavbios_blob_len : isavbios_blob_len;
    const char *what = trio_vlb ? "open Trio64 VBIOS" : cl_vlb ? "open Cirrus VBIOS (ISA)" : "SeaVGABIOS ISA";
    static unsigned char rom_file[0x8000];
    if (scfg && devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX)) {
        char rp[512];
        UINT8 vd = devcfg_dev(&scfg->devs, devcfg_slot_of_class(&scfg->devs, DEVCLS_VIDEO, VGA_CARD_IDX));
        size_t got = 0;
        if (setup_rom_host_path(vd, rp, sizeof rp)) {
            FILE *rf = fopen(rp, "rb");
            got = rf ? fread(rom_file, 1, sizeof rom_file, rf) : 0;
            if (rf) fclose(rf);
        }
        if (got >= 2 && rom_file[0] == 0x55 && rom_file[1] == 0xAA) {
            rom = rom_file; rom_len = (unsigned int)got; what = "ROM file";
        } else if (trio_vlb && trio64real_blob_len == SEAVGABIOS_ROM_SIZE) {
            rom = trio64real_blob; rom_len = trio64real_blob_len; what = "Trio64 Phoenix (real)";
        } else if (cl_vlb && cl5428real_blob_len) {
            rom = cl5428real_blob; rom_len = cl5428real_blob_len; what = "CL-GD542X BIOS 1.41 (real)";
        } else if (!trio_vlb && !cl_vlb && isavgareal_blob_len) {
            rom = isavgareal_blob; rom_len = isavgareal_blob_len; what = "IBM VGA (real)";
        } else
            serial_print("[VGA] video_bios = real but no IBM VGA ROM here — using SeaVGABIOS ISA\n");
    }
    for (UINT32 off = 0; off < rom_len; off++) {
        UINT32 gpa = 0xC0000u + off;
        guest_pages[gpa >> GUEST_PAGE_SHIFT][gpa & (GUEST_PAGE_SIZE - 1)] = rom[off];
    }
    serial_printf("[VGA] video card: %a — %a, %d KB at C0000\n",
                  trio_vlb ? "S3 Trio64 (VLB)" : cl_vlb ? "Cirrus GD5428 (VLB)" : "VGA (ISA)",
                  what, (INT64)(rom_len / 1024));
    /* SeaBIOS clears C0000 and deploys the VGA ROM from fw_cfg (no PCI to find it on). */
    if (machine_get()->system_rom == MACHINE_ROM_SEABIOS)
        fw_cfg_set_isa_vgarom(rom, rom_len);
}

void vga_device_pci_init(void)
{
    const setup_cfg_t *scfg = setup_cfg_get();
    /* The chip identity the guest probes is the Trio64's (PCI 5333:8811,
     * CR2D/2E = 88/11), and it runs on the shared S3 layer — defensible
     * because the ViRGE's 2D core is a Trio64 derivative and everything below
     * the accelerator is common.
     *
     * The legacy S3 "Enhanced Commands" register file (0x*2E8) lives in
     * s3_accel.c — the shipping VBIOS needs it to clear the screen on a VESA
     * mode set, and an accelerated Windows driver drives every command in it.
     * The one thing still absent for that driver is the same file reached
     * through the 0xA0000 "old MMIO" window (CR53[4]), which our S3 layer
     * currently points at the ViRGE's S3D blitter instead. */
    const BOOLEAN want_trio64 = scfg && devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_S3_TRIO64;
    const BOOLEAN want_s3 = scfg && (devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_S3_VIRGE_DX ||
                                     devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_S3_TRIO64);
    const BOOLEAN is_s3 = want_s3 && s3vbios_blob_len == SEAVGABIOS_ROM_SIZE;
    g_vga_is_s3 = is_s3;
    /* ANDed with is_s3 on purpose: if the S3 VBIOS blob is absent we fall back
     * to Cirrus below, and a "this is a Trio64" predicate answering TRUE while
     * a Cirrus is running is the kind of quiet lie this file keeps paying for. */
    g_vga_s3_trio64 = is_s3 && want_trio64;
    g_vga_bus_card = !is_s3 ? 0 : g_vga_s3_trio64 ? 1 : 2;
    vga_bus_timing_update(FALSE);
    if (g_vga_s3_trio64)
        serial_printf("[VGA] S3 Trio64: identity wired (5333:8811), legacy Enhanced "
                      "Commands present (I/O + 0xA0000 old-MMIO alias)\n");
    /* The Voodoo3 (DESIGN-P4-CLASS.md §4) runs our open VBIOS; `video_bios = real` asks for
     * the card ROM — the embedded dev-box one or a file picked in Setup (ROM File). */
    const BOOLEAN want_v3 = scfg && devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_VOODOO3;
    BOOLEAN is_v3 = FALSE, v3_real = FALSE;
    if (want_v3) {
        char rp[512];
        v3_real = devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) &&
                  (v3real_blob_len == SEAVGABIOS_ROM_SIZE || setup_rom_host_path(DEV_VOODOO3_2K_PCI, rp, sizeof rp));
        if (devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) && !v3_real)
            serial_print("[VGA] video.bios=real requested but no Voodoo3 ROM (embedded or ROM File) "
                         "— using our open Voodoo3 VBIOS\n");
        is_v3 = v3_real || bnsvbios_blob_len == SEAVGABIOS_ROM_SIZE;
        if (!is_v3)
            serial_print("[VGA] 3dfx Voodoo3 requested but no VBIOS — running Standard VGA\n");
    }
    if (is_v3) {
        banshee_select();
        vga_vram_size_set(BANSHEE_VRAM_BYTES);
    }
    /* §v2 — virtio-vga is the basic card + a virtio-gpu on the same function (only with VirtIO on and a PCI board) */
    {   const BOOLEAN want_vvga = scfg && devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_VIRTIO_VGA;
        g_vga_is_vvga = want_vvga && !VGA_CARD_IDX && viovbios_blob_len == SEAVGABIOS_ROM_SIZE && setup_virtio_on(scfg) &&
                        machine_get()->bus == MACHINE_BUS_PCI;
        if (want_vvga && !g_vga_is_vvga)
            serial_print("[VGA] virtio-vga requested but VirtIO is off (Machine ▶ Board & BIOS), no PCI bus or no VBIOS — running Standard VGA\n");
    }
    /* §v2 — bochs-display is the basic card without its VGA half (its own VBIOS) */
    const BOOLEAN want_bdisp = scfg && devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_BOCHS_DISPLAY;
    g_vga_is_bdisp = want_bdisp && dispvbios_blob_len == SEAVGABIOS_ROM_SIZE;
    if (want_bdisp && !g_vga_is_bdisp)
        serial_print("[VGA] bochs-display requested but its VBIOS is not embedded — running Standard VGA\n");
    /* §x3 — VMware SVGA II is the basic card + its register file and FIFO (PCI only · its own VBIOS) */
    {   const BOOLEAN want_vmsvga = scfg && devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_VMWARE_SVGA;
        g_vga_is_vmsvga = want_vmsvga && !VGA_CARD_IDX && vmsvbios_blob_len == SEAVGABIOS_ROM_SIZE &&
                          machine_get()->bus == MACHINE_BUS_PCI;
        if (want_vmsvga && !g_vga_is_vmsvga)
            serial_print("[VGA] VMware SVGA II requested but not the first card, no PCI bus or no VBIOS — running Standard VGA\n");
        if (g_vga_is_vmsvga) { vmsvga_select(TRUE); vga_vram_size_set(VMSVGA_VRAM_BYTES); }
    }
    const BOOLEAN want_std = scfg && (devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_STD ||
                                      want_bdisp ||
                                      devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_VMWARE_SVGA ||
                                      devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_VIRTIO_VGA ||
                                      (want_v3 && !is_v3));
    g_vga_is_std = !is_s3 && want_std && stdvbios_blob_len == SEAVGABIOS_ROM_SIZE;
    g_vga_std_big = g_vga_is_std && (g_vga_is_bdisp || devcfg_video_card_n(&scfg->devs, VGA_CARD_IDX) == VIDEO_CARD_STD);
    if (g_vga_std_big) vga_vram_size_set(VBE_DISPI_STD_VIDEO_MEMORY_MB * 1024u * 1024u);   /* the BAR decodes 16 MB */
    if (!is_s3 && want_std && !g_vga_is_std)
        serial_print("[VGA] basic card requested but its VBIOS is not embedded "
                     "— falling back to Cirrus\n");
    g_vga_ops   = is_s3 ? &s3_card_ops : is_v3 ? &banshee_card_ops
                : g_vga_is_std ? &std_card_ops : &cirrus_card_ops;
    serial_printf("[VGA] video card: %s\n",
                  is_v3             ? "3dfx Voodoo3 2000 (PCI · 16 MB)"
                  : g_vga_is_bdisp  ? "Bochs Display (DISPI framebuffer · no VGA · 16 MB)"
                  : g_vga_is_vvga   ? "VirtIO VGA (Standard VGA + virtio-gpu 2D)"
                  : g_vga_is_vmsvga ? "VMware SVGA II (Standard VGA + SVGA 2D · 16 MB)"
                  : g_vga_std_big   ? "Standard VGA (Bochs VBE 3.0 · 16 MB · up to 2560x1600)"
                  : g_vga_is_std    ? "Standard VGA (Bochs VBE 3.0)"
                  : !is_s3          ? "Cirrus GD5446"
                  : g_vga_s3_trio64 ? "S3 Trio64"
                                    : "S3 ViRGE/DX");

    /* ★Device 9, not 2 (2026-08-08, M4).  The board this machine claims to be —
     * the ASUS P/I-P65UP5, which is the fixed set's reference and what the 86Box
     * oracle boots — puts its first NORMAL PCI slot at device 0x09
     * (machine_at_p65up5_common_init: 0x00 northbridge, 0x01 southbridge,
     * 0x09-0x0D expansion).  Device 2 was the QEMU convention, and it is what
     * made a cross-axis snapshot load stop dead at "saved BDF 0:9.0 not
     * registered": the two axes disagreed on where the same card lives, so the
     * video card's config space could not be carried across.
     *
     * ★"Guests and SeaBIOS both enumerate, so nothing reads this number directly"
     * — that was written here and it was WRONG.  vbe.c looked the card up as
     * pci_find_device(0, 2, 0), so moving it returned NULL and the linear
     * framebuffer never got mapped: everything drawn through the LFB vanished
     * (Win3.1 icons and cursor, Duke3D) while the 0xA0000 bank window kept
     * working, so text and window chrome stayed.  Bisected 2026-08-10 from a
     * frozen Win3.1 master — this one line, on BOTH Cirrus and Trio64, because
     * the broken lookup is in the shared VBE path rather than in a card.
     *
     * The number now lives in exactly ONE place: this call.  Everything that
     * needs the card asks vga_device_pci() below.  (Two comments in this tree
     * — pci_emu.h and ui_setup.c — already record the same trap biting the
     * Setup inventory a day after the move; this was the third copy.)
     *
     * pci_inventory_hash() DOES hash the BDF, so moving it invalidated every
     * snapshot taken before that commit (baked initial_state assets included).
     * That was weighed and accepted; see docs/platform/DESIGN-86BOX-SNAPSHOT.md §D4b. */
    /* §dual-head — the second card (`video2`) sits in board slot 5, device 0x0D: after
     * the NE2000 (0x0A) and the Voodoo add-ons (0x0B/0x0C), and above the primary, so
     * firmware that takes the first VGA it finds keeps 0:9.0 as the primary. */
    pci_device_t *d;
    {   /* §pci-bridge (P0) test vehicle: PCI_BRIDGE_TEST=1 puts the primary card behind a plain
         * PCI-PCI bridge (DEC 21152 1011:0024 — Win98 / SeaBIOS know it as a standard bridge) at
         * 00:0E.0, as device 0 of the secondary bus: the shape an AGP card has behind the 845's
         * 00:01.0 (P1).  Debug knob only — a machine never sets it. */
        const char *e = getenv("PCI_BRIDGE_TEST");
        pci_device_t *br = (!VGA_CARD_IDX && e && *e == '1') ? pci_add_bridge(0x0E, 0, 0x1011, 0x0024) : NULL;
        if (br) serial_print("[VGA] PCI_BRIDGE_TEST: the card sits behind a PCI-PCI bridge at 00:0E.0\n");
        /* P1: on an 845 board the primary card is the AGP card — device 0 behind the AGP bridge */
        if (!br && !VGA_CARD_IDX) br = i845_agp_bridge();
        if (!br && VGA_CARD_IDX) br = machine_pci_slot_parent();   /* P2: the second card is an add-in PCI card */
        /* behind the hub bridge (an add-in PCI card) it takes slot 5 = dev 0Dh, as on bus 0 (board_i845.inc) */
        d = br ? pci_add_device_behind(br, (br == machine_pci_slot_parent()) ? machine_pci_slot_dev(5) : 0, 0)
               : pci_add_device(0, VGA_CARD_IDX ? 0x0D : 9, 0);
    }
    if (!d) return;
    g_vga_pci_dev = d;

    UINT8 *c = d->config;
    g_vga_ops->pci_init(d);   /* card-specific vendor/device IDs (card-ops seam) */
    /* Reset = I/O + MEMORY.  ★NOT the reference's 0x07: it sets bus master here
     * (vid_cl54xx.c: pci_regs[PCI_REG_COMMAND] = 7) and then drops the bit on
     * the guest's first write, because its write is an ASSIGNMENT under the
     * 0x23 mask — so the same register reads "bus master" before POST touches
     * it and "no bus master" after.  This card has no bus master, and PCI 2.1
     * §6.2.2 says an unimplemented bit reads 0 at all times; our writes PRESERVE
     * bits outside the mask, so copying the 0x07 left bit 2 stuck set forever —
     * the guest wrote 0 and read back 0x04 (measured 2026-08-12).  A reset value
     * may not set a bit the mask cannot clear. */
    pci_cfg_write16(c, PCI_COMMAND, PCI_CMD_IO | PCI_CMD_MEMORY);
    pci_cfg_write16(c, PCI_STATUS, 0x0200);           /* DEVSEL medium */
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, g_vga_is_bdisp ? 0x0380 : 0x0300);   /* VGA controller · §v2 other display */
    c[PCI_HEADER_TYPE] = 0x00;
    pci_cfg_write32(c, PCI_BAR0, VBE_DISPI_LFB_PHYSICAL_ADDRESS);
    /* BAR0 type bits are hardwired 0 — memory, 32-bit, NOT prefetchable — on
     * all three cards.  For the CL-GD5446 the TRM says so (PCI10 bits 3:0 read
     * 0; cl46rb PCI10); 86Box answers 0x08 there and we used to copy it.  The
     * bit decides which SeaBIOS bucket the LFB is allocated from (pciinit.c
     * reads PCI_BASE_ADDRESS_MEM_PREFETCH) — a cold Cirrus boot measured the
     * same 0xE0000000 assignment either way. */
    /* Interrupt line resets to 0 — firmware routes INTA# and writes the number
     * it chose (our NE2K already models it that way, "Will be set by BIOS").
     * Publishing 11 here was us answering a question only firmware may answer:
     * measured 2026-08-12, the period BIOS's first read of 0x3C returned 0x10B
     * on this axis against the oracle's 0x100, i.e. we told it the routing
     * before it had routed anything.  Both firmwares we run do write it. */
    c[PCI_INTERRUPT_LINE] = 0;
    c[PCI_INTERRUPT_PIN]  = PCI_PIN_INTA;

    /* Writable: command, interrupt line, BAR0 */
    /* Command: only I/O, MEMORY and VGA-palette-snoop are implemented — the
     * reference masks the guest's write with 0x23 (vid_cl54xx.c cl_pci_write,
     * case PCI_REG_COMMAND) and PCI 2.1 §6.2.2 says an unimplemented bit reads
     * 0.  All 16 bits were writable here, so a POST probe left Memory-Write-
     * and-Invalidate advertised on a card that has none: measured 0x17 against
     * the oracle's 0x07. */
    /* 커맨드 레지스터의 쓰기 마스크도 카드마다 다르다.  Cirrus 는 0x23
     * (vid_cl54xx.c:4388 `pci_regs[PCI_REG_COMMAND] = val & 0x23`), ViRGE 는
     * **0x27** — 버스마스터 비트(0x04)가 더 열려 있다
     * (vid_s3_virge.c `case PCI_REG_COMMAND: pci_regs[…] = val & 0x27`).
     * 실측 2026-08-21: 실 Award POST 가 00:09.0 의 커맨드를 7 로 올리는데
     * 우리는 3 까지밖에 안 올라갔다 — 마스크가 버스마스터를 삼켰다. */
    pci_set_writable(d, PCI_COMMAND,
                     (is_s3 && !vga_s3_is_trio64()) ? 0x27 : 0x23);
    /* b15-8 (SERR# enable among them) are reserved on all three parts —
     * GD5446 TRM PCI04 «24:6 Reserved» (10067, 10080), DB014-B 12743, DB019-B
     * Table 15-6 16783-16812 — so they read 0 whatever POST writes. */
    pci_set_writable(d, PCI_COMMAND + 1, 0x00);
    pci_set_writable(d, PCI_INTERRUPT_LINE, 0xFF);

    /* ViRGE 만 갖는 세 바이트.  Trio64 는 셋 다 0 을 답하므로(vid_s3.c:10484
     * `0x0d` -> 0x00, :10509 `0x3e` -> TRIO64V2 에서만 0x04) 카드로 갈린다.
     *
     *   0x0D  레이턴시 타이머 — 읽기·쓰기 모두 `& 0xf8` (vid_s3_virge.c)
     *   0x3E  MIN_GNT = 0x04   읽기전용 상수
     *   0x3F  MAX_LAT = 0xff   읽기전용 상수
     *
     * 실측: 오라클 reg 0x3C 더블워드가 0xff040100 인데 우리는 0x00000100 이었다.
     * 상위 두 바이트가 그 상수 둘이다 — 버스 중재 파라미터라 칩이 고정으로
     * 답하는 값이고, 0 은 «요구 없음» 이라는 다른 뜻이 된다. */
    if (is_s3 && !vga_s3_is_trio64()) {
        pci_set_writable(d, PCI_LATENCY_TIMER, 0xF8);
        c[PCI_MIN_GNT] = 0x04;
        c[PCI_MAX_LAT] = 0xFF;
    }

    /* BAR0 = 4MB memory aperture (authentic S3 ViRGE/DX = 4MB VRAM; matches
     * CR36 and 86Box).  The writable mask advertises the size: address bits
     * [31:22] writable, the low 22 (4MB) bits + type bits fixed 0.  A fully-
     * writable mask (0xFFFFFFFF) makes SeaBIOS's size probe read back all-ones
     * and mis-size the BAR — the D5 bug in docs/device/DESIGN-VBE-LFB.md.
     * Mask = 0xFFC00000.  (Was 8MB/0xFF800000; the extra 4MB pushed SeaBIOS's
     * top-down allocation up to 0xFE000000, near the 0xFEC00000 reserved
     * boundary, where Win386 would not identity-map the LFB — the MCIAVI
     * playback #PF, project_s3_avi_playback_device_gaps.) */
    /* ★The Cirrus is NOT 4MB.  A CL-GD5436+ on PCI decodes a **16MB** linear
     * aperture — four 4MB BitBLT apertures, selected by GPA bits [23:22]
     * (86Box gd543x_recalc_mapping: `size = 16MB` for >= CLGD5436, and
     * `aperture_mask = 0x03` exactly when size >= 16MB).  Aperture 0 is the
     * plain framebuffer; 1 and 2 are the same VRAM with the CPU→screen source
     * stream's byte lanes swapped (gd54xx_mem_sys_pos_adj: ap1 pos^=1,
     * ap2 pos^=3), which is how the driver feeds colour-expand glyph masks
     * without shuffling them in software.
     *
     * Measured 2026-08-03 on the oracle: the Win3.1 256-colour driver streams
     * 160 source bytes through aperture 1 and 256 through aperture 2 during
     * one Program Manager startup.  On our 4MB BAR it uses aperture 0 for
     * everything instead — i.e. the ADVERTISED SIZE changes what the guest
     * driver does, so this is an input to the defect, not a detail. */
    /* ★그 «광고된 크기» 를 우리는 두 S3 에 같은 값으로 주고 있었고, 정본에서는
     * 둘이 다르며 우리 값은 어느 쪽과도 맞지 않았다.  86Box 의 PCI 쓰기 경로가
     * 그대로 답이다 — 어느 비트가 살아남는지가 곧 마스크다:
     *
     *   Trio64  vid_s3.c        0x12: crtc[0x5a] = val & 0x80
     *                           0x13: crtc[0x59] = val            -> 0xFF800000  (8 MB)
     *   ViRGE   vid_s3_virge.c  0x12: (없음, 읽기 0x00)
     *                           0x13: crtc[0x59] = … | (val & 0xfc)-> 0xFC000000 (64 MB)
     *
     * 우리는 둘 다 0xFFC00000(4 MB)이었다.  실측 2026-08-21, 실 Award POST 의
     * 사이징 되읽기(F000:9E33 -> 9E60): 우리 ffc00000 against 오라클 fc000000,
     * 그리고 그 결과로 배정 베이스가 우리 0xE7000000 / 오라클 0xE0000000 로 갈렸다.
     *
     * VRAM 이 4 MB 인데 창이 64 MB 인 것은 모순이 아니다 — S3 의 선형 창은 칩이
     * 디코드하는 «주소 범위» 이고 그 안에서 VRAM 이 앨리어싱된다.  위 주석이
     * 말하는 대로 드라이버는 이 크기를 보고 어느 애퍼처를 쓸지 고른다. */
    pci_set_writable(d, PCI_BAR0 + 0, 0x00);
    pci_set_writable(d, PCI_BAR0 + 1, 0x00);
    pci_set_writable(d, PCI_BAR0 + 2,
                     is_s3 ? (vga_s3_is_trio64() ? 0x80 : 0x00) : 0x00);
    pci_set_writable(d, PCI_BAR0 + 3,
                     (is_s3 && !vga_s3_is_trio64()) ? 0xFC : 0xFF);
    /* §v2 bochs-display: the BAR is the framebuffer, sized to it (QEMU: the VRAM size) — Linux `bochs` checks the
     * BAR length against DISPI VIDEO_MEMORY_64K («Size mismatch» on the 16 MB the basic card decodes). */
    if (g_vga_is_bdisp) pci_set_writable(d, PCI_BAR0 + 2, (UINT8)(~((g_vga_vram_size - 1u) >> 16) & 0xFF));

    /* Re-map/relocate the LFB slot when SeaBIOS moves BAR0 or toggles
     * COMMAND.MEMORY (the other half of the LFB gate; see vbe_lfb_reeval). */
    if (vga_bar2_regs()) {   /* §v2 · §x1 — BAR2: 4 KB of registers, memory, 32-bit, not prefetchable */
        pci_cfg_write32(c, PCI_BAR2, 0);
        pci_set_writable(d, PCI_BAR2,     0x00);
        pci_set_writable(d, PCI_BAR2 + 1, 0xF0);
        pci_set_writable(d, PCI_BAR2 + 2, 0xFF);
        pci_set_writable(d, PCI_BAR2 + 3, 0xFF);
    }
    d->write_cb = vga_pci_write_cb;
    d->on_config_loaded = vga_pci_config_loaded;   /* §pci-loaded */
    /* §v2 virtio-vga — the virtio function goes on THIS device (after the card's callbacks: it chains them) and
     * rewrites the identity (1AF4:1050 rev 1 · class 0300h · subsystem) · BAR2 = the VGA MMIO window + its registers */
    if (g_vga_is_vvga) virtio_gpu_attach(d, bdisp_mmio_read, bdisp_mmio_write, scfg && devcfg_video_3d(&scfg->devs) == 1);
    if (is_v3) banshee_pci_setup(d);   /* the 3dfx header: three BARs · caps · subsystem (banshee.c) */
    if (g_vga_is_vmsvga) vmsvga_pci_setup(d);   /* §x3 — 15AD:0405 · BAR0 I/O registers · BAR1 VRAM · BAR2 FIFO (chains the callbacks) */

    /* Expansion ROM (SeaVGABIOS).  Copy from rodata into a 4KB-aligned
     * pmm allocation so the identity-mapped HPA is page-aligned for
     * vm_remap_page(), then register.  SeaBIOS's map_pcirom sees
     * OPTION_ROM_SIGNATURE + matching pci_data (VID/DID 0x1013/0x00b8)
     * and installs it into shadow RAM at 0xC0000.  Sizing is handled
     * by the writable-mask we configure at registration. */
    /* Cirrus can run either firmware.  `video.bios = real` picks the ROM 86Box
     * runs, which is what a verification run wants: same disk, same device AND
     * same firmware, so a CRC difference is ours rather than the environment's.
     * Requesting it without the (dev-only) ROM embedded falls back and says so
     * — silently running the other firmware would be the worst outcome, since
     * the whole point is knowing which one is in play. */
    /* «Card ROM» from a file the user picked (Devices ▶ Display ▶ ROM File ·
     * setup_cfg [roms]) — ROMs cannot ship with the app (2026-11-18), so this is
     * the product path; the embedded blobs below are the dev box's.  Zero-padded
     * to the option-ROM slot like those. */
    static unsigned char rom_file_blob[SEAVGABIOS_ROM_SIZE] __attribute__((aligned(4096)));
    BOOLEAN have_rom_file = FALSE;
    if (scfg && devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) && !g_vga_is_std) {
        char rp[512];
        UINT8 vd = devcfg_dev(&scfg->devs, devcfg_slot_of_class(&scfg->devs, DEVCLS_VIDEO, VGA_CARD_IDX));
        if (setup_rom_host_path(vd, rp, sizeof rp)) {
            FILE *rf = fopen(rp, "rb");
            size_t got = rf ? fread(rom_file_blob, 1, sizeof rom_file_blob, rf) : 0;
            if (rf) fclose(rf);
            for (size_t k = got; k < sizeof rom_file_blob; k++) rom_file_blob[k] = 0;
            have_rom_file = got >= 2 && rom_file_blob[0] == 0x55 && rom_file_blob[1] == 0xAA;
            serial_printf("[VGA] card ROM file %a: %u bytes%a\n", rp, (UINT64)got,
                          have_rom_file ? "" : " - not an option ROM (no 55 AA), ignored");
        }
    }
    BOOLEAN want_real = (scfg && devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) && !is_s3 && !g_vga_is_std);
    if (scfg && devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) && g_vga_is_std)
        serial_print("[VGA] video.bios=real ignored — the basic card has no "
                     "period ROM\n");
    if (want_real && cirrusreal_blob_len != SEAVGABIOS_ROM_SIZE && !have_rom_file) {
        serial_printf("[VGA] video.bios=real requested but the GD5446 ROM is not "
                      "embedded — using SeaVGABIOS\n");
        want_real = FALSE;
    }

    /* Trio64 honours the same per-run knob.  It has to: every video scenario
     * that compares us against 86Box holds the FIRMWARE constant so that a CRC
     * difference is the device — and 86c764x1.bin is exactly the ROM the oracle
     * runs.  The open VBIOS is the default, so a run that says nothing gets
     * what ships; the verification runs that need the oracle's firmware ask for
     * it by name (project_verifier_never_runs_our_vbios is the other half of
     * this — vbiosreg-trio64 inverts the constant and judges our VBIOS). */
    BOOLEAN want_trio64_real = (scfg && devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) && g_vga_s3_trio64);
    if (want_trio64_real && trio64real_blob_len != SEAVGABIOS_ROM_SIZE && !have_rom_file) {
        serial_printf("[VGA] video.bios=real requested but the Trio64 ROM (%s) is "
                      "not embedded — using our open Trio64 VBIOS\n",
                      "tools/86box/roms/video/s3/86c764x1.bin");
        want_trio64_real = FALSE;
    }

    /* Trio64 runs our own open VBIOS (vgasrc/s3trio64.c).  It is a separate
     * backend from the ViRGE one, which checks CR2D and returns -1 on anything
     * but 0x8A — the reason the bring-up ran on the real ROM until the card
     * itself was finished, exactly the staging project_s3_open_vbios used. */
    const BOOLEAN trio64 = is_s3 && g_vga_s3_trio64;

    /* The ViRGE honours it too, and it has to for the same reason — 86c375_1.bin
     * is the ROM the oracle's virge_dx_pci runs, so a differential run that wants
     * the device isolated asks for it here.  It was a BUILD-time switch
     * (S3VBIOS_REAL=1) until now, which cannot express the ViRGE's two axes at
     * once: the fuzz wants the oracle's firmware while a vbiosreg-class scenario
     * inverts the constant to judge the VBIOS we ship. */
    BOOLEAN want_virge_real = (scfg && devcfg_video_bios_real_n(&scfg->devs, VGA_CARD_IDX) && is_s3 && !trio64);
    if (want_virge_real && virgereal_blob_len != SEAVGABIOS_ROM_SIZE && !have_rom_file) {
        serial_printf("[VGA] video.bios=real requested but the ViRGE ROM (%s) is "
                      "not embedded — using our open ViRGE VBIOS\n",
                      "tools/86box/roms/video/s3virge/86c375_1.bin");
        want_virge_real = FALSE;
    }

    const unsigned char *rom_blob = is_v3 ? (v3_real ? v3real_blob : bnsvbios_blob)
                                  : want_trio64_real ? trio64real_blob
                                  : want_virge_real ? virgereal_blob
                                  : trio64     ? trio64vbios_blob
                                  : is_s3      ? s3vbios_blob
                                  : g_vga_is_bdisp ? dispvbios_blob
                                  : g_vga_is_vvga  ? viovbios_blob
                                  : g_vga_is_vmsvga ? vmsvbios_blob
                                  : g_vga_is_std ? stdvbios_blob
                                  : want_real  ? cirrusreal_blob : seavgabios_blob;
    unsigned int         rom_len  = is_v3 ? (v3_real ? v3real_blob_len : bnsvbios_blob_len)
                                  : want_trio64_real ? trio64real_blob_len
                                  : want_virge_real ? virgereal_blob_len
                                  : trio64     ? trio64vbios_blob_len
                                  : is_s3      ? s3vbios_blob_len
                                  : g_vga_is_bdisp ? dispvbios_blob_len
                                  : g_vga_is_vvga  ? viovbios_blob_len
                                  : g_vga_is_vmsvga ? vmsvbios_blob_len
                                  : g_vga_is_std ? stdvbios_blob_len
                                  : want_real  ? cirrusreal_blob_len : seavgabios_blob_len;
    const char          *rom_name = is_v3 ? (v3_real ? "real Voodoo3 2000 VBIOS (2k11sd)" : "Voodoo3 VBIOS")
                                  : want_trio64_real ? "real S3 Trio64 VBIOS (86c764x1)"
                                  : want_virge_real ? "real S3 ViRGE VBIOS (86c375_1)"
                                  : trio64     ? "S3 Trio64 VBIOS"
                                  : is_s3      ? "S3 ViRGE VBIOS"
                                  : g_vga_is_bdisp ? "SeaVGABIOS (bochs-display)"
                                  : g_vga_is_vvga  ? "SeaVGABIOS (virtio-vga)"
                                  : g_vga_is_std ? "SeaVGABIOS (Bochs VBE)"
                                  : want_real  ? "real GD5446 VBIOS" : "SeaVGABIOS";
    if (have_rom_file && (want_real || want_trio64_real || want_virge_real || v3_real)) {
        rom_blob = rom_file_blob;
        rom_len  = SEAVGABIOS_ROM_SIZE;
        rom_name = "card ROM (picked file)";
    }
    if (rom_len == SEAVGABIOS_ROM_SIZE) {
        UINT64 rom_pa = pmm_alloc_pages(SEAVGABIOS_ROM_SIZE / EFI_PAGE_SIZE);
        if (rom_pa) {
            UINT8 *rom = (UINT8 *)rom_pa;
            for (UINT32 i = 0; i < SEAVGABIOS_ROM_SIZE; i++)
                rom[i] = rom_blob[i];
            /* The decoded ROM size is the card's, not the blob's: the GD5446
             * decodes 32 KB at PCI30 (TRM 10405, 13295; cl46rb PCI30), and its
             * real ROM is 32 KB.  Our open SeaVGABIOS is 40 KB, so on that
             * firmware the BAR stays 64 KB — a deviation the image forces. */
            /* Voodoo3: 32 KB — the BIOS-size strap (spec §21 b1 = 0) for its 32 KB ROM;
             * 86Box maps 64 KB. */
            /* Our open Voodoo3 VBIOS decodes 32 KB too when its image fits (the strap stays the card's). */
            UINT32 rom_dec = ((want_real && !is_s3) || v3_real ||
                              (is_v3 && bnsvbios_image_len <= 0x8000u)) ? 0x8000u : SEAVGABIOS_ROM_SIZE;
            pci_register_option_rom(d, rom, rom_dec);
            g_vga_rom = rom;
            s3v_subsys_sync();
            ept_kind_register(VGA_EPT_ROM, rom_pa, SEAVGABIOS_ROM_SIZE);
            serial_printf("[VGA] %s ROM registered (%dKB decoded)\n", rom_name,
                          (UINT64)(rom_dec >> 10));
        } else {
            serial_printf("[VGA] WARN: %s ROM allocation failed\n", rom_name);
        }
    } else {
        serial_printf("[VGA] WARN: %s blob size %d != expected %d\n",
                      rom_name, rom_len, SEAVGABIOS_ROM_SIZE);
    }
}

/* ================================================================== */
/* Device initialization                                               */
/* ================================================================== */

/* §vram-prot (VRAM_PROT=<hex VRAM offset>) — "who wrote this VRAM byte?"
 * of last resort.
 *
 * Every §vram-watch probe lives inside one of our device handlers, so the whole
 * set of them is blind to a store that never enters a handler: an EPT/host-page
 * direct write, a path we forgot to instrument, or a stray host-side write.
 * When each probe reports zero on a page that is demonstrably changing, the
 * probes are the thing that is wrong, and adding an n+1-th one guesses again.
 * mprotect + SIGSEGV cannot be evaded by any store our own process makes: it
 * names the writer with a real backtrace.  One-shot — the page is restored to
 * RW in the handler so the run continues normally.
 *
 * (A store the GUEST makes through an EPT-direct mapping is executed by KVM,
 * not by us, so it faults out to KVM_EXIT_MMIO instead of SIGSEGV.  Either way
 * the silence ends: one prints a backtrace, the other stops being direct.) */
static void         *g_vprot_page;
static volatile int  g_vprot_rearm;
static int           g_vprot_hits;
static void vram_prot_sigsegv(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)uc;
    /* Let the faulting store proceed, then re-protect from the render tick —
     * re-protecting here would just re-fault the same instruction forever. */
    mprotect(g_vprot_page, 4096, PROT_READ | PROT_WRITE);
    if (++g_vprot_hits > 24) return;             /* bounded; the first ones matter */
    serial_printf("[vram-prot] HIT #%d at %lx (page %lx)\n",
                  (UINT64)g_vprot_hits, (UINT64)(UINTN)si->si_addr,
                  (UINT64)(UINTN)g_vprot_page);
    void  *bt[24];
    int    n = backtrace(bt, 24);
    char **s = backtrace_symbols(bt, n);
    for (int i = 0; i < n; i++)
        serial_printf("[vram-prot]   #%d %a\n", (UINT64)i, s && s[i] ? s[i] : "?");
    g_vprot_rearm = 1;
}
static void vram_prot_rearm(void)
{
    if (!g_vprot_rearm) return;
    g_vprot_rearm = 0;
    mprotect(g_vprot_page, 4096, PROT_READ);
}
static void vram_prot_arm(void)
{
    const char *e = getenv("VRAM_PROT");
    if (!e || !*e) return;
    UINT32 off = (UINT32)strtoul(e, NULL, 16) & ~0xFFFu;
    g_vprot_page = (void *)((UINTN)vs.memory + off);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = vram_prot_sigsegv;
    sa.sa_flags     = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    if (mprotect(g_vprot_page, 4096, PROT_READ) != 0)
        serial_printf("[vram-prot] mprotect FAILED for vram+%x\n", (UINT64)off);
    else
        serial_printf("[vram-prot] armed: vram+%x (host %lx) read-only\n",
                      (UINT64)off, (UINT64)(UINTN)g_vprot_page);
}

void vga_device_init(void)
{
    vgatr_init();               /* activity recorder (VGATRACE) */
    vram_watch_init();          /* §vram-watch — eager parse; hot-path gate */

    /* Allocate VGA VRAM (vga_vram_size_set: 4 MB, or the card's size when bigger) */
    UINT64 vram_pa = pmm_alloc_pages(g_vga_vram_alloc / GUEST_PAGE_SIZE);
    if (!vram_pa) {
        serial_print("[VGA] ERROR: VRAM allocation failed\n");
        return;
    }
    vs.memory  = (UINT8 *)vram_pa;
    vs.memsize = g_vga_vram_size;   /* the card's VRAM (GD5428 2 MB); the allocation is g_vga_vram_alloc */
    gd54xx_mark_sync_dirty();                    /* §sync-dirty */
#if VGA_CARD_IDX == 0
    {   extern void cirrus_shadow_init(void); cirrus_shadow_init(); }   /* §cl-shadow */
#endif

    /* Zero-fill VRAM */
    for (UINTN i = 0; i < g_vga_vram_alloc; i++)
        vs.memory[i] = 0;

    /* Register VRAM as snapshot page-source — covers legacy aperture
     * (0xA0000-0xBFFFF) and VBE LFB mapping (PCI BAR0). */
    ept_kind_register(VGA_EPT_VRAM, vram_pa, g_vga_vram_alloc);

    vram_prot_arm();            /* §vram-prot (VRAM_PROT) — debug, no-op unset */
    banshee_engine_start();     /* Voodoo3: the 2D / 3D engine over this VRAM (no-op on other cards) */

    /* Remap legacy window 0xA0000-0xBFFFF to first 128KB of VRAM (text-mode
     * default; vga_update_legacy_window() re-evaluates B0000-BFFFF on mode set). */
    for (UINTN i = 0; i < VGA_LEGACY_PAGES; i++) {
        UINT64 gpa = VGA_VRAM_BASE + i * GUEST_PAGE_SIZE;
        UINT64 hpa = vram_pa + i * GUEST_PAGE_SIZE;
        vm_remap_page(vcpu, gpa, hpa, TRUE, TRUE, TRUE);
    }

    /* Allocate + 0xFF-fill the legacy-window hole page (see g_vga_hole_hpa). */
    g_vga_hole_hpa = pmm_alloc_pages(1);
    if (g_vga_hole_hpa) {
        UINT8 *hole = (UINT8 *)(UINTN)g_vga_hole_hpa;
        for (UINTN i = 0; i < GUEST_PAGE_SIZE; i++) hole[i] = 0xFF;
        /* The hole appears in the EPT like any other host buffer, so the
         * snapshot walker has to be able to name it.  Without this,
         * classify_page() finds no owner for 0xB0000-0xBFFFF whenever the
         * window is holed (any graphics mode) and the save aborts --
         * "has no kind owner", one line per page.
         *
         * All sixteen guest pages alias this single page, so each one lands
         * at offset 0 and the run encoder emits sixteen one-page records
         * rather than one sixteen-page run (a run only continues while the
         * offset advances).  That is what we want: on restore every one of
         * them resolves back to the same hole. */
        if (VGA_CARD_IDX == 0)   /* card 1 never maps the window, so never this page */
            ept_kind_register(EPT_KIND_VHOL, g_vga_hole_hpa, GUEST_PAGE_SIZE);
    }

    /* Size printed from the constant, not spelled out: the literal said "8MB"
     * while VGA_VRAM_SIZE has been 4 MB, and that line cost real time during
     * the M4 cross-load work (a VRAM-size mismatch was a live hypothesis). */
    serial_printf("[VGA] VRAM allocated: %dMB at 0x",
                  (INT64)(g_vga_vram_alloc / (1024 * 1024)));
    serial_print_hex(vram_pa);
    serial_print(", legacy window mapped 0xA0000-0xBFFFF\n");

    /* Initialize VGA state to power-on defaults */
    vga_state_init();

    /* Register I/O port handlers */
    vga_regs_init();

    /* Legacy S3 "Enhanced Commands" engine (0x*2E8).  No-op on a Cirrus —
     * those ports must stay undecoded there. */
    s3_accel_init();

    /* Register VBE (Bochs DISPI) I/O ports */
    vbe_init();

    /* §std-bwin — Standard VGA claims its B window now: vga_update_legacy_window()
     * otherwise first runs on a GR06 CHANGE, and the power-on GR06 already is text
     * mode's, so SeaBIOS's mode 3 never triggers it and the init remap above (flat
     * VRAM alias) would stay.  Cirrus / S3 claim theirs in their own init. */
    if (!vs.cirrus.active && !vs.s3.active) vga_update_legacy_window();

    /* Pre-populate guest_surface with the current (cleared) VGA text
     * frame so guest_surface has valid `used` extents the moment the
     * compositor switches to LAYER_GUEST_ONLY at ui_leave_boot.  No
     * fb_clear / present_now here — the host clock's periodic
     * present_tick handles framebuffer updates from this point on, and
     * fb_clear would wipe the still-displayed vintage POST screen. */
    if (fb.initialized) {
        vga_update_text(&guest_surface);
    }

    /* Register guest VGA for periodic rendering (GUEST clock — frozen
     * during pause, matching a real VGA card whose scan-out halts when
     * the card is halted). */
    /* §scanout-cadence: produce frames at the MODE's rate on the HOST clock — the
     * same cadence present_set_vtotal() already pins present to.  (Was a fixed
     * 60 Hz on the guest clock: a 60 Hz producer feeding a 70 Hz consumer, with
     * the producer additionally dropping every tick that fell in retrace.)
     * vga_retrace_retune() re-arms this whenever the mode timing changes. */
    g_vga_render_timer = timer_register(vga_render_quiesceable, NULL,
                                        vga_render_period_us());
    if (band_snap_knob())                                     /* §band-snap-off (12-05) — 꺼진 판에는 엣지를 안 단다 */
        timer_set_edge(g_vga_render_timer, vga_band_snap_edge);   /* §band-snap — vCPU fixes the band's rows */
    timer_set_turbo_worker(g_vga_render_timer);               /* §turbo */

    /* host-side presenter is registered once in host_init (after
     * timer_init) — see present_init().  Idempotency is preserved
     * because chipset-reset paths re-exec the VMM (host_reset_warm/
     * cold); vga_device_init then runs from a fresh process. */

    snapshot_register(&vga_snap_ops);   /* card 1: 'VGA1' (VGA_SNAP_MAGIC) */

    serial_printf("[VGA] Device initialized (~60 Hz refresh, %dMB VRAM)\n",
                  (INT64)(g_vga_vram_alloc / (1024 * 1024)));
}

/* Re-evaluate the legacy VGA window (0xB0000-0xBFFFF) backing per the current
 * mode.  In a GRAPHICS mode whose CPU window is 64k-at-0xA0000 — S3 enhanced
 * (CR31[3]; 86Box s3_virge_updatemapping forces 64k@A0000) or GR06 memory-map=1
 * — 0xB0000-0xBFFFF fall OUTSIDE the window and must NOT alias live framebuffer
 * VRAM, so they map to the 0xFF hole page (real-HW "unmapped window reads 0xFF").
 * Everywhere else — and ALWAYS in text/alpha mode, where 0xB8000 is the live text
 * buffer (BIOS POST, DOS text) — they map to VRAM.  The graphics_alpha gate keeps
 * text-mode boot output intact.  vm_remap_page updates BOTH guest_pages (JIT) and
 * the EPT (HV), so one path fixes both backends with no per-access trap.  Call on
 * GR06 / CR31 / S3-bank changes.  0xA0000-0xAFFFF is owned by the bank-remap path. */
static int g_std_bwin_handle = -1;   /* §std-bwin — the Standard VGA B window */

void vga_update_legacy_window(void)
{
    if (!vs.memory || !g_vga_hole_hpa) return;

    /* §one-representation: on this card 0xB0000-0xBFFFF stays TRAPPED, full stop.
     * Mapping it straight at vs.memory lets writes land in the legacy layout
     * behind the card's back (the boot-time System Configuration screen went
     * blank exactly this way: 0 text writes reached the engine, so the
     * interleaved renderer had nothing to show).
     *
     * The condition used to be `cirrus_engine_mapped()`, i.e. the MAPPING state,
     * and that left two holes — the packed/chain-4 identity case and the linear
     * aperture, both of which cleared the flag while the card still had exactly
     * one VRAM array.  In those two the alias came back and 0xB8000 became a
     * second name for VRAM 0x18000; cirrus_claim_bwindow() now owns these pages
     * in every Cirrus state, so what is left here is to not fight it. */
    /* S3 joins Cirrus here (2026-07-30).  It had been falling through to the
     * remap below, which handed 0xB0000-0xBFFFF back to the guest RWX and so
     * undid s3_claim_bwindow()'s trap — the claim was correct and this function
     * was overwriting it a moment later.
     *
     * The fall-through was also deciding the decode itself, and getting it
     * wrong: `exclude` requires graphics_alpha, so in TEXT mode the window was
     * mapped straight at VRAM no matter what GR06[3:2] said.  T14 sets mode 03h
     * and then selects the 64K window at 0xA0000, which makes 0xB8000 undecoded
     * — and on S3 4000 bytes written there landed in VRAM and corrupted the text
     * page (both halves of the test then read the same thing: rb=5F96D92E for
     * `text page dead` AND `text page intact`, where Cirrus separates them).
     *
     * Precomputing "is this window decoded" from mode bits is the shape of the
     * bug.  It is a per-access question — vga_window_decodes() answers it on the
     * access — so the window stays trapped whenever a card that has one exists,
     * and the answer is given where the access is. */
    if (vs.cirrus.active || vs.s3.active) {
        for (UINT32 gpa = 0xB0000; gpa < 0xC0000; gpa += GUEST_PAGE_SIZE)
            vm_set_page_perm(vcpu, gpa, FALSE, FALSE, FALSE);
        return;
    }

    /* §std-bwin (2026-11-18) — Standard VGA (Bochs VBE) joins them: the window is
     * TRAPPED and goes through the vga_mem path, like S3's (s3_claim_bwindow).
     *
     * It had been left on the remap that used to sit here — 0xB0000-0xBFFFF
     * aliased straight onto `vs.memory + (gpa - 0xA0000)` in text mode — after
     * the renderer stopped reading that store (render.c: «the non-Cirrus arm …
     * is gone with the store it read»).  So every std machine drew an empty
     * screen from the first frame: SeaBIOS and DOS wrote their text, it landed
     * flat at VRAM 0x18000 (vramdump: "HIMEM" at 0x1803A, stride 2), and the
     * text renderer read the chain-2 interleaved page at plane offset 0, which
     * nothing had written.  Measured the same on 0e0c2732 and on the QEMU
     * appliance — not a dev-box dump artefact.
     *
     * Whether the window decodes (GR06[3:2]) is then answered per access by
     * vga_window_decodes() inside vga_mem_read/write, as on the other cards. */
    if (g_std_bwin_handle < 0)
        g_std_bwin_handle = mmio_register(0xB0000, 0x10000, 0x10000, &vs,
                                          vga_mem_read, vga_mem_write);
    for (UINT32 gpa = 0xB0000; gpa < 0xC0000; gpa += GUEST_PAGE_SIZE)
        vm_set_page_perm(vcpu, gpa, FALSE, FALSE, FALSE);
}

/* ================================================================== */
/* Snapshot — exchange core (86Box-compatible), M4-b                    */
/*                                                                      */
/* The 'VGA ' payload is layered, and the layering is the whole point:   */
/*                                                                      */
/*   [1] common core   1604 B  — architectural register index space.    */
/*                               BYTE-IDENTICAL to 86Box's              */
/*                               osa_vga_hdr_t (osa_snap_vga.c).        */
/*   [2] VRAM          page-RLE                                          */
/*   [3] 'VCRD'        24 B    — card state that lives OUTSIDE any index */
/*                               space (S3 cursor colours, Cirrus hidden */
/*                               DAC).  86Box's block, same layout.      */
/*   [4] 'VOSA'        var     — OUR appendix: the raw vga_state_t head. */
/*                                                                      */
/* Why [4] exists.  86Box's layout is the right EXCHANGE schema — both   */
/* implementations can produce and consume it — but it has no place for  */
/* state only we have: the whole Bochs DISPI (VBE) register file, the S3 */
/* streams processor, our plane latches.  A pure switch to their layout  */
/* would silently drop all of that from OUR OWN snapshots, and nothing   */
/* in the round-trip gate would notice, because the gate compares bytes  */
/* WE wrote against bytes WE wrote.                                      */
/*                                                                      */
/* So the change is ADDITIVE.  A same-axis load still applies the struct */
/* head exactly as v6 did — zero behaviour change for the product — and  */
/* the core exists so the oracle can read us and we can read it.  When   */
/* the core path has proven itself the struct can go; until then the     */
/* struct is the ledger and the core is a second, checkable view of it.  */
/*                                                                      */
/* ★SNAP_VGA_CORE=1 forces the core+replay path even on a same-axis  */
/*   load.  Without it the core path would only ever run in cross-axis   */
/*   loads and would rot untested — this is the knob that lets the same  */
/*   machine be restored both ways and the two outcomes compared.        */
/* ================================================================== */

#define VGA_SNAP_CARD_MAGIC 0x44524356U   /* 'VCRD' — 86Box's card block  */
#define VGA_SNAP_OSA_MAGIC  0x41534F56U   /* 'VOSA' — our own appendix    */

/* MIRROR of osa_vga_hdr_t in tools/86box/src/src/osa_snap_vga.c.  Any change
 * here is a change to the exchange format and must land on BOTH axes in the
 * same commit, with the module version bumped on both. */
typedef struct __attribute__((packed)) {
    UINT32 vram_size;           /* bytes — must match the live card         */
    UINT8  misc_output;         /* 3C2                                       */
    UINT8  vga_enabled;         /* 3C3                                       */
    UINT8  dac_mask;            /* 3C6 pixel mask                            */
    UINT8  dac_status;          /* 3C7 read state                            */
    UINT8  dac_addr;            /* current palette index                     */
    UINT8  dac_pos;             /* sub-index 0..2                            */
    UINT8  attrff;              /* 3C0 address/data flip-flop                */
    UINT8  attr_palette_enable;
    UINT8  attraddr;
    UINT8  crtcreg;             /* 3D4 index latch                           */
    UINT8  gdcaddr;             /* 3CE                                       */
    UINT8  seqaddr;             /* 3C4                                       */
    UINT8  hidden_dac;          /* dead on both axes — 86Box keeps the slot   */
    UINT8  hidden_dac_state;    /* so the head size stays fixed.  Real value  */
    /* ★Is `vga_enabled` above real state, or just a field nobody wrote?
     *
     * Port 0x3C3 (Video Subsystem Enable) is modelled by exactly ONE card in
     * the oracle — its plain IBM VGA (vid_vga.c).  Cirrus and S3 never touch
     * `svga->vga_enabled`, so it sits at its allocation-time 0 forever, and
     * 86Box's own display path never reads it.  That 0 means "this card has no
     * such register", not "the display is off".
     *
     * The text path used to gate the display on it (vga_display_off, gone with
     * §blank-line).  Taking the oracle's 0 at face value blanked the whole
     * screen — measured: after a cross-load the text renderer skipped every
     * frame and guest_surface froze at 720x1, the init-time geometry, while
     * every register and the VRAM were perfect.
     *
     * 0 is a legal value for this field, so it cannot double as "absent" —
     * the same reason D4d gave the PC-speaker latch its own valid flag.  A
     * writer that does not model the register leaves this clear and the reader
     * keeps its own value.  Carved from the two spare bytes, so no layout
     * change on either axis.                                                  */
    UINT8  vga_enabled_valid;
    UINT8  reserved[1];

    UINT8  crtc[256];
    UINT8  gdc[256];
    UINT8  seq[256];
    UINT8  attr[32];
    UINT8  egapal[16];
    UINT8  pal[256 * 3];        /* DAC palette r,g,b                         */
} vga_snap_core_t;
_Static_assert(sizeof(vga_snap_core_t) == 20 + 256 * 3 + 32 + 16 + 768,
               "VGA exchange core layout drift vs 86Box osa_vga_hdr_t");

/* MIRROR of osa_vga_card_t (86Box).  Fields are appended at the END only, and
 * `size` says how much the writer had — a shorter block from an older writer
 * leaves the tail zero, and zero means "present flag clear" = not carried. */
typedef struct __attribute__((packed)) {
    UINT32 magic;
    UINT16 size;
    UINT8  s3_present;
    UINT8  cl_present;
    UINT32 s3_hwc_fg_col;
    UINT32 s3_hwc_bg_col;
    UINT8  s3_hwc_col_stack_pos;
    UINT8  cl_hidden_dac;
    UINT8  cl_hidden_dac_state;
    UINT8  reserved[5];

    /* ---- v4 (2026-08-09), appended per the rule above ---- */
    UINT8           s3_accel_present;
    s3_accel_snap_t s3_accel;      /* s3_accel.h — mirror of osa_s3_accel_t */

    /* ---- v5 (2026-08-09) — the ViRGE's two MMIO units.  Same class as the
     * 8514/A file above ("outside every index space") but a DIFFERENT unit:
     * a ViRGE has no 0x*2E8 file on the reference at all, and answers instead
     * with a streams processor and the S3D blitter.  s3_virge_snap.h. ---- */
    UINT8                   s3_virge_present;    /* streams + S3D carried    */
    UINT8                   s3_virge_ext_valid;  /* line/poly walkers too    */
    s3_virge_streams_snap_t s3_virge_streams;
    s3_virge_s3d_snap_t     s3_virge_s3d;
    s3_virge_s3d_ext_snap_t s3_virge_s3d_ext;
} vga_snap_card_t;
_Static_assert(sizeof(vga_snap_card_t) == 24 + 1 + 175 + 2 + 88 + 868 + 60,
               "VGA card block layout drift");

typedef struct __attribute__((packed)) {
    UINT32 magic;               /* 'VOSA'                                    */
    UINT32 size;                /* bytes of struct head that follow          */
} vga_snap_osa_hdr_t;

/* Read one index-space register through the CANONICAL read path.
 *
 * ★The index latch is poked directly instead of writing the index PORT.  The
 *   latch itself is a pure field, but the port write is not: 0x3C0 carries the
 *   palette-enable bit (writing an index with bit5 clear blanks the screen)
 *   and the attribute flip-flop.  Poking the field gets us the same readback
 *   with none of that.
 *
 * ★Used ONLY for the standard registers we keep DECODED (SEQ 0-4, GDC 0-8,
 *   ATTR 0-14h).  Extended index spaces are raw arrays on our side and are
 *   copied directly — going through the read path there would capture
 *   SYNTHESIZED values (hardwired chip IDs, bank latches) instead of the
 *   stored bytes, and 86Box's payload means stored bytes.  Two axes filling
 *   the same field with different meanings is the trap this avoids.          */
static UINT8 vga_core_read_seq(UINT8 idx)
{
    UINT8 saved = vs.sequencer.index;
    vs.sequencer.index = idx;
    UINT8 v = vga_port_read(0x03C5);
    vs.sequencer.index = saved;
    return v;
}

static UINT8 vga_core_read_gdc(UINT8 idx)
{
    UINT8 saved = vs.graphics_ctrl.index;
    vs.graphics_ctrl.index = idx;
    UINT8 v = vga_port_read(0x03CF);
    vs.graphics_ctrl.index = saved;
    return v;
}

static UINT8 vga_core_read_attr(UINT8 idx)
{
    UINT8 saved = vs.attribute_ctrl.address;
    vs.attribute_ctrl.address = idx;
    UINT8 v = vga_port_read(0x03C1);
    vs.attribute_ctrl.address = saved;
    return v;
}

/* Encode the live VGA into the exchange core. */
static void vga_core_capture(vga_snap_core_t *h)
{
    for (UINTN i = 0; i < sizeof(*h); i++) ((UINT8 *)h)[i] = 0;

    h->vram_size   = vs.memsize;
    h->misc_output = vga_port_read(0x03CC);   /* pure readback of the latch */
    h->vga_enabled = vs.vga_enabled ? 1 : 0;
    /* We DO model port 0x3C3 — our value is authoritative. */
    h->vga_enabled_valid = 1;

    /* DAC latches read straight from state: 0x3C6 read ARMS the Cirrus hidden
     * DAC sequence (four consecutive reads open it) and 0x3C9 read ADVANCES
     * the palette pointer.  A save must not do either. */
    h->dac_mask   = vs.pel.mask;
    h->dac_status = vs.pel.dac_state;
    h->dac_addr   = vs.pel.write_data_register;
    h->dac_pos    = vs.pel.write_data_cycle;

    h->attrff              = vs.attribute_ctrl.flip_flop;
    h->attr_palette_enable = vs.attribute_ctrl.video_enabled ? 0x20 : 0x00;
    h->attraddr            = vs.attribute_ctrl.address;
    h->crtcreg             = vs.CRTC.address;
    h->gdcaddr             = vs.graphics_ctrl.index;
    h->seqaddr             = vs.sequencer.index;

    /* ---- CRTC.  Ours is already a raw byte array; the split is where the
     * extended bank lives (S3 keeps its own 0x00-0xFF space, Cirrus extends
     * CRTC.reg up to 0x27 and again over the 0x50-0x5E capture file). ---- */
    for (UINTN i = 0; i <= 0x18; i++)
        h->crtc[i] = vs.CRTC.reg[i];
    if (vga_card_is_s3()) {
        for (UINTN i = 0x19; i < 0x100; i++)
            h->crtc[i] = vs.s3.crtc[i];
    } else {
        /* 0x80, the GD5446's whole 7-bit index space (§crtc-index-width).
         * The payload is crtc[256] on both axes, so widening the SOURCE
         * changes no byte of the exchange format — it only stops the top
         * half of our own file from being dropped on every save. */
        for (UINTN i = 0x19; i < 0x80; i++)
            h->crtc[i] = vs.CRTC.reg[i];
        /* ★CR27 is the ONE extended index where "the stored byte" and "what
         * the guest reads" must not be allowed to differ, because on the
         * reference the stored byte IS the identity: vid_cl54xx.c keeps the
         * part number in svga->crtc[0x27] and branches on it everywhere —
         * gd54xx_is_5422 / is_5434 / has_transp, the overlay shift,
         * set_svga_fast, the aperture recalc, and cl_pci_read case 0x02,
         * which derives the PCI device ID from it.
         *
         * We model the register the way the silicon does — read-only, the
         * value synthesized on read (vga_regs.c §chip-id) and the write path
         * refusing to store it — so vs.CRTC.reg[0x27] is 0 forever.  Copying
         * that raw 0 out shipped "this is a pre-5422 Cirrus" to the other
         * axis: measured 2026-08-12, the graft's PCI device ID came back
         * 0x1013:0x0000 instead of 0x1013:0x00B8, which is also what made a
         * native re-base on top of a graft fail our own pci-inventory gate.
         *
         * The blanket rule above ("extended spaces are raw; the read path
         * would capture synthesized values") is still right for every other
         * index — but its premise, that the payload means stored bytes, is
         * exactly backwards here.  Stamp the identity the guest sees. */
        if (vs.cirrus.active)
            h->crtc[0x27] = cirrus_chip_id();  /* §chip-id — one source */
    }

    /* ---- Sequencer: 0-4 decoded, 5+ raw per card ---- */
    for (UINT8 i = 0; i <= 0x04; i++)
        h->seq[i] = vga_core_read_seq(i);
    if (vs.cirrus.active) {
        for (UINTN i = 0x05; i < 0x20; i++)
            h->seq[i] = vs.cirrus.sr[i];
    } else if (vga_card_is_s3()) {
        for (UINTN i = 0x05; i < 0x100; i++)
            h->seq[i] = vs.s3.seq[i];
    }

    /* ---- Graphics controller: 0-8 decoded, 9+ raw per card ---- */
    for (UINT8 i = 0; i <= 0x08; i++)
        h->gdc[i] = vga_core_read_gdc(i);
    if (vs.cirrus.active) {
        for (UINTN i = 0x09; i < 0x40; i++)
            h->gdc[i] = vs.cirrus.gr[i];
    } else if (vga_card_is_s3()) {
        for (UINTN i = 0x09; i < 0x10; i++)
            h->gdc[i] = vs.s3.gr[i];
    }

    /* ---- Attribute controller + EGA palette ---- */
    for (UINT8 i = 0; i <= 0x14; i++)
        h->attr[i] = vga_core_read_attr(i);
    for (UINTN i = 0; i < 16; i++)
        h->egapal[i] = vs.attribute_ctrl.palette_reg[i];

    /* ---- DAC palette ---- */
    for (UINTN i = 0; i < 256; i++) {
        h->pal[i * 3 + 0] = vs.pel.data[i].red;
        h->pal[i * 3 + 1] = vs.pel.data[i].green;
        h->pal[i * 3 + 2] = vs.pel.data[i].blue;
    }
}

/* Apply the exchange core by REPLAYING it through the write handlers — the
 * same code the guest's own OUT instructions take.
 *
 * ★Do not write a second decoder here.  Our state is decoded fields plus
 *   derived shadows (chain4, banking, palette lookup, timing), and every one
 *   of those is produced inside a write handler.  A hand-written applier would
 *   be a second copy of that derivation, and the two would drift apart
 *   silently — 86Box hit exactly this and its osa_vga_replay() is the same
 *   shape as what follows.
 *
 * Order mirrors how a VBIOS sets a mode: MISC → SEQ → GDC → CRTC → DAC → ATTR.
 */
static void vga_core_replay(const vga_snap_core_t *h)
{
    const UINT16 crtc_idx = (h->misc_output & 1) ? 0x03D4 : 0x03B4;
    const UINT16 crtc_dat = (UINT16)(crtc_idx + 1);

    /* Extended banks are raw on our side — put them in place BEFORE the
     * replay so a handler that cross-references another index sees final
     * values, and so locked registers are correct even if a write is gated. */
    if (vs.cirrus.active) {
        for (UINTN i = 0x05; i < 0x20; i++) vs.cirrus.sr[i] = h->seq[i];
        for (UINTN i = 0x09; i < 0x40; i++) vs.cirrus.gr[i] = h->gdc[i];
        gd54xx_mark_sync_dirty();                /* §sync-dirty */
        for (UINTN i = 0x19; i < 0x80; i++) vs.CRTC.reg[i]  = h->crtc[i];
    } else if (vga_card_is_s3()) {
        for (UINTN i = 0; i < 0x100; i++)   vs.s3.seq[i]    = h->seq[i];
        for (UINTN i = 0; i < 0x10; i++)    vs.s3.gr[i]     = h->gdc[i];
        for (UINTN i = 0; i < 0x100; i++)   vs.s3.crtc[i]   = h->crtc[i];
    }

    g_vga_lock_bypass = TRUE;          /* §virge-locks — the guest's locks are state, not a gate on us */
    vga_port_write(0x03C2, h->misc_output);

    for (UINT8 i = 0; i <= 0x04; i++) {
        vga_port_write(0x03C4, i);
        vga_port_write(0x03C5, h->seq[i]);
    }
    for (UINT8 i = 0; i <= 0x08; i++) {
        vga_port_write(0x03CE, i);
        vga_port_write(0x03CF, h->gdc[i]);
    }

    /* CRTC twice.  One index's side effect can depend on another index's
     * CURRENT value (S3 cursor X is scaled by the bpp that CR67 sets), so a
     * single ascending pass reads stale neighbours; the second pass sees final
     * values everywhere and is a fixed point.  Write protect (CR11 bit 7) is
     * lifted for the sweep and restored last — with it on, CR00-07 are
     * silently dropped. */
    const UINT8 real_cr11 = h->crtc[0x11];
    vs.CRTC.reg[0x11] = (UINT8)(real_cr11 & 0x7F);
    vs.CRTC.write_protect = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (UINT8 i = 0; i <= 0x18; i++) {
            if (i == 0x11) continue;
            vga_port_write(crtc_idx, i);
            vga_port_write(crtc_dat, h->crtc[i]);
        }
        if (vga_card_is_s3()) {
            for (UINT16 i = 0x19; i <= 0x6F; i++) {
                /* CR4A/4B are a three-byte colour STACK whose internal pointer
                 * advances per write — replaying them is not the identity.
                 * They ride in the VCRD block instead, applied after this. */
                if (i == 0x4A || i == 0x4B) continue;
                vga_port_write(crtc_idx, (UINT8)i);
                vga_port_write(crtc_dat, h->crtc[i]);
            }
        } else if (vs.cirrus.active) {
            for (UINT8 i = 0x19; i <= 0x27; i++) {
                if (i == 0x27) continue;   /* read-only chip ID */
                vga_port_write(crtc_idx, i);
                vga_port_write(crtc_dat, h->crtc[i]);
            }
        }
    }
    vga_port_write(crtc_idx, 0x11);
    vga_port_write(crtc_dat, real_cr11);

    /* DAC: index to 0 and stream 768 bytes so vs.pel and every derived
     * lookup are rebuilt by the same code that built them originally. */
    vga_port_write(0x03C6, h->dac_mask);
    vga_port_write(0x03C8, 0x00);
    for (UINTN i = 0; i < 256 * 3; i++)
        vga_port_write(0x03C9, h->pal[i]);

    /* ATTR: index and data share port 0x3C0, selected by a flip-flop.  Force
     * it to the index phase first, then restore the saved index + palette
     * enable as the last write. */
    vs.attribute_ctrl.flip_flop = 0;
    for (UINT8 i = 0; i <= 0x14; i++) {
        vga_port_write(0x03C0, i);
        vga_port_write(0x03C0, h->attr[i]);
    }
    vga_port_write(0x03C0,
                   (UINT8)((h->attraddr & 0x1F) | (h->attr_palette_enable & 0x20)));
    g_vga_lock_bypass = FALSE;
    if (vga_card_is_s3() && !vga_s3_is_trio64()) s3v_dclk_snap_loaded();

    /* Latches the replay moved — put them back at their saved values. */
    for (UINTN i = 0; i < 16; i++)
        vs.attribute_ctrl.palette_reg[i] = h->egapal[i];
    vs.attribute_ctrl.flip_flop     = h->attrff;
    vs.attribute_ctrl.address       = h->attraddr;
    vs.attribute_ctrl.video_enabled = (h->attr_palette_enable & 0x20) ? 1 : 0;
    vs.CRTC.address                 = h->crtcreg;
    vs.graphics_ctrl.index          = h->gdcaddr;
    vs.sequencer.index              = h->seqaddr;
    gd54xx_mark_sync_dirty();                    /* §sync-dirty — 스냅샷 상태 적재 */
    vs.pel.mask                     = h->dac_mask;
    vs.pel.dac_state                = h->dac_status;
    vs.pel.write_data_register      = h->dac_addr;
    vs.pel.write_data_cycle         = h->dac_pos;
    /* Only when the writer says the field is real (see vga_enabled_valid).
     * Otherwise keep ours: a card that does not model 0x3C3 would otherwise
     * hand us a 0 that reads as "display off" and blanks the screen. */
    if (h->vga_enabled_valid)
        vs.vga_enabled              = h->vga_enabled;
    else
        serial_print("[VGA] snapshot: vga_enabled 무효 표시 — 0x3C3 을 모델링하지 "
                     "않는 축이 쓴 페이로드다.  우리 값을 유지한다\n");
}

/* Card state with no home in the index space.  Which card wrote it is carried
 * as an explicit per-card present flag — NOT inferred from a zero value, since
 * 0 is a legal cursor colour and a legal hidden-DAC byte (cold boot is 0). */
static void vga_card_capture(vga_snap_card_t *c)
{
    for (UINTN i = 0; i < sizeof(*c); i++) ((UINT8 *)c)[i] = 0;
    c->magic = VGA_SNAP_CARD_MAGIC;
    c->size  = (UINT16)sizeof(*c);

    if (vga_card_is_s3()) {
        c->s3_present           = 1;
        c->s3_hwc_fg_col        = vs.s3.hwc_fg_col;
        c->s3_hwc_bg_col        = vs.s3.hwc_bg_col;
        c->s3_hwc_col_stack_pos = vs.s3.hwc_col_stack_pos;
    }
    if (vs.cirrus.active) {
        c->cl_present          = 1;
        c->cl_hidden_dac       = vs.cirrus.hidden_dac;
        c->cl_hidden_dac_state = vs.cirrus.hidden_dac_lockidx;
    }
    /* ★The engine, not the cursor colours: gated on "is this card a Trio64",
     * because a ViRGE answers the same addresses with its own MMIO S3D blitter
     * and has no 8514/A file at all (project_s3_two_families_two_files).
     * Writing the block for a ViRGE would ship 175 bytes of zeroes with the
     * present flag set, which the other axis would then apply. */
    if (vga_card_is_s3() && vga_s3_is_trio64()) {
        c->s3_accel_present = 1;
        s3_accel_snap_capture(&c->s3_accel);
    }
    /* ★The other half of that same either/or: a ViRGE has the streams
     * processor and the MMIO S3D blitter where a Trio64 has the 8514/A file.
     * `s3_virge_ext_valid` stays CLEAR — the line/polygon walkers are a gap in
     * our engine (we execute BITBLT and RECTFILL only), and the reader must be
     * able to tell "we did not carry it" from "it was zero". */
    if (vga_card_is_s3() && !vga_s3_is_trio64()) {
        c->s3_virge_present = 1;
        s3_virge_snap_capture(&c->s3_virge_streams, &c->s3_virge_s3d);
    }
}

static void vga_card_apply(const vga_snap_card_t *c)
{
    if (c->s3_present) {
        if (!vga_card_is_s3())
            serial_print("[VGA] ★ snapshot carries S3 cursor colours but this "
                         "card is not an S3 — 같은 카드 설정으로 띄워라\n");
        else {
            vs.s3.hwc_fg_col        = c->s3_hwc_fg_col;
            vs.s3.hwc_bg_col        = c->s3_hwc_bg_col;
            vs.s3.hwc_col_stack_pos = c->s3_hwc_col_stack_pos;
        }
    }
    if (c->cl_present) {
        if (!vs.cirrus.active)
            serial_print("[VGA] ★ snapshot carries a Cirrus hidden DAC but this "
                         "card is not a Cirrus — 같은 카드 설정으로 띄워라\n");
        else {
            vs.cirrus.hidden_dac         = c->cl_hidden_dac;
            vs.cirrus.hidden_dac_lockidx = c->cl_hidden_dac_state;
        }
    }
    if (c->s3_accel_present) {
        if (!vga_card_is_s3() || !vga_s3_is_trio64())
            serial_print("[VGA] ★ snapshot carries the S3 2D engine register "
                         "file but this card does not have that engine — "
                         "같은 카드 설정으로 띄워라\n");
        else
            s3_accel_snap_apply(&c->s3_accel);
    }
    if (c->s3_virge_present) {
        if (!vga_card_is_s3() || vga_s3_is_trio64())
            serial_print("[VGA] ★ snapshot carries the ViRGE streams processor "
                         "and S3D blitter but this card does not have them — "
                         "같은 카드 설정으로 띄워라\n");
        else {
            s3_virge_snap_apply(&c->s3_virge_streams, &c->s3_virge_s3d);
            /* The reference models 2D LINE / POLY and we do not, so a payload
             * it wrote carries walker state with nowhere to land.  Say so once
             * instead of dropping it silently — this is the ratchet item, and
             * a run that hits the message is a run where it mattered. */
            if (c->s3_virge_ext_valid)
                serial_print("[VGA] snapshot carries ViRGE line/polygon walker "
                             "state — we model neither command, so it is "
                             "dropped (s3_virge_snap.h §ext)\n");
        }
    }
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* Streaming variant — payload is sizeof(vga_state_t) (~140 KB) plus   */
/* 4 MB VRAM, well above the buffered cap.  The vga_state_t is written */
/* with the .memory pointer nulled (host addresses are meaningless     */
/* across boots); load reattaches the live host pointer before VRAM is */
/* read back into it.  VRAM goes through snapshot_save_pages_rle /     */
/* snapshot_load_pages_rle so the 8 MB buffer collapses on disk when   */
/* mostly zero (which it is at boot and through most text-mode runs).  */
/* ================================================================== */

/* The serialized head ends where the derived (recomputed-on-load) fields begin. */
#define VGA_SNAP_HEAD_BYTES \
    __builtin_offsetof(vga_state_t, vtotal_lines)

/* Fixed bytes ahead of / behind the VRAM stream: exchange core in front,
 * card block + our appendix header + struct head behind. */
#define VGA_SNAP_FIXED_BYTES                                   \
    (sizeof(vga_snap_core_t) + sizeof(vga_snap_card_t) +       \
     sizeof(vga_snap_osa_hdr_t) + (UINTN)VGA_SNAP_HEAD_BYTES)

static UINT32 vga_snap_size_fn(void)
{
    /* Upper bound — snapshot engine patches TLV.size with the actual
     * post-RLE byte count after save_stream returns. */
    return (UINT32)VGA_SNAP_FIXED_BYTES + g_vga_vram_alloc + banshee_snap_size();   /* [5] Voodoo3 */
}

static UINT64 vga_snap_estimate_fn(void)
{
    return (UINT64)VGA_SNAP_FIXED_BYTES +
           snapshot_estimate_pages_rle(vs.memory, vs.memsize) + banshee_snap_size();
}

void s3v_engine_drain(void);   /* vbe.c §s3d-prog */
static EFI_STATUS vga_snap_save_stream(meta_file_t *f)
{
    /* §s3d-prog — ViRGE 2D commands still waiting their turn are drawn first: the VRAM and the register file
     * go out as one instant, and the queue is not part of the payload. */
    if (vga_card_is_s3() && !vga_s3_is_trio64()) s3v_engine_drain();
    /* [1] exchange core — written FIRST so the layout matches 86Box's
     * payload exactly up to the end of the VRAM stream. */
    {
        vga_snap_core_t core;
        vga_core_capture(&core);
        EFI_STATUS cst = meta_write(f, &core, sizeof(core));
        if (EFI_ERROR(cst)) return cst;
    }
    /* [2] VRAM, [3] card block, [4] our appendix — emitted below in that
     * order; the struct head is written as the appendix payload. */

    /* [2] VRAM — page-RLE, identical encoding on both axes. */
    /* §whpx-ramfifo · Voodoo3: the engine at rest before its VRAM goes out (banshee_snap_vram) */
    if (banshee_snap_present()) banshee_snap_vram(TRUE);
    EFI_STATUS vst = snapshot_save_pages_rle(f, vs.memory, vs.memsize);
    if (banshee_snap_present()) banshee_snap_vram(FALSE);
    if (EFI_ERROR(vst)) return vst;

    /* [3] card block — state with no index-space home. */
    {
        vga_snap_card_t card;
        vga_card_capture(&card);
        EFI_STATUS cst = meta_write(f, &card, sizeof(card));
        if (EFI_ERROR(cst)) return cst;
    }

    /* [4] our appendix — the raw struct head, so a same-axis load stays
     * exactly as lossless as v6 was.  86Box stops reading after [3]. */
    {
        vga_snap_osa_hdr_t oh = { VGA_SNAP_OSA_MAGIC, (UINT32)VGA_SNAP_HEAD_BYTES };
        EFI_STATUS ost = meta_write(f, &oh, sizeof(oh));
        if (EFI_ERROR(ost)) return ost;
    }

    /* Null the host pointers in the saved struct.  The current values
     * are kept on the stack and reinstated immediately after the write,
     * so the running renderer doesn't observe a NULL window. */
    UINT8 *saved_mem      = vs.memory;
    /* gd54xx (in the serialized head since P0) embeds host pointers — the
     * vram alias, the card back-pointer, and the render fn — all of which
     * are non-deterministic across boots.  Null them for the write, same as
     * vs.memory, so save-A == save-B after a load.  P0: already NULL (off the
     * datapath); this keeps the invariant once P1 sets svga.vram = vs.memory. */
    UINT8          *saved_gd_vram   = vs.gd54xx.svga.vram;
    void           *saved_gd_priv   = vs.gd54xx.svga.priv;
    svga_render_fn  saved_gd_render = vs.gd54xx.svga.render;
    vs.memory             = NULL;
    vs.gd54xx.svga.vram   = NULL;
    vs.gd54xx.svga.priv   = NULL;
    vs.gd54xx.svga.render = NULL;

    EFI_STATUS st = meta_write(f, &vs, VGA_SNAP_HEAD_BYTES);

    vs.memory             = saved_mem;
    vs.gd54xx.svga.vram   = saved_gd_vram;
    vs.gd54xx.svga.priv   = saved_gd_priv;
    vs.gd54xx.svga.render = saved_gd_render;
    gd54xx_mark_sync_dirty();                    /* §sync-dirty — 저장 중 비운 별칭을 되살린다 */
    /* [5] Voodoo3 — the rest of the card (register file · 3D/2D engine), only when the card is one: every
     * other card's payload stays byte for byte what it was (DESIGN-P4-CLASS V6). */
    if (!EFI_ERROR(st) && banshee_snap_present()) st = banshee_snap_save(f);
    return st;
}

static EFI_STATUS vga_snap_load_stream_body(meta_file_t *f, UINT32 size);
/* §whpx-ramfifo · Voodoo3: the old world's engine stopped before the VRAM comes in (banshee_snap_load_fence) */
static EFI_STATUS vga_snap_load_stream(meta_file_t *f, UINT32 size)
{
    banshee_snap_load_fence(FALSE);
    g_vram_ugen++;                                   /* §vbe-dirty */
    EFI_STATUS st = vga_snap_load_stream_body(f, size);
    g_vram_ugen++;
    banshee_snap_load_fence(TRUE);
    return st;
}
static EFI_STATUS vga_snap_load_stream_body(meta_file_t *f, UINT32 size)
{
    /* size is the on-disk byte count (post-RLE for VRAM).  Lower bound: the
     * exchange core plus at minimum one 8 B RLE run header.  Tighter
     * validation comes from the RLE decoder itself, which fails on overflow /
     * empty records. */
    if (size < sizeof(vga_snap_core_t) + 8U) return EFI_COMPROMISED_DATA;

    /* Snapshot current host-side pointers and tile geometry — these
     * are meaningless in the saved file (saved as NULL / from the
     * save-time host) and must be re-applied after the read. */
    /* §load-mmio-teardown — the registrations belonging to the machine we are
     * about to REPLACE.  Read them here, before the struct dump overwrites vs
     * with the incoming snapshot's (meaningless) handle values.  Everything
     * below that tears these down depends on capturing them now. */
    const int live_s3_old     = vs.s3.mmio_old_handle;
    const int live_s3_new     = vs.s3.mmio_new_handle;
    const int live_cirrus_blt = vs.cirrus.mmio_blt_handle;

    mmio_dump_regions("load-pre ", 0xA0000);

    UINT8 *cur_mem        = vs.memory;
    UINT32 cur_memsize    = vs.memsize;

    /* Absolute file offsets throughout — `size` is the TLV's byte count, so
     * payload_end is the one bound every optional block is tested against. */
    const UINT64 payload_start = meta_tell(f);
    const UINT64 payload_end   = payload_start + size;

    /* ---- [1] exchange core ---- */
    UINTN got = 0;
    vga_snap_core_t core;
    EFI_STATUS st = meta_read(f, &core, sizeof(core), &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof(core)) return EFI_END_OF_FILE;

    if (core.vram_size != cur_memsize) {
        serial_printf("[VGA] ★ snapshot VRAM %d B != live %d B — 같은 카드 "
                      "설정으로 띄워라\n",
                      (INT64)core.vram_size, (INT64)cur_memsize);
        return EFI_INCOMPATIBLE_VERSION;
    }

    /* ---- [2] VRAM ---- */
    st = snapshot_load_pages_rle(f, cur_mem, cur_memsize);
    if (EFI_ERROR(st)) return st;

    /* ---- [3] card block, [4] our appendix ----
     * Presence is decided by BYTES REMAINING + MAGIC, not by the module
     * version: that is what lets a payload written by either axis, at either
     * revision, be read without a version table. */
    /* ★Read by the block's OWN `size`, never by our sizeof.  The block grows —
     * it went 24 B -> 200 B when the S3 2D engine register file joined it — and
     * both directions have to work:
     *
     *   writer SHORTER than us (an older file, e.g. the M4 cross-load asset):
     *     take the bytes that are there, leave the tail zero.  Zero means
     *     "present flag clear" = that state was not carried.
     *   writer LONGER than us (a newer file):
     *     take our prefix and SKIP the rest.
     *
     * Either way the stream is left exactly `size` bytes on, which is what the
     * VOSA scan below depends on.  Reading a fixed sizeof here would consume
     * the appendix header of a short file — and the appendix is the lossless
     * ledger, so the machine would come back through the core path with no
     * DISPI, no streams processor, and nothing would say so. */
    vga_snap_card_t card;
    BOOLEAN have_card = FALSE;
    for (UINTN i = 0; i < sizeof(card); i++) ((UINT8 *)&card)[i] = 0;
    if (meta_tell(f) + 8U <= payload_end) {
        const UINT64 at = meta_tell(f);
        struct __attribute__((packed)) { UINT32 magic; UINT16 size; } hdr;
        st = meta_read(f, &hdr, sizeof(hdr), &got);
        if (EFI_ERROR(st)) return st;
        const UINT64 blk = (UINT64)hdr.size;
        if (got == sizeof(hdr) && hdr.magic == VGA_SNAP_CARD_MAGIC &&
            blk >= 8U && at + blk <= payload_end) {
            st = meta_seek(f, at);
            if (EFI_ERROR(st)) return st;
            const UINTN want = (blk < sizeof(card)) ? (UINTN)blk : sizeof(card);
            st = meta_read(f, &card, want, &got);
            if (EFI_ERROR(st)) return st;
            if (got != want) return EFI_END_OF_FILE;
            st = meta_seek(f, at + blk);        /* skip a longer writer's tail */
            if (EFI_ERROR(st)) return st;
            have_card = TRUE;
            if (blk != sizeof(card))
                serial_printf("[VGA] snapshot: card block is %d B (we carry %d) "
                              "— 못 받은 자리는 «안 실렸다» 로 둔다\n",
                              (INT64)blk, (INT64)sizeof(card));
        } else {
            /* Not a card block — rewind so the appendix scan sees these bytes. */
            for (UINTN i = 0; i < sizeof(card); i++) ((UINT8 *)&card)[i] = 0;
            st = meta_seek(f, at);
            if (EFI_ERROR(st)) return st;
        }
    }

    BOOLEAN have_struct = FALSE;
    if (meta_tell(f) + sizeof(vga_snap_osa_hdr_t) <= payload_end) {
        vga_snap_osa_hdr_t oh;
        st = meta_read(f, &oh, sizeof(oh), &got);
        if (EFI_ERROR(st)) return st;
        if (got == sizeof(oh) && oh.magic == VGA_SNAP_OSA_MAGIC &&
            oh.size == (UINT32)VGA_SNAP_HEAD_BYTES &&
            meta_tell(f) + oh.size <= payload_end) {
            /* ★The struct head is the LOSSLESS ledger for a same-axis load —
             * it carries what the exchange core has no place for (the whole
             * Bochs DISPI file, the S3 streams processor, plane latches).
             * Apply it exactly as v6 did. */
            st = meta_read(f, &vs, VGA_SNAP_HEAD_BYTES, &got);
            if (EFI_ERROR(st)) return st;
            if (got != VGA_SNAP_HEAD_BYTES) return EFI_END_OF_FILE;
            have_struct = TRUE;

            vs.memory       = cur_mem;
            vs.memsize      = cur_memsize;
            gd54xx_mark_sync_dirty();            /* §sync-dirty — vs 통째 적재 */
        }
    }

    /* ---- [5] Voodoo3 — by bytes remaining + magic, as [3] / [4] ---- */
    BOOLEAN have_bns = FALSE;
    if (meta_tell(f) < payload_end) {
        st = banshee_snap_load(f, payload_end - meta_tell(f), &have_bns);
        if (EFI_ERROR(st)) return st;
    }
    if (!have_bns && banshee_snap_present())
        serial_print("[VGA] ★ snapshot: Voodoo3 블록이 없다 — 카드 레지스터·엔진은 로드 전 머신 것이 그대로 남는다\n");

    /* ★The core+replay path runs when the struct is absent (a payload from the
     * other axis) — or when explicitly forced, so it can be exercised against
     * a machine we can also restore losslessly and the two compared.  Without
     * that knob this path would only ever run cross-axis and would rot. */
    static int core_forced = -1;
    if (core_forced < 0) {
        const char *e = getenv("SNAP_VGA_CORE");
        core_forced = (e && *e && *e != '0') ? 1 : 0;
    }
    BOOLEAN force_core = core_forced ? TRUE : FALSE;
    if (!have_struct || force_core) {
        serial_printf("[VGA] snapshot: exchange-core path (%a)\n",
                      have_struct ? "forced — SNAP_VGA_CORE=1"
                                  : "no VOSA appendix — 다른 축이 쓴 페이로드");
        vga_core_replay(&core);

        /* Load-path diagnostic, deliberately kept (86Box's osa_vga_diag is its
         * twin).  The register file round-tripping tells you nothing about
         * whether the DERIVED geometry came back — and that is the half of the
         * state the replay exists to rebuild.  One line per load, never on a
         * guest path. */
        {
            vga_text_geom_t tg;
            vga_text_geometry(&tg);
            serial_printf("[VGA] replay geom: vde=%d (fld %d) rows=%d cols=%d "
                          "font %dx%d -> %dx%d | CR07=%02x CR09=%02x CR10=%02x "
                          "CR12=%02x CR15=%02x\n",
                          (INT64)vga_vdisplay_end(),
                          (INT64)vs.vertical_display_end,
                          (INT64)tg.rows, (INT64)tg.cols,
                          (INT64)tg.fontwidth, (INT64)tg.fontheight,
                          (INT64)tg.w, (INT64)tg.h,
                          (UINT64)vs.CRTC.reg[0x07], (UINT64)vs.CRTC.reg[0x09],
                          (UINT64)vs.CRTC.reg[0x10], (UINT64)vs.CRTC.reg[0x12],
                          (UINT64)vs.CRTC.reg[0x15]);
        }
    }
    if (have_card)
        vga_card_apply(&card);
    else if (!have_struct)
        serial_print("[VGA] ★ snapshot: 카드 부록 블록이 없다 — 하드웨어 커서 "
                     "색·hidden DAC 은 로드 전 머신 것이 그대로 남는다\n");


    /* §load-mmio-teardown — release the PRE-LOAD machine's MMIO windows.
     *
     * ★2026-08-08, measured.  This used to happen only inside the
     * `if (vs.s3.active)` / `if (vs.cirrus.active)` blocks below, i.e. gated on
     * the state that just ARRIVED — while the handles those blocks need belong
     * to the state we just DESTROYED, and were overwritten by the struct dump a
     * few lines up.  Both blocks then set the handle to -1 and re-registered,
     * so the previous region was never unregistered: every load LEAKED one
     * permanently-active region.
     *
     * That leak is not cosmetic, because mmio.c decides overlaps by SLOT NUMBER
     * — mmio_register() takes the lowest free slot and region_for() returns the
     * first match scanning upward.  So a dead region parked at a low slot beats
     * the live one above it.  Measured on «공명전 → Keen → 공명전 → Keen»:
     *
     *   1st Keen load : [11]=VGA planar trap  [14]=dead S3 window   winner 11 ✓
     *   2nd Koumei    : ept_release frees 11, the new S3 window TAKES slot 11
     *   2nd Keen load : [11]=dead S3  [12]=VGA planar trap  [14]=dead S3
     *                   winner = 11 ⟹ Keen's planar writes go to the S3 engine
     *
     * The screen then freezes with only AR13 pixel panning responding (that is
     * an I/O write, not a memory one) — 0..7 px and snap back, exactly the
     * reported symptom.  It takes two cycles because the first leak lands ABOVE
     * the trap and only the second one lands below it.
     *
     * ∴ tear down by what the LIVE machine had, unconditionally, before anything
     * re-registers.  Unregistering a stale handle is harmless; leaking one is
     * not. */
    if (live_s3_old >= 0)     mmio_unregister(live_s3_old);
    if (live_s3_new >= 0)     mmio_unregister(live_s3_new);
    if (live_cirrus_blt >= 0) {
        mmio_unregister(live_cirrus_blt);
        kvm_backend_coalesce_zone(0xB8000, 0x4000, TRUE);   /* §cl-blt-order */
    }
    cirrus_mmio_lin_teardown();          /* §clmmio-pciaddr (vbe.c static) */
    vs.s3.mmio_old_handle     = -1;
    vs.s3.mmio_new_handle     = -1;
    vs.s3.mmio_new_base       = 0;
    vs.cirrus.mmio_blt_handle = -1;

    /* Re-derive the MMIO trap state from the just-restored VGA mode
     * registers.  vga_mmio_handle is a host-side static in vga_mem.c
     * (not snapshotted) — fresh boot starts at -1 even if the saver
     * had a planar / Mode-X write trap active.  Without this call,
     * the next guest write to 0xA0000-0xBFFFF would NPF (saved EPT
     * has W cleared via ept_shadow) but no MMIO handler is registered
     * to dispatch it, leaving the guest stuck on planar VRAM writes. */
    vga_mem_ept_update();

    /* Same problem, one layer up, for the S3 2D-engine MMIO windows.  The
     * mmio.c regions[] table is host-side state that a snapshot does NOT
     * carry, but vs.s3.mmio_{old,new}_handle DO get restored — to their
     * save-time index values, which now point at nothing.  s3_update_mapping()
     * treats a handle >= 0 as "already registered" and would skip re-adding
     * the region, so the CR53-gated window silently decodes as plain RAM after
     * a load.  The S3VIRGE.DRV then polls SUBSYS_STAT (MMIO 0x8504 bit 13)
     * through that window, reads RAM (0), and spins forever — the exact wedge
     * a snapshot-then-move-mouse reproduces while a cold boot does not.  Reset
     * the handles to -1 (mirroring vga_mmio_handle's fresh-boot state) and
     * re-run the mapping so the windows are registered from scratch. */
    if (vs.s3.active)
        s3_update_mapping();   /* handles already reset by §load-mmio-teardown */
    /* Same host-side-handle-staleness problem for the Cirrus 0xB8000 BitBLT
     * MMIO window: mmio.c regions[] is not snapshotted but vs.cirrus.mmio_blt_handle
     * is, so a restore into a 256-colour session would treat the window as
     * already registered and never re-add it — the desktop would go black again
     * after a load.  Reset the handle and re-derive from SR07/SR17. */
    if (vs.cirrus.active) {
        cirrus_memsys_reset();   /* drop any half-armed stream before remapping */
        cirrus_update_mmio();    /* handle already reset by §load-mmio-teardown */
    }

    /* §load-mmio-teardown gate.  Keep this — a snapshot load is rare, one line
     * costs nothing, and it is the only thing that makes a region leak visible:
     * the count of regions covering 0xA0000 must not grow across loads, and the
     * winner must be the VGA planar trap whenever the guest is in a planar mode.
     * The struct-dump payload cannot express any of that, so the round-trip gate
     * is blind to it by construction. */
    /* §retune-after-load — 복원된 CRTC 로부터 래스터 타이밍을 다시 유도한다.
     *
     * ★위의 cirrus_update_mmio 와 같은 이유이고, 빠져 있던 나머지 반쪽이다: 페이로드는
     * vs 의 타이밍 «값» 을 실어 오지만, 그 값에서 유도되는 호스트측 양 — 렌더 타이머의
     * 주기 — 은 아무도 갱신하지 않는다.  calculate_retrace_timing 의 호출자는 전부
     * 레지스터 «쓰기» 트리거라, 모드가 이미 잡힌 채로 재개하는 로드에서는 한 번도
     * 돌지 않는다(실측: 런 전체 0 회).
     *
     * 값: 렌더 타이머는 시드 주기 14268 us 를 유지하는데 복원된 CRTC 는 14239 us 다.
     * 0x3DA 귀선 위상은 «앵커 + vrstart» 에 서고 다음 앵커는 «+타이머주기» 이므로,
     * 게스트가 보는 vblank 가 1203 us — Δ(vtotal-vrstart=1174 us)보다 29 us 길다.
     * 귀선에 앵커링된 게스트(SR 의 DIS 는 IRQ0 ISR 안에서 0x3DA 를 기다린 뒤 PIT 를
     * 재프로그램한다)의 스크롤 쌍 쓰기가 그만큼 앞당겨져 프레임 꼭대기의 **반대편**
     * 에 떨어지고, 팬은 이번 프레임·시작주소는 다음 프레임에 들어가 한 프레임
     * 어긋난다.  86Box 는 같은 쓰기가 vc=1(꼭대기 직후)에 떨어져 둘이 같이 간다. */
    if (have_bns) banshee_snap_post_load();     /* V6 — after the PCI and VGA halves are back */
    { extern void vga_retrace_retune(const char *why);
      vga_retrace_retune("snapshot_load"); }

    mmio_dump_regions("load-post", 0xA0000);
    vga_raster_request_resync();     /* §raster — the live file changed behind the log */
    vga_card_decode_changed();       /* §dual-head — PCI COMMAND came back with the PCI module */
    return EFI_SUCCESS;
}

static snapshot_device_ops_t vga_snap_ops = {
    .name         = VGA_SNAP_NAME,
    .magic        = VGA_SNAP_MAGIC, /* 'VGA ' · card 1 'VGA1' */
    .version      = 7,              /* ★STAYS 7 through the 2026-08-09 growth of
                                     * the 'VCRD' appendix (24 B -> 200 B, the
                                     * S3 2D engine register file).  The version
                                     * describes the CORE layout, which did not
                                     * change; the appendix is found by magic +
                                     * its own `size` and applied by per-card
                                     * present flags, so a short block from an
                                     * older writer reads correctly and reports
                                     * "not carried".
                                     * ★Bumping would have been actively worse.
                                     * The realistic build skew in this tree is
                                     * a STALE 86Box (it is built by a separate
                                     * cmake step and routinely lags), which
                                     * writes the 24 B block — a payload our
                                     * reader handles exactly right.  A version
                                     * gate would turn that into a skipped
                                     * module: no VGA state at all, and a
                                     * chimera that is harder to read than the
                                     * honest "accel absent" flag.
                                     * v6->v7: payload is now LAYERED — 86Box's
                                     * architectural register core in front, our
                                     * raw struct head demoted to a trailing
                                     * 'VOSA' appendix.  The core is what makes
                                     * the two axes able to read each other
                                     * (M4-b); the appendix is what keeps a
                                     * same-axis load exactly as lossless as v6.
                                     * ★86Box declares 7 for the same core.
                                     * v5->v6: vs.cirrus.hwc_addr removed — the
                                     * hardware-cursor pattern address is mode-
                                     * dependent and is answered at draw time
                                     * (cirrus_hwc_addr, §hwc-base), so storing
                                     * it was a second, stale truth.  Dropping
                                     * the field moves every later offset.
                                     * v4->v5: the legacy S3 Enhanced Commands
                                     * register file joined vs.s3, which moves
                                     * every field after it in the serialized
                                     * head.  A v4 image would land its bytes
                                     * at the wrong offsets.
                                     * v3->v4: the LEGACY (S3 / no-card) store
                                     * moved into the same plane-interleaved
                                     * array — v3 images have its planes 64 KB
                                     * apart, so the same refusal applies for the
                                     * same reason as below.
                                     * v1->v2: gd54xx_t folded into the head
                                     * (Cirrus 86Box-model rewrite).
                                     * v2->v3: VRAM CONTENTS changed meaning —
                                     * text / chain-4 / Mode X now live in the
                                     * plane-interleaved store like every other
                                     * mode (§one-representation).  The bytes in
                                     * a v2 image are laid out the old way, so
                                     * restoring one would put a correct-looking
                                     * buffer under a reader that addresses it
                                     * differently.  The generic TLV check
                                     * rejects older versions outright
                                     * (EFI_INCOMPATIBLE_VERSION), which is the
                                     * outcome we want: a clear refusal beats a
                                     * silently wrong screen. */
    .size         = vga_snap_size_fn,
    .estimate     = vga_snap_estimate_fn,
    .fingerprint  = NULL,
    .save_stream  = vga_snap_save_stream,
    .load_stream  = vga_snap_load_stream,
};
