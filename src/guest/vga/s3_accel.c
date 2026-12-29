/*
 * s3_accel.c — legacy S3 "Enhanced Commands" engine (8514/A register file).
 *
 * The register file at I/O 0x*2E8 that every S3 from the 86C911 to the Trio64
 * carries.  It is NOT the ViRGE's MMIO S3D blitter (vbe.c `S3D_CMD_*`, vs.s3.d)
 * — that is a later, separate file, and the two live on the same die.
 *
 * Why this exists: the shipping Trio64 VBIOS clears the screen on every VESA
 * mode set by programming a rectangle fill HERE, not with the CPU.  With the
 * ports undecoded those writes went nowhere and each VESA mode started on top
 * of whatever the previous case had left in VRAM — measured, one line per port,
 * with IOUNCLAIMED=1 (project_s3_vbios_clears_via_legacy_engine):
 *
 *     w1 4ae8 <- 10     ADVFUNC_CNTL      w2 a6e8 <- 0000  FRGD_COLOR
 *     w2 82e8 <- 0000   CUR_Y             w2 aae8 <- ffff  WRT_MASK
 *     w2 86e8 <- 0000   CUR_X             w2 bae8 <- 0027  FRGD_MIX
 *     w2 96e8 <- 0fff   MAJ_AXIS_PCNT     w2 bee8 <- 1000  MULTIFUNC_CNTL
 *     w2 9ae8 <- 40b3   CMD = rectangle fill
 *
 * Reference: 86Box tools/86box/src/src/video/vid_s3.c — s3_accel_out /
 * s3_accel_out_fifo (register file), s3_accel_in (read-back), s3_accel_start
 * (the drawing engine).  Structure and naming follow that file so the two can
 * be diffed; where a branch is unreachable on this chip it is dropped and the
 * reason is stated rather than carried as dead code.
 *
 * §chip scope.  We are a Trio64, i.e. 86Box `chip >= S3_VISION964` and
 * `chip >= S3_TRIO64`.  Three families of branches in the reference therefore
 * collapse and are NOT ported:
 *   · `color_16bit` / `b2e8_pix` / `minus` / `*_actual[]` — 86C911/924/805
 *     15-16bpp quirks (`chip <= S3_86C805I`), dead here.
 *   · `s3_cpu_dest()` — always 0 from the Vision964 up, so the CPU-reads-VRAM
 *     direction of the image transfer does not exist; `s3_cpu_src()` reduces
 *     to `cmd & 0x100`.
 *   · the FIFO thread — 86Box runs the engine on its own thread and the status
 *     port reports queue depth.  We execute synchronously on the I/O thread, so
 *     `s3_wait_fifo_idle` is a no-op and the queue always reads empty.  That is
 *     the `s3_enable_fifo(s3) == 0` side of every branch in the reference.
 *
 * §what is here.  All eight Trio64 commands: short-stroke vectors (0), line
 * (1), rectangle fill (2), polygon fill solid (3), BitBlt (6), pattern fill
 * (7), polyline (9), polygon fill patterned (11).  Command 14 (ROPBlt) is a
 * Vision868/968 addition and does not exist on this part.
 *
 * §cost.  The VBIOS clear is a 4096x4096 rectangle — 16.77 million pixel
 * writes, measured (§accdbg px counter: 2,901,749,933 writes over the 173
 * clears of one vgafuzz-trio64 run).  We execute it synchronously on the I/O
 * thread where 86Box hands it to a FIFO worker, so a VESA mode set stalls the
 * guest for the whole fill.  That is NOT a fidelity problem and needs no
 * fast path: a real Trio64 draws about one pixel per clock at ~60 MHz, so the
 * same rectangle costs the hardware ~0.28 s.  We are faster than the part we
 * are emulating.
 *
 * §what is NOT here.  The drawing engine only.  The same register file is also
 * reachable as memory through the two MMIO windows — that is §mmio-alias at
 * the bottom of this file, and it is what a Trio64 Windows driver actually
 * uses; vbe.c routes the window here when the card is a Trio64 and to the
 * ViRGE S3D blitter when it is not.
 */

#include "guest/vga/s3_accel.h"
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_device.h"
#include "guest/ioport.h"
#include "tools/serial.h"
#include "tools/gtime.h"   /* §s3-cmd-log — guest_now */
#include <stdlib.h>
#include "tools/debug/debug_printf.h"
void s3v_vsync_observe(void);   /* vbe.c §vsync-lazy */

#define A (&vs.s3.accel)

void vga_vint_update(void);   /* vbe.c — the INTA# pin */
void vbe_lfb_reeval(void);    /* vbe.c — §lfb-gate */

/* §t64-pat — PAT_Y (EAE8) / PAT_X (EAEA): the upper-left corner of the 8x8
 * pattern the pattern polygon / trapezoid fills tile from (DB014-B 12597-12640,
 * 11950-11959).  86Box treats the ports as Vision868 colour-pattern registers
 * and the Trio64 polygon as tiling from the last PatBLT.  Host-only (vs is a
 * raw snapshot head). */
static UINT16 g_pat_y, g_pat_x;
/* §t64-trap — 8EEA is X2 for polygons / 4-point trapezoids but the DIAGONAL
 * step of edge 2 for a Bresenham trapezoid (ALT_STEP2 high word, 2*(MIN-MAX),
 * DB014-B 6627-6629): a signed 14-bit value where A->x2 keeps 12 bits. */
static INT16  g_diag2;

/* §accdbg latch — see s3_accel.h.  Filled at every command trigger, printed at
 * frame capture so the numbers belong to the case that produced the image. */
static struct {
    UINT32 triggers;      /* commands accepted since boot                    */
    UINT32 dropped;       /* commands refused because CR40 bit 0 was clear   */
    UINT32 px;            /* pixels actually written                         */
    UINT16 cmd;
    UINT16 cur_x, cur_y, maj_axis, height;
    UINT32 frgd, wrt_mask, dest0;
    UINT16 width;
    UINT8  bpp, frgd_mix, bkgd_mix;
} g_accdbg;

/* ================================================================== */
/* Geometry the engine draws into                                      */
/* ================================================================== */

/* Destination pixel format.  86Box latches this into s3->bpp on the CR50
 * write; reading CR50 here is the same function of the same register and
 * cannot go stale against it. */
static int s3a_bpp(void)
{
    return (vs.s3.crtc[0x50] >> 4) & 3;      /* 0=8 1=16 2=24 3=32 bpp */
}

static int s3a_x_mul(void)
{
    return s3a_bpp() + 1;                    /* bytes per pixel */
}

/* Destination stride in PIXELS (86Box s3->width, set in s3_recalctimings).
 * Two encodings of CR50 leave it alone in the reference, so it is state, not
 * a pure function — hence the stored field with a "no change" default.
 *
 * ★KNOWN DEVIATION, stated rather than hidden: the reference latches width in
 * recalctimings, i.e. at the last CRTC change, while we recompute it when a
 * command runs.  They differ only if the guest moves CR50/CR31 between the
 * mode-set and the blit.  The VBIOS clear is unaffected (it covers the whole
 * card at any stride); a driver that did that would diverge, and the fix then
 * is a latch on the mode-set path, not more arithmetic here.
 *
 * `enhanced_8bpp_modes` in the reference is
 *   (crtc[0x3a] & 0x10) && !svga->lowres,  lowres = (attr10 & 0x40) && !(crtc[0x3a] & 0x10)
 * whose second factor is 1 exactly when the first is, so it reduces to
 * CR3A bit 4. */
static void s3a_recalc_width(void)
{
    const BOOLEAN enhanced_8bpp = (vs.s3.crtc[0x3a] & 0x10) != 0;

    switch (vs.s3.crtc[0x50] & 0xc1) {
    case 0x00: A->width = (vs.s3.crtc[0x31] & 0x02) ? 2048 : 1024; break;
    case 0x01: A->width = 1152; break;
    case 0x40: A->width = 640;  break;
    case 0x80: A->width = ((A->advfunc_cntl & 0x04) && !enhanced_8bpp) ? 1600 : 800; break;
    case 0x81: A->width = 1600; break;
    case 0xc0: A->width = 1280; break;
    default:   break;                        /* 0x41 / 0xc1: unchanged */
    }
    if (!A->width) A->width = 1024;          /* 86Box s3_init default */
}

/* ================================================================== */
/* VRAM access (86Box READ / WRITE macros)                             */
/* ================================================================== */

/* Note there is no dword_remap here: the legacy engine addresses VRAM
 * linearly, exactly as the reference's READ/WRITE do.  Our store has been one
 * linear array since 24543b9, so this needs no translation either. */
static UINT32 s3a_read_px(UINT32 addr)
{
    const UINT8 *m = vs.memory;
    UINT32 mask;
    if (!m || !vs.memsize) return 0;
    mask = vs.memsize - 1;
    switch (s3a_bpp()) {
    case 0:  return m[addr & mask];
    case 1:  return (UINT32)m[addr & mask] | ((UINT32)m[(addr + 1) & mask] << 8);
    case 2:  return (UINT32)m[addr & mask] | ((UINT32)m[(addr + 1) & mask] << 8)
                  | ((UINT32)m[(addr + 2) & mask] << 16);
    default: return (UINT32)m[addr & mask] | ((UINT32)m[(addr + 1) & mask] << 8)
                  | ((UINT32)m[(addr + 2) & mask] << 16)
                  | ((UINT32)m[(addr + 3) & mask] << 24);
    }
}

static void s3a_write_px(UINT32 addr, UINT32 dat)
{
    UINT8 *m = vs.memory;
    UINT32 mask;
    int bpp = s3a_bpp();
    if (!m || !vs.memsize) return;
    mask = vs.memsize - 1;
    m[addr & mask] = (UINT8)dat;
    if (bpp >= 1) m[(addr + 1) & mask] = (UINT8)(dat >> 8);
    if (bpp >= 2) m[(addr + 2) & mask] = (UINT8)(dat >> 16);
    /* bpp 2 is 24-bit: the fourth byte belongs to the next pixel and the
     * reference preserves it (it read-modify-writes a dword).  Only bpp 3
     * writes it. */
    if (bpp >= 3) m[(addr + 3) & mask] = (UINT8)(dat >> 24);
    g_accdbg.px++;
}

/* The 16 binary mixes (86Box MIX_READ).  `sel` is the low nibble of whichever
 * of frgd_mix / bkgd_mix the mix bit selected. */
static UINT32 s3a_mix(UINT8 sel, UINT32 src_dat, UINT32 dest_dat)
{
    switch (sel & 0x0f) {
    case 0x0: return ~dest_dat;
    case 0x1: return 0;
    case 0x2: return ~0u;
    case 0x3: return dest_dat;
    case 0x4: return ~src_dat;
    case 0x5: return src_dat ^ dest_dat;
    case 0x6: return ~(src_dat ^ dest_dat);
    case 0x7: return src_dat;
    case 0x8: return ~(src_dat & dest_dat);
    case 0x9: return ~src_dat | dest_dat;
    case 0xa: return src_dat | ~dest_dat;
    case 0xb: return src_dat | dest_dat;
    case 0xc: return src_dat & dest_dat;
    case 0xd: return src_dat & ~dest_dat;
    case 0xe: return ~src_dat & dest_dat;
    default:  return ~(src_dat | dest_dat);
    }
}

/* The whole of 86Box's MIX macro: read the destination, mix, then let the
 * write mask decide which bits of the result actually replace it. */
static UINT32 s3a_blend(UINT32 addr, UINT32 src_dat, UINT8 mix_sel, UINT32 wrt_mask)
{
    UINT32 dest_dat = s3a_read_px(addr);
    UINT32 old      = dest_dat;
    dest_dat = s3a_mix(mix_sel, src_dat, dest_dat);
    return (dest_dat & wrt_mask) | (old & ~wrt_mask);
}

/* Colour compare — the gate every command puts around its write.  Enabled by
 * multifunc[0xe] bit 8; bit 7 picks "draw only where equal" over the default
 * "draw only where different". */
static BOOLEAN s3a_compare_ok(UINT32 src_dat, UINT32 compare)
{
    if (!(A->multifunc[0xe] & 0x100)) return TRUE;
    return (A->multifunc[0xe] & 0x80) ? (src_dat == compare) : (src_dat != compare);
}

/* CPU supplies the image data (86Box s3_cpu_src, reduced for chip >= 964). */
static BOOLEAN s3a_cpu_src(void)
{
    return (A->cmd & 0x100) != 0;
}

static INT32 s3a_abs(INT32 v) { return v < 0 ? -v : v; }

/* Recompute the two polygon edge slopes whenever their endpoint registers
 * moved (86Box polygon_setup).  The x accumulators carry 20 fraction bits. */
static void s3a_polygon_setup(void)
{
    if (A->point_1_updated) {
        INT32 start_x = A->poly_cx;
        INT32 start_y = A->poly_cy;
        INT32 end_x   = (INT32)A->destx_distp << 20;
        INT32 end_y   = A->desty_axstp;

        A->poly_dx1 = (end_y - start_y) ? (end_x - start_x) / (end_y - start_y) : 0;
        A->point_1_updated = 0;
        if (end_y == A->poly_cy) {
            A->poly_cx = end_x;
            A->poly_x  = end_x >> 20;
        }
    }
    if (A->point_2_updated) {
        INT32 start_x = A->poly_cx2;
        INT32 start_y = A->poly_cy2;
        INT32 end_x   = (INT32)A->x2 << 20;
        INT32 end_y   = A->desty_axstp2;

        A->poly_dx2 = (end_y - start_y) ? (end_x - start_x) / (end_y - start_y) : 0;
        A->point_2_updated = 0;
        /* Not a typo: the reference compares against poly_cy, not poly_cy2. */
        if (end_y == A->poly_cy)
            A->poly_cx2 = end_x;
    }
}

/* §t64-trap — a 4-point trapezoid is the polygon fill with both edges starting
 * on the top line and ending on the bottom one: «The y coordinates for line 2
 * (y3 and y4) are not required» (DB014-B 6533-6535), so edge 2 is taken from
 * CUR_X2 → X2 over edge 1's rows. */
static void s3a_trap4_setup(void)
{
    INT32 dy = (INT32)A->desty_axstp - (INT32)A->poly_cy;
    A->poly_cy2 = A->poly_cy;
    A->poly_cx2 = (INT32)A->cur_x2 << 20;
    A->poly_dx2 = dy ? ((((INT32)A->x2 << 20) - A->poly_cx2) / dy) : 0;
    A->point_2_updated = 0;
}

/* §t64-trap — one Bresenham-parameter edge (DB014-B 6594-6651): the start,
 * MAX-1, the axial (2*MIN) and diagonal (2*(MIN-MAX)) steps, the error term and
 * the drawing direction (CMD / CMD2 bits 7-5: b7 +Y, b6 Y major, b5 +X; 11985-
 * 11996).  Each pixel steps the major axis; err >= 0 also steps the minor axis
 * and adds the diagonal step, otherwise the axial one. */
typedef struct { INT32 x, y, err, left, axial, diag; UINT8 dir; } s3a_edge_t;

/* The x extent the edge covers on row `y` (consumes those pixels).  FALSE when
 * the edge has no pixel there — the trapezoid ends. */
static BOOLEAN s3a_edge_row(s3a_edge_t *e, INT32 y, INT32 *xmin, INT32 *xmax)
{
    BOOLEAN any = FALSE;
    while (e->left > 0 && e->y == y) {
        if (!any || e->x < *xmin) *xmin = e->x;
        if (!any || e->x > *xmax) *xmax = e->x;
        any = TRUE;
        e->left--;
        if (e->dir & 0x40) {                     /* Y major */
            e->y += (e->dir & 0x80) ? 1 : -1;
            if (e->err >= 0) { e->x += (e->dir & 0x20) ? 1 : -1; e->err += e->diag; }
            else               e->err += e->axial;
        } else {                                 /* X major */
            e->x += (e->dir & 0x20) ? 1 : -1;
            if (e->err >= 0) { e->y += (e->dir & 0x80) ? 1 : -1; e->err += e->diag; }
            else               e->err += e->axial;
        }
    }
    return any;
}

/* ================================================================== */
/* The drawing engine (86Box s3_accel_start)                           */
/* ================================================================== */

/* §s3-fast — the two commands a Win9x scroll is made of, row by row instead of pixel by pixel, ONLY where
 * the bytes come out the same as the walk below (2026-11-09: Win98 Explorer smooth scroll on Trio64 spent
 * ~36 % of the busy vCPU in s3a_read_px / s3a_start / s3a_write_px / s3a_mix — one BitBlt c0f3 of
 * 698×~500 and one rectangle fill 40f3 per step).  Same rule as Cirrus §pat-fast: any doubt → the walk.
 *   Common conditions: a fresh trigger · DRAW YES (CMD b4) · +X and +Y (CMD b5, b7) · no colour compare
 *   (MULT_MISC b8) · no external clipping (b5) · the write mask covers the whole pixel · nothing wraps
 *   (the 12-bit x counters, the VRAM mask).
 *   BitBlt: the straight-copy loop's own conditions (source = display memory, mix 7 both, PIX_CNTL not
 *     VRAM-mask) · per row one memmove — equal to the forward pixel walk unless the destination starts
 *     inside the source span AFTER it (the walk smears there; memmove would not) → walk.
 *   Rectangle fill: not CPU-fed, PIX_CNTL not VRAM-mask, FRGD source 0/1 (a colour), FRGD mix 7.  The
 *     trigger's mix data is all ones, so every pixel takes FRGD.
 *   End state = what the walk leaves (CUR / DEST / counters).
 *   S3_FAST=0 → always the walk · S3_FAST_CHK=1 → run both on a VRAM copy and report any byte that differs. */
