/*
 * vga_raster.h — scanline scan-out (DESIGN-VGA-RASTER.md).
 *
 * The guest picture is produced the way the card produces it: a CRTC walk
 * over scanlines in TIME.  A band timer (VGA_RASTER_BANDS per frame) wakes
 * the render worker; it steps the svga_poll state machine (vc / row scan /
 * split / dispon) over every line whose instant has passed and draws each
 * such line from the VRAM and the continuously-sampled registers AS THEY
 * ARE NOW — a late worker shows the picture the card would have shown that
 * much later, never a frame that could not exist.
 *
 * §edge-latch — the two registers the card SAMPLES AT AN EDGE (start address
 * at vc == vsyncstart, pel pan at vc == vtotal) are the one place a late
 * worker would go wrong: sampling them late captures the guest's write that
 * came right after the retrace it saw.  So their writes carry a timestamp
 * (vga_raster_note_sa / _pan, on the vCPU), and the walk takes «the value as
 * of the edge's instant».  That is faithful because the hardware itself
 * samples them at that instant; continuous registers (DAC, masks, pitch) and
 * VRAM are read live, together, so a line never mixes two moments.
 *
 * This is the only scan-out (2026-09-19, user: 「KVM_VGA_RASTER=1 이 정본」).
 * The frame-at-once vga_render and its two-latch scroll machinery are in git
 * history (≤ 24fda980) if ever needed for a comparison.
 */
#pragma once
#include "vm.h"
#include "render/surface.h"   /* surface_t — §band-snap */

/* Band pacing: the render timer fires this many times per frame on the raster
 * path, and each tick draws the lines the beam has finished since the last one
 * (DESIGN-VGA-RASTER §2-e).
 * ★§one-band (2026-12-05 사용자 결정) — the default is ONE tick per frame: the walk draws the whole
 *   frame at the top of the next one.  What makes that safe: §retrace-freeze copies the frame's VRAM
 *   the instant the guest sees the retrace (standard VGA arms too — §frz-std), and the edge rings
 *   answer «as of the line's instant» a frame back (EL_N 256 — §edge-over).  Checked by eye: Keen1 ·
 *   SR (COMAN) · BM98 · 대항해시대4pk.  Fast Forward ×N draws one frame in N (turbo_skip_frame).
 *   VGA_RASTER_BANDS (32) stays for §band-snap (BAND_SNAP=1).  RASTER_BANDS=<n> pins any rate (측정용). */
#define VGA_RASTER_BANDS      32u
#define VGA_RASTER_BANDS_BASE 1u
UINT32 vga_raster_bands(void);          /* the current rate; RASTER_BANDS=<n> (1..256) pins it for every mode — 측정용 */
UINT64 vga_render_period_us(void);

/* §band-snap — a row shows VRAM «as of the guest instant of its band», not
 * as of whenever the walk thread gets to it.  The render timer's EDGE (run by the
 * vCPU at its own ledger time under JIT_PACE=4 — timer_vcpu_fire_due) fixes the
 * geometry of the rows the beam has finished and copies their bytes; the walk
 * draws those rows from the record (a row is copied within ± half a band of its
 * beam instant).  Rows without a record (other arms, a frame
 * the vCPU did not see, a resync) are drawn live as before and counted.
 * ★§band-snap-off (2026-12-02): OFF by default — BAND_SNAP=1 turns it on.  Design: DESIGN-VGA-RASTER §2-j. */
#define VGA_SNAP_GEOM_BYTES 64u
void    vga_band_snap_edge(void *arg);                                    /* vCPU (timer edge) */
BOOLEAN band_snap_knob(void);                                     /* BAND_SNAP=1 — 엣지는 그때만 등록한다 (vga_device.c) */
BOOLEAN vga_s3_snap_geom(void *out, UINT32 ma_latch, const UINT32 *str_latch);   /* vbe_render.c (str_latch NULL = live) */
BOOLEAN vga_s3_snap_row(const void *geom, UINT32 gy, UINT32 *start, UINT32 *bytes, UINT32 *mask);
void    vga_s3_snap_dims(const void *geom, UINT32 *w, UINT32 *h);
void    vga_s3_raster_line_snap(surface_t *dst, UINT32 gy, const void *geom, const UINT8 *mem);
BOOLEAN vga_raster_arm_is_s3_flat(void);                                  /* vga_render_gfx.c */

