/*
 * vga_raster.c — scanline scan-out: the CRTC walk on the render worker.
 * Design: docs/device/DESIGN-VGA-RASTER.md.  Reference: 86Box vid_svga.c
 * svga_poll() — the per-line state machine below is that function's shape
 * with the timer replaced by t(vc) on our grid.
 *
 * Runs on the render worker (timer_register, non-bsp, band period).  Every
 * line is drawn from the live register file and live VRAM at the moment the
 * worker gets to it.  The two edge-sampled registers are taken «as of the
 * edge» from timestamped write histories (vga_raster.h §edge-latch).
 */
#include "guest/vga/vga_raster.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_device.h"
#include "guest/vga/render.h"
#include "guest/vga/cirrus_gd54xx.h"   /* cirrus_start_latch — the one reader */
#include "guest/vga/vga_trace.h"       /* VGATR_K_NONE */
#include "render/render_ctx.h"
#include "render/surface.h"
#include "tools/tsc.h"
#include "tools/serial.h"
#include "tools/timer.h"   /* timer_set_interval — §band-split */
#include <stdlib.h>

extern UINT64 g_vga_frame_tsc;              /* vga_device.c — 0x3DA phase origin */

/* ------------------------------------------------------------------ */
/* Knob                                                                */
/* ------------------------------------------------------------------ */


/* Self-check counters (DESIGN-VGA-RASTER §2-g). */
static UINT64 st_frames, st_late, st_worst_us, st_resync, st_skipped, st_lines, st_lost;
static volatile int g_resync_req = 1;      /* first tick starts the walk */

static void edges_forget(void);
void vga_raster_request_resync(void)
{
    g_resync_req = 1;
    /* §edge-forget — the register file was replaced without the writes that would have
     * noted it (snapshot load · state init).  Every §edge-latch history belongs to the
     * machine that was replaced: a load moves guest time back to the save instant, so
     * «the latest write at or before T» picked the writes of THIS boot made before the
     * load.  Measured (Win98 Trio64 · Quake II 320x240 8 bpp, loaded in a new process):
     * the boot's text-mode AR13 = 8 came back as pan 6 + half pixel, the indexed arm
     * paired neighbouring bytes' nibbles and the whole picture turned to coloured noise —
     * a same-process load looked right only because its ring held the right history.
     * With the rings empty every reader falls back to the live (restored) register. */
    edges_forget();
    /* the register file may have been replaced (snapshot load) without a
     * write: re-note the display-off signal from the new state */
    extern void vga_raster_note_blank_reset(void);
    vga_raster_note_blank_reset();
}

/* ------------------------------------------------------------------ */
/* §edge-latch — timestamped write histories                           */
/* ------------------------------------------------------------------ */

/* Per edge quantity, a small ring of (payload, tsc) written by the vCPU and
 * read by the worker, which wants «the latest value written at or before T».
 * Lock-free: the writer fills the slot then publishes the index
 * (release/acquire); a reader that sees the index sees the slot. */
#define EL_N 256u   /* §edge-over (12-05) — 16 이면 1 띠에서 페이드 (PAS 토글) 한 프레임 안에 넘쳐 줄이 검게 (Keen1) */
typedef struct {
    UINT8  val[EL_N][VGA_EDGE_MAX_BYTES];
    UINT64 tsc[EL_N];
    UINT32 n;                /* writes so far; slot = n & (EL_N-1) */
} edge_t;

static edge_t g_edge[VGA_EDGE_COUNT];
static UINT64 st_edge_over[VGA_EDGE_COUNT], st_blank_lines;   /* §edge-over (12-05) — 링에 남은 기록이 전부 T 보다 새것 (가장 오래된 값으로 답함) */

void vga_raster_note_edge(vga_edge_t id, const void *payload, UINT32 len)
{
    if (id >= VGA_EDGE_COUNT || len > VGA_EDGE_MAX_BYTES) return;
    edge_t *e = &g_edge[id];
    UINT32 n = __atomic_load_n(&e->n, __ATOMIC_RELAXED);
    UINT32 i = n & (EL_N - 1u);
    __builtin_memcpy(e->val[i], payload, len);
    e->tsc[i] = guest_now();
    __atomic_store_n(&e->n, n + 1u, __ATOMIC_RELEASE);
}

/* The latest value written at or before T into `out`; FALSE when nothing was
 * ever written (the caller reads live).  Every kept write newer than T = a
 * burst older than the ring: the oldest kept is the closest answer. */
static BOOLEAN edge_at(vga_edge_t id, UINT64 T, void *out, UINT32 len)
{
    const edge_t *e = &g_edge[id];
    UINT32 n = __atomic_load_n(&e->n, __ATOMIC_ACQUIRE);
    if (n == 0) return FALSE;
    UINT32 k = n < EL_N ? n : EL_N;
    UINT32 best = 0; UINT64 best_t = 0; BOOLEAN have = FALSE;
    for (UINT32 j = 0; j < k; j++) {
        UINT32 i = (n - 1u - j) & (EL_N - 1u);
        UINT64 t = e->tsc[i];
        if (t <= T && (!have || t > best_t)) { best = i; best_t = t; have = TRUE; break; }   /* 새것부터 — 처음 맞는 것이 답 (쓰기 시각은 단조) */
    }
    if (!have) { best = (n - k) & (EL_N - 1u); if (n > EL_N) st_edge_over[id]++; }
    __builtin_memcpy(out, e->val[best], len);
    return TRUE;
}

static void edges_forget(void)
{
    for (UINT32 id = 0; id < VGA_EDGE_COUNT; id++)
        __atomic_store_n(&g_edge[id].n, 0u, __ATOMIC_RELEASE);
}

void vga_raster_note_sa(UINT32 sa)  { vga_raster_note_edge(VGA_EDGE_SA,  &sa,  sizeof sa); }
void vga_raster_note_pan(UINT8 pan) { vga_raster_note_edge(VGA_EDGE_PAN, &pan, sizeof pan); }

/* ------------------------------------------------------------------ */
/* CRTC walk (svga_poll)                                                */
/* ------------------------------------------------------------------ */

static struct {
    UINT64  anchor;          /* tsc of vc == 0 for the frame being walked */
    UINT64  vt_tsc;          /* this frame's vertical total, in tsc */
    UINT32  lines;           /* this frame's vertical total, in scanlines */
    UINT32  vc;
    BOOLEAN need_top;        /* vc == 0 events pending (frame_begin) */
    BOOLEAN frame_open;      /* frame_begin done, frame_end pending */

    /* per-frame numbers (registers at the frame top) */
    UINT32  dispend, vsync, split;
    BOOLEAN indexed;         /* this frame's arm is the line-split one */
    UINT8   kind;            /* VGATR_K_* from the probe */
    vga_frame_t F;
    UINT32  w, h;

    /* svga_poll state */
    UINT32  sc, linecountff, ma, ma_backup, ma_latch;
    BOOLEAN dispon;
    UINT32  displine;
    UINT32  rowcount, row_step, vmask, pan_dots;
    BOOLEAN linedbl, half;
    UINT8   pan;             /* AR13 as of the frame top (vc == vtotal) */

    BOOLEAN il;              /* §deinterlace — this frame is interlaced (linear FB → draw 2 display rows per field line) */
    UINT32  blank_lines;     /* §blank-line — display lines of this frame blanked */
    BOOLEAN unblank_redraw;  /* §blank-line — an earlier line of this frame was
                              * blanked: re-derive the arm at the unblank */

    /* this frame's edge-sampled state (§edge-latch): taken at the edges */
    UINT8   edge[VGA_EDGE_COUNT][VGA_EDGE_MAX_BYTES];
    BOOLEAN edge_ok[VGA_EDGE_COUNT];
} R;

static __thread int g_on_raster_thread;