static int s3a_fast_mode = -1;     /* 0 off · 1 on · 2 on + check */
static BOOLEAN s3a_fast_rows(int cmd, UINT32 srcbase, UINT32 dstbase, int x_mul, int bpp, UINT32 wrt_mask,
                             UINT32 frgd_color, UINT32 bkgd_color, int frgd_mix,
                             int clip_l, int clip_r, int clip_t, int clip_b, BOOLEAN ext_clip, int vram_mask)
{
    static const UINT32 full[4] = { 0xffu, 0xffffu, 0xffffffu, 0xffffffffu };
    UINT8 *m = vs.memory;
    if (!m || !vs.memsize) return FALSE;
    /* +Y always for the fill; the BitBlt also takes -Y (§s3-fast-up: rows bottom-up, each row still +X) */
    const BOOLEAN yneg = cmd == 6 && !(A->cmd & 0x80);
    if ((A->cmd & 0x30) != 0x30 || (!yneg && !(A->cmd & 0x80)) || ext_clip || vram_mask || (A->multifunc[0xe] & 0x100)) return FALSE;
    if ((wrt_mask & full[bpp]) != full[bpp]) return FALSE;
    INT32 w  = (A->maj_axis_pcnt & 0xfff) + 1;
    INT32 h  = (A->multifunc[0] & 0xfff) + 1;
    INT32 x0 = (cmd == 6) ? (A->destx_distp & 0xfff) : (A->cur_x & 0xfff);
    INT32 y0 = (cmd == 6) ? (A->desty_axstp & 0xfff) : (A->cur_y & 0xfff);
    INT32 sx0 = A->cur_x & 0xfff, sy0 = A->cur_y & 0xfff;
    if (x0 + w - 1 > 0xfff) return FALSE;
    if (cmd == 2 && y0 + h - 1 > 0xfff) return FALSE;            /* the fill masks cy */
    if (yneg && (y0 - h + 1 < 0 || sy0 - h + 1 < 0)) return FALSE;   /* -Y: no row above 0 */
    const INT32 ystep = yneg ? -1 : 1;
    const INT32 ylast = yneg ? y0 : y0 + h - 1, sylast = yneg ? sy0 : sy0 + h - 1;   /* the lowest rows touched */
    UINT64 stride = (UINT64)A->width * (UINT64)x_mul;
    UINT64 rowb = (UINT64)w * (UINT64)x_mul;
    UINT64 d_end = dstbase + (UINT64)ylast * stride + (UINT64)x0 * x_mul + rowb;
    if (d_end > vs.memsize) return FALSE;
    UINT32 color = 0;
    if (cmd == 6) {
        UINT64 s_end = srcbase + (UINT64)sylast * stride + (UINT64)sx0 * x_mul + rowb;
        if (s_end > vs.memsize) return FALSE;
        INT64 delta = (INT64)(srcbase + (UINT64)sy0 * stride + (UINT64)sx0 * x_mul)
                    - (INT64)(dstbase + (UINT64)y0 * stride + (UINT64)x0 * x_mul);
        if (delta < 0 && (UINT64)(-delta) < rowb) return FALSE;  /* the walk smears forward */
    } else {
        if (A->cmd & 0x100) return FALSE;                        /* CPU-fed */
        if (frgd_mix > 1 || (A->frgd_mix & 0x0f) != 7) return FALSE;
        color = frgd_mix ? frgd_color : bkgd_color;
    }
    /* the clipped span, the same for every row (x is not masked on the way: x0 + w - 1 <= 0xfff) */
    INT32 lo = x0 > clip_l ? x0 : clip_l, hi = x0 + w - 1 < clip_r ? x0 + w - 1 : clip_r;
    UINT8 rowbuf[4096 * 4];
    if (cmd == 2 && hi >= lo) {
        for (INT32 i = 0; i < hi - lo + 1; i++)
            for (int k = 0; k < x_mul; k++) rowbuf[i * x_mul + k] = (UINT8)(color >> (8 * k));
    }
    UINT64 px = 0;
    for (INT32 r = 0; r < h; r++) {
        INT32 y = y0 + r * ystep;
        if (y < clip_t || y > clip_b || hi < lo) continue;
        UINT8 *d = m + dstbase + (UINT64)y * stride + (UINT64)lo * x_mul;
        UINT64 n = (UINT64)(hi - lo + 1) * x_mul;
        if (cmd == 6) memmove(d, m + srcbase + (UINT64)(sy0 + r * ystep) * stride + (UINT64)(sx0 + lo - x0) * x_mul, n);
        else          memcpy(d, rowbuf, n);
        px += (UINT64)(hi - lo + 1);
    }
    g_accdbg.px += (UINT32)px;
    /* the walk's end state */
    A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);
    A->sy = -1;
    if (cmd == 6) {
        A->cx = (INT16)sx0; A->cy = (INT16)(sy0 + h * ystep);
        A->dx = (INT16)x0;  A->dy = (INT16)(y0 + h * ystep);
        A->src  = srcbase + (UINT32)A->cy * A->width * x_mul;
        A->dest = dstbase + (UINT32)A->dy * A->width * x_mul;
        A->destx_distp = A->dx;
        A->desty_axstp = A->dy;
    } else {
        A->cx = (INT16)x0; A->cy = (INT16)((y0 + h) & 0xfff);
        A->dest = dstbase + (UINT32)A->cy * A->width * x_mul;
        A->cur_x = (UINT16)A->cx;
        A->cur_y = (UINT16)A->cy;
    }
    return TRUE;
}

/* count == -1 : fresh trigger (a CMD write).  Latch the origin and run to
 *               completion, unless the source is CPU data, in which case
 *               return and let each image-transfer write feed us.
 * count >  0  : units of CPU image data arriving through 0xE2E8. */