/* §edge-latch — the state the card SAMPLES AT AN EDGE (86Box svga_poll):
 *   at vc == vsyncstart : start address (memaddr_latch), text cursor address
 *   at vc == vtotal     : pel pan (scrollcache), HW cursor (Cirrus / S3),
 *                         Cirrus video overlay window
 * The vCPU notes each write with the register's new EFFECTIVE value; the walk
 * takes «the value as of the edge's instant».  Consumers on the raster thread
 * ask vga_raster_edge(); off it they read live (legacy path). */
typedef enum {
    VGA_EDGE_SA = 0,        /* UINT32 — cirrus_start_latch()                  vsync */
    VGA_EDGE_CURSOR,        /* UINT32 — vga_cursor_addr()                     vsync */
    VGA_EDGE_PAN,           /* UINT8  — AR13 & 0x0F                           top   */
    VGA_EDGE_CL_HWC,        /* vga_edge_cl_hwc_t                              top   */
    VGA_EDGE_CL_OVL,        /* UINT8[16] — CRTC 0x30..0x3F raw                top   */
    VGA_EDGE_S3_HWC,        /* vga_edge_s3_hwc_t                              top   */
    VGA_EDGE_BLANK,         /* UINT8  — display off (§blank-line)     every line   */
    VGA_EDGE_S3_STR_SA,     /* UINT32 — ViRGE streams primary base (MM81CC b0 ? 81C4 : 81C0)  vsync */
    VGA_EDGE_COUNT
} vga_edge_t;
typedef struct { UINT16 x, y; UINT8 ena, xsize; UINT32 addr; } vga_edge_cl_hwc_t;
typedef struct { UINT8 ena, xoff, yoff, pad; UINT16 x, y; UINT32 addr, fg, bg; } vga_edge_s3_hwc_t;
#define VGA_EDGE_MAX_BYTES 32u

void    vga_raster_note_edge(vga_edge_t id, const void *payload, UINT32 len);   /* vCPU */
BOOLEAN vga_raster_edge(vga_edge_t id, void *out, UINT32 len);                  /* raster thread */
/* convenience noters (vga_regs.c) */
void vga_raster_note_sa(UINT32 start_address);
void vga_raster_note_pan(UINT8 pan);
void vga_raster_note_cl_hwc(void);
void vga_raster_note_blank(void);      /* after any SR01 / CR17 / AR-index write */
BOOLEAN vga_display_blanked(void);      /* the rule, live (86Box svga_recalctimings) */
UINT32 vga_cursor_addr(void);

/* Snapshot restore / reset: the CRTC walk restarts from the next tick. */
void vga_raster_request_resync(void);

/* The render-timer callback body when the raster path is on (called from
 * vga_render's slot with the grid's scheduled time). */
void vga_raster_tick(UINT64 sched);

/* Always-on self-check, one line (DESIGN-VGA-RASTER §2-g). */
void vga_raster_report(void);

/* §retrace-freeze — the guest saw the vertical retrace (0x3DA): on the card the
 * beam finished the display before that instant, so nothing the guest writes
 * after it can reach this frame.  Our walk draws a band late (up to ~1 ms) from
 * live VRAM, so a game that flips at the retrace and then overwrites the buffer
 * that was on screen (DH4PK: full-screen BitBLT into it, 10-31) had its bottom
 * rows drawn from the overwritten bytes.  At the guest's first retrace read the
 * vCPU copies the bytes of the rows the walk has not drawn yet; the walk draws
 * those rows from the copy. */
void vga_raster_retrace_seen(void);                 /* vCPU — 0x3DA read at or after the start of vsync (once a frame takes effect) */
extern __thread const UINT8 *t_vga_scan_mem;        /* raster thread: rows read from here when set */
#define VGA_SCAN_MEM() (t_vga_scan_mem ? t_vga_scan_mem : (const UINT8 *)vs.memory)