/* The frame-at-once arms ask vga_effective_scroll() for the scroll pair.  On
 * the raster thread that pair is the CRTC walk's own: the start address as
 * of the previous vertical retrace and the pan as of the frame top.  The
 * live-side two-latch machinery (§scroll-push) is not consulted here. */
void vga_effective_scroll(UINT32 *sa_out, UINT8 *pan_out)
{
    if (g_on_raster_thread) {
        if (sa_out)  *sa_out  = R.ma_latch;
        if (pan_out) *pan_out = R.pan;
    } else {                                     /* outside the walk: the init paint */
        if (sa_out)  *sa_out  = cirrus_start_latch();
        if (pan_out) *pan_out = vs.attribute_ctrl.horiz_pel_panning;
    }
}

/* A consumer on the raster thread: the frame's edge value, if one was ever
 * written; otherwise FALSE and the consumer reads live (= reset defaults). */
BOOLEAN vga_raster_edge(vga_edge_t id, void *out, UINT32 len)
{
    if (!g_on_raster_thread || id >= VGA_EDGE_COUNT || len > VGA_EDGE_MAX_BYTES) return FALSE;
    if (!R.edge_ok[id]) return FALSE;
    __builtin_memcpy(out, R.edge[id], len);
    return TRUE;
}

static void take_edge(vga_edge_t id, UINT64 T)
{
    R.edge_ok[id] = edge_at(id, T, R.edge[id], VGA_EDGE_MAX_BYTES);
}

static UINT64 line_start(UINT32 vc) { return R.anchor + ((UINT64)vc * R.vt_tsc) / R.lines; }

static void raster_consts(void)
{
    vga_indexed_raster_consts(&R.rowcount, &R.linedbl, &R.row_step, &R.vmask,
                              &R.pan_dots, &R.half);
}

/* §blank-line — 86Box's rule, copied (vid_svga.c svga_recalctimings):
 *
 *     render = blank unless !scrblank && CR17 bit7 && attr_palette_enable
 *
 * scrblank is SR01 bit5, attr_palette_enable the AR index bit5 (PAS).  86Box
 * re-selects the render function on the write itself and svga_poll calls it
 * per scanline, so a PAS-off window of a few µs blanks the line or two the
 * beam covers meanwhile and nothing at all if it falls in the retrace.
 *
 * The signal is an edge quantity like the start address: every write that
 * can change it is noted with its instant (vga_raster_note_blank, on the
 * vCPU), and each line asks «was the display off at MY instant on the grid».
 * Sampling it once per band instead would blow a 5 µs blink up to the whole
 * band (~28 lines) whenever it happened to cover the tick — measured on SR's
 * vector part, where the pan write's PAS-off window drifts through the
 * display area: a black bar where the card shows part of one line.
 *
 * SR00 reset and 0x3C3 are not in the rule — the oracle does not read them
 * on either card.  The DISPI (Bochs VBE) arm is exempt: it is not real
 * hardware and its mode set never passes through the VGA attribute
 * controller, so PAS can sit at whatever the last legacy mode left (QEMU
 * vga.c makes the same exemption). */
BOOLEAN vga_display_blanked(void)
{
    if (vs.vbe.enabled && vs.vbe.bpp != 4) return FALSE;
    if (vga_paravirt_scanout()) return FALSE;    /* §v2 virtio-vga — the GPU's picture */
    /* GD5446: the DAC powered down — HDR 11xx011x, or GRE[2]/GRE[1] (static
     * V/HSYNC: «identical» side effect, TRM §8.37 note c) — outputs nothing;
     * GRE[4] (system power management) disables screen refresh (TRM §8.24). */
    if (vs.cirrus.active &&
        ((vs.cirrus.hidden_dac & 0xCE) == 0xC6 || (cirrus_gre() & 0x16)))
        return TRUE;
    /* §s3-dpms — Trio64 / ViRGE: SR0D b4/b6 (HSYNC · VSYNC off) or CR56 b1/b2 cut the sync, so the monitor
     * shows nothing (86Box vid_s3.c · vid_s3_virge.c `dpms`, same rule on both cards).  The card ROM's
     * VBE/PM 4F10 also sets SR01 b5 (below) — this arm is for a driver that writes the sync bits itself. */
    if (vga_card_is_s3() && ((vs.s3.seq[0x0D] & 0x50) || (vs.s3.crtc[0x56] & 0x06)))
        return TRUE;
    return (vs.sequencer.reg1 & 0x20) || !(vs.CRTC.reg[0x17] & 0x80)
        || !vs.attribute_ctrl.video_enabled;
}

static UINT8 g_blank_last = 0xFF;
void vga_raster_note_blank(void)
{
    UINT8 b = vga_display_blanked() ? 1 : 0;
    if (b != g_blank_last) { g_blank_last = b; vga_raster_note_edge(VGA_EDGE_BLANK, &b, sizeof b); }
}

void vga_raster_note_blank_reset(void) { g_blank_last = 0xFF; vga_raster_note_blank(); }

static BOOLEAN blank_at(UINT64 T)
{
    UINT8 b;
    if (edge_at(VGA_EDGE_BLANK, T, &b, sizeof b)) return b != 0;
    return vga_display_blanked();                /* nothing noted yet: live */
}

/* Blank display line `displine` of the frame being walked: the row of the
 * inner surface the beam is on.  Arms whose surface is not one row per
 * scanline (a 200-row image of a 400-line double-scanned mode) map by ratio. */
static void blank_line(UINT32 displine)
{
    surface_t *S = &R.F.inner;
    if (!S->pixels || !S->used.w || !S->used.h || !R.dispend) return;
    UINT32 frame_h = R.il ? (R.dispend << 1) : R.dispend;   /* §deinterlace — field end → display rows */
    UINT32 row = (S->used.h == frame_h) ? displine
               : (UINT32)(((UINT64)displine * S->used.h) / frame_h);
    if (row >= S->used.h) return;
    __builtin_memset(S->pixels + (size_t)row * S->stride, 0, (size_t)S->used.w * 4u);
    if (R.il && row + 1u < S->used.h)
        __builtin_memset(S->pixels + (size_t)(row + 1u) * S->stride, 0, (size_t)S->used.w * 4u);
    R.blank_lines++; st_blank_lines++;
}

/* vc == 0: the frame top.  86Box's `vc == vtotal` block: row scan preset,
 * pan latched, display on, counter from the retrace latch. */