static BOOLEAN s3a_fast_used;      /* §s3-fast — the last trigger took a fast path */
static BOOLEAN s3a_fast_on;
static void s3a_start_engine(INT32 count, int cpu_input, UINT32 mix_dat, UINT32 cpu_dat)
{
    /* §force-busy (vga_state.h) — 정본 조건 그대로:
     *   (cmd & 0x100) && (cpu_src || cpu_dest) && (!cpu_input || fifo 꺼짐)
     * Trio64 는 fifo 가 늘 켜져 있으므로 뒤 절은 !cpu_input 만 남는다. */
    if ((A->cmd & 0x100) && s3a_cpu_src() && !cpu_input)
        A->force_busy = 1;

    UINT32 src_dat = 0;
    int    frgd_mix, bkgd_mix;
    int    clip_t = A->multifunc[1] & 0xfff;
    int    clip_l = A->multifunc[2] & 0xfff;
    /* MULT_MISC b5 EXT CLIP: «only pixels outside the clipping rectangle are
     * drawn» (DB014-B 12487-12489) — every command, not only rectangles
     * (t64res extclip_line / extclip_blt). */
    const BOOLEAN ext_clip = (A->multifunc[0xe] & 0x20) != 0;
#define S3A_CLIP(x, y) ((((x) >= clip_l) && ((x) <= clip_r) && \
                         ((y) >= clip_t) && ((y) <= clip_b)) != ext_clip)
    int    clip_b = A->multifunc[3] & 0xfff;
    int    clip_r = A->multifunc[4] & 0xfff;
    int    vram_mask = (A->multifunc[0xa] & 0xc0) == 0xc0;
    UINT32 mix_mask = 0;
    UINT32 compare  = A->color_cmp;
    UINT32 rd_mask  = A->rd_mask;
    UINT32 wrt_mask = A->wrt_mask;
    UINT32 frgd_color = A->frgd_color;
    UINT32 bkgd_color = A->bkgd_color;
    int    cmd = A->cmd >> 13;
    UINT32 srcbase, dstbase;
    int    bpp, x_mul;

    s3a_recalc_width();
    bpp   = s3a_bpp();
    x_mul = s3a_x_mul();

    frgd_mix = (A->frgd_mix >> 5) & 3;
    bkgd_mix = (A->bkgd_mix >> 5) & 3;

    /* Trio64 and up widen the command select to four bits with CMD bit 11. */
    if (A->cmd & (1u << 11))
        cmd |= 0x08;

    /* SRC-BASE / DST-BASE: multifunc[0xd] (3 bits each) wins over the two-bit
     * legacy field in multifunc[0xe] when non-zero.  1 MB segments of display
     * memory, i.e. BYTES (DB014-B; t64blt dstbase16/srcbase16).  86Box divides
     * by the pixel size because ITS dest is a pixel index scaled at the access;
     * ours is a byte address (× x_mul below), so the port's divide moved the
     * base to 1 MB / bytes-per-pixel. */
    srcbase = ((A->multifunc[0xd] >> 4) & 7) ? 0x100000u * ((A->multifunc[0xd] >> 4) & 7)
                                             : 0x100000u * ((A->multifunc[0xe] >> 2) & 3);
    dstbase = ((A->multifunc[0xd] >> 0) & 7) ? 0x100000u * ((A->multifunc[0xd] >> 0) & 7)
                                             : 0x100000u * ((A->multifunc[0xe] >> 0) & 3);

    if (!cpu_input)
        A->dat_count = 0;

    if (cpu_input) {
        if (((A->multifunc[0xa] & 0xc0) != 0x80) || !(A->cmd & 0x02)) {
            if (bpp == 3 && count == 2) {
                /* 32bpp takes two 16-bit port writes per pixel. */
                if (A->dat_count) {
                    cpu_dat = ((cpu_dat & 0xffff) << 16) | A->dat_buf;
                    count = 4;
                    A->dat_count = 0;
                } else {
                    A->dat_buf = cpu_dat & 0xffff;
                    A->dat_count = 1;
                }
            }
            if (bpp == 1)      count >>= 1;
            else if (bpp >= 2) count >>= 2;
        }
    }

    if (bpp == 0)      { rd_mask &= 0xff;   compare &= 0xff;   }
    else if (bpp == 1) { rd_mask &= 0xffff; compare &= 0xffff; }

    switch (A->cmd & 0x600) {
    case 0x000: mix_mask = 0x80; break;
    case 0x200: mix_mask = 0x8000; break;
    case 0x400: mix_mask = 0x80000000u; break;
    /* 0x600 is the Trio32/Trio64V+/Vision868/968 byte-wide form; a plain
     * Trio64 takes the dword form. */
    default:    mix_mask = 0x80000000u; break;
    }

    if (bpp == 2) {
        if (wrt_mask == 0xffff) wrt_mask = 0xffffff;
        if (rd_mask  == 0xffff) rd_mask  = 0xffffff;
    }

    if (!cpu_input) {
        g_accdbg.triggers++;
        g_accdbg.cmd      = A->cmd;
        g_accdbg.cur_x    = A->cur_x;
        g_accdbg.cur_y    = A->cur_y;
        g_accdbg.maj_axis = (UINT16)(A->maj_axis_pcnt & 0xfff);
        g_accdbg.height   = (UINT16)(A->multifunc[0] & 0xfff);
        g_accdbg.frgd     = frgd_color;
        g_accdbg.wrt_mask = wrt_mask;
        g_accdbg.dest0    = dstbase;
        g_accdbg.width    = A->width;
        g_accdbg.bpp      = (UINT8)bpp;
        g_accdbg.frgd_mix = A->frgd_mix;
        g_accdbg.bkgd_mix = A->bkgd_mix;
    }

    switch (cmd) {
    case 0: /* NOP — short-stroke vectors */
        /* Only the radial form draws; the reference has no non-radial arm
         * here at all, which is why a plain NOP is a plain no-op. */
        if (!A->ssv_state || !(A->cmd & 0x08))
            break;

        while (count-- && A->ssv_len >= 0) {
            if (S3A_CLIP(A->cx & 0xfff, A->cy & 0xfff)) {
                switch ((mix_dat & mix_mask) ? frgd_mix : bkgd_mix) {
                case 0:  src_dat = bkgd_color; break;
                case 1:  src_dat = frgd_color; break;
                case 2:  src_dat = cpu_dat;    break;
                default: src_dat = 0;          break;
                }
                if (s3a_compare_ok(src_dat, compare)) {
                    UINT32 a = ((UINT32)A->cy * A->width + (UINT32)A->cx) * x_mul;
                    UINT32 d = s3a_blend(a, src_dat,
                                         (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                         wrt_mask);
                    /* A vector can be a move rather than a draw (SSV bit 4);
                     * CMD b2 (LAST PIXEL OFF) skips its last pixel. */
                    if (A->ssv_draw && !(A->ssv_len == 0 && (A->cmd & 0x04)))
                        s3a_write_px(a, d);
                }
            }

            mix_dat <<= 1;
            mix_dat |= 1;
            cpu_dat >>= (bpp == 0) ? 8 : 16;

            if (!A->ssv_len) {
                A->cur_x = (UINT16)(A->cx & 0xfff);
                A->cur_y = (UINT16)(A->cy & 0xfff);
                break;
            }

            switch (A->ssv_dir & 0xe0) {
            case 0x00: A->cx++;            break;
            case 0x20: A->cx++; A->cy--;   break;
            case 0x40:          A->cy--;   break;
            case 0x60: A->cx--; A->cy--;   break;
            case 0x80: A->cx--;            break;
            case 0xa0: A->cx--; A->cy++;   break;
            case 0xc0:          A->cy++;   break;
            default:   A->cx++; A->cy++;   break;
            }
            A->ssv_len--;
            A->cx &= 0xfff;
            A->cy &= 0xfff;
        }
        break;

    case 1: /* Draw line */
        if (!cpu_input) {
            A->cx = (INT16)(A->cur_x & 0xfff);
            A->cy = (INT16)(A->cur_y & 0xfff);
            A->sy = A->maj_axis_pcnt;
            if (s3a_cpu_src())
                return;             /* wait for data from the CPU */
        }

        while (count-- && A->sy >= 0) {
            if (S3A_CLIP(A->cx & 0xfff, A->cy & 0xfff)) {
                UINT32 a  = ((UINT32)A->cy * A->width + (UINT32)A->cx) * x_mul;
                /* PIX_CNTL 11 — mask bit from the destination pixel (t64res
                 * pixcntl11_line; see the rectangle). */
                UINT32 md = vram_mask ? (((s3a_read_px(a) & rd_mask) == rd_mask) ? mix_mask : 0)
                                      : mix_dat;
                switch ((md & mix_mask) ? frgd_mix : bkgd_mix) {
                case 0:  src_dat = bkgd_color; break;
                case 1:  src_dat = frgd_color; break;
                case 2:  src_dat = cpu_dat;    break;
                default: src_dat = 0;          break;
                }
                if (s3a_compare_ok(src_dat, compare)) {
                    /* CMD b4 DRAW YES gates the line too (0 = move only), and
                     * b2 LAST PIXEL OFF drops its final pixel (DB014-B CMD;
                     * t64blt line_de0/line_lpo — 86Box writes unconditionally). */
                    if ((A->cmd & 0x10) && !(A->sy == 0 && (A->cmd & 0x04)))
                        s3a_write_px(a, s3a_blend(a, src_dat,
                                                  (md & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                                  wrt_mask));
                }
            }

            mix_dat <<= 1;
            mix_dat |= 1;
            cpu_dat >>= (bpp == 0) ? 8 : 16;

            if (!A->sy)
                break;

            if (A->cmd & 0x08) {        /* radial: one of eight directions */
                switch (A->cmd & 0xe0) {
                case 0x00: A->cx++;            break;
                case 0x20: A->cx++; A->cy--;   break;
                case 0x40:          A->cy--;   break;
                case 0x60: A->cx--; A->cy--;   break;
                case 0x80: A->cx--;            break;
                case 0xa0: A->cx--; A->cy++;   break;
                case 0xc0:          A->cy++;   break;
                default:   A->cx++; A->cy++;   break;
                }
            } else {                    /* Bresenham */
                if (A->cmd & 0x40) {    /* y is the major axis */
                    if (A->cmd & 0x80) A->cy++;
                    else               A->cy--;
                    if (A->err_term >= A->maj_axis_pcnt) {
                        A->err_term = (INT16)(A->err_term + A->destx_distp);
                        if (A->cmd & 0x20) A->cx++;
                        else               A->cx--;
                    } else
                        A->err_term = (INT16)(A->err_term + A->desty_axstp);
                } else {                /* x is the major axis */
                    if (A->cmd & 0x20) A->cx++;
                    else               A->cx--;
                    if (A->err_term >= A->maj_axis_pcnt) {
                        A->err_term = (INT16)(A->err_term + A->destx_distp);
                        if (A->cmd & 0x80) A->cy++;
                        else               A->cy--;
                    } else
                        A->err_term = (INT16)(A->err_term + A->desty_axstp);
                }
            }

            A->sy--;
            A->cx &= 0xfff;
            A->cy &= 0xfff;
        }
        A->cur_x = (UINT16)(A->cx & 0xfff);
        A->cur_y = (UINT16)(A->cy & 0xfff);
        break;

    case 2: /* Rectangle fill */
        if (!cpu_input) {           /* !cpu_input is the trigger to start */
            A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);
            A->sy = (INT16)(A->multifunc[0] & 0xfff);
            A->cx = (INT16)(A->cur_x & 0xfff);
            A->cy = (INT16)(A->cur_y & 0xfff);
            A->dest = dstbase + (UINT32)A->cy * A->width * x_mul;

            if (s3a_cpu_src()) {
                A->data_available = 0;
                return;             /* wait for data from the CPU */
            }
            if (s3a_fast_on && s3a_fast_rows(2, srcbase, dstbase, x_mul, bpp, wrt_mask, frgd_color, bkgd_color,
                                             frgd_mix, clip_l, clip_r, clip_t, clip_b, ext_clip, vram_mask)) {
                s3a_fast_used = TRUE;   /* §s3-fast */
                return;
            }
        }

        while (count-- && A->sy >= 0) {
            /* MULT_MISC b5 (external clipping): draw only OUTSIDE the scissors
             * (DB014-B; t64blt ext_clip).  86Box's inverted arm asks for cx both
             * below clip_l and above clip_r and can never be true. */
            BOOLEAN inside = (A->cx >= clip_l) && (A->cx <= clip_r) &&
                             (A->cy >= clip_t) && (A->cy <= clip_b);
            if ((A->multifunc[0xe] & 0x20) ? !inside : inside) {
                UINT32 a  = A->dest + (UINT32)A->cx * x_mul;
                /* PIX_CNTL 11: the mask bit is the current display bitmap — all
                 * read-enabled planes of the destination pixel 1 → FRGD (DB014-B
                 * 5346-5350; t64res pixcntl11_rect). */
                UINT32 md = vram_mask ? (((s3a_read_px(a) & rd_mask) == rd_mask) ? mix_mask : 0)
                                      : mix_dat;

                switch ((md & mix_mask) ? frgd_mix : bkgd_mix) {
                case 0:  src_dat = bkgd_color; break;
                case 1:  src_dat = frgd_color; break;
                case 2:  src_dat = cpu_dat;    break;
                default: src_dat = 0;          break;
                }

                if (s3a_compare_ok(src_dat, compare)) {
                    UINT32 d = s3a_blend(a, src_dat,
                                         (md & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                         wrt_mask);
                    /* CMD bit 4 is "draw yes": with it clear the engine walks
                     * the rectangle but writes nothing. */
                    if (A->cmd & 0x10)
                        s3a_write_px(a, d);
                }
            }

            mix_dat <<= 1;
            mix_dat |= 1;
            cpu_dat >>= (bpp == 0) ? 8 : 16;

            if (A->cmd & 0x20) A->cx++;
            else               A->cx--;
            A->cx &= 0xfff;

            A->sx--;
            if (A->sx < 0) {
                A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);
                if (A->cmd & 0x20) A->cx = (INT16)(A->cx - (A->sx + 1));
                else               A->cx = (INT16)(A->cx + (A->sx + 1));

                if (A->cmd & 0x80) A->cy++;
                else               A->cy--;
                A->cy &= 0xfff;
                A->dest = dstbase + (UINT32)A->cy * A->width * x_mul;

                A->sy--;
                /* The rectangle is done — CUR moves past it whether the data
                 * came from the CPU or not (t64blt img_cp32: the CPU-fed path
                 * returned per row before reaching this). */
                if (A->sy < 0) {
                    A->cur_x = (UINT16)A->cx;
                    A->cur_y = (UINT16)A->cy;
                    return;
                }
                if (cpu_input)
                    return;
            }
        }
        break;

    case 4:   /* 4-point trapezoid, solid (DB014-B 6489-6537) */
    case 3: { /* Polygon fill, solid */
        INT32 end_y1, end_y2;

        if (cmd == 4) s3a_trap4_setup();
        s3a_polygon_setup();
        if ((A->cmd & 0x100) && !cpu_input)
            return;                 /* wait for data from the CPU */

        end_y1 = A->desty_axstp;
        end_y2 = (cmd == 4) ? end_y1 : A->desty_axstp2;

        while ((A->poly_cy < end_y1) && (A->poly_cy2 < end_y2)) {
            INT32 y       = A->poly_cy;
            INT32 x_count = s3a_abs((A->poly_cx2 >> 20) - A->poly_x) + 1;

            A->dest = dstbase + (UINT32)y * A->width * x_mul;

            while (x_count-- && count--) {
                if (S3A_CLIP(A->poly_x & 0xfff, A->poly_cy & 0xfff)) {
                    /* The source select here is frgd_mix alone — a solid fill
                     * has no per-pixel mix data to consult. */
                    switch (frgd_mix) {
                    case 0:  src_dat = A->bkgd_color; break;
                    case 1:  src_dat = A->frgd_color; break;
                    case 2:  src_dat = cpu_dat;       break;
                    default: src_dat = 0;             break;
                    }
                    if (s3a_compare_ok(src_dat, compare)) {
                        UINT32 a = A->dest + (UINT32)A->poly_x * x_mul;
                        UINT32 d = s3a_blend(a, src_dat,
                                             (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                             wrt_mask);
                        if (A->cmd & 0x10)
                            s3a_write_px(a, d);
                    }
                }
                cpu_dat >>= (bpp == 0) ? 8 : 16;

                if (A->poly_x < (A->poly_cx2 >> 20)) A->poly_x++;
                else                                 A->poly_x--;
            }

            A->poly_cx  += A->poly_dx1;
            A->poly_cx2 += A->poly_dx2;
            A->poly_x    = A->poly_cx >> 20;
            A->poly_cy++;
            A->poly_cy2++;

            if (!count)
                break;
        }

        A->cur_x  = (UINT16)(A->poly_cx  & 0xfff);
        A->cur_y  = (UINT16)(A->poly_cy  & 0xfff);
        A->cur_x2 = (UINT16)(A->poly_cx2 & 0xfff);
        A->cur_y2 = (UINT16)(A->poly_cy2 & 0xfff);
        break;
    }

    case 6: /* BitBlt */
        if (!cpu_input) {           /* !cpu_input is the trigger to start */
            A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);
            A->sy = (INT16)(A->multifunc[0] & 0xfff);
            A->dx = (INT16)(A->destx_distp & 0xfff);
            A->dy = (INT16)(A->desty_axstp & 0xfff);
            A->cx = (INT16)(A->cur_x & 0xfff);
            A->cy = (INT16)(A->cur_y & 0xfff);

            A->src  = srcbase + (UINT32)A->cy * A->width * x_mul;
            A->dest = dstbase + (UINT32)A->dy * A->width * x_mul;
        }

        if ((A->cmd & 0x100) && !cpu_input)
            return;                 /* wait for data from the CPU */

        /* Screen-to-screen straight copy: source-as-is, no mix data, no
         * compare, forward in both axes.  The reference gives it its own
         * loop that ignores `count` and runs to completion — this is the
         * common case and the one worth not paying per-pixel branching for. */
        if (!cpu_input && (frgd_mix == 3) && !vram_mask &&
            !(A->multifunc[0xe] & 0x100) && ((A->cmd & 0xa0) == 0xa0) &&
            ((A->frgd_mix & 0x0f) == 7) && ((A->bkgd_mix & 0x0f) == 7)) {
            if (s3a_fast_on && s3a_fast_rows(6, srcbase, dstbase, x_mul, bpp, wrt_mask, frgd_color, bkgd_color,
                                             frgd_mix, clip_l, clip_r, clip_t, clip_b, ext_clip, vram_mask)) {
                s3a_fast_used = TRUE;   /* §s3-fast */
                return;
            }
            for (;;) {
                if (S3A_CLIP(A->dx, A->dy)) {
                    UINT32 sa = A->src  + (UINT32)A->cx * x_mul;
                    UINT32 da = A->dest + (UINT32)A->dx * x_mul;
                    UINT32 sd = s3a_read_px(sa);
                    UINT32 dd = s3a_read_px(da);
                    dd = (sd & wrt_mask) | (dd & ~wrt_mask);
                    if (A->cmd & 0x10)
                        s3a_write_px(da, dd);
                }

                A->cx++;
                A->dx++;
                A->sx--;
                A->dx &= 0xfff;

                if (A->sx < 0) {
                    A->cx = (INT16)(A->cx - ((A->maj_axis_pcnt & 0xfff) + 1));
                    A->dx = (INT16)(A->dx - ((A->maj_axis_pcnt & 0xfff) + 1));
                    A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);

                    A->cy++;
                    A->dy++;
                    A->src  = srcbase + (UINT32)A->cy * A->width * x_mul;
                    A->dest = dstbase + (UINT32)A->dy * A->width * x_mul;

                    A->sy--;
                    if (A->sy < 0) {
                        A->destx_distp = A->dx;
                        A->desty_axstp = A->dy;
                        return;
                    }
                }
            }
        }

        /* §s3-fast-up — the -Y screen copy (Win98 PageUp scroll: c073, rows bottom-up) is not the straight-copy loop's
         *   shape above (that one is +X +Y), so it walked here pixel by pixel.  Same row path when every pixel takes the
         *   source as-is: the trigger's mix data is all ones and the loop shifts ones in, so every pixel takes FRGD
         *   (whatever mix_mask is) — FRGD «display memory, replace» · no VRAM mask · no compare. */
        if (!cpu_input && !(A->cmd & 0x80) && mix_dat == 0xffffffffu && frgd_mix == 3 && !vram_mask &&
            !(A->multifunc[0xe] & 0x100) && ((A->frgd_mix & 0x0f) == 7) &&
            s3a_fast_on && s3a_fast_rows(6, srcbase, dstbase, x_mul, bpp, wrt_mask, frgd_color, bkgd_color,
                                         frgd_mix, clip_l, clip_r, clip_t, clip_b, ext_clip, vram_mask)) {
            s3a_fast_used = TRUE;
            return;
        }
        while (count-- && A->sy >= 0) {
            if (S3A_CLIP(A->dx, A->dy)) {
                /* "VRAM mask" mode: the source pixel is compared against the
                 * read mask and the RESULT (one bit) is the mix data, i.e. the
                 * blit expands a colour-keyed source into fg/bg. */
                if (vram_mask && (A->cmd & 0x10)) {
                    mix_dat = s3a_read_px(A->src + (UINT32)A->cx * x_mul);
                    mix_dat = ((mix_dat & rd_mask) == rd_mask) ? mix_mask : 0;
                }
                switch ((mix_dat & mix_mask) ? frgd_mix : bkgd_mix) {
                case 0:  src_dat = bkgd_color; break;
                case 1:  src_dat = frgd_color; break;
                case 2:  src_dat = cpu_dat;    break;
                default:
                    src_dat = s3a_read_px(A->src + (UINT32)A->cx * x_mul);
                    if (vram_mask && (A->cmd & 0x10))
                        src_dat = ((src_dat & rd_mask) == rd_mask);
                    break;
                }

                if (s3a_compare_ok(src_dat, compare)) {
                    UINT32 a = A->dest + (UINT32)A->dx * x_mul;
                    UINT32 d = s3a_blend(a, src_dat,
                                         (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                         wrt_mask);
                    if (A->cmd & 0x10)      /* DRAW YES, also across the plane (de0_blt_across) */
                        s3a_write_px(a, d);
                }
            }

            mix_dat <<= 1;
            mix_dat |= 1;
            cpu_dat >>= (bpp == 0) ? 8 : 16;

            if (A->cmd & 0x20) { A->cx++; A->dx++; }
            else               { A->cx--; A->dx--; }
            A->dx &= 0xfff;

            A->sx--;
            if (A->sx < 0) {
                if (A->cmd & 0x20) {
                    A->cx = (INT16)(A->cx - ((A->maj_axis_pcnt & 0xfff) + 1));
                    A->dx = (INT16)(A->dx - ((A->maj_axis_pcnt & 0xfff) + 1));
                } else {
                    A->cx = (INT16)(A->cx + ((A->maj_axis_pcnt & 0xfff) + 1));
                    A->dx = (INT16)(A->dx + ((A->maj_axis_pcnt & 0xfff) + 1));
                }
                A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);

                if (A->cmd & 0x80) { A->cy++; A->dy++; }
                else               { A->cy--; A->dy--; }

                A->src  = srcbase + (UINT32)A->cy * A->width * x_mul;
                A->dest = dstbase + (UINT32)A->dy * A->width * x_mul;

                A->sy--;
                if (cpu_input)
                    return;
                if (A->sy < 0) {
                    A->destx_distp = A->dx;
                    A->desty_axstp = A->dy;
                    return;
                }
            }
        }
        break;

    case 7: /* Pattern fill — BitBlt with the source limited to 8x8 */
        if (!cpu_input) {
            A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);
            A->sy = (INT16)(A->multifunc[0] & 0xfff);
            A->dx = (INT16)(A->destx_distp & 0xfff);
            A->dy = (INT16)(A->desty_axstp & 0xfff);
            A->cx = (INT16)(A->cur_x & 0xfff);
            A->cy = (INT16)(A->cur_y & 0xfff);

            /* Align the 8x8 source cell with the destination: the pattern
             * origin is CUR_X/CUR_Y, and the phase within it comes from the
             * low three bits of the destination. */
            A->pattern = ((UINT32)A->cy * A->width + (UINT32)A->cx) * x_mul;
            A->dest    = dstbase + (UINT32)A->dy * A->width * x_mul;
            A->cx = (INT16)(A->dx & 7);
            A->cy = (INT16)(A->dy & 7);
            A->src = srcbase + A->pattern + (UINT32)A->cy * A->width * x_mul;
        }

        if ((A->cmd & 0x100) && !cpu_input)
            return;                 /* wait for data from the CPU */

        while (count-- && A->sy >= 0) {
            if (S3A_CLIP(A->dx, A->dy)) {
                if (vram_mask) {
                    mix_dat = s3a_read_px(A->src + (UINT32)A->cx * x_mul);
                    mix_dat = ((mix_dat & rd_mask) == rd_mask) ? mix_mask : 0;
                }
                switch ((mix_dat & mix_mask) ? frgd_mix : bkgd_mix) {
                case 0:  src_dat = bkgd_color; break;
                case 1:  src_dat = frgd_color; break;
                case 2:  src_dat = cpu_dat;    break;
                default:
                    src_dat = s3a_read_px(A->src + (UINT32)A->cx * x_mul);
                    if (vram_mask)
                        src_dat = ((src_dat & rd_mask) == rd_mask);
                    break;
                }

                if (s3a_compare_ok(src_dat, compare)) {
                    UINT32 a = A->dest + (UINT32)A->dx * x_mul;
                    UINT32 d = s3a_blend(a, src_dat,
                                         (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                         wrt_mask);
                    if (A->cmd & 0x10)
                        s3a_write_px(a, d);
                }
            }

            mix_dat <<= 1;
            mix_dat |= 1;
            cpu_dat >>= (bpp == 0) ? 8 : 16;

            /* The source x wraps inside the 8-pixel cell while the
             * destination x runs free — hence the `& 7 | & ~7` pairs. */
            if (A->cmd & 0x20) { A->cx = (INT16)(((A->cx + 1) & 7) | (A->cx & ~7)); A->dx++; }
            else               { A->cx = (INT16)(((A->cx - 1) & 7) | (A->cx & ~7)); A->dx--; }
            A->dx &= 0xfff;

            A->sx--;
            if (A->sx < 0) {
                INT32 span = (A->maj_axis_pcnt & 0xfff) + 1;
                if (A->cmd & 0x20) {
                    A->cx = (INT16)(((A->cx - span) & 7) | (A->cx & ~7));
                    A->dx = (INT16)(A->dx - span);
                } else {
                    A->cx = (INT16)(((A->cx + span) & 7) | (A->cx & ~7));
                    A->dx = (INT16)(A->dx + span);
                }
                A->sx = (INT16)(A->maj_axis_pcnt & 0xfff);

                if (A->cmd & 0x80) { A->cy = (INT16)(((A->cy + 1) & 7) | (A->cy & ~7)); A->dy++; }
                else               { A->cy = (INT16)(((A->cy - 1) & 7) | (A->cy & ~7)); A->dy--; }

                A->src  = srcbase + A->pattern + (UINT32)A->cy * A->width * x_mul;
                A->dest = dstbase + (UINT32)A->dy * A->width * x_mul;

                A->sy--;
                if (cpu_input)
                    return;
                if (A->sy < 0) {
                    A->destx_distp = A->dx;
                    A->desty_axstp = A->dy;
                    return;
                }
            }
        }
        break;

    case 9: { /* Polyline / 2-point line */
        INT32 error;

        if (!cpu_input) {
            A->dx = (INT16)s3a_abs((INT32)A->destx_distp - (INT32)A->cur_x);
            if (A->destx_distp & 0x1000) A->dx = (INT16)(A->dx | ~0xfff);
            A->dy = (INT16)s3a_abs((INT32)A->desty_axstp - (INT32)A->cur_y);
            if (A->desty_axstp & 0x1000) A->dy = (INT16)(A->dy | ~0xfff);

            A->cx = (INT16)(A->cur_x & 0xfff);
            A->cy = (INT16)(A->cur_y & 0xfff);
        }

        if ((A->cmd & 0x100) && !cpu_input)
            return;                 /* wait for data from the CPU */

        /* Unlike command 1 this one is given both endpoints and derives the
         * Bresenham term itself; the colour is always the foreground. */
        if (A->dx > A->dy) {
            error = A->dx / 2;
            while (A->cx != A->destx_distp && count--) {
                if (S3A_CLIP(A->cx & 0xfff, A->cy & 0xfff)) {
                    src_dat = A->frgd_color;
                    if (s3a_compare_ok(src_dat, compare)) {
                        UINT32 a = ((UINT32)A->cy * A->width + (UINT32)A->cx) * x_mul;
                        UINT32 d = s3a_blend(a, src_dat,
                                             (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                             wrt_mask);
                        if (A->cmd & 0x10)
                            s3a_write_px(a, d);
                    }
                }
                error -= A->dy;
                if (error < 0) {
                    error += A->dx;
                    if (A->desty_axstp > (INT16)A->cur_y) A->cy++;
                    else                                  A->cy--;
                    A->cy &= 0xfff;
                }
                if (A->destx_distp > (INT16)A->cur_x) A->cx++;
                else                                  A->cx--;
                A->cx &= 0xfff;
            }
        } else {
            error = A->dy / 2;
            while (A->cy != A->desty_axstp && count--) {
                if (S3A_CLIP(A->cx & 0xfff, A->cy & 0xfff)) {
                    src_dat = A->frgd_color;
                    if (s3a_compare_ok(src_dat, compare)) {
                        UINT32 a = ((UINT32)A->cy * A->width + (UINT32)A->cx) * x_mul;
                        UINT32 d = s3a_blend(a, src_dat,
                                             (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                             wrt_mask);
                        if (A->cmd & 0x10)
                            s3a_write_px(a, d);
                    }
                }
                error -= A->dx;
                if (error < 0) {
                    error += A->dy;
                    if (A->destx_distp > (INT16)A->cur_x) A->cx++;
                    else                                  A->cx--;
                    A->cx &= 0xfff;
                }
                if (A->desty_axstp > (INT16)A->cur_y) A->cy++;
                else                                  A->cy--;
                A->cy &= 0xfff;
            }
        }
        A->cur_x = (UINT16)A->cx;
        A->cur_y = (UINT16)A->cy;
        break;
    }

    case 12:   /* 4-point trapezoid, patterned (DB014-B 6539-6592) */
    case 11: { /* Polygon fill, patterned */
        INT32 end_y1, end_y2;

        if (cmd == 12) s3a_trap4_setup();
        s3a_polygon_setup();
        if ((A->cmd & 0x100) && !cpu_input)
            return;                 /* wait for data from the CPU */

        end_y1 = A->desty_axstp;
        end_y2 = (cmd == 12) ? end_y1 : A->desty_axstp2;

        while ((A->poly_cy < end_y1) && (A->poly_cy2 < end_y2)) {
            INT32 y       = A->poly_cy;
            INT32 x_count = s3a_abs((A->poly_cx2 >> 20) - A->poly_x) + 1;

            /* §t64-pat — the pattern sits at (PAT_X, PAT_Y); copies align to
             * 8-pixel boundaries of the destination (DB014-B 6420-6424). */
            A->src  = srcbase + (((UINT32)g_pat_y + (UINT32)(y & 7)) * A->width
                                 + (UINT32)g_pat_x) * x_mul;
            A->dest = dstbase + (UINT32)y * A->width * x_mul;

            while (x_count-- && count--) {
                INT32 pat_x = A->poly_x & 7;

                if (S3A_CLIP(A->poly_x & 0xfff, A->poly_cy & 0xfff)) {
                    if (vram_mask) {
                        mix_dat = s3a_read_px(A->src + (UINT32)pat_x * x_mul);
                        mix_dat = ((mix_dat & rd_mask) == rd_mask) ? mix_mask : 0;
                    }
                    switch ((mix_dat & mix_mask) ? frgd_mix : bkgd_mix) {
                    case 0:  src_dat = A->bkgd_color; break;
                    case 1:  src_dat = A->frgd_color; break;
                    case 2:  src_dat = cpu_dat;       break;
                    default:
                        src_dat = s3a_read_px(A->src + (UINT32)pat_x * x_mul);
                        if (vram_mask)
                            src_dat = ((src_dat & rd_mask) == rd_mask);
                        break;
                    }

                    if (s3a_compare_ok(src_dat, compare)) {
                        UINT32 a = A->dest + (UINT32)A->poly_x * x_mul;
                        UINT32 d = s3a_blend(a, src_dat,
                                             (mix_dat & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                             wrt_mask);
                        if (A->cmd & 0x10)
                            s3a_write_px(a, d);
                    }
                }
                cpu_dat >>= (bpp == 0) ? 8 : 16;
                mix_dat <<= 1;
                mix_dat |= 1;

                if (A->poly_x < (A->poly_cx2 >> 20)) A->poly_x++;
                else                                 A->poly_x--;
            }

            A->poly_cx  += A->poly_dx1;
            A->poly_cx2 += A->poly_dx2;
            A->poly_x    = A->poly_cx >> 20;
            A->poly_cy++;
            A->poly_cy2++;

            if (!count)
                break;
        }

        A->cur_x  = (UINT16)(A->poly_cx  & 0xfff);
        A->cur_y  = (UINT16)(A->poly_cy  & 0xfff);
        A->cur_x2 = (UINT16)(A->poly_cx2 & 0xfff);
        /* Not a typo — the reference writes poly_cy here, not poly_cy2. */
        A->cur_y2 = (UINT16)(A->poly_cy  & 0xfff);
        break;
    }

    case 5:    /* Bresenham parameter trapezoid, solid (DB014-B 6594-6651) */
    case 13: { /* … patterned (6653-6700) */
        s3a_edge_t e1 = { A->cur_x & 0xfff, A->cur_y & 0xfff, A->err_term,
                          (A->maj_axis_pcnt & 0xfff) + 1, A->desty_axstp, A->destx_distp,
                          (UINT8)(A->cmd & 0xe0) };
        s3a_edge_t e2 = { A->cur_x2 & 0xfff, A->cur_y2 & 0xfff, A->err_term2,
                          (A->maj_axis_pcnt2 & 0xfff) + 1, A->desty_axstp2, g_diag2,
                          (UINT8)(A->cmd2 & 0xe0) };
        INT32 y = e1.y, guard = 0;

        if (A->cmd & 0x100)
            break;                  /* CPU-fed trapezoids: not modelled */

        while (guard++ < 4096) {
            INT32 a0 = 0, a1 = 0, b0 = 0, b1 = 0, xl, xr;
            if (!s3a_edge_row(&e1, y, &a0, &a1)) break;
            if (!s3a_edge_row(&e2, y, &b0, &b1)) break;
            xl = a0 < b0 ? a0 : b0;
            xr = a1 > b1 ? a1 : b1;

            A->src  = srcbase + (((UINT32)g_pat_y + (UINT32)(y & 7)) * A->width
                                 + (UINT32)g_pat_x) * x_mul;
            A->dest = dstbase + (UINT32)y * A->width * x_mul;
            for (INT32 x = xl; x <= xr; x++) {
                UINT32 m = mix_dat;
                if (!S3A_CLIP(x & 0xfff, y & 0xfff))
                    continue;
                if (cmd == 13) {
                    UINT32 pa = A->src + (UINT32)(x & 7) * x_mul;
                    if (vram_mask) {
                        m = s3a_read_px(pa);
                        m = ((m & rd_mask) == rd_mask) ? mix_mask : 0;
                    }
                    switch ((m & mix_mask) ? frgd_mix : bkgd_mix) {
                    case 0:  src_dat = A->bkgd_color; break;
                    case 1:  src_dat = A->frgd_color; break;
                    case 2:  src_dat = cpu_dat;       break;
                    default:
                        src_dat = s3a_read_px(pa);
                        if (vram_mask) src_dat = ((src_dat & rd_mask) == rd_mask);
                        break;
                    }
                } else {
                    switch (frgd_mix) {
                    case 0:  src_dat = A->bkgd_color; break;
                    case 1:  src_dat = A->frgd_color; break;
                    case 2:  src_dat = cpu_dat;       break;
                    default: src_dat = 0;             break;
                    }
                }
                if (s3a_compare_ok(src_dat, compare)) {
                    UINT32 a = A->dest + (UINT32)x * x_mul;
                    UINT32 d = s3a_blend(a, src_dat,
                                         (m & mix_mask) ? A->frgd_mix : A->bkgd_mix,
                                         wrt_mask);
                    if (A->cmd & 0x10)
                        s3a_write_px(a, d);
                }
            }
            y++;
        }
        A->cur_x  = (UINT16)(e1.x & 0xfff);
        A->cur_y  = (UINT16)(e1.y & 0xfff);
        A->cur_x2 = (UINT16)(e2.x & 0xfff);
        A->cur_y2 = (UINT16)(e2.y & 0xfff);
        break;
    }

    default:
        /* 14 is the Vision868/968 ROPBlt — the Trio64 has no ternary-ROP
         * command, so there is nothing to reach here. */
        break;
    }
}

/* §s3-fast — S3_FAST=0 / S3_FAST_CHK=1 (see s3a_fast_rows). */
static void s3a_start(INT32 count, int cpu_input, UINT32 mix_dat, UINT32 cpu_dat)
{
    if (s3a_fast_mode < 0) {
        const char *e = getenv("S3_FAST"), *c = getenv("S3_FAST_CHK");
        s3a_fast_mode = (e && *e == '0') ? 0 : (c && *c == '1') ? 2 : 1;
        if (s3a_fast_mode != 1) serial_printf("[S3] §s3-fast mode %d (0 = walk only · 2 = check)\n", (INT64)s3a_fast_mode);
    }
    s3a_fast_used = FALSE;
    if (s3a_fast_mode != 2 || cpu_input || !vs.memory || !vs.memsize) {
        s3a_fast_on = s3a_fast_mode != 0;
        s3a_start_engine(count, cpu_input, mix_dat, cpu_dat);
        return;
    }
    static UINT8 *before, *fast; static UINT32 cap;
    static UINT64 n_chk, n_bad;
    if (cap != vs.memsize) {
        free(before); free(fast); cap = vs.memsize;
        before = malloc(cap); fast = malloc(cap);
        if (!before || !fast) { s3a_fast_mode = 1; s3a_fast_on = TRUE; s3a_start_engine(count, cpu_input, mix_dat, cpu_dat); return; }
    }
    __typeof__(*A) st0 = *A, st_fast;
    __typeof__(g_accdbg) dbg0 = g_accdbg;
    memcpy(before, vs.memory, cap);
    s3a_fast_on = TRUE;
    s3a_start_engine(count, cpu_input, mix_dat, cpu_dat);
    if (!s3a_fast_used) return;
    memcpy(fast, vs.memory, cap); st_fast = *A;
    memcpy(vs.memory, before, cap); *A = st0; g_accdbg = dbg0;
    s3a_fast_on = FALSE;
    s3a_start_engine(count, cpu_input, mix_dat, cpu_dat);
    n_chk++;
    UINT32 first = 0xffffffffu, nb = 0;
    for (UINT32 k = 0; k < cap; k++) if (fast[k] != vs.memory[k]) { if (first == 0xffffffffu) first = k; nb++; }
    BOOLEAN st_bad = memcmp(&st_fast, A, sizeof st_fast) != 0;
    if (nb || st_bad) {
        n_bad++;
        if (n_bad <= 20)
            serial_printf("[S3] §s3-fast CHECK MISMATCH cmd %04x · bytes %u (first %x) · state %d\n",
                          (UINT64)A->cmd, (UINT64)nb, (UINT64)first, (INT64)st_bad);
    }
    if ((n_chk & (n_chk - 1)) == 0)
        serial_printf("[S3] §s3-fast check %lu fast commands · %lu mismatches\n", n_chk, n_bad);
}

/* One packed short-stroke vector: 4-bit length, direction, draw/move
 * (86Box s3_short_stroke_start). */
static void s3a_short_stroke(UINT8 ssv)
{
    A->ssv_len  = ssv & 0x0f;
    A->ssv_dir  = ssv & 0xe0;
    A->ssv_draw = (ssv & 0x10) ? 1 : 0;

    if (s3a_cpu_src())
        return;                     /* wait for data from the CPU */

    s3a_start(-1, 0, 0xffffffffu, 0);
}

/* ================================================================== */
/* Register file — writes (86Box s3_accel_out / s3_accel_out_fifo)     */
/* ================================================================== */

/* MULT_MISC b9 CMR 32B «applies to programmed I/O accesses only and is a
 * don't care for MMIO accesses» (DB014-B 12518-12527): an MMIO access to the
 * colour/mask/compare registers is always the 32-bit form (t64res cmr32b_mmio). */
static BOOLEAN g_s3a_mmio_wr;
#define S3A_CMR32B ((A->multifunc[0xe] & 0x200) || g_s3a_mmio_wr)

static void s3a_out_fifo(UINT16 port, UINT8 val)
{
    switch (port) {
    /* ---- current Y (82E8) / Y2 (82EA).  These are also the polygon walker's
     * starting scanlines, which is why each write reloads poly_cy. ---- */
    case 0x82e8:
        A->cur_y = (A->cur_y & 0xf00) | val;
        A->poly_cy = A->cur_y;
        break;
    case 0x82e9:
        A->cur_y = (A->cur_y & 0x0ff) | (UINT16)((val & 0x0f) << 8);
        A->poly_cy = A->cur_y;
        break;
    case 0x82ea:
        A->cur_y2 = (A->cur_y2 & 0xf00) | val;
        A->poly_cy2 = A->cur_y2;
        break;
    case 0x82eb:
        A->cur_y2 = (A->cur_y2 & 0x0ff) | (UINT16)((val & 0x0f) << 8);
        A->poly_cy2 = A->cur_y2;
        break;

    /* ---- current X (86E8) / X2 (86EA) ---- */
    case 0x86e8:
        A->cur_x = (A->cur_x & 0xf00) | val;
        A->cur_x_overflow = (A->cur_x_overflow & 0xff00) | val;
        A->poly_cx = (INT32)A->cur_x << 20;
        A->poly_x  = A->poly_cx >> 20;
        break;
    case 0x86e9:
        A->cur_x = (A->cur_x & 0x0ff) | (UINT16)((val & 0x0f) << 8);
        A->cur_x_overflow = (A->cur_x_overflow & 0x00ff) | (UINT16)(val << 8);
        A->poly_cx = (INT32)A->cur_x << 20;
        A->poly_x  = A->poly_cx >> 20;
        break;
    case 0x86ea:
        A->cur_x2 = (A->cur_x2 & 0xf00) | val;
        A->poly_cx2 = (INT32)A->cur_x2 << 20;
        break;
    case 0x86eb:
        A->cur_x2 = (A->cur_x2 & 0x0ff) | (UINT16)((val & 0x0f) << 8);
        A->poly_cx2 = (INT32)A->cur_x2 << 20;
        break;

    /* ---- DESTY_AXSTP (8AE8) — 14-bit signed ---- */
    case 0xcae8:
    case 0x8ae8:
        A->desty_axstp = (INT16)((A->desty_axstp & 0x3f00) | val);
        A->point_1_updated = 1;
        break;
    case 0xcae9:
    case 0x8ae9:
        A->desty_axstp = (INT16)((A->desty_axstp & 0xff) | ((val & 0x3f) << 8));
        if (val & 0x20) A->desty_axstp = (INT16)(A->desty_axstp | ~0x3fff);
        A->point_1_updated = 1;
        break;
    case 0x8aea:
        A->desty_axstp2 = (INT16)((A->desty_axstp2 & 0x3f00) | val);
        A->point_2_updated = 1;
        break;
    case 0x8aeb:
        A->desty_axstp2 = (INT16)((A->desty_axstp2 & 0xff) | ((val & 0x3f) << 8));
        if (val & 0x20) A->desty_axstp2 = (INT16)(A->desty_axstp2 | ~0x3fff);
        A->point_2_updated = 1;
        break;

    /* ---- DESTX_DISTP (8EE8) / X2 (8EEA) ---- */
    case 0x8ee8:
        A->destx_distp = (INT16)((A->destx_distp & 0x3f00) | val);
        A->destx_overflow = (A->destx_overflow & 0xff00) | val;
        A->point_1_updated = 1;
        break;
    case 0x8ee9:
        A->destx_distp = (INT16)((A->destx_distp & 0xff) | ((val & 0x3f) << 8));
        A->destx_overflow = (A->destx_overflow & 0x00ff) | (UINT16)(val << 8);
        if (val & 0x20) A->destx_distp = (INT16)(A->destx_distp | ~0x3fff);
        A->point_1_updated = 1;
        break;
    case 0x8eea: A->x2 = (A->x2 & 0xf00) | val; A->point_2_updated = 1;
                 g_diag2 = (INT16)((g_diag2 & 0x3f00) | val); break;
    case 0x8eeb: A->x2 = (A->x2 & 0x0ff) | (UINT16)((val & 0x0f) << 8); A->point_2_updated = 1;
                 g_diag2 = (INT16)((g_diag2 & 0xff) | ((val & 0x3f) << 8));
                 if (val & 0x20) g_diag2 = (INT16)(g_diag2 | ~0x1fff);
                 break;

    /* ---- ERR_TERM (92E8) ---- */
    case 0x92e8: A->err_term = (INT16)((A->err_term & 0x3f00) | val); break;
    case 0x92e9:
        A->err_term = (INT16)((A->err_term & 0xff) | ((val & 0x3f) << 8));
        if (val & 0x20) A->err_term = (INT16)(A->err_term | ~0x1fff);
        break;
    case 0x92ea: A->err_term2 = (INT16)((A->err_term2 & 0x3f00) | val); break;
    case 0x92eb:
        A->err_term2 = (INT16)((A->err_term2 & 0xff) | ((val & 0x3f) << 8));
        if (val & 0x20) A->err_term2 = (INT16)(A->err_term2 | ~0x1fff);
        break;

    /* ---- MAJ_AXIS_PCNT (96E8) = rectangle width - 1 ---- */
    case 0x96e8: A->maj_axis_pcnt = (INT16)((A->maj_axis_pcnt & 0xf00) | val); break;
    case 0x96e9: A->maj_axis_pcnt = (INT16)((A->maj_axis_pcnt & 0xff) | ((val & 0x0f) << 8)); break;
    case 0x96ea: A->maj_axis_pcnt2 = (INT16)((A->maj_axis_pcnt2 & 0xf00) | val); break;
    case 0x96eb: A->maj_axis_pcnt2 = (INT16)((A->maj_axis_pcnt2 & 0xff) | ((val & 0x0f) << 8)); break;

    /* ---- CMD (9AE8): the high byte fires the command ---- */
    case 0x9ae8:
        A->cmd = (A->cmd & 0xff00) | val;
        A->data_available = 0;
        break;
    case 0x9ae9:
        A->cmd = (UINT16)((A->cmd & 0xff) | (val << 8));
        A->ssv_state = 0;
        if (s3a_bpp() == 3 && !S3A_CMR32B)
            A->multifunc[0xe] &= (UINT16)~0x10;   /* reset the 32bpp byte phase */
        {   /* §s3-cmd-log — S3_CMD_LOG=<n>: 명령 n 개의 게스트 시각(us) · 명령 · 크기 · 좌표 (진단용) */
            static INT64 left = -1; static UINT64 t_prev;
            if (left < 0) { const char *e = getenv("S3_CMD_LOG"); left = (e && *e) ? atoll(e) : 0; }
            if (left > 0) {
                left--;
                UINT64 now = guest_now(), us = now / (tsc_per_us ? tsc_per_us : 1u);
                /* 지난 명령 뒤 장부 항목 (사이클: MMIO 버스 · REP · IO · 사건) 과 MMIO 쓰기 수 · 벌크 바이트 (JIT_STATS=dev 일 때만 셈) */
                extern UINT64 g_pace_cat[4]; extern void mmio_dev_totals(UINT64 *w, UINT64 *bulk);
                static UINT64 pc[4], pw, pb; UINT64 w = 0, b = 0; mmio_dev_totals(&w, &b);
                extern UINT64 jit_gcount(void); extern BOOLEAN g_xcount_on; static UINT64 pg;
                UINT64 gc = g_xcount_on ? jit_gcount() : 0;
                if (g_xcount_on) serial_printf("[S3CMD] 명령 수 +%lu\n", gc - pg);
                {   extern UINT64 g_pace_forgiven_all_us; static UINT64 pf;
                    if (g_pace_forgiven_all_us != pf) serial_printf("[S3CMD] 탕감 +%lu us\n", g_pace_forgiven_all_us - pf);
                    pf = g_pace_forgiven_all_us; }
                pg = gc;
                serial_printf("[S3CMD] t=%lu us (+%lu) cmd %04x w %d h %d src %d,%d dst %d,%d mix %02x | cyc mmio %lu rep %lu io %lu ev %lu · mmioW %lu bulk %lu\n",
                              us, us - t_prev, (UINT64)A->cmd, (INT64)A->maj_axis_pcnt + 1, (INT64)(A->multifunc[0] & 0xfff) + 1,
                              (INT64)A->cur_x, (INT64)A->cur_y, (INT64)A->destx_distp, (INT64)A->desty_axstp, (UINT64)A->frgd_mix,
                              g_pace_cat[0] - pc[0], g_pace_cat[1] - pc[1], g_pace_cat[2] - pc[2], g_pace_cat[3] - pc[3], w - pw, b - pb);
                for (int k = 0; k < 4; k++) pc[k] = g_pace_cat[k];
                pw = w; pb = b;
                t_prev = us;
            }
        }
        s3a_start(-1, 0, 0xffffffffu, 0);
        /* The command left the FIFO: FIFO EMP status (42E8 b3, DB014-B
         * 11284-11286) — our engine takes every command at once. */
        A->subsys_stat |= 0x08;
        vga_vint_update();
        break;
    case 0x9aea: A->cmd2 = (A->cmd2 & 0xff00) | val; break;
    case 0x9aeb: A->cmd2 = (UINT16)((A->cmd2 & 0xff) | (val << 8)); break;

    /* ---- SHORT_STROKE (9EE8): two packed vectors, drawn in CMD-bit-12
     * order the moment the high byte lands. ---- */
    case 0xeae8: g_pat_y = (UINT16)((g_pat_y & 0xf00) | val); break;
    case 0xeae9: g_pat_y = (UINT16)((g_pat_y & 0x0ff) | ((val & 0x0f) << 8)); break;
    case 0xeaea: g_pat_x = (UINT16)((g_pat_x & 0xf00) | val); break;
    case 0xeaeb: g_pat_x = (UINT16)((g_pat_x & 0x0ff) | ((val & 0x0f) << 8)); break;

    case 0x9ee8: A->short_stroke = (A->short_stroke & 0xff00) | val; break;
    case 0x9ee9:
        A->short_stroke = (UINT16)((A->short_stroke & 0xff) | (val << 8));
        A->ssv_state = 1;
        A->cx = (INT16)(A->cur_x & 0xfff);
        A->cy = (INT16)(A->cur_y & 0xfff);
        if (A->cmd & 0x1000) {
            s3a_short_stroke((UINT8)(A->short_stroke & 0xff));
            s3a_short_stroke((UINT8)(A->short_stroke >> 8));
        } else {
            s3a_short_stroke((UINT8)(A->short_stroke >> 8));
            s3a_short_stroke((UINT8)(A->short_stroke & 0xff));
        }
        break;

    /* ---- BKGD_COLOR (A2E8) ----
     * multifunc[0xe] bit 4 is a byte phase that toggles on every high-byte
     * write so a 32bpp driver can push four bytes through two ports; bit 9
     * ("all four bytes addressable") disables the toggle. */
    case 0xa2e8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->bkgd_color = (A->bkgd_color & ~0x00ff0000u) | ((UINT32)val << 16);
        else
            A->bkgd_color = (A->bkgd_color & ~0x000000ffu) | val;
        break;
    case 0xa2e9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->bkgd_color = (A->bkgd_color & ~0xff000000u) | ((UINT32)val << 24);
        else
            A->bkgd_color = (A->bkgd_color & ~0x0000ff00u) | ((UINT32)val << 8);
        if (!S3A_CMR32B) A->multifunc[0xe] ^= 0x10;
        break;
    case 0xa2ea:
        if S3A_CMR32B
            A->bkgd_color = (A->bkgd_color & ~0x00ff0000u) | ((UINT32)val << 16);
        else if (s3a_bpp() == 3)
            A->bkgd_color = (A->multifunc[0xe] & 0x10)
                ? ((A->bkgd_color & ~0x00ff0000u) | ((UINT32)val << 16))
                : ((A->bkgd_color & ~0x000000ffu) | val);
        break;
    case 0xa2eb:
        if S3A_CMR32B
            A->bkgd_color = (A->bkgd_color & ~0xff000000u) | ((UINT32)val << 24);
        else if (s3a_bpp() == 3) {
            A->bkgd_color = (A->multifunc[0xe] & 0x10)
                ? ((A->bkgd_color & ~0xff000000u) | ((UINT32)val << 24))
                : ((A->bkgd_color & ~0x0000ff00u) | ((UINT32)val << 8));
            A->multifunc[0xe] ^= 0x10;
        }
        break;

    /* ---- FRGD_COLOR (A6E8) ---- */
    case 0xa6e8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->frgd_color = (A->frgd_color & ~0x00ff0000u) | ((UINT32)val << 16);
        else
            A->frgd_color = (A->frgd_color & ~0x000000ffu) | val;
        break;
    case 0xa6e9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->frgd_color = (A->frgd_color & ~0xff000000u) | ((UINT32)val << 24);
        else
            A->frgd_color = (A->frgd_color & ~0x0000ff00u) | ((UINT32)val << 8);
        if (!S3A_CMR32B) A->multifunc[0xe] ^= 0x10;
        break;
    case 0xa6ea:
        if S3A_CMR32B
            A->frgd_color = (A->frgd_color & ~0x00ff0000u) | ((UINT32)val << 16);
        else if (s3a_bpp() == 3)
            A->frgd_color = (A->multifunc[0xe] & 0x10)
                ? ((A->frgd_color & ~0x00ff0000u) | ((UINT32)val << 16))
                : ((A->frgd_color & ~0x000000ffu) | val);
        break;
    case 0xa6eb:
        if S3A_CMR32B
            A->frgd_color = (A->frgd_color & ~0xff000000u) | ((UINT32)val << 24);
        else if (s3a_bpp() == 3) {
            A->frgd_color = (A->multifunc[0xe] & 0x10)
                ? ((A->frgd_color & ~0xff000000u) | ((UINT32)val << 24))
                : ((A->frgd_color & ~0x0000ff00u) | ((UINT32)val << 8));
            A->multifunc[0xe] ^= 0x10;
        }
        break;

    /* ---- WRT_MASK (AAE8) ---- */
    case 0xaae8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->wrt_mask = (A->wrt_mask & ~0x00ff0000u) | ((UINT32)val << 16);
        else
            A->wrt_mask = (A->wrt_mask & ~0x000000ffu) | val;
        break;
    case 0xaae9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->wrt_mask = (A->wrt_mask & ~0xff000000u) | ((UINT32)val << 24);
        else
            A->wrt_mask = (A->wrt_mask & ~0x0000ff00u) | ((UINT32)val << 8);
        if (!S3A_CMR32B) A->multifunc[0xe] ^= 0x10;
        break;
    case 0xaaea:
        if S3A_CMR32B
            A->wrt_mask = (A->wrt_mask & ~0x00ff0000u) | ((UINT32)val << 16);
        else if (s3a_bpp() == 3)
            A->wrt_mask = (A->multifunc[0xe] & 0x10)
                ? ((A->wrt_mask & ~0x00ff0000u) | ((UINT32)val << 16))
                : ((A->wrt_mask & ~0x000000ffu) | val);
        break;
    case 0xaaeb:
        if S3A_CMR32B
            A->wrt_mask = (A->wrt_mask & ~0xff000000u) | ((UINT32)val << 24);
        else if (s3a_bpp() == 3) {
            A->wrt_mask = (A->multifunc[0xe] & 0x10)
                ? ((A->wrt_mask & ~0xff000000u) | ((UINT32)val << 24))
                : ((A->wrt_mask & ~0x0000ff00u) | ((UINT32)val << 8));
            A->multifunc[0xe] ^= 0x10;
        }
        break;

    /* ---- RD_MASK (AEE8) ---- */
    case 0xaee8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->rd_mask = (A->rd_mask & ~0x00ff0000u) | ((UINT32)val << 16);
        else
            A->rd_mask = (A->rd_mask & ~0x000000ffu) | val;
        break;
    case 0xaee9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->rd_mask = (A->rd_mask & ~0xff000000u) | ((UINT32)val << 24);
        else
            A->rd_mask = (A->rd_mask & ~0x0000ff00u) | ((UINT32)val << 8);
        if (!S3A_CMR32B) A->multifunc[0xe] ^= 0x10;
        break;
    case 0xaeea:
        if S3A_CMR32B
            A->rd_mask = (A->rd_mask & ~0x00ff0000u) | ((UINT32)val << 16);
        else if (s3a_bpp() == 3)
            A->rd_mask = (A->multifunc[0xe] & 0x10)
                ? ((A->rd_mask & ~0x00ff0000u) | ((UINT32)val << 16))
                : ((A->rd_mask & ~0x000000ffu) | val);
        break;
    case 0xaeeb:
        if S3A_CMR32B
            A->rd_mask = (A->rd_mask & ~0xff000000u) | ((UINT32)val << 24);
        else if (s3a_bpp() == 3) {
            A->rd_mask = (A->multifunc[0xe] & 0x10)
                ? ((A->rd_mask & ~0xff000000u) | ((UINT32)val << 24))
                : ((A->rd_mask & ~0x0000ff00u) | ((UINT32)val << 8));
            A->multifunc[0xe] ^= 0x10;
        }
        break;

    /* ---- COLOR_CMP (B2E8).  From the 86C928 up this port is always the
     * colour-compare register (the 911/924 alternative, where it doubles as a
     * pattern pixel source, is out of scope — see §chip scope). ---- */
    case 0xb2e8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->color_cmp = (A->color_cmp & ~0x00ff0000u) | ((UINT32)val << 16);
        else
            A->color_cmp = (A->color_cmp & ~0x000000ffu) | val;
        break;
    case 0xb2e9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !S3A_CMR32B)
            A->color_cmp = (A->color_cmp & ~0xff000000u) | ((UINT32)val << 24);
        else
            A->color_cmp = (A->color_cmp & ~0x0000ff00u) | ((UINT32)val << 8);
        if (!S3A_CMR32B) A->multifunc[0xe] ^= 0x10;
        break;
    case 0xb2ea:
        if S3A_CMR32B
            A->color_cmp = (A->color_cmp & ~0x00ff0000u) | ((UINT32)val << 16);
        else if (s3a_bpp() == 3)
            A->color_cmp = (A->multifunc[0xe] & 0x10)
                ? ((A->color_cmp & ~0x00ff0000u) | ((UINT32)val << 16))
                : ((A->color_cmp & ~0x000000ffu) | val);
        break;
    case 0xb2eb:
        if S3A_CMR32B
            A->color_cmp = (A->color_cmp & ~0xff000000u) | ((UINT32)val << 24);
        else if (s3a_bpp() == 3) {
            A->color_cmp = (A->multifunc[0xe] & 0x10)
                ? ((A->color_cmp & ~0xff000000u) | ((UINT32)val << 24))
                : ((A->color_cmp & ~0x0000ff00u) | ((UINT32)val << 8));
            A->multifunc[0xe] ^= 0x10;
        }
        break;

    /* ---- mixes (B6E8 background, BAE8 foreground) ---- */
    case 0xb6e8: A->bkgd_mix = val; break;
    case 0xb6e9: break;                    /* high byte reads back as nothing */
    case 0xbae8: A->frgd_mix = val; break;
    case 0xbae9: break;

    /* ---- MULTIFUNC_CNTL (BEE8): index in [15:12], data in [11:0].
     * Index 0x0f selects a register for read-back instead of writing. ---- */
    case 0xbee8:
        if ((A->multifunc_cntl >> 12) == 0x00) {
            A->multifunc_phase = 1;
            A->height = A->multifunc[0];
        }
        A->multifunc_cntl = (A->multifunc_cntl & 0xff00) | val;
        break;
    case 0xbee9:
        A->multifunc_cntl = (UINT16)((A->multifunc_cntl & 0xff) | (val << 8));
        if ((val >> 4) == 0x0f)
            A->read_sel_reg = A->multifunc_cntl & 0xfff;
        else {
            A->multifunc[A->multifunc_cntl >> 12] = A->multifunc_cntl & 0xfff;
            if (A->multifunc_phase == 2) {
                /* A read-back of the height register between the two halves of
                 * a write must not lose the value the driver wrote first. */
                if (A->height != A->multifunc[0])
                    A->multifunc[0] = A->height;
                A->multifunc_phase = 0;
            }
        }
        break;

    /* ---- PIX_TRANS (E2E8): CPU image data.  A byte write feeds the engine
     * only in the 8-bit transfer form (CMD[10:9] == 0). ---- */
    case 0xe2e8:
        A->pix_trans[0] = val;
        if (A->cmd & 0x100) {
            if ((A->cmd & 0x600) == 0x000) {
                if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                    if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                        s3a_start(8, 1, A->pix_trans[0], 0);
                    else
                        s3a_start(1, 1, 0xffffffffu, A->pix_trans[0]);
                } else
                    s3a_start(1, 1, 0xffffffffu, A->pix_trans[0]);
            }
        }
        break;
    case 0xe2e9:
        A->pix_trans[1] = val;
        if (A->cmd & 0x100) {
            UINT32 d = (UINT32)A->pix_trans[0] | ((UINT32)A->pix_trans[1] << 8);
            UINT32 dsw = (UINT32)A->pix_trans[1] | ((UINT32)A->pix_trans[0] << 8);
            switch (A->cmd & 0x600) {
            case 0x000:
                if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                    if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                        s3a_start(8, 1, d, 0);
                    else
                        s3a_start(1, 1, 0xffffffffu, d);
                } else
                    s3a_start(1, 1, 0xffffffffu, d);
                break;
            case 0x200:
                if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                    if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                        s3a_start(16, 1, (A->cmd & 0x1000) ? dsw : d, 0);
                    else
                        s3a_start(2, 1, 0xffffffffu, (A->cmd & 0x1000) ? d : dsw);   /* colour: BYTE SWP 1 = low byte first */
                } else
                    s3a_start(2, 1, 0xffffffffu, (A->cmd & 0x1000) ? d : dsw);   /* colour: BYTE SWP 1 = low byte first */
                break;
            case 0x400:
                /* 32-bit transfers need CR53 bit 3 (new MMIO / 32-bit path). */
                if (vs.s3.crtc[0x53] & 0x08) {
                    if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                        if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                            s3a_start(32, 1, d, 0);
                        else
                            s3a_start(4, 1, 0xffffffffu, d);
                    } else
                        s3a_start(4, 1, 0xffffffffu, d);
                }
                break;
            default:
                break;   /* 0x600 is not a plain Trio64 form */
            }
        }
        break;
    case 0xe2ea: A->pix_trans[2] = val; break;
    case 0xe2eb:
        A->pix_trans[3] = val;
        if (A->cmd & 0x100) {
            UINT32 d = (UINT32)A->pix_trans[0] | ((UINT32)A->pix_trans[1] << 8)
                     | ((UINT32)A->pix_trans[2] << 16) | ((UINT32)A->pix_trans[3] << 24);
            UINT32 dsw = (UINT32)A->pix_trans[3] | ((UINT32)A->pix_trans[2] << 8)
                       | ((UINT32)A->pix_trans[1] << 16) | ((UINT32)A->pix_trans[0] << 24);
            switch (A->cmd & 0x600) {
            case 0x000:
                if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                    if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                        s3a_start(8, 1, d, 0);
                    else
                        s3a_start(1, 1, 0xffffffffu, d);
                } else
                    s3a_start(1, 1, 0xffffffffu, d);
                break;
            case 0x200:
                if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                    if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                        s3a_start(16, 1, (A->cmd & 0x1000) ? dsw : d, 0);
                    else
                        s3a_start(2, 1, 0xffffffffu, (A->cmd & 0x1000) ? d : dsw);   /* colour: BYTE SWP 1 = low byte first */
                } else
                    s3a_start(2, 1, 0xffffffffu, (A->cmd & 0x1000) ? d : dsw);   /* colour: BYTE SWP 1 = low byte first */
                break;
            case 0x400:
                if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
                    if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                        s3a_start(32, 1, d, 0);
                    else
                        s3a_start(4, 1, 0xffffffffu, d);
                } else
                    s3a_start(4, 1, 0xffffffffu, d);
                break;
            default:
                break;
            }
        }
        break;

    default:
        break;
    }
}

/* Word writes to the image-transfer port carry a whole transfer unit, so they
 * are NOT two byte writes (86Box s3_accel_out_pixtrans_w). */
static void s3a_out_pixtrans_w(UINT16 val)
{
    UINT32 d;
    if (!(A->cmd & 0x100)) return;
    switch (A->cmd & 0x600) {
    case 0x000:
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40)) {
                if (A->cmd & 0x1000) val = (UINT16)((val >> 8) | (val << 8));
                d = (UINT32)val | ((UINT32)val << 16);
                s3a_start(8, 1, d, 0);
            } else {
                d = (UINT32)val | ((UINT32)val << 16);
                s3a_start(1, 1, 0xffffffffu, d);
            }
        } else {
            d = (UINT32)val | ((UINT32)val << 16);
            s3a_start(1, 1, 0xffffffffu, d);
        }
        break;
    case 0x200:
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40)) {
                if (A->cmd & 0x1000) val = (UINT16)((val >> 8) | (val << 8));
                d = (UINT32)val | ((UINT32)val << 16);
                s3a_start(16, 1, d, 0);
                break;
            }
        }
        /* Colour data: CMD b12 BYTE SWP — 1 = Intel order, the low byte is
         * the first pixel; 0 = the high byte first (DB014-B 5782-5783, 11902;
         * t64blt img_c16_swp0).  86Box never swaps colour data. */
        if (!(A->cmd & 0x1000)) val = (UINT16)((val >> 8) | (val << 8));
        d = (UINT32)val | ((UINT32)val << 16);
        s3a_start(2, 1, 0xffffffffu, d);
        break;
    case 0x400:
        d = (UINT32)val | ((UINT32)val << 16);
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40)) {
                if (A->cmd & 0x1000) val = (UINT16)((val >> 8) | (val << 8));
                d = (UINT32)val | ((UINT32)val << 16);
                s3a_start((vs.s3.crtc[0x53] & 0x08) ? 32 : 16, 1, d, 0);
            } else
                s3a_start(4, 1, 0xffffffffu, d);
        } else
            s3a_start(4, 1, 0xffffffffu, d);
        break;
    default:
        break;
    }
}