/* ------------------------------------------------------------------ */
/* §row-probe — ROW_PROBE=<y0>-<y1>: when are these display rows scanned, and  */
/* what did the guest do to them around it?  One line each into ./row-probe.log */
/* (host TSC µs — the one clock every thread shares):                          */
/*   L displine crc ma   the walk drew the row (crc of the drawn pixels)       */
/*                       c = µs the walk is behind the line's own instant (G)  */
/*   F frame             vsync — the frame handed to the presenter             */
/*   R phase_us          the guest's first 0x3DA read that saw vretrace        */
/*   B dst w|h<<16 rop   a Cirrus BitBLT started (vCPU)                        */
/* DH4PK's speed bar (10-31): erased black in ~1 % of frames, top row still    */
/* red — the scan met the game between «erase» and «redraw».                    */
/* ------------------------------------------------------------------ */
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#define RP_N (1u << 21)
typedef struct { UINT64 t; UINT32 a, b, c; char k; volatile char ok; } rp_ent_t;
static rp_ent_t *g_rp;
static UINT32 g_rp_n, g_rp_y0, g_rp_y1;
int g_rp_on = -1;
static void *rp_writer_fn(void *arg)
{
    (void)arg;
    FILE *f = fopen("row-probe.log", "w");
    if (!f) { serial_printf("[row-probe] cannot open ./row-probe.log\n"); return NULL; }
    UINT64 per = tsc_per_us ? tsc_per_us : 1;
    fprintf(f, "# us kind a b c   (L displine crc late_us · F frame · R phase_us · B dst w|h<<16 rop)\n");
    UINT32 done = 0;
    for (;;) {
        UINT32 n = __atomic_load_n(&g_rp_n, __ATOMIC_RELAXED);
        if (n > RP_N) n = RP_N;
        while (done < n && __atomic_load_n(&g_rp[done].ok, __ATOMIC_ACQUIRE)) {
            rp_ent_t *e = &g_rp[done++];
            fprintf(f, "%lu %c %u %x %u\n", (unsigned long)(e->t / per), e->k, e->a, e->b, e->c);
        }
        fflush(f);
        usleep(100000);
    }
    return NULL;
}
static void rp_init(void)
{
    const char *e = getenv("ROW_PROBE");
    g_rp_on = 0;
    if (!e || !*e) return;
    g_rp_y0 = (UINT32)strtoul(e, NULL, 0);
    const char *d = strchr(e, '-');
    g_rp_y1 = d ? (UINT32)strtoul(d + 1, NULL, 0) : g_rp_y0;
    g_rp = calloc(RP_N, sizeof *g_rp);
    if (!g_rp) return;
    pthread_t th; pthread_create(&th, NULL, rp_writer_fn, NULL); pthread_detach(th);
    serial_printf("[row-probe] rows %u-%u -> ./row-probe.log\n", (UINT64)g_rp_y0, (UINT64)g_rp_y1);
    __atomic_store_n(&g_rp_on, 1, __ATOMIC_RELEASE);
}
void row_probe(char k, UINT32 a, UINT32 b, UINT32 c)
{
    if (g_rp_on <= 0) return;
    UINT32 i = __atomic_fetch_add(&g_rp_n, 1, __ATOMIC_RELAXED);
    if (i >= RP_N) return;
    rp_ent_t *e = &g_rp[i];
    e->t = tsc_now(); e->a = a; e->b = b; e->c = c; e->k = k;
    __atomic_store_n(&e->ok, 1, __ATOMIC_RELEASE);
}
static void rp_line(UINT32 vc)
{
    if (R.displine < g_rp_y0 || R.displine > g_rp_y1 || R.displine >= R.F.inner.h) return;
    const UINT32 *px = R.F.inner.pixels + (size_t)R.displine * R.F.inner.stride;
    UINT32 crc = 2166136261u;
    for (UINT32 x = 0; x < R.F.inner.used.w; x++) crc = (crc ^ px[x]) * 16777619u;
    UINT64 now = guest_now(), ls = line_start(vc + 1u);
    row_probe('L', R.displine, crc, now > ls ? (UINT32)tsc_to_us(now - ls) : 0u);
}



/* ------------------------------------------------------------------ */
/* §band-snap (vga_raster.h)                                           */
/* ------------------------------------------------------------------ */
static UINT32 g_bands_pin = ~0u;          /* RASTER_BANDS=<n>; 0 = not pinned */
static UINT32 g_bands_cur = VGA_RASTER_BANDS_BASE;
static UINT32 bands_pin(void)
{
    if (g_bands_pin == ~0u) {
        const char *e = getenv("RASTER_BANDS");
        UINT32 v = (e && *e) ? (UINT32)strtoul(e, NULL, 0) : 0u;
        g_bands_pin = !v ? 0u : (v > 256u) ? 256u : v;   /* 1 = 프레임당 한 번 (12-05 시험) */
        if (g_bands_pin) serial_printf("[raster] RASTER_BANDS — %u bands/frame (고정)\n", (UINT64)g_bands_pin);
    }
    return g_bands_pin;
}
UINT32 vga_raster_bands(void)
{
    UINT32 p = bands_pin();
    return p ? p : __atomic_load_n(&g_bands_cur, __ATOMIC_RELAXED);
}

/* §band-split (vga_raster.h) — at the frame top: does §band-snap copy rows in this
 * mode?  Same conditions as the copy itself (the edge runs only under the pacer's
 * vCPU timer mode; bs_record skips interlace; vga_s3_snap_geom refuses the rest). */
BOOLEAN vga_s3_snap_capable(void);        /* vbe_render.c */
BOOLEAN vga_idx_snap_capable(void);    /* vga_render_gfx.c — §band-snap-idx */
BOOLEAN vga_idx_snap_row(UINT32 sa, UINT32 vc, UINT32 *start, UINT32 *bytes, UINT32 *mask);
/* ★§band-snap-off (2026-12-02 사용자) — 기본 꺼짐 · `BAND_SNAP=1` 로 켠다.  띠 사본은 페이서 판 (JIT) 에만 있었고
 *   HV · HYBRID 는 늘 라이브로 그려 왔는데 큰 문제가 없었다 · 덧붙인 까닭이던 BM98 하단 깨짐은 다른 원인
 *   (§frz-idx · §hyb-ledger) 이었다 · vCPU 쪽 복사 비용이 있다.  켜면 예전 그대로 (32 띠 · 반 띠 앞당김 · -idx). */
BOOLEAN band_snap_knob(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("BAND_SNAP"); on = (e && *e && *e != '0') ? 1 : 0; }
    return on == 1;
}
static void vga_raster_bands_pick(BOOLEAN il)
{
    if (bands_pin()) return;
    BOOLEAN snap = band_snap_knob() && g_gtime_cyc && !il &&
                   ((vga_raster_arm_is_s3_flat() && vga_s3_snap_capable()) || vga_idx_snap_capable());   /* §band-snap-idx */
    UINT32 want = (snap && !g_turbo) ? VGA_RASTER_BANDS : VGA_RASTER_BANDS_BASE;   /* §one-band — 터보도 프레임당 한 번 */
    if (want == g_bands_cur) return;
    __atomic_store_n(&g_bands_cur, want, __ATOMIC_RELAXED);
    { extern int g_vga_render_timer;
      if (g_vga_render_timer >= 0 && vs.vtotal_usec > 0) timer_set_interval(g_vga_render_timer, vga_render_period_us()); }
    serial_printf("[raster] §band-split: %u bands/frame (%a)\n", (UINT64)want, snap ? "band-snap copies" : "no copy");
}

/* Two records, one per frame parity: the walk may still be drawing frame k
 * while the vCPU fills frame k+1.  Per line: which frame (its anchor) the
 * record is for, and which geometry; the bytes sit at their VRAM offsets. */
#define BS_LINES 2048u
#define BS_RECS  512u
static int     g_bs_on = -1;
static UINT8  *g_bs_buf[2];
static UINT32  g_bs_size;
static volatile UINT64 g_bs_frame[2][BS_LINES];   /* anchor of the frame the line's record is for (0 = being written) */
static UINT16  g_bs_rec[2][BS_LINES];
static UINT8   g_bs_idx[2][BS_LINES];            /* §band-snap-idx — 1 = recorded for the indexed arm (no geometry) */
static UINT8   g_bs_geom[2][BS_RECS][VGA_SNAP_GEOM_BYTES];
static UINT32  g_bs_nrec[2];
static UINT64  g_bs_A;                            /* vCPU: the frame being filled */
static UINT32  g_bs_vc;                           /* vCPU: lines of g_bs_A already recorded */
static UINT64  st_bs_hit, st_bs_miss, st_bs_lines, st_bs_bytes;

static BOOLEAN edge_at(vga_edge_t id, UINT64 T, void *out, UINT32 len);
/* The start address the walk latches for frame A (frame_close of A − vt). */
/* §prefault — touch every page of a fresh allocation where it is made (once),
 * not where it is first used: a first touch of an anonymous page is a page
 * fault that allocates it, measured 100-300 µs (2026-11-04) — inside a band
 * copy (vCPU) or a frame's freeze copy.  A volatile store a page: a zero memset
 * after calloc is dead to the compiler and was dropped (no call in the object). */