/* A dword write to the image-transfer window is TWO transfer units when the
 * programmed transfer size is 8 or 16 bits (CMD bits 10:9 = 0x000 / 0x200) —
 * the low half then the high half.  Firing only once does not merely lose the
 * high half: at 32bpp the engine's byte phase (see s3a_start's dat_buf) pairs
 * up two consecutive calls into one pixel, so a single call per dword makes
 * every pixel out of the low halves of TWO different source pixels and halves
 * the pixel count.  That is what shredded Program Manager's group icons in
 * 16.7M colour — B,G from pixel N and R from pixel N+1, black next to white
 * coming out cyan and red.  86Box s3_accel_out_pixtrans_l. */
static void s3a_out_pixtrans_l(UINT32 val)
{
    if (!(A->cmd & 0x100)) return;
    switch (A->cmd & 0x600) {
    case 0x000:
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40)) {
                if (A->cmd & 0x1000)
                    val = ((val & 0xff00ff00u) >> 8) | ((val & 0x00ff00ffu) << 8);
                s3a_start(8, 1, val, 0);
                s3a_start(8, 1, val >> 16, 0);
            } else {
                s3a_start(1, 1, 0xffffffffu, val);
                s3a_start(1, 1, 0xffffffffu, val >> 16);
            }
        } else {
            s3a_start(1, 1, 0xffffffffu, val);
            s3a_start(1, 1, 0xffffffffu, val >> 16);
        }
        break;
    case 0x200:
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40)) {
                if (A->cmd & 0x1000)
                    val = ((val & 0xff00ff00u) >> 8) | ((val & 0x00ff00ffu) << 8);
                s3a_start(16, 1, val, 0);
                s3a_start(16, 1, val >> 16, 0);
            } else {
                s3a_start(2, 1, 0xffffffffu, val);
                s3a_start(2, 1, 0xffffffffu, val >> 16);
            }
        } else {
            s3a_start(2, 1, 0xffffffffu, val);
            s3a_start(2, 1, 0xffffffffu, val >> 16);
        }
        break;
    case 0x400:
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40)) {
                /* CMD bit 12 reverses the bit order the mono mask is consumed
                 * in.  At the 32-bit transfer size that is a whole-dword byte
                 * reversal, not the 16-bit pairwise swap the smaller sizes
                 * above take (86Box s3_accel_out_pixtrans_l). */
                if (A->cmd & 0x1000)
                    val = ((val & 0xff000000u) >> 24) | ((val & 0x00ff0000u) >> 8)
                        | ((val & 0x0000ff00u) <<  8) | ((val & 0x000000ffu) << 24);
                s3a_start(32, 1, val, 0);
            } else
                s3a_start(4, 1, 0xffffffffu, val);
        } else
            s3a_start(4, 1, 0xffffffffu, val);
        break;
    default:
        break;
    }
}