static void prefault(void *p, size_t n)
{
    volatile UINT8 *b = (volatile UINT8 *)p;
    for (size_t i = 0; i < n; i += 4096u) b[i] = 0;
    if (n) b[n - 1u] = 0;
}

static UINT32 bs_frame_sa(UINT64 A, UINT64 vt, UINT32 lines)
{
    UINT32 sa;
    UINT64 T = (A - vt) + ((UINT64)vs.vrstart_line * vt) / lines;
    if (edge_at(VGA_EDGE_SA, T, &sa, sizeof sa)) return sa;
    return cirrus_start_latch();
}

/* Record lines [v0, v1) of frame A as of now. */
static void bs_record(UINT64 A, UINT64 vt, UINT32 lines, UINT32 v0, UINT32 v1)
{
    UINT32 dispend = vga_vdisplay_end();
    if (v1 > dispend) v1 = dispend;
    if (v1 > BS_LINES) v1 = BS_LINES;
    if (v0 >= v1 || vga_interlace()) return;
    UINT32 par = (UINT32)((A / vt) & 1u);
    if (g_bs_nrec[par] >= BS_RECS) return;
    UINT8 *geom = g_bs_geom[par][g_bs_nrec[par]];
    UINT32 str_sa;                                       /* §str-sa-latch — the streams base as of the same edge */
    UINT64 Tv = (A - vt) + ((UINT64)vs.vrstart_line * vt) / lines;
    BOOLEAN have_str = edge_at(VGA_EDGE_S3_STR_SA, Tv, &str_sa, sizeof str_sa);
    UINT32 fsa = bs_frame_sa(A, vt, lines);
    if (!vga_s3_snap_geom(geom, fsa, have_str ? &str_sa : NULL)) {
        /* §band-snap-idx — the S3 packed 8 bpp arm: same record, rows only (the
         * walk draws them through the indexed renderer, which keeps its DAC and
         * pan).  BM98's title clears the shown page's bottom rows during the scan:
         * read a band late, the walk drew them black — 2-5 rows flickering. */
        if (!vga_idx_snap_capable()) return;
        for (UINT32 vc = v0; vc < v1; vc++) {
            UINT32 st, n, mask;
            if (!vga_idx_snap_row(fsa, vc, &st, &n, &mask) || mask + 1u > g_bs_size) continue;
            __atomic_store_n(&g_bs_frame[par][vc], 0, __ATOMIC_RELEASE);
            for (UINT32 a = st; a < st + n; ) {
                UINT32 o = a & mask, k = st + n - a;
                if (k > mask + 1u - o) k = mask + 1u - o;
                __builtin_memcpy(g_bs_buf[par] + o, vs.memory + o, k);
                a += k;
            }
            g_bs_idx[par][vc] = 1;
            __atomic_store_n(&g_bs_frame[par][vc], A, __ATOMIC_RELEASE);
            st_bs_lines++; st_bs_bytes += n;
        }
        return;
    }
    UINT16 rec = (UINT16)g_bs_nrec[par]++;
    for (UINT32 vc = v0; vc < v1; vc++) {
        UINT32 st, n, mask;
        if (!vga_s3_snap_row(geom, vc, &st, &n, &mask) || mask + 1u > g_bs_size) continue;
        __atomic_store_n(&g_bs_frame[par][vc], 0, __ATOMIC_RELEASE);
        for (UINT32 a = st; a < st + n; ) {                 /* & mask — the row may wrap */
            UINT32 o = a & mask, k = st + n - a;
            if (k > mask + 1u - o) k = mask + 1u - o;
            __builtin_memcpy(g_bs_buf[par] + o, vs.memory + o, k);
            a += k;
        }
        g_bs_rec[par][vc] = rec;
        g_bs_idx[par][vc] = 0;
        __atomic_store_n(&g_bs_frame[par][vc], A, __ATOMIC_RELEASE);
        st_bs_lines++; st_bs_bytes += n;
    }
}

void vga_band_snap_edge(void *arg)
{
    (void)arg;
    if (g_turbo) return;                 /* §turbo — 그림만을 위한 vCPU 복사 (줄은 라이브로 그려진다) */
    if (__builtin_expect(g_bs_on < 0, 0)) {
        g_bs_on = band_snap_knob() ? 1 : 0;                       /* §band-snap-off — 기본 꺼짐 */
        if (g_bs_on && vs.memsize) {
            g_bs_buf[0] = calloc(1, vs.memsize); g_bs_buf[1] = calloc(1, vs.memsize);
            g_bs_size = (g_bs_buf[0] && g_bs_buf[1]) ? vs.memsize : 0u;
            if (!g_bs_size) g_bs_on = 0;
            else { prefault(g_bs_buf[0], vs.memsize); prefault(g_bs_buf[1], vs.memsize); }   /* §prefault */
        }
        serial_printf("[raster] §band-snap %a · %u bands/frame\n", g_bs_on ? "on (BAND_SNAP=1)" : "off (default · BAND_SNAP=1 = on)",
                      (UINT64)vga_raster_bands());
    }
    if (g_bs_on <= 0 || !vs.memory) return;
    UINT64 T  = guest_now();
    UINT64 vt = (UINT64)vs.vtotal_usec * tsc_per_us;
    UINT32 lines = vs.vtotal_lines;
    UINT64 A  = __atomic_load_n(&g_vga_frame_tsc, __ATOMIC_ACQUIRE);
    if (!vt || !lines || !A || A > T) return;
    while (A + vt <= T) A += vt;                          /* the walk may not have wrapped yet */
    if (g_bs_A != A) {
        /* finish the frame before (its remaining display lines ended before T) */
        if (g_bs_A && g_bs_A + vt == A) bs_record(g_bs_A, vt, lines, g_bs_vc, lines);
        g_bs_A = A; g_bs_vc = 0;
        g_bs_nrec[(UINT32)((A / vt) & 1u)] = 0;
    }
    UINT32 done = (UINT32)(((T - A) * lines) / vt);       /* lines with line_start(vc + 1) <= T */
    while (done > 0 && A + (((UINT64)done) * vt) / lines > T) done--;
    /* Half a band ahead: a row's copy lands within ± half a band of its beam instant, not up to a
     * whole band after it.  Late is the visible direction — a game that clears the shown page right
     * behind the beam (BM98's opening, 2-6 rows at 32 bands) — and this gives 64 bands' lateness
     * at 32 bands' cost (no more ticks, same bytes). */
    if (done) { done += lines / (2u * vga_raster_bands()); if (done > lines) done = lines; }
    if (done > g_bs_vc) { cirrus_shadow_flush(); bs_record(A, vt, lines, g_bs_vc, done); g_bs_vc = done; }   /* §cl-shadow */
}