/* ================================================================== */
/* Register file — read-back (86Box s3_accel_in)                       */
/* ================================================================== */

static UINT8 s3a_in_fifo(UINT16 port)
{
    UINT8 t = 0;

    switch (port) {
    case 0x82e8: return (UINT8)(A->cur_y & 0xff);
    case 0x82e9: return (UINT8)(A->cur_y >> 8);
    /* The second-edge halves are Read/Write too (DB014-B 11453, 11502, 11561,
     * 11634, 11734; t64eng rb_*). */
    case 0x82ea: return (UINT8)(A->cur_y2 & 0xff);
    case 0x82eb: return (UINT8)(A->cur_y2 >> 8);
    case 0x86e8: return (UINT8)(A->cur_x & 0xff);
    case 0x86e9: return (UINT8)(A->cur_x >> 8);
    case 0x86ea: return (UINT8)(A->cur_x2 & 0xff);
    case 0x86eb: return (UINT8)(A->cur_x2 >> 8);
    case 0x8ae8: return (UINT8)(A->desty_axstp & 0xff);
    case 0x8ae9: return (UINT8)((A->desty_axstp >> 8) & 0xff);
    case 0x8aea: return (UINT8)(A->desty_axstp2 & 0xff);
    case 0x8aeb: return (UINT8)((A->desty_axstp2 >> 8) & 0xff);
    case 0x8ee8: return (UINT8)(A->destx_distp & 0xff);
    case 0x8ee9: return (UINT8)((A->destx_distp >> 8) & 0xff);
    case 0x8eea: return (UINT8)(A->x2 & 0xff);
    case 0x8eeb: return (UINT8)(A->x2 >> 8);
    case 0x96ea: return (UINT8)(A->maj_axis_pcnt2 & 0xff);
    case 0x96eb: return (UINT8)((A->maj_axis_pcnt2 >> 8) & 0xff);
    case 0xeae8: return (UINT8)(g_pat_y & 0xff);
    case 0xeae9: return (UINT8)(g_pat_y >> 8);
    case 0xeaea: return (UINT8)(g_pat_x & 0xff);
    case 0xeaeb: return (UINT8)(g_pat_x >> 8);
    case 0x92e8: return (UINT8)(A->err_term & 0xff);
    case 0x92e9: return (UINT8)((A->err_term >> 8) & 0xff);
    case 0x92ea: return (UINT8)(A->err_term2 & 0xff);
    case 0x92eb: return (UINT8)((A->err_term2 >> 8) & 0xff);
    case 0x96e8: return (UINT8)(A->maj_axis_pcnt & 0xff);
    case 0x96e9: return (UINT8)((A->maj_axis_pcnt >> 8) & 0xff);

    case 0x9ae8:
        return 0;                            /* FIFO depth — always empty */
    case 0x9ae9:
        /* GP status.  §force-busy: 정본의 FIFO 팔은 «FIFO 안 비었거나 force_busy 면
         * 0x02(하드웨어 busy), 아니면 0x04(FIFO 비었음)» 이고 읽으면 플래그를
         * 소진한다.  우리는 동기로 그리니 FIFO 는 늘 비어 있지만, 명령 직후 한 번의
         * busy 는 재현할 수 있고 VBIOS 2D 엔진 시험이 바로 그것을 본다. */
        if (A->force_busy) {
            A->force_busy = 0;
            t |= 0x02;
            if (A->data_available) { t |= 0x01; A->data_available = 0; }
            return t;
        }
        /* AE: the full four-bit type (CMD b11 is type bit 3).  Every command
         * runs to completion inside its trigger here, so the engine is empty
         * unless a rectangle is still waiting for CPU data (t64eng gp_ae_*;
         * this switch used to read bits 15-13 alone and never set AE after a
         * polygon or trapezoid). */
        switch ((A->cmd >> 13) | ((A->cmd & 0x800) ? 8 : 0)) {
        case 2:
        case 6:
        case 7:
            /* A CPU-fed rectangle still short of its data is «executing»:
             * HDW BSY (b9) and no AE (DB014-B 11791-11793; t64res hdwbsy_wait). */
            if (A->cmd & 0x100) { if (A->sy < 0) t |= 0x04; else t |= 0x02; }
            else                t |= 0x04;
            break;
        default:
            t |= 0x04;
            break;
        }
        if (A->data_available) { t |= 0x01; A->data_available = 0; }
        return t;

    case 0x9ee8: return (UINT8)(A->short_stroke & 0xff);
    case 0x9ee9: return (UINT8)(A->short_stroke >> 8);

    case 0xa2e8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            return (UINT8)(A->bkgd_color >> 16);
        return (UINT8)(A->bkgd_color & 0xff);
    case 0xa2e9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            t = (UINT8)(A->bkgd_color >> 24);
        else
            t = (UINT8)(A->bkgd_color >> 8);
        if (!(A->multifunc[0xe] & 0x200)) A->multifunc[0xe] ^= 0x10;
        return t;
    case 0xa6e8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            return (UINT8)(A->frgd_color >> 16);
        return (UINT8)(A->frgd_color & 0xff);
    case 0xa6e9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            t = (UINT8)(A->frgd_color >> 24);
        else
            t = (UINT8)(A->frgd_color >> 8);
        if (!(A->multifunc[0xe] & 0x200)) A->multifunc[0xe] ^= 0x10;
        return t;
    case 0xaae8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            return (UINT8)(A->wrt_mask >> 16);
        return (UINT8)(A->wrt_mask & 0xff);
    case 0xaae9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            t = (UINT8)(A->wrt_mask >> 24);
        else
            t = (UINT8)(A->wrt_mask >> 8);
        if (!(A->multifunc[0xe] & 0x200)) A->multifunc[0xe] ^= 0x10;
        return t;
    case 0xaee8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            return (UINT8)(A->rd_mask >> 16);
        return (UINT8)(A->rd_mask & 0xff);
    case 0xaee9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            t = (UINT8)(A->rd_mask >> 24);
        else
            t = (UINT8)(A->rd_mask >> 8);
        if (!(A->multifunc[0xe] & 0x200)) A->multifunc[0xe] ^= 0x10;
        return t;
    case 0xb2e8:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            return (UINT8)(A->color_cmp >> 16);
        return (UINT8)(A->color_cmp & 0xff);
    case 0xb2e9:
        if (s3a_bpp() == 3 && (A->multifunc[0xe] & 0x10) && !(A->multifunc[0xe] & 0x200))
            t = (UINT8)(A->color_cmp >> 24);
        else
            t = (UINT8)(A->color_cmp >> 8);
        if (!(A->multifunc[0xe] & 0x200)) A->multifunc[0xe] ^= 0x10;
        return t;

    case 0xb6e8: return A->bkgd_mix;
    case 0xbae8: return A->frgd_mix;

    /* BEE8 read-back walks the selected register; the low byte reports the
     * multifunc write phase, the high byte advances the selector. */
    case 0xbee8:
        if (A->multifunc_phase == 1) A->multifunc_phase = 2;
        switch (A->read_sel_reg & 0xf) {
        case 0x0: return (UINT8)(A->multifunc[0x0] & 0xff);
        case 0x1: return (UINT8)(A->multifunc[0x1] & 0xff);
        case 0x2: return (UINT8)(A->multifunc[0x2] & 0xff);
        case 0x3: return (UINT8)(A->multifunc[0x3] & 0xff);
        case 0x4: return (UINT8)(A->multifunc[0x4] & 0xff);
        case 0x5: return (UINT8)(A->multifunc[0xa] & 0xff);
        case 0x6: return (UINT8)(A->multifunc[0xe] & 0xff);
        case 0x7: return (UINT8)(A->cmd & 0xff);
        case 0x8: return (UINT8)(A->subsys_cntl & 0xff);
        case 0x9: return (UINT8)(A->setup_md & 0xff);
        case 0xa: return (UINT8)(A->multifunc[0xd] & 0xff);
        default:  break;
        }
        break;
    case 0xbee9: {
        UINT16 sel = A->read_sel_reg & 0xf;
        A->read_sel_reg = (UINT16)((A->read_sel_reg + 1) & 0xf);
        switch (sel) {
        case 0x0: return (UINT8)(A->multifunc[0x0] >> 8);
        case 0x1: return (UINT8)(A->multifunc[0x1] >> 8);
        case 0x2: return (UINT8)(A->multifunc[0x2] >> 8);
        case 0x3: return (UINT8)(A->multifunc[0x3] >> 8);
        case 0x4: return (UINT8)(A->multifunc[0x4] >> 8);
        case 0x5: return (UINT8)(A->multifunc[0xa] >> 8);
        case 0x6: return (UINT8)(A->multifunc[0xe] >> 8);
        /* «0111 = 9AE8H (Bits 15-13 … forced to 0) · 1000 = 42E8H (Bits 15-12
         * … forced to 0)» (DB014-B 12551-12552) — the reference had the two
         * masks the other way round. */
        case 0x7: return (UINT8)((A->cmd >> 8) & ~0xe0);
        case 0x8: return (UINT8)((A->subsys_cntl >> 8) & ~0xf0);
        case 0x9: return (UINT8)(A->setup_md >> 8);
        case 0xa: return (UINT8)(A->multifunc[0xd] >> 8);
        default:  break;
        }
        break;
    }

    case 0xe2e8: return A->pix_trans[0];
    case 0xe2e9: return A->pix_trans[1];
    case 0xe2ea: return A->pix_trans[2];
    case 0xe2eb: return A->pix_trans[3];

    default:
        break;
    }
    return 0xff;
}

/* ================================================================== */
/* Port dispatch                                                       */
/* ================================================================== */

/* CR40 bit 0 — "enable 8514/A functions".  Below 0x8000 the setup and
 * advanced-function ports answer regardless (that is how the guest turns the
 * engine on in the first place). */
static BOOLEAN s3a_enabled(void)
{
    return (vs.s3.crtc[0x40] & 0x01) != 0;
}

static void s3a_write8(UINT16 port, UINT8 val)
{
    if (port != 0x46e8 && port != 0x46e9 && !vga_pci_io_on())
        return;                                /* decoders off (46E8 b3 / PCI04 b0) */
    if (!vga_pci_cmd_io())
        return;                                /* PCI04 b0 off — not even 46E8 (vga_device.c vga_pci_cmd_io) */
    if (port >= 0x8000) {
        /* SR9 b7 MMIO ONLY: «when MMIO is enabled» (CR53 b4 / 4AE8 b5) the
         * enhanced registers answer through the MMIO window alone — port writes
         * are ignored (DB014-B 7267-7270; t64scn sr9_mmio_only).  The MMIO path
         * enters s3a_out_fifo directly. */
        if ((vs.s3.seq[0x09] & 0x80) &&
            ((vs.s3.crtc[0x53] & 0x10) || (A->advfunc_cntl & 0x20)))
            return;
        if (!s3a_enabled()) {
            /* A command written with the engine disabled is the failure mode
             * that looks like "the screen was not cleared", so count it. */
            if (port == 0x9ae9) g_accdbg.dropped++;
            return;
        }
        s3a_out_fifo(port, val);
        return;
    }
    switch (port) {
    case 0x42e8:
        A->subsys_stat = (UINT8)(A->subsys_stat & ~val);
        A->subsys_cntl = (A->subsys_cntl & 0xff00) | val;
        vga_vint_update();                     /* status cleared (DB014-B 4652-4654) */
        break;
    case 0x42e9:
        A->subsys_cntl = (UINT16)((A->subsys_cntl & 0xff) | (val << 8));
        /* GE-RST 10 = Graphics Engine Software Reset (DB014-B 11371-11375): the
         * command in progress is abandoned, so the engine reads idle (t64res
         * gerst_idle).  What else a reset clears is not stated. */
        if ((val & 0xC0) == 0x80) {
            A->sy = -1; A->ssv_state = 0; A->force_busy = 0;
            A->data_available = 0; A->dat_count = 0;
        }
        vga_vint_update();                     /* enables b11-8 */
        break;
    case 0x46e8: A->setup_md = (A->setup_md & 0xff00) | val;
                 vga_mem_ept_update(); vbe_lfb_reeval();   /* b3/b4 decode (vga_pci_io_on) */
                 break;
    case 0x46e9: A->setup_md = (UINT16)((A->setup_md & 0xff) | (val << 8)); break;
    case 0x4ae8:
        A->advfunc_cntl = val;
        s3a_recalc_width();
        vga_vint_update();                     /* b0: VGA vs Enhanced interrupt sources */
        vbe_lfb_reeval();                      /* b4 opens the linear window (§lfb-gate) */
        /* Bit 4 enables linear addressing and bit 5 the MMIO window; both take
         * the banked 0xA0000 aperture away from the card (86Box calls
         * s3_updatemapping on this write for exactly that reason). */
        s3_update_mapping();
        break;
    default:
        break;
    }
}