/* Walk: draw display row `vc` of this frame from its record.  FALSE = no record. */
static BOOLEAN bs_draw(UINT32 vc)
{
    if (g_bs_on <= 0 || R.il || vc >= BS_LINES || !R.vt_tsc) return FALSE;
    BOOLEAN flat = vga_raster_arm_is_s3_flat();
    if (!flat && !vga_idx_snap_capable()) return FALSE;
    UINT32 par = (UINT32)((R.anchor / R.vt_tsc) & 1u);
    if (__atomic_load_n(&g_bs_frame[par][vc], __ATOMIC_ACQUIRE) != R.anchor) { st_bs_miss++; return FALSE; }
    if (g_bs_idx[par][vc]) {                              /* §band-snap-idx */
        if (flat || R.displine >= R.h) { st_bs_miss++; return FALSE; }
        t_vga_scan_mem = g_bs_buf[par];
        vga_indexed_raster_line(&R.F.inner, R.displine, R.ma, R.sc, R.pan_dots, R.half);
        t_vga_scan_mem = NULL;
        if (__atomic_load_n(&g_bs_frame[par][vc], __ATOMIC_ACQUIRE) != R.anchor) { st_bs_miss++; return FALSE; }
        st_bs_hit++;
        return TRUE;
    }
    if (!flat) { st_bs_miss++; return FALSE; }
    const UINT8 *geom = g_bs_geom[par][g_bs_rec[par][vc]];
    UINT32 w, h;
    vga_s3_snap_dims(geom, &w, &h);
    if (w != R.w || h != R.h || R.displine >= h) { st_bs_miss++; return FALSE; }
    vga_s3_raster_line_snap(&R.F.inner, R.displine, geom, g_bs_buf[par]);
    if (__atomic_load_n(&g_bs_frame[par][vc], __ATOMIC_ACQUIRE) != R.anchor) { st_bs_miss++; return FALSE; }   /* overwritten mid-draw */
    st_bs_hit++;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* §retrace-freeze (vga_raster.h)                                      */
/* ------------------------------------------------------------------ */
/* The walk publishes, after every band, which rows of the frame it has not
 * drawn yet and where their bytes are (a seqlock — the vCPU reads it).  The
 * vCPU copies those bytes into g_frz_buf at the same offsets and names the
 * frame and the first row; the walk then reads rows >= that one of that frame
 * from the copy.  Rows it drew before the copy read the same bytes live (the
 * vCPU was busy copying, not writing). */
__thread const UINT8 *t_vga_scan_mem;
BOOLEAN vga_raster_line_span(UINT32 dl, UINT32 *start, UINT32 *bytes, UINT32 *mask);   /* vga_render_gfx.c */
static UINT8 *g_frz_buf;                 /* vs.memsize, allocated by the walk */
static UINT32 g_frz_size;
static volatile UINT32 g_pend_ver;       /* seqlock: odd = being written */
static UINT32 g_pend_seq, g_pend_line, g_pend_lo, g_pend_hi, g_pend_mask;   /* hi = 0: nothing to freeze */
static volatile UINT32 g_frz_seq, g_frz_line = 0xFFFFFFFFu;
static UINT64 g_pend_close;              /* §frz-due — when that frame's vertical sync starts (guest time) */
static UINT32 g_frame_seq;               /* walk: frames begun */
static int g_frz_on = -1;
static UINT64 st_frz, st_frz_bytes, st_frz_ns, st_frz_std;
static UINT64 st_frz_seen, st_frz_nospan, st_frz_dup;   /* §frz-why (12-05) — 귀선을 본 횟수 · 걸린 구간 없음 · 이미 얼림 */
static UINT64 st_pub_n, st_pub_closed, st_pub_notidx, st_pub_nodisp, st_pub_nospan;   /* 발행: 전체 · 닫힌 프레임 · 인덱스 아님 · 표시 밖 · 구간 없음 */
static volatile UINT8 g_pend_std;        /* §frz-std — 지금 걸린 구간이 표준 VGA 통째 */
static void frz_publish(void)
{
    if (g_frz_on <= 0) return;
    UINT32 lo = 0, hi = 0, mask = 0, a, b, m, z; UINT8 std = 0u;
    st_pub_n++;
    if (!R.frame_open) st_pub_closed++; else if (!R.indexed) st_pub_notidx++; else if (!R.dispon || R.displine >= R.h) st_pub_nodisp++;
    if (R.frame_open && R.indexed && R.dispon && R.displine < R.h && g_frz_buf) {
        BOOLEAN ok = vga_raster_line_span(R.displine, &lo, &b, &mask) &&
                     vga_raster_line_span(R.h - 1u, &a, &z, &m);
        /* §frz-idx (2026-12-01) — the packed 8 bpp arms too: one contiguous VRAM run per row under the
         *   same conditions as §band-snap-idx (whose row span this is), from the frame's own start latch.
         *   BM98 in-game (Win98 Trio64 · 256 colours · HYBRID/HV/JIT_PACE=0 = no band-snap): it flips at
         *   ~line 200, then right after seeing the retrace starts its fill of the page that was on screen —
         *   the walk, a band late, drew that page's bottom rows from the fill (3–18 flat rows, 25/40 frames;
         *   RASTER_BANDS=256 → 0/40).  The direct arms had this since DH4PK (10-31); 8 bpp had only the
         *   ledger-only §band-snap-idx. */
        if (!ok && vga_idx_snap_capable())
            ok = vga_idx_snap_row(R.ma_latch, R.displine, &lo, &b, &mask) &&
                 vga_idx_snap_row(R.ma_latch, R.h - 1u, &a, &z, &m);
        if (ok && a + z > lo && a + z - lo <= g_frz_size) hi = a + z;
        if (!ok) {                                 /* §frz-std — 표준 VGA 아암: 읽는 VRAM 통째 (≤ 256 KB) */
            extern BOOLEAN vga_idx_whole_span(UINT32 *mask);
            if (vga_idx_whole_span(&mask) && mask + 1u <= g_frz_size) { lo = 0; hi = mask + 1u; std = 1u; }
        }
    }
    if (R.frame_open && R.indexed && R.dispon && R.displine < R.h && hi <= lo) st_pub_nospan++;
    __atomic_store_n(&g_pend_ver, g_pend_ver + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    g_pend_seq = g_frame_seq; g_pend_line = R.displine; g_pend_lo = lo; g_pend_hi = hi; g_pend_mask = mask; g_pend_std = std;
    g_pend_close = line_start(R.vsync);
    __atomic_store_n(&g_pend_ver, g_pend_ver + 1u, __ATOMIC_RELEASE);
}
void vga_raster_retrace_seen(void)
{
    if (__builtin_expect(g_frz_on <= 0, 0)) return;   /* §one-band — 터보도 (건너뛴 프레임은 발행이 없어 복사도 없다) */
    UINT32 v, seq, line, lo, hi, mask; UINT8 std; UINT64 close;
    do {
        v = __atomic_load_n(&g_pend_ver, __ATOMIC_ACQUIRE);
        seq = g_pend_seq; line = g_pend_line; lo = g_pend_lo; hi = g_pend_hi; mask = g_pend_mask; std = g_pend_std; close = g_pend_close;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    } while ((v & 1u) || v != __atomic_load_n(&g_pend_ver, __ATOMIC_ACQUIRE));
    if (seq == g_frz_seq && line >= g_frz_line) { st_frz_dup++; return; }          /* this frame's rest is already frozen */
    /* §frz-due — the published frame may already be the next one (the walk closed the one whose retrace this is): not due,
     * leave it live.  40 µs = 3DAh's whole-µs phase against line_start. */
    if (guest_now() + 40u * tsc_per_us < close) return;
    st_frz_seen++;
    if (hi <= lo || !vs.memory || mask + 1u > g_frz_size) { st_frz_nospan++; return; }
    cirrus_shadow_flush();                                         /* §cl-shadow — 얼리는 바이트를 그림자에서 */
    UINT64 t0 = tsc_now();
    for (UINT32 a = lo; a < hi; ) {                                /* & mask — the span may wrap */
        UINT32 o = a & mask, n = hi - a;
        if (n > mask + 1u - o) n = mask + 1u - o;
        __builtin_memcpy(g_frz_buf + o, vs.memory + o, n);
        a += n;
    }
    __atomic_store_n(&g_frz_line, line, __ATOMIC_RELAXED);
    __atomic_store_n(&g_frz_seq, seq, __ATOMIC_RELEASE);
    UINT64 ns = (tsc_now() - t0) * 1000u / (tsc_per_us ? tsc_per_us : 1u);
    st_frz++; st_frz_bytes += hi - lo; st_frz_ns += ns; st_frz_std += std;
    if (g_rp_on > 0) row_probe('Z', line, hi - lo, (UINT32)ns);   /* §row-probe */
}
static void frz_init(void)
{
    const char *e = getenv("RETRACE_FREEZE");
    g_frz_on = !(e && *e == '0');
    if (g_frz_on && vs.memsize && !g_frz_buf) {
        g_frz_buf = calloc(1, vs.memsize);
        g_frz_size = g_frz_buf ? vs.memsize : 0u;
        if (g_frz_buf) prefault(g_frz_buf, vs.memsize);   /* §prefault */
    }
    serial_printf("[raster] §retrace-freeze %a\n", g_frz_on ? "on" : "off (RETRACE_FREEZE=0)");
}
static inline void frz_line_begin(void)
{
    t_vga_scan_mem = (__atomic_load_n(&g_frz_seq, __ATOMIC_ACQUIRE) == g_frame_seq &&
                      R.displine >= __atomic_load_n(&g_frz_line, __ATOMIC_RELAXED)) ? g_frz_buf : NULL;
}

static void frame_top(void)
{
    R.lines  = vs.vtotal_lines ? vs.vtotal_lines : 449u;
    R.vt_tsc = (UINT64)(vs.vtotal_usec ? vs.vtotal_usec : 14285u) * tsc_per_us;
    if (R.vt_tsc == 0) R.vt_tsc = 1;
    R.dispend = vga_vdisplay_end();
    R.vsync   = vs.vrstart_line;
    R.split   = vga_split_display_line();
    /* §deinterlace — the CRTC counts FIELD lines (vtotal_lines/vrstart are field
     * values); vga_vdisplay_end()/split doubled for the frame-at-once arms.  For
     * the per-line walk of a LINEAR framebuffer we work in field units and emit
     * TWO consecutive display rows per field line (interlace is scan timing, the
     * stored image is linear) — full de-interlace in one frame, SWAP-safe. */
    R.il = vga_interlace();
    if (R.il) { R.dispend >>= 1; if (R.split != 0xFFFFFFFFu) R.split >>= 1; }

    vga_frame_begin(&R.F);
    R.kind = vga_frame_dispatch(&R.F, FRAME_PROBE, &R.indexed);
    vga_raster_bands_pick(R.il);                         /* §band-split — the arm is known now */
    /* §edge-latch — the vc == vtotal samples, as of THIS instant on the grid
     * (the frame top), not as of when the worker got here */
    take_edge(VGA_EDGE_PAN,    R.anchor);
    take_edge(VGA_EDGE_CL_HWC, R.anchor);
    take_edge(VGA_EDGE_CL_OVL, R.anchor);
    take_edge(VGA_EDGE_S3_HWC, R.anchor);
    R.pan = R.edge_ok[VGA_EDGE_PAN] ? R.edge[VGA_EDGE_PAN][0]
                                    : vs.attribute_ctrl.horiz_pel_panning;

    /* §scroll-back — the same judge the legacy path prints (vga_regs.c
     * vga_effective_scroll, SCROLL_BACK=1); same format, so
     * tools/vgareg's tear scene reads both axes. */
    {
        static int on = -1; static UINT32 prev_pos, frames, backs; static BOOLEAN have;
        if (on < 0) { const char *e = getenv("SCROLL_BACK"); on = (e && *e && *e != '0'); }
        if (on) {
            UINT32 pos = R.ma_latch * 8u + (R.pan & 0x0Fu);
            frames++;
            if (have && pos < prev_pos) {
                INT64 dp = (INT64)pos - (INT64)prev_pos;
                if (dp > -64) backs++;
                serial_printf("[scroll-back] #%u %a %d px 역행: pos %u→%u (raster)\n",
                              (UINT64)frames, (dp <= -64) ? "정상(플립/되감기)" : "★찢김",
                              dp, (UINT64)prev_pos, (UINT64)pos);
            }
            if ((frames % 2000) == 0)
                serial_printf("[scroll-back] %u 프레임 중 ★찢김 %u 회 (플립/되감기는 제외)\n",
                              (UINT64)frames, (UINT64)backs);
            prev_pos = pos; have = TRUE;
        }
    }

    if (vga_passthru_owns()) {
        /* §passthru-owns — the pass-through card's picture is this frame (vga_frame_end puts it in): no VGA picture
         * under it, whole-frame or by lines.  Nothing drawn and no card frame = nothing published (the last stays). */
        R.indexed = FALSE;
    } else if (!R.indexed) {
        /* Arms not line-split yet draw the whole frame NOW: continuous
         * registers and VRAM as they are, the scroll pair as of its edges.
         * Drawing them at the retrace instead read VRAM a frame late, in the
         * middle of the guest's next page (measured: page-flipping parts of
         * SR flickered).  Publish still happens at vsync (frame_close). */
        R.kind = vga_frame_dispatch(&R.F, FRAME_DRAW_NON_INDEXED, NULL);
        vga_blank_frame_begin(&R.F.inner);               /* §blank-active */
        vga_blank_all(&R.F.inner);
    } else {
        R.indexed = vga_indexed_raster_prepare(&R.F.inner, R.ma_latch, R.pan, &R.w, &R.h);
        if (R.indexed) raster_consts();
        vga_blank_frame_begin(&R.F.inner);               /* §blank-active */
    }
    R.sc = (UINT32)(vs.CRTC.reg[0x08] & 0x1Fu);
    R.linecountff = 0;
    R.dispon   = TRUE;
    R.displine = 0;
    R.ma = R.ma_backup = (R.ma_latch << 2) & (R.indexed ? R.vmask : 0xFFFFFFFFu);
    R.blank_lines = 0;
    R.unblank_redraw = FALSE;
    R.frame_open = TRUE;
    R.need_top   = FALSE;
    g_frame_seq++;                               /* §retrace-freeze */
}

UINT64 g_vga_close_g;                            /* §vidcap — G of the frame being closed (its top) */

static void latch_vsync_edges(UINT64 T)
{
    take_edge(VGA_EDGE_SA,     T);
    take_edge(VGA_EDGE_CURSOR, T);
    take_edge(VGA_EDGE_S3_STR_SA, T);            /* §str-sa-latch */
    R.ma_latch = R.edge_ok[VGA_EDGE_SA] ? *(UINT32 *)R.edge[VGA_EDGE_SA] : cirrus_start_latch();
}

/* vc == vsyncstart: hand this frame to the presenter, then latch the start
 * address for the NEXT frame — as of the retrace's instant on the grid. */
static void frame_close(void)
{
    if (R.frame_open) {
        if (R.indexed) {
            vga_frame_indexed_finish(&R.F, R.kind);   /* §raster-cirrus-il */
            vga_blank_all(&R.F.inner);                /* §blank-active — finish may redraw (S3 SVGA) */
        }
        if (R.indexed || R.blank_lines)
            surface_dirty_mark(&R.F.inner, 0, R.F.inner.used.h);
        /* a frame blanked on every display line has no scan-out path — the
         * trace records it as 0x0 / no kind, as the frame-top gate used to */
        {   /* §ramdac-sig (vbe.c) — the frame's active pixels, as scanned */
            extern void s3v_sig_raster_frame(const surface_t *f, UINT64 top, UINT64 close);
            s3v_sig_raster_frame(&R.F.inner, R.anchor, line_start(R.vsync));
        }
        g_vga_close_g = R.anchor;                     /* §vidcap — the frame's G: the TOP of its scan-out
                                                       * (a monitor shows it from there — its vsync put the
                                                       * picture a frame late, avsync.c measured 17 ms) */
        vga_frame_end(&R.F, (R.blank_lines && R.blank_lines >= R.dispend) ? VGATR_K_NONE : R.kind);
        if (__builtin_expect(g_rp_on > 0, 0)) row_probe('F', (UINT32)st_frames, 0, 0);   /* §row-probe */
        R.frame_open = FALSE;
        st_frames++;
    }
    /* §edge-latch — the vc == vsyncstart samples, as of the retrace's instant */
    latch_vsync_edges(line_start(R.vsync));
}

/* §turbo (DESIGN-PACER §10) — at a frame top: a whole frame is drawn only if the guest's own period
 * has passed on the WALL clock (the presenter stays on it, it could not show more).  What the guest
 * can see does not skip: the frame grid stays exact (0x3DA, the line counter), and vsync IRQs are
 * their own vCPU timer.  An open RAMDAC signature window folds every frame, so it draws them all.
 * TRUE = nothing to draw now. */
static UINT64 st_turbo_skipped;
static UINT32 g_turbo_cnt;
/* 진단 노브 (12-13 · 대조 벤치 DOS PC Player · VBE_RENDER_DIV 의 VGA 짝): `VGA_RENDER_DIV=N` — §turbo 의 건너뛰기로 프레임 N 개에
 *   하나만 그린다 (귀선 · 3DAh 위상은 그대로).  헤드리스 렌더가 공유 L3 를 다투는지 가르기.  제품 경로 아님. */
static int g_rdiv = -1;
static inline UINT32 rdiv(void)
{
    if (__builtin_expect(g_rdiv < 0, 0)) { const char *e = getenv("VGA_RENDER_DIV"); g_rdiv = e ? atoi(e) : 0; }
    return g_rdiv > 1 ? (UINT32)g_rdiv : 0u;
}
/* §turbo · §one-band (2026-12-05 사용자) — Fast Forward ×N 은 프레임 N 개에 한 번 그린다 (×2 = 둘에 하나 · ×8 = 여덟에 하나).
 *   벽시계로 거르던 예전 판정 (호스트 프레임 주기 안에 든 꼭대기는 버림) 대신 배율 그대로.  걸음이 밀려 건너뛴 프레임도 센다. */
static BOOLEAN turbo_skip_frame(UINT64 sched)
{
    extern UINT64 g_s3v_sig_on, g_s3v_sig_off;
    extern UINT32 jit_ff_get(void);
    const UINT64 vt = (UINT64)(vs.vtotal_usec ? vs.vtotal_usec : 14285u) * tsc_per_us;
    if (g_s3v_sig_on && g_s3v_sig_off == ~0ull) return FALSE;
    UINT64 k = 0;
    if (sched >= R.anchor + vt) {
        k = (sched - R.anchor) / vt;
        R.anchor += k * vt;
        g_vga_frame_tsc = R.anchor;      /* 0x3DA's phase origin — on the grid */
        st_turbo_skipped += k;
    }
    vga_raster_bands_pick(R.il);
    {   UINT32 n = jit_ff_get(); if (n < 1u) n = 1u;
        if (rdiv() > n) n = rdiv();
        g_turbo_cnt += k ? (UINT32)k : 1u;
        if (g_turbo_cnt < n) return TRUE;
        g_turbo_cnt = 0; }
    latch_vsync_edges(R.anchor);         /* the skipped frame_close's latch */
    return FALSE;
}

/* §blank-line — the first visible line after a blanked span of this frame.
 * The guest may have reprogrammed the card while it was dark (a BIOS mode
 * set: PAS off, registers, the clear, PAS on — all inside one frame; the
 * card's timing is the same before and after, so the monitor stays locked
 * and the rest of THIS frame is visible).  What the hardware shows there:
 * the address counter kept running through the blank, from the row it was
 * on, with the new offset once the CRTC was written (the writes take a line
 * or two); the lines after the unblank read wherever it got to, through the
 * new geometry.  Our counter cannot reproduce that: the indexed arm's
 * constants are re-folded per band from the LIVE registers, and a band is
 * ~28 lines walked after the fact, so a half-programmed CRTC (CR14 dword
 * mode written, CR17 not yet) steps the counter at 4x for a whole band, and
 * even the band before the blank sees the mode set's transient — the Trio64
 * ENDPIC→13h frame: 60160 by line 113, past the 64 KB the 13h clear covers,
 * so the stale picture came back for the rest of the frame.  So the counter
 * is REPLAYED here: from the frame's start address, over the lines walked so
 * far, with the constants as they are now — a frame walked entirely in the
 * new geometry.  The hardware differs by the pre-blank lines' old-geometry
 * steps (ENDPIC→13h: 29 rows of 320 vs 14; a few KB) and by the transient
 * (under a line); timing the constants per line is the R2 arm split.
 *
 * The arm is chosen again (a mode set can move a frame-at-once arm to the
 * indexed one or back); a frame-at-once arm is redrawn from the state now
 * (its image was from before the blank).  The lines already walked stay
 * blank. */
static void advance_row(void);
static void unblank_rearm(void)
{
    R.unblank_redraw = FALSE;
    R.kind = vga_frame_dispatch(&R.F, FRAME_PROBE, &R.indexed);
    if (R.indexed) {
        R.indexed = vga_indexed_raster_prepare(&R.F.inner, R.ma_latch, R.pan, &R.w, &R.h);
        if (R.indexed) raster_consts();
        R.ma = R.ma_backup = (R.ma_latch << 2) & R.vmask;
        R.sc = (UINT32)(vs.CRTC.reg[0x08] & 0x1Fu);
        R.linecountff = 0;
        for (UINT32 l = 0; l < R.displine; l += (R.il ? 2u : 1u)) {   /* as step_line walked them */
            if (l == R.split) { R.ma = R.ma_backup = 0; R.sc = 0; }
            advance_row(); if (R.il) advance_row();
        }
    } else {
        R.kind = vga_frame_dispatch(&R.F, FRAME_DRAW_NON_INDEXED, NULL);
    }
    UINT32 bl = R.blank_lines;
    for (UINT32 l = 0; l < R.displine; l++) blank_line(l);
    R.blank_lines = bl;
}

/* row advance — svga_poll's `if (svga->dispon)` block */
static void advance_row(void)
{
    if (R.linedbl && !R.linecountff) {
        R.linecountff = 1;
        R.ma = R.ma_backup;
    } else if (R.sc == R.rowcount) {
        R.linecountff = 0;
        R.sc = 0;
        R.ma_backup = (R.ma_backup + R.row_step) & R.vmask;
        R.ma = R.ma_backup;
    } else {
        R.linecountff = 0;
        R.sc = (R.sc + 1u) & 0x1Fu;
        R.ma = R.ma_backup;
    }
}


/* One scanline at vc, from the registers and VRAM as they are now. */
static void step_line(void)
{
    if (R.vc == R.split) {                       /* line compare */
        R.ma = R.ma_backup = 0;
        R.sc = 0;
        if (vs.attribute_ctrl.mode_ctrl.pixel_panning_compat) {
            R.pan_dots = 0; R.half = FALSE;
        }
    }

    if (R.dispon) {
        if (blank_at(line_start(R.vc))) {
            blank_line(R.displine);              /* §blank-line */
            R.unblank_redraw = TRUE;
        } else {
            if (R.unblank_redraw) unblank_rearm();
            if (R.indexed && R.displine < R.h) {
                if (!bs_draw(R.vc)) {                                 /* §band-snap — the row as of its band */
                    if (g_frz_on > 0) frz_line_begin();              /* §retrace-freeze */
                    vga_indexed_raster_line(&R.F.inner, R.displine, R.ma, R.sc, R.pan_dots, R.half);
                    t_vga_scan_mem = NULL;
                }
                vga_blank_line(&R.F.inner, R.displine, R.w, R.vc);   /* §blank-active */
                if (__builtin_expect(g_rp_on > 0, 0)) rp_line(R.vc);   /* §row-probe */
                if (R.il && R.displine + 1u < R.h) { /* §deinterlace — the field line's paired display row */
                    vga_indexed_raster_line(&R.F.inner, R.displine + 1u, (R.ma + R.row_step) & R.vmask, R.sc, R.pan_dots, R.half);
                    vga_blank_line(&R.F.inner, R.displine + 1u, R.w, R.vc);
                }
            }
        }
        R.displine += R.il ? 2u : 1u;
        advance_row();
        if (R.il) advance_row();                    /* §deinterlace — advance the paired VRAM row too */
    }
    st_lines++;

    R.vc++;
    if (R.vc == R.dispend) R.dispon = FALSE;
    if (R.vc == R.vsync)   frame_close();
}

/* ------------------------------------------------------------------ */
/* Tick                                                                */
/* ------------------------------------------------------------------ */

/* The grid time the walk has scanned through (written by the raster thread). */
UINT64 g_vga_raster_done;

/* Wait (bounded) until the scan-out has walked past guest time T — for a
 * register whose value is what the beam has already scanned (§ramdac-sig). */
void vga_raster_wait_past(UINT64 T)
{
    if (g_on_raster_thread) return;
    /* ★JIT_PACE=4 — the vCPU owns G and the render deadlines, and it is the one waiting: G stands still
     * here and no band would ever fire.  So it hands the walk T itself, and the limit is on the wall
     * clock (a guest-time limit never came: SR18 hung the machine, virgeres sig_frame_black). */
    if (g_gtime_cyc) {
        extern void vga_render_kick(UINT64 sched);
        vga_render_kick(T);
    }
    UINT64 lim = tsc_rdtsc() + (UINT64)(vs.vtotal_usec ? vs.vtotal_usec : 14285u) * 2u * tsc_per_us;
    while (__atomic_load_n(&g_vga_raster_done, __ATOMIC_ACQUIRE) < T && tsc_rdtsc() < lim)
        __builtin_ia32_pause();
}

void vga_raster_tick(UINT64 sched)
{
    g_on_raster_thread = 1;
    if (__builtin_expect(g_rp_on < 0, 0)) rp_init();   /* §row-probe */
    if (__builtin_expect(g_frz_on < 0, 0)) frz_init();   /* §retrace-freeze */

    if (g_resync_req || R.anchor == 0) {         /* resync, or the very first tick */
        g_resync_req = 0;
        st_resync++;
        R.anchor = sched; R.vc = 0; R.need_top = TRUE; R.frame_open = FALSE;
        R.ma_latch = cirrus_start_latch();
        g_vga_frame_tsc = R.anchor;              /* 0x3DA's phase origin (vc 0) */
        return;                                  /* nothing scanned yet */
    }

    if (!vga_render_try_lock()) {
        st_lost++;                               /* a lost tick = a frame read late, unprotected (§compose-nolock) */
        return;
    }

    {   /* lateness of this tick against its grid slot (before the walk) */
        UINT64 t0 = guest_now();
        if (t0 > sched) {
            UINT64 late = tsc_to_us(t0 - sched);
            if (late > 2000) st_late++;
            if (late > st_worst_us) st_worst_us = late;
        }
    }

    UINT32 frames_walked = 0;
    for (;;) {
        if (R.need_top) {
            if ((g_turbo || rdiv()) && turbo_skip_frame(sched)) break;   /* §turbo · VGA_RENDER_DIV */
            frame_top();
        }
        /* The line is drawn once the beam has finished it. */
        if (line_start(R.vc + 1u) > sched) break;

        /* the register-file constants of the indexed arm (palette, masks,
         * pitch) — re-folded once per band from the live registers; the pan
         * stays as of the frame top */
        if (R.indexed && R.dispon) {
            UINT32 w, h;
            if (vga_indexed_raster_prepare(&R.F.inner, R.ma_latch, R.pan, &w, &h)) {
                UINT32 pd; BOOLEAN hf;
                vga_indexed_raster_consts(&R.rowcount, &R.linedbl, &R.row_step, &R.vmask,
                                          &pd, &hf);
            }
        }
        /* walk every line due in this band */
        while (line_start(R.vc + 1u) <= sched) {
            step_line();
            if (R.vc >= R.lines) break;
        }

        if (R.vc >= R.lines) {                   /* vc == vtotal: wrap */
            if (R.frame_open) frame_close();     /* vsync never came (bad CRTC) */
            R.vc = 0;
            R.anchor += R.vt_tsc;                /* the frame grid: exactly vtotal apart */
            R.need_top = TRUE;
            g_vga_frame_tsc = R.anchor;          /* 0x3DA's phase origin (vc 0) */
            if (++frames_walked >= 4) {          /* stalled: skip ahead */
                st_skipped++;
                if (!g_turbo) {                  /* §turbo — the next tick's frame top lands on the grid */
                    R.anchor = sched;
                    g_vga_frame_tsc = R.anchor;
                }
                break;
            }
        }
    }

    frz_publish();                               /* §retrace-freeze */
    __atomic_store_n(&g_vga_raster_done, sched, __ATOMIC_RELEASE);

    /* RASTER_LOG=<secs>: the self-check line periodically (default: exit only). */
    {
        static int per = -1; static UINT64 rep;
        UINT64 t = guest_now();
        if (per < 0) { const char *e = getenv("RASTER_LOG"); per = (e && *e) ? (int)strtoul(e, NULL, 0) : 0; }
        if (per > 0) {
            if (!rep) rep = t;
            else if (tsc_to_us(t - rep) >= (UINT64)per * 1000000ull) { rep = t; vga_raster_report(); }
        }
    }

    vga_render_unlock();
}

void vga_raster_report(void)
{
    serial_printf("[raster] frames %u, lines %u, band late>2ms %u (worst %u us), resync %u, skipped %u, lost %u\n",
                  (UINT64)st_frames, (UINT64)st_lines, (UINT64)st_late, (UINT64)st_worst_us,
                  (UINT64)st_resync, (UINT64)st_skipped, (UINT64)st_lost);
    if (st_turbo_skipped)
        serial_printf("[raster] §turbo frames not drawn %u\n", (UINT64)st_turbo_skipped);
    if (st_bs_hit || st_bs_miss)
        serial_printf("[raster] §band-snap rows from record %u · live %u · recorded %u rows %u KB\n",
                      (UINT64)st_bs_hit, (UINT64)st_bs_miss, (UINT64)st_bs_lines, (UINT64)(st_bs_bytes >> 10));
    {   UINT64 s_ = 0; for (UINT32 i_ = 0; i_ < VGA_EDGE_COUNT; i_++) s_ += st_edge_over[i_];
        if (s_ || st_blank_lines) { serial_printf("[raster] §edge-over 링 넘침 답 (엣지별):");
                  for (UINT32 i_ = 0; i_ < VGA_EDGE_COUNT; i_++) if (st_edge_over[i_]) serial_printf(" #%u=%u", (UINT64)i_, st_edge_over[i_]);
                  serial_printf(" · 검게 그린 줄 %u\n", (UINT64)st_blank_lines); } }
    if (st_frz_seen || st_pub_n)
        serial_printf("[raster] §frz-why 귀선 봄 %u · 구간 없음 %u · 이미 얼림 %u | 발행 %u: 닫힘 %u · 인덱스 아님 %u · 표시 밖 %u · 구간 없음 %u\n",
                      (UINT64)st_frz_seen, (UINT64)st_frz_nospan, (UINT64)st_frz_dup, (UINT64)st_pub_n, (UINT64)st_pub_closed,
                      (UINT64)st_pub_notidx, (UINT64)st_pub_nodisp, (UINT64)st_pub_nospan);
    if (st_frz)
        serial_printf("[raster] §retrace-freeze %u copies (표준 VGA 통째 %u), avg %u bytes, avg %u ns\n",
                      (UINT64)st_frz, (UINT64)st_frz_std, (UINT64)(st_frz_bytes / st_frz), (UINT64)(st_frz_ns / st_frz));
}

__attribute__((constructor)) static void raster_ctor(void) { atexit(vga_raster_report); }