static UINT8 s3a_read8(UINT16 port)
{
    if (!vga_pci_io_on()) return 0xff;         /* decoders off (46E8 b3 / PCI04 b0) */
    if (port >= 0x8000) {
        if (!s3a_enabled()) return 0xff;
        return s3a_in_fifo(port);
    }
    switch (port) {
    case 0x42e8:
        /* Bit 7 mirrors "enhanced 8bpp modes" (CR3A bit 4). */
        s3v_vsync_observe();                   /* §vsync-lazy — VSY 비트를 읽기 전에 지난 귀선을 적용 */
        return (UINT8)(A->subsys_stat | ((vs.s3.crtc[0x3a] & 0x10) ? 0x80 : 0x00));
    case 0x42e9: return (UINT8)(A->subsys_cntl >> 8);
    case 0x4ae8: return A->advfunc_cntl;
    case 0x4ae9: return 0x00;
    default:     return 0xff;
    }
}

/* Word/dword access.  Our I/O dispatcher does not decompose sizes (see
 * ioport.h), so every claimed width is registered explicitly: the image
 * transfer port takes a whole unit per access, everything else is the two
 * (or four) byte writes the real decoder performs. */
static void s3a_write16(UINT16 port, UINT16 val)
{
    if (port == 0xe2e8 || port == 0xe2ea) {
        if (!s3a_enabled()) return;
        s3a_out_pixtrans_w(val);
        return;
    }
    s3a_write8(port, (UINT8)val);
    s3a_write8((UINT16)(port + 1), (UINT8)(val >> 8));
}


/* Port-side reads.  SR9 b7: with MMIO on «only memory-mapped I/O register
 * accesses are allowed» (DB014-B 7267-7270) — port reads do not answer either
 * (t64res sr9_port_rd).  The MMIO path calls s3a_read8 directly. */
static UINT8 s3a_port_read8(UINT16 port)
{
    if (port >= 0x8000 && (vs.s3.seq[0x09] & 0x80) &&
        ((vs.s3.crtc[0x53] & 0x10) || (A->advfunc_cntl & 0x20)))
        return 0xff;
    return s3a_read8(port);
}
static UINT16 s3a_port_read16(UINT16 port)
{
    return (UINT16)((UINT16)s3a_port_read8(port) |
                    ((UINT16)s3a_port_read8((UINT16)(port + 1)) << 8));
}
static UINT32 s3a_port_read32(UINT16 port)
{
    return (UINT32)s3a_port_read16(port) | ((UINT32)s3a_port_read16((UINT16)(port + 2)) << 16);
}

static void s3a_write32(UINT16 port, UINT32 val)
{
    if (port == 0xe2e8) {
        if (!s3a_enabled()) return;
        s3a_out_pixtrans_l(val);
        return;
    }
    s3a_write16(port, (UINT16)val);
    s3a_write16((UINT16)(port + 2), (UINT16)(val >> 16));
}


/* ================================================================== */
/* §mmio-alias — the same register file, addressed as memory           */
/* ================================================================== */
/*
 * Everything above is also reachable as MEMORY, and that is the form the S3
 * Windows drivers use: the "old MMIO" window at 0xA0000 (CR53 bit 4 or
 * ADVFUNC_CNTL bit 5) and the "new MMIO" window 16 MB above the linear
 * aperture (CR53 bit 3).  Until this existed a Trio64 driver programmed
 * nothing at all — it never touches the I/O ports.
 *
 * 86Box: s3_accel_write / _w / _l and s3_accel_read / _w / _l, plus the
 * s3_accel_write_fifo family they hand off to.  Two chip constants collapse
 * the branching:
 *   · s3_enable_fifo() returns 1 unconditionally on the Trio64, so only the
 *     queued arm of the top-level handlers exists here.  (We then execute
 *     synchronously — §chip scope — so the queue is just a call.)
 *   · packed_mmio is 1 on the Trio32/Trio64 and the Vision964 up, which turns
 *     on the §packed image below.
 *
 * ★Which window an access arrived through is NOT what selects the decode: the
 * reference gives both mappings the same handler and that handler asks
 * CR53 bit 3.  So with both windows open, an access to 0xA0000 is decoded with
 * new-MMIO rules.  Mirrored deliberately rather than fixed.
 *
 * Not ported, with the reason:
 *   · offsets 0x8000-0x803F are PCI config space, reachable only through the
 *     new-MMIO window (the reference gates that block on CR53 bit 3 as well).
 *   · 0x8180-0x81FF is the streams processor and 0x10000+ the Vision968 video
 *     engine.  Neither exists on a Trio64; the reference decodes them from a
 *     shared handler, we let them fall through to a register file that does
 *     not answer, which is what the part does.
 */

/* 86Box WRITE8(addr, var, val) — byte lane select into a 16-bit register. */
#define S3A_WRITE8(lane, var, val)                                             \
    do {                                                                       \
        if (lane) (var) = (UINT16)(((var) & 0x00ffu) | ((UINT16)(val) << 8));  \
        else      (var) = (UINT16)(((var) & 0xff00u) | (UINT8)(val));          \
    } while (0)

static BOOLEAN s3a_new_mmio(void)  { return (vs.s3.crtc[0x53] & 0x08) != 0; }
static UINT32  s3a_mmio_mask(void) { return s3a_new_mmio() ? 0x1ffffu : 0xffffu; }

typedef enum {
    S3A_PACKED_NONE,   /* no entry — the offset already IS the port number */
    S3A_PACKED_DONE,   /* serviced in place                                */
    S3A_PACKED_PORT,   /* replay the byte on the port handed back          */
} s3a_packed_t;

/*
 * §packed — the compact image at 0x8100-0x816E.  Two bytes per register where
 * the 0x*2E8 image spends four, and the multifunc file is written straight
 * through instead of via the BEE8 index/data handshake.  86Box
 * s3_accel_write_fifo, the `if (s3->packed_mmio)` block.
 */
static s3a_packed_t s3a_packed(UINT32 off, UINT8 val, UINT16 *port)
{
    UINT32 lane = off & 1;
    UINT16 p;

    switch (off & 0x1fffe) {
    case 0x8100: p = 0x82e8; break;                     /* ALT_CURXY    */
    case 0x8102: p = 0x86e8; break;
    case 0x8104: p = 0x82ea; break;                     /* ALT_CURXY2   */
    case 0x8106: p = 0x86ea; break;
    case 0x8108: p = 0x8ae8; break;                     /* ALT_STEP     */
    case 0x810a: p = 0x8ee8; break;
    case 0x810c: p = 0x8aea; break;                     /* ALT_STEP2    */
    case 0x810e: p = 0x8eea; break;
    case 0x8110: p = 0x92e8; break;                     /* ALT_ERR      */
    case 0x8112: p = 0x92ea; break;                     /* ERR_TERM2 (t64blt mm_err2) */
    case 0x8118: p = 0x9ae8; break;                     /* ALT_CMD      */
    case 0x811a: p = 0x9aea; break;
    case 0x811c: p = 0x9ee8; break;                     /* SHORT_STROKE */
    case 0x8120: p = 0xa2e8; break;                     /* BKGD_COLOR   */
    case 0x8122: p = 0xa2ea; break;
    case 0x8124: p = 0xa6e8; break;                     /* FRGD_COLOR   */
    case 0x8126: p = 0xa6ea; break;
    case 0x8128: p = 0xaae8; break;                     /* WRT_MASK     */
    case 0x812a: p = 0xaaea; break;
    case 0x812c: p = 0xaee8; break;                     /* RD_MASK      */
    case 0x812e: p = 0xaeea; break;
    case 0x8130: p = 0xb2e8; break;                     /* COLOR_CMP    */
    case 0x8132: p = 0xb2ea; break;
    case 0x8134: p = 0xb6e8; break;                     /* ALT_MIX: bkgd */
    case 0x8136: p = 0xbae8; break;                     /*        ...frgd */

    case 0x8138: S3A_WRITE8(lane, A->multifunc[0x1], val); return S3A_PACKED_DONE;
    case 0x813a: S3A_WRITE8(lane, A->multifunc[0x2], val); return S3A_PACKED_DONE;
    case 0x813c: S3A_WRITE8(lane, A->multifunc[0x3], val); return S3A_PACKED_DONE;
    case 0x813e: S3A_WRITE8(lane, A->multifunc[0x4], val); return S3A_PACKED_DONE;
    case 0x8140: S3A_WRITE8(lane, A->multifunc[0xa], val); return S3A_PACKED_DONE;
    case 0x8142: S3A_WRITE8(lane, A->multifunc[0xd], val); return S3A_PACKED_DONE;
    case 0x8144: S3A_WRITE8(lane, A->multifunc[0xe], val); return S3A_PACKED_DONE;
    case 0x8146: S3A_WRITE8(lane, A->multifunc[0xf], val);             /* READ_SEL, as BEE8 index F */
                 A->read_sel_reg = (UINT16)(A->multifunc[0xf] & 0xfff); return S3A_PACKED_DONE;
    case 0x8148: S3A_WRITE8(lane, A->multifunc[0x0], val); return S3A_PACKED_DONE;

    case 0x814a: p = 0x96e8; break;                     /* MAJ_AXIS_PCNT */
    case 0x814c: p = 0x96ea; break;
    /* ROPMIX (D2E8) and E6E8/EEE8 are Vision868/968 registers the Trio64 does
     * not have — those ports are not decoded, so the write lands nowhere.
     * EAE8/EAEA (8168/816A) ARE the Trio64's PAT_Y/PAT_X (§t64-pat). */
    case 0x8150: p = 0xd2e8; break;
    case 0x8154: p = 0x8ee8; break;
    case 0x8156: p = 0x96e8; break;
    case 0x8164: p = 0xe6e8; break;
    case 0x8166: p = 0xe6ea; break;
    case 0x8168: p = 0xeae8; break;
    case 0x816a: p = 0xeaea; break;
    case 0x816c: p = 0xeee8; break;
    case 0x816e: p = 0xeeea; break;
    default:     return S3A_PACKED_NONE;
    }

    *port = (UINT16)(p | lane);
    return S3A_PACKED_PORT;
}

/* CPU image data written a byte at a time.  The two windows disagree on the
 * shape: through the new-MMIO window the reference always takes the 8-bit
 * form, the old one discriminates on CMD[10:9] the way the ports do. */
static void s3a_out_pixtrans_b(UINT8 val, BOOLEAN new_mmio)
{
    UINT32 d = (UINT32)val * 0x01010101u;

    if (!(A->cmd & 0x100)) return;

    if (!new_mmio && (A->cmd & 0x600) == 0x200) {
        if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
            if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
                s3a_start(16, 1, d, 0);
            else
                s3a_start(2, 1, 0xffffffffu, d);
        } else
            s3a_start(2, 1, 0xffffffffu, d);
        return;
    }

    if (((A->multifunc[0xa] & 0xc0) == 0x80) || (A->cmd & 0x02)) {
        if (((A->frgd_mix & 0x60) != 0x40) || ((A->bkgd_mix & 0x60) != 0x40))
            s3a_start(8, 1, d, 0);
        else
            s3a_start(1, 1, 0xffffffffu, d);
    } else
        s3a_start(1, 1, 0xffffffffu, d);
}

/* 86Box s3_accel_write_fifo — the byte that reaches the register file after
 * the §packed image has had its say. */
static void s3a_mmio_write_fifo8_body(UINT32 off, UINT8 val);
static void s3a_mmio_write_fifo8(UINT32 off, UINT8 val)
{
    g_s3a_mmio_wr = TRUE;                     /* S3A_CMR32B — MMIO is always 32-bit */
    s3a_mmio_write_fifo8_body(off, val);
    g_s3a_mmio_wr = FALSE;
}
static void s3a_mmio_write_fifo8_body(UINT32 off, UINT8 val)
{
    UINT16 port = (UINT16)(off & 0xffff);

    switch (s3a_packed(off, val, &port)) {
    case S3A_PACKED_DONE: return;
    case S3A_PACKED_PORT: off = port; break;
    case S3A_PACKED_NONE: break;
    }

    if (s3a_new_mmio()) {
        if ((off & 0x1ffff) < 0x8000) s3a_out_pixtrans_b(val, TRUE);
        else                          s3a_out_fifo((UINT16)(off & 0xffff), val);
        return;
    }
    if (off & 0x8000) s3a_out_fifo((UINT16)(off & 0xffff), val);
    else              s3a_out_pixtrans_b(val, FALSE);
}

static void s3a_mmio_write8(UINT32 off, UINT8 val)
{
    UINT32 a = off & s3a_mmio_mask();

    if (a < 0x8000) { s3a_mmio_write_fifo8(a, val); return; }

    if (a >= 0x83b0 && a <= 0x83df) {          /* VGA port alias */
        vga_port_write((UINT16)(a & 0x3ff), val);
        return;
    }
    switch (a) {
    case 0x8504:                               /* SUBSYS_STAT, write-1-to-clear */
        A->subsys_stat = (UINT8)(A->subsys_stat & ~val);
        vga_vint_update();
        return;
    case 0x8505:
        /* SUBSYS_CNTL here is the interrupt-enable mask, a different register
         * from the one port 0x42E9 writes (86Box keeps the two in separate
         * fields).  We raise no engine interrupt, so nothing consumes it and
         * the old-MMIO read path does not decode it either — dropped. */
        return;
    case 0x850c:                               /* ADVFUNC_CNTL = port 0x4AE8 */
        s3a_write8(0x4ae8, val);
        return;
    default:
        s3a_mmio_write_fifo8(a, val);
        return;
    }
}

/* 86Box s3_accel_write_fifo_w. */
static void s3a_mmio_write_fifo16(UINT32 off, UINT16 val)
{
    if ((off & 0x1fffe) < 0x8000) { s3a_out_pixtrans_w(val); return; }
    /* The packed alias of SHORT_STROKE takes the whole word at once — both
     * halves are strokes, and the order depends on CMD bit 12. */
    if ((off & 0x1fffe) == 0x811c) { s3a_write16(0x9ee8, val); return; }
    if ((off & 0x1fffe) < 0x10000) {
        s3a_mmio_write_fifo8(off,     (UINT8)val);
        s3a_mmio_write_fifo8(off + 1, (UINT8)(val >> 8));
    }
}

static void s3a_mmio_write16(UINT32 off, UINT16 val)
{
    UINT32 a = off & (s3a_mmio_mask() - 1u);

    if (a < 0x8000) { s3a_out_pixtrans_w(val); return; }

    switch (a) {
    case 0x83c8: case 0x83ca: case 0x83d4:
        s3a_mmio_write8(a,     (UINT8)val);
        s3a_mmio_write8(a + 1, (UINT8)(val >> 8));
        return;
    default:
        s3a_mmio_write_fifo16(a, val);
        return;
    }
}

/* 86Box s3_accel_write_fifo_l.  Note that a dword at the image transfer PORT
 * (0xE2E8) is NOT a long pixel transfer here: on this chip the reference walks
 * it out as four bytes into the register file. */
static void s3a_mmio_write_fifo32(UINT32 off, UINT32 val)
{
    if ((off & 0x1fffc) < 0x8000) { s3a_out_pixtrans_l(val); return; }
    if ((off & 0x1fffc) < 0x10000) {
        s3a_mmio_write_fifo8(off,     (UINT8)val);
        s3a_mmio_write_fifo8(off + 1, (UINT8)(val >> 8));
        s3a_mmio_write_fifo8(off + 2, (UINT8)(val >> 16));
        s3a_mmio_write_fifo8(off + 3, (UINT8)(val >> 24));
    }
}

static void s3a_mmio_write32(UINT32 off, UINT32 val)
{
    UINT32 a = off & (s3a_mmio_mask() - 3u);

    if (a < 0x8000) { s3a_out_pixtrans_l(val); return; }

    switch (a) {
    case 0x8504:
        A->subsys_stat = (UINT8)(A->subsys_stat & ~(val & 0xff));
        vga_vint_update();
        return;                                /* high half = interrupt mask */
    case 0x850c:
        s3a_write8(0x4ae8, (UINT8)val);
        return;
    case 0x8118:
        /* ALT_CMD: «CMD in the lower word (15-0) and CMD2 in the upper word»
         * (DB014-B 6639-6641) arrive in ONE write, so CMD2 is in place before
         * the CMD high byte fires the command (t64eng mm_trapb). */
        s3a_mmio_write16(0x811a, (UINT16)(val >> 16));
        s3a_mmio_write16(0x8118, (UINT16)val);
        return;
    default:
        s3a_mmio_write_fifo32(a, val);
        return;
    }
}

static UINT8 s3a_mmio_read8(UINT32 off)
{
    if (s3a_new_mmio()) {
        UINT32 a = off & 0x1ffff;
        if (a >= 0x83b0 && a <= 0x83df) return vga_port_read((UINT16)(a & 0x3ff));
        if (a == 0x8504) { s3v_vsync_observe(); return A->subsys_stat; }   /* §vsync-lazy */
        if (a == 0x8505) return 0x00;          /* interrupt mask, see write */
        return s3a_read8((UINT16)(a & 0xffff));
    }
    if (off & 0x8000) return s3a_read8((UINT16)(off & 0xffff));
    /* Below 0x8000 a read is the CPU pulling image data back out of the
     * engine.  s3_cpu_dest() is 0 from the Vision964 up, so that direction
     * does not exist on this part (§chip scope) and the reference leaves its
     * accumulator at 0. */
    return 0x00;
}

static UINT16 s3a_mmio_read16(UINT32 off)
{
    if (s3a_new_mmio()) {
        if ((off & 0x1fffe) == 0x811c) return A->short_stroke;
        return (UINT16)((UINT16)s3a_mmio_read8(off) |
                        ((UINT16)s3a_mmio_read8(off + 1) << 8));
    }
    if (off & 0x8000) {
        if ((off & 0xffff) == 0x811c) return A->short_stroke;
        UINT32 a = off & 0xfffe;
        return (UINT16)((UINT16)s3a_mmio_read8(a) |
                        ((UINT16)s3a_mmio_read8(a + 1) << 8));
    }
    return 0x0000;
}

static UINT32 s3a_mmio_read32(UINT32 off)
{
    if (s3a_new_mmio())
        return (UINT32)s3a_mmio_read16(off) |
               ((UINT32)s3a_mmio_read16(off + 2) << 16);

    if (off & 0x8000) {
        UINT32 a = off & 0xfffc;
        return (UINT32)s3a_mmio_read8(a)
             | ((UINT32)s3a_mmio_read8(a + 1) << 8)
             | ((UINT32)s3a_mmio_read8(a + 2) << 16)
             | ((UINT32)s3a_mmio_read8(a + 3) << 24);
    }
    return 0x00000000;
}

/* MMFF20, the DDC serial port.  The DB014-B book defines no such register ("supports DDC" and
 * nothing more), so 86Box is the judge: vid_s3.c decodes it here, behind CR40 b0 like the rest. */
UINT32 s3_ddc_port_read(void);
void   s3_ddc_port_write(UINT32 off, UINT32 value, UINT32 size);

void s3_accel_mmio_write(UINT32 off, UINT32 value, UINT32 size)
{
    if (!s3a_enabled()) return;               /* CR40 bit 0 gates the window */
    if ((off & ~3u) == 0xFF20) { s3_ddc_port_write(off, value, size); return; }
    switch (size) {
    case 1:  s3a_mmio_write8(off, (UINT8)value);   break;
    case 2:  s3a_mmio_write16(off, (UINT16)value); break;
    default: s3a_mmio_write32(off, value);         break;
    }
}

UINT32 s3_accel_mmio_read(UINT32 off, UINT32 size)
{
    /* With the 8514/A functions off the window floats: the reference returns
     * all-ones at every width. */
    if (!s3a_enabled())
        return (size >= 4) ? 0xffffffffu : ((1u << (size * 8)) - 1u);

    if ((off & ~3u) == 0xFF20) {
        UINT32 v = s3_ddc_port_read() >> ((off & 3u) * 8u);
        return (size >= 4) ? v : (v & ((1u << (size * 8)) - 1u));
    }
    switch (size) {
    case 1:  return s3a_mmio_read8(off);
    case 2:  return s3a_mmio_read16(off);
    default: return s3a_mmio_read32(off);
    }
}

/* The port set a Trio64 decodes (86Box s3_io_set, the `chip == S3_TRIO64`
 * arm, plus EAE8 PAT_Y/PAT_X which the databook gives the Trio64, §t64-pat).
 * 0xD2E8 (ROPMIX) and 0xE6E8/0xEEE8 belong to the Vision868/968 and are
 * deliberately absent — claiming them would make us answer where the real
 * part floats the bus. */
static const UINT16 s3a_port_bases[] = {
    0x42e8, 0x46e8, 0x4ae8,                                  /* setup / advfunc */
    0x82e8, 0x86e8, 0x8ae8, 0x8ee8, 0x92e8, 0x96e8,          /* coordinates     */
    0x9ae8, 0x9ee8,                                          /* command / SSV   */
    0xa2e8, 0xa6e8, 0xaae8, 0xaee8,                          /* colours / masks */
    0xb2e8, 0xb6e8, 0xbae8, 0xbee8,                          /* compare / mixes */
    0xcae8, 0xe2e8, 0xeae8, 0xfee8,
};

/* How many byte ports each base decodes.  Four for the registers the Trio64
 * widened to two 16-bit halves; two for the rest. */
static UINT16 s3a_port_count(UINT16 base)
{
    switch (base) {
    case 0x82e8: case 0x86e8: case 0x8ae8: case 0x8ee8:
    case 0x92e8: case 0x96e8:
    case 0xa2e8: case 0xa6e8: case 0xaae8: case 0xaee8:
    case 0xb2e8: case 0xe2e8: case 0xeae8:
    case 0x9ae8:              /* + CMD2 at 9AEA (DB014-B 11973-11976) */
        return 4;
    default:
        return 2;
    }
}

void s3_accel_dbg_dump(void)
{
    serial_printf("[ACCDBG] trig=%u drop=%u px=%u cmd=%04x c=(%u,%u) "
                  "wh=%ux%u frgd=%08x wm=%08x mix=%02x/%02x "
                  "w=%u bpp=%u dstbase=%06x cr40=%02x cr50=%02x adv=%02x "
                  "cr53=%02x cr58=%02x cr59=%02x cr5a=%02x dark=%d\n",
                  (UINT64)g_accdbg.triggers, (UINT64)g_accdbg.dropped,
                  (UINT64)g_accdbg.px, (UINT64)g_accdbg.cmd,
                  (UINT64)g_accdbg.cur_x, (UINT64)g_accdbg.cur_y,
                  (UINT64)(g_accdbg.maj_axis + 1u), (UINT64)(g_accdbg.height + 1u),
                  (UINT64)g_accdbg.frgd, (UINT64)g_accdbg.wrt_mask,
                  (UINT64)g_accdbg.frgd_mix, (UINT64)g_accdbg.bkgd_mix,
                  (UINT64)g_accdbg.width, (UINT64)g_accdbg.bpp,
                  (UINT64)g_accdbg.dest0, (UINT64)vs.s3.crtc[0x40],
                  (UINT64)vs.s3.crtc[0x50], (UINT64)A->advfunc_cntl,
                  (UINT64)vs.s3.crtc[0x53], (UINT64)vs.s3.crtc[0x58],
                  (UINT64)vs.s3.crtc[0x59], (UINT64)vs.s3.crtc[0x5a],
                  (INT64)(s3_banked_window_dark() ? 1 : 0));
}

/* 0x02E8 — the 8514/A register file's BASE: DISP_STAT on read, H_TOTAL on write.
 *
 * ★Read-only here, exactly as the reference registers it: vid_s3.c s3_io_set()
 * does `io_sethandler(0x02e8, 0x0002, s3_in, NULL, NULL, NULL, NULL, NULL, s3)`
 * — a byte read handler and NOTHING else, so a write falls off the bus.  The
 * write side (H_TOTAL) is an 8514/A CRTC register the S3 does not drive from
 * here, and claiming writes we do not implement would swallow them silently.
 *
 * The status itself, from the reference's `case 0x2e8`: zero, except bit 1 on
 * the scanline that starts vertical retrace AND only while the 8514/A advanced
 * function is enabled (ADVFUNC_CNTL bit 2).  ★Note the AND — a driver that has
 * not turned the accelerator on reads a flat 0x00, which is still very
 * different from open bus.
 *
 * 0x02E9 is decoded (width 2) but has no register behind it — the reference's
 * s3_in has no case for it and falls through to 0xFF.  Measured: the oracle
 * answers 323 reads of 0x2E9 with FF, and we were answering the same value by
 * *accident* (nobody decoded it).  Decoding it and returning FF is the same
 * byte for the guest and the truthful model.
 *
 * ★SCOPE — Trio64 only.  86Box splits the family by file: vid_s3.c (Trio64 and
 * its siblings) registers 0x02E8; vid_s3_virge.c does NOT mention the port at
 * all, so a ViRGE leaves it undecoded.  Our stack models exactly those two S3s,
 * so "S3 but not ViRGE" is vga_s3_is_trio64().  Cirrus never reaches this
 * function — s3_accel_init returns early for a non-S3 card. */
static UINT8 s3_dispstat_read8(UINT16 port)
{
    if (port != 0x02E8)
        return 0xFF;                       /* 0x02E9 — decoded, nothing behind */
    if (!(A->advfunc_cntl & 0x04))
        return 0x00;                       /* 8514/A advanced function off */
    return vga_in_vsync_first_line() ? (UINT8)0x02 : (UINT8)0x00;
}

void s3_accel_init(void)
{
    if (!vga_card_is_s3()) return;

    /* §disp-stat — see s3_dispstat_read8.  Trio64 only, read-only, width 2. */
    if (vga_s3_is_trio64()) {
        ioport_set_read8(0x02E8, s3_dispstat_read8);
        ioport_set_read8(0x02E9, s3_dispstat_read8);
        ioport_set_bus(0x02E8, 2, TRUE);   /* behind the PCI VGA decode */
        extern UINT8 trio_102_read8(UINT16 port);
        extern void  trio_102_write8(UINT16 port, UINT8 v);
        ioport_set_read8 (0x0102, trio_102_read8);    /* Setup Option Select (vga_device.c) */
        ioport_set_write8(0x0102, trio_102_write8);
    }

    A->width    = 1024;          /* 86Box s3_init */
    A->wrt_mask = 0xffffffffu;
    A->rd_mask  = 0xffffffffu;

    for (UINTN i = 0; i < sizeof(s3a_port_bases) / sizeof(s3a_port_bases[0]); i++) {
        UINT16 base = s3a_port_bases[i];
        UINT16 n    = s3a_port_count(base);
        for (UINT16 k = 0; k < n; k++) {
            ioport_set_read8 ((UINT16)(base + k), s3a_port_read8);
            ioport_set_write8((UINT16)(base + k), s3a_write8);
        }
        for (UINT16 k = 0; k < n; k += 2) {
            ioport_set_read16 ((UINT16)(base + k), s3a_port_read16);
            ioport_set_write16((UINT16)(base + k), s3a_write16);
        }
        if (n == 4) {
            ioport_set_read32 (base, s3a_port_read32);
            ioport_set_write32(base, s3a_write32);
        }
        /* The engine sits behind the PCI VGA decode, not on ISA. */
        ioport_set_bus(base, n, TRUE);
    }

    serial_print("[VGA] S3 legacy Enhanced Commands engine: ports 0x*2E8 claimed\n");
}

/* ================================================================== */
/* §exchange — the register file as a snapshot payload                 */
/*                                                                     */
/* Field-for-field, no derivation on either side.  ★That is the whole  */
/* point: the two functions below are exact inverses over the same     */
/* field list, so a field added to one and forgotten in the other is a */
/* silent divergence — which is why the list is kept in the SAME order */
/* as the struct in s3_accel.h, and why the struct's size is asserted  */
/* against 86Box's mirror rather than trusted.                         */
/*                                                                     */
/* `width` is absent on purpose (one ledger): it is recomputed from    */
/* CR50/CR31/CR3A by s3a_recalc_width() at every command start, and    */
/* those registers ride in the exchange core.  Carrying it as well     */
/* would give the same fact two homes that can disagree.               */
/*                                                                     */
/* No FIFO drain here, unlike the oracle's twin (osa_s3_accel_get):    */
/* we execute commands synchronously on the I/O thread, so there is    */
/* never a queued-but-unexecuted command at a safepoint — that is the  */
/* `s3_enable_fifo(s3) == 0` side of §chip scope at the top of this    */
/* file, and it is why our status port always reads "empty".           */
/* ================================================================== */

void s3_accel_snap_capture(s3_accel_snap_t *a)
{
    for (UINTN i = 0; i < sizeof(*a); i++) ((UINT8 *)a)[i] = 0;

    a->subsys_cntl    = A->subsys_cntl;
    a->subsys_stat    = A->subsys_stat;
    a->advfunc_cntl   = A->advfunc_cntl;
    a->setup_md       = A->setup_md;
    a->cur_x          = A->cur_x;
    a->cur_y          = A->cur_y;
    a->cur_x2         = A->cur_x2;
    a->cur_y2         = A->cur_y2;
    a->cur_x_overflow = A->cur_x_overflow;
    a->destx_overflow = A->destx_overflow;
    a->desty_axstp    = A->desty_axstp;
    a->desty_axstp2   = A->desty_axstp2;
    a->destx_distp    = A->destx_distp;
    a->x2             = A->x2;
    a->err_term       = A->err_term;
    a->err_term2      = A->err_term2;
    a->maj_axis_pcnt  = A->maj_axis_pcnt;
    a->maj_axis_pcnt2 = A->maj_axis_pcnt2;
    a->cmd            = A->cmd;
    a->cmd2           = A->cmd2;
    a->short_stroke   = A->short_stroke;
    a->bkgd_color     = A->bkgd_color;
    a->frgd_color     = A->frgd_color;
    a->wrt_mask       = A->wrt_mask;
    a->rd_mask        = A->rd_mask;
    a->color_cmp      = A->color_cmp;
    a->bkgd_mix       = A->bkgd_mix;
    a->frgd_mix       = A->frgd_mix;
    a->multifunc_cntl = A->multifunc_cntl;
    for (UINTN i = 0; i < 16; i++) a->multifunc[i] = A->multifunc[i];
    a->height          = A->height;
    a->read_sel_reg    = A->read_sel_reg;
    a->multifunc_phase = A->multifunc_phase;
    a->data_available  = A->data_available;
    for (UINTN i = 0; i < 4; i++) a->pix_trans[i] = A->pix_trans[i];

    a->sx              = A->sx;
    a->sy              = A->sy;
    a->cx              = A->cx;
    a->cy              = A->cy;
    a->dx              = A->dx;
    a->dy              = A->dy;
    a->src             = A->src;
    a->dest            = A->dest;
    a->pattern         = A->pattern;
    a->ssv_state       = A->ssv_state;
    a->ssv_dir         = A->ssv_dir;
    a->ssv_draw        = A->ssv_draw;
    a->point_1_updated = A->point_1_updated;
    a->point_2_updated = A->point_2_updated;
    a->ssv_len         = A->ssv_len;
    a->poly_cx         = A->poly_cx;
    a->poly_cx2        = A->poly_cx2;
    a->poly_cy         = A->poly_cy;
    a->poly_cy2        = A->poly_cy2;
    a->poly_dx1        = A->poly_dx1;
    a->poly_dx2        = A->poly_dx2;
    a->poly_x          = A->poly_x;
    a->dat_buf         = A->dat_buf;
    a->dat_count       = A->dat_count;
}

void s3_accel_snap_apply(const s3_accel_snap_t *a)
{
    A->subsys_cntl    = a->subsys_cntl;
    A->subsys_stat    = a->subsys_stat;
    A->advfunc_cntl   = a->advfunc_cntl;
    A->setup_md       = a->setup_md;
    { extern UINT8 g_trio_slp; g_trio_slp = 1; }   /* 102H is not in the payload: a saved machine was awake */
    A->cur_x          = a->cur_x;
    A->cur_y          = a->cur_y;
    A->cur_x2         = a->cur_x2;
    A->cur_y2         = a->cur_y2;
    A->cur_x_overflow = a->cur_x_overflow;
    A->destx_overflow = a->destx_overflow;
    A->desty_axstp    = a->desty_axstp;
    A->desty_axstp2   = a->desty_axstp2;
    A->destx_distp    = a->destx_distp;
    A->x2             = a->x2;
    A->err_term       = a->err_term;
    A->err_term2      = a->err_term2;
    A->maj_axis_pcnt  = a->maj_axis_pcnt;
    A->maj_axis_pcnt2 = a->maj_axis_pcnt2;
    A->cmd            = a->cmd;
    A->cmd2           = a->cmd2;
    A->short_stroke   = a->short_stroke;
    A->bkgd_color     = a->bkgd_color;
    A->frgd_color     = a->frgd_color;
    A->wrt_mask       = a->wrt_mask;
    A->rd_mask        = a->rd_mask;
    A->color_cmp      = a->color_cmp;
    A->bkgd_mix       = a->bkgd_mix;
    A->frgd_mix       = a->frgd_mix;
    A->multifunc_cntl = a->multifunc_cntl;
    for (UINTN i = 0; i < 16; i++) A->multifunc[i] = a->multifunc[i];
    A->height          = a->height;
    A->read_sel_reg    = a->read_sel_reg;
    A->multifunc_phase = a->multifunc_phase;
    A->data_available  = a->data_available;
    for (UINTN i = 0; i < 4; i++) A->pix_trans[i] = a->pix_trans[i];

    A->sx              = a->sx;
    A->sy              = a->sy;
    A->cx              = a->cx;
    A->cy              = a->cy;
    A->dx              = a->dx;
    A->dy              = a->dy;
    A->src             = a->src;
    A->dest            = a->dest;
    A->pattern         = a->pattern;
    A->ssv_state       = a->ssv_state;
    A->ssv_dir         = a->ssv_dir;
    A->ssv_draw        = a->ssv_draw;
    A->point_1_updated = a->point_1_updated;
    A->point_2_updated = a->point_2_updated;
    A->ssv_len         = a->ssv_len;
    A->poly_cx         = a->poly_cx;
    A->poly_cx2        = a->poly_cx2;
    A->poly_cy         = a->poly_cy;
    A->poly_cy2        = a->poly_cy2;
    A->poly_dx1        = a->poly_dx1;
    A->poly_dx2        = a->poly_dx2;
    A->poly_x          = a->poly_x;
    A->dat_buf         = a->dat_buf;
    A->dat_count       = a->dat_count;

    /* The one derived value the block does not carry — recomputed from the
     * CRTC bytes the exchange core just restored, exactly as a command start
     * would.  Without it a load into a machine that had a different stride
     * would draw the first blit at the OLD pitch. */
    s3a_recalc_width();
}
