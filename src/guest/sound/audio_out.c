/*
 * audio_out.c — §g-mix output stage: G-domain mix → wall-clock host frames.  See audio_out.h.
 *
 * Runs only on the mixer tick (audio_tick holds audio_tick_running) — single-threaded, no locks.
 */

#include "guest/sound/audio_out.h"
#include "guest/sound/audio.h"
#include "tools/serial.h"
#include <math.h>
#include <stdlib.h>

/* ---- FIFO of G frames ---------------------------------------------------- */
#define FIFO_FRAMES  65536u                  /* 1.37 s — power of two */
#define FIFO_MASK    (FIFO_FRAMES - 1u)
static INT16  fifo[FIFO_FRAMES * 2];
static UINT32 f_wr, f_rd;                     /* frame indices, free-running */

static inline UINT32 f_level(void) { return f_wr - f_rd; }
static inline INT16  f_at(UINT32 i, UINT32 c) { return fifo[((i & FIFO_MASK) << 1) | c]; }

/* ---- resample mode (G ≈ wall) -------------------------------------------- */
#define RS_TARGET    (AUDIO_FRAMES_PER_TICK * 3u)            /* 12 ms — G wanders around the wall clock */
#define RS_HIGH      (RS_TARGET + AUDIO_RATE * 60u / 1000u)  /* 60 ms over: drop the oldest */
static UINT32 rs_frac;                         /* Q32 position between f_rd and f_rd+1 */
static double rs_avg = RS_TARGET;              /* the level, low-passed (τ ≈ 4 s) */
static double eg_long, ew_long;                /* G and wall frames, low-passed (τ ≈ 16 s) */
static UINT32 warm;                            /* ticks since the long average restarted */
static UINT32 lvl_min = ~0u, lvl_max;          /* between two log lines */
static BOOLEAN primed;

/* ---- WSOLA mode (G ahead of wall) ---------------------------------------- *
 * SoundTouch's TDStretch shape: 40 ms sequences, 8 ms crossfade, 15 ms seek.  Each sequence
 * outputs SEQ − OVL frames and moves the input by tempo × (SEQ − OVL). */
#define WS_SEQ       1920u
#define WS_OVL       384u
#define WS_SEEK      720u
#define WS_NEED      (WS_SEEK + WS_SEQ)                     /* input one sequence reads */
#define WS_HOP       (WS_SEQ - WS_OVL)                      /* output frames per sequence */
#define WS_SLACK     (AUDIO_RATE / 2u)                      /* 0.5 s over the target: drop the oldest */
#define WS_ENTER     1.15
#define WS_LEAVE     1.05
static BOOLEAN ws_on;
static INT16   ws_mid[WS_OVL * 2];             /* the previous sequence's tail */
static INT16   ws_stage[WS_SEQ * 2];           /* produced, not yet pulled */
static UINT32  ws_stage_n, ws_stage_pos;
static double  ws_skip_frac;
static UINT32  ws_debt;                        /* skip beyond what was buffered — taken from later pushes */
static float   ws_win[WS_NEED];                /* mono scratch for the seek */

/* ---- ratio estimate (G frames per wall frame) ----------------------------- */
static double  eg, ew;                         /* EMAs of per-tick frames, τ ≈ 150 ms */
static UINT64  n_drop, n_pad, n_ticks;
static int     log_on = -1;

void aout_reset(void)
{
    f_wr = f_rd = 0;
    rs_frac = 0;
    primed = FALSE;
    ws_on = FALSE;
    ws_stage_n = ws_stage_pos = 0;
    ws_skip_frac = 0;
    ws_debt = 0;
}

void aout_init(void)
{
    aout_reset();
    eg = ew = AUDIO_FRAMES_PER_TICK;
}

void aout_push(const INT16 *buf, UINT32 frames)
{
    if (ws_debt) {                              /* WSOLA skipped past the buffer: these are inside the skip */
        UINT32 k = frames < ws_debt ? frames : ws_debt;
        ws_debt -= k; buf += k * 2u; frames -= k;
    }
    for (UINT32 i = 0; i < frames; i++) {
        UINT32 j = (f_wr & FIFO_MASK) << 1;
        fifo[j] = buf[i * 2u]; fifo[j + 1] = buf[i * 2u + 1];
        f_wr++;
        if (f_level() > FIFO_FRAMES) { f_rd++; n_drop++; }   /* never in practice: the HIGH marks drop first */
    }
}

static void drop_to(UINT32 keep)
{
    UINT32 lvl = f_level();
    if (lvl > keep) { n_drop += lvl - keep; f_rd = f_wr - keep; rs_frac = 0; rs_avg = keep; }
}

/* ---- resample: `n` output frames, step leaning on the level ---------------- */
static UINT32 rs_pull(INT16 *out, UINT32 n, double r_long)
{
    UINT32 lvl = f_level();
    if (lvl > RS_HIGH) { drop_to(RS_TARGET); lvl = RS_TARGET; }
    if (!primed) {
        if (lvl < RS_TARGET) return 0;
        primed = TRUE;
        rs_avg = lvl;
    }
    /* The step is the LONG-RUN ratio of G to the wall (τ ≈ 16 s): G's short-term wander
     * around the wall clock (pacer bursts, the host trim) lands in the FIFO level, not in the
     * pitch.  A weak lean on the low-passed level only keeps the FIFO from drifting off —
     * a whole target off = 0.05 %.  Both together at most ± 0.5 %.
     * (Measured 2026-11-22 on oplmelo: leaning on the level alone wobbled each note by
     * +0.04 … +0.6 %; the old wall-clock mixer held every note at one offset.) */
    rs_avg += ((double)lvl - rs_avg) * 0.001;
    double lean = (r_long - 1.0) + (rs_avg - RS_TARGET) / RS_TARGET * 0.0005;
    if (lean >  0.005) lean =  0.005;
    if (lean < -0.005) lean = -0.005;
    UINT64 step = (UINT64)((1.0 + lean) * 4294967296.0);

    UINT32 done = 0;
    while (done < n && f_level() >= 2u) {
        UINT32 a = (UINT32)(rs_frac >> 16);     /* 16-bit weight */
        for (UINT32 c = 0; c < 2; c++) {
            INT32 s0 = f_at(f_rd, c), s1 = f_at(f_rd + 1, c);
            out[done * 2u + c] = (INT16)(s0 + (((s1 - s0) * (INT32)a) >> 16));
        }
        done++;
        UINT64 p = (UINT64)rs_frac + step;
        f_rd   += (UINT32)(p >> 32);
        rs_frac = (UINT32)p;
    }
    if (done < n) primed = FALSE;               /* ran dry — build the cushion again */
    return done;
}

UINT32 aout_backlog(INT16 *out, UINT32 n)
{
    const UINT32 lvl = f_level();
    if (ws_on || !primed || lvl <= RS_TARGET) return 0;
    if (n > lvl - RS_TARGET) n = lvl - RS_TARGET;
    const UINT32 w = (UINT32)(rs_frac >> 16);     /* the place between two frames rs_pull stopped at */
    for (UINT32 i = 0; i < n; i++, f_rd++)
        for (UINT32 c = 0; c < 2; c++) {
            INT32 s0 = f_at(f_rd, c), s1 = f_at(f_rd + 1, c);
            out[i * 2u + c] = (INT16)(s0 + (((s1 - s0) * (INT32)w) >> 16));
        }
    return n;
}

/* ---- WSOLA ----------------------------------------------------------------- */
static void ws_start(void)
{
    for (UINT32 i = 0; i < WS_OVL; i++) {
        ws_mid[i * 2u] = f_at(f_rd + i, 0); ws_mid[i * 2u + 1] = f_at(f_rd + i, 1);
    }
    f_rd += WS_OVL;
    ws_stage_n = ws_stage_pos = 0;
    ws_skip_frac = 0;
    ws_on = TRUE;
}

/* Best offset in [0, WS_SEEK): normalized cross-correlation of the input window against the
 * previous tail, coarse (every 4th offset, every 2nd sample) then refined ±3. */
static UINT32 ws_seek(void)
{
    for (UINT32 i = 0; i < WS_NEED; i++)
        ws_win[i] = (float)f_at(f_rd + i, 0) + (float)f_at(f_rd + i, 1);
    float mid[WS_OVL];
    for (UINT32 i = 0; i < WS_OVL; i++)
        mid[i] = (float)ws_mid[i * 2u] + (float)ws_mid[i * 2u + 1];

    UINT32 best = 0; float best_v = -1e30f;
    for (int pass = 0; pass < 2; pass++) {
        UINT32 lo = 0, hi = WS_SEEK, st = 4, ss = 2;
        if (pass) { lo = best > 3 ? best - 3 : 0; hi = best + 4 < WS_SEEK ? best + 4 : WS_SEEK; st = 1; ss = 1; best_v = -1e30f; }
        for (UINT32 o = lo; o < hi; o += st) {
            float dot = 0, en = 1e-3f;
            const float *w = ws_win + o;
            for (UINT32 i = 0; i < WS_OVL; i += ss) { dot += w[i] * mid[i]; en += w[i] * w[i]; }
            float v = dot / sqrtf(en);
            if (v > best_v) { best_v = v; best = o; }
        }
    }
    return best;
}

/* The level a sequence should find: what it reads (WS_NEED) plus what its skip takes
 * (≈ r × WS_HOP) — at ×8 one skip is ~12 k frames, far more than WS_NEED — plus two ticks
 * of G for the jitter. */
static double ws_target(double r)
{
    return (double)WS_NEED + r * (WS_HOP + 2.0 * AUDIO_FRAMES_PER_TICK);
}

/* One sequence → ws_stage (WS_HOP frames).  The tempo is r leaning on the level the
 * sequence finds (±25 %), so over time the skips take exactly what G produced. */
static void ws_step(double r)
{
    const double tgt = ws_target(r);
    double tempo = r * (1.0 + ((double)f_level() - tgt) / (tgt * 2.0));
    if (tempo < r * 0.75) tempo = r * 0.75;
    if (tempo > r * 1.25) tempo = r * 1.25;
    if (tempo < 1.0)  tempo = 1.0;
    if (tempo > 16.0) tempo = 16.0;

    UINT32 off = ws_seek();
    UINT32 b = f_rd + off, k = 0;
    for (UINT32 i = 0; i < WS_OVL; i++, k++)          /* crossfade the old tail into the new sequence */
        for (UINT32 c = 0; c < 2; c++) {
            INT32 o = ws_mid[i * 2u + c], s = f_at(b + i, c);
            ws_stage[k * 2u + c] = (INT16)((o * (INT32)(WS_OVL - i) + s * (INT32)i) / (INT32)WS_OVL);
        }
    for (UINT32 i = WS_OVL; i < WS_SEQ - WS_OVL; i++, k++) {
        ws_stage[k * 2u] = f_at(b + i, 0); ws_stage[k * 2u + 1] = f_at(b + i, 1);
    }
    for (UINT32 i = 0; i < WS_OVL; i++) {
        ws_mid[i * 2u] = f_at(b + WS_SEQ - WS_OVL + i, 0); ws_mid[i * 2u + 1] = f_at(b + WS_SEQ - WS_OVL + i, 1);
    }
    ws_stage_n = k; ws_stage_pos = 0;

    double sk = tempo * (double)WS_HOP + ws_skip_frac;
    UINT32 skip = (UINT32)sk;
    ws_skip_frac = sk - skip;
    UINT32 lvl = f_level();
    if (skip > lvl) { ws_debt += skip - lvl; skip = lvl; }
    f_rd += skip;
}

static UINT32 ws_pull(INT16 *out, UINT32 n, double r)
{
    const UINT32 tgt = (UINT32)ws_target(r);
    if (f_level() > tgt + WS_SLACK) drop_to(tgt);

    UINT32 done = 0;
    while (done < n) {
        if (ws_stage_pos >= ws_stage_n) {
            if (f_level() < WS_NEED) break;
            ws_step(r);
        }
        UINT32 k = ws_stage_n - ws_stage_pos;
        if (k > n - done) k = n - done;
        for (UINT32 i = 0; i < k * 2u; i++) out[done * 2u + i] = ws_stage[ws_stage_pos * 2u + i];
        ws_stage_pos += k; done += k;
    }
    return done;
}

void aout_pull(INT16 *out, UINT32 frames, UINT32 g_frames, UINT32 w_frames)
{
    if (log_on < 0) { const char *e = getenv("AUDIO_GLOG"); log_on = (e && *e && *e != '0'); }

    eg += ((double)g_frames - eg) * 0.027;      /* 4 ms tick / 150 ms — the mode switch */
    ew += ((double)w_frames - ew) * 0.027;
    double r = ew > 0 ? eg / ew : 1.0;
    /* The long average restarts after a pause (G still ~100 ms) and when time-stretch ends —
     * either way what it held is another regime (×8 decaying over 16 s would pin the pitch).
     * A fresh one is a handful of ticks: blend it in over its first 16 s (4000 ticks) so its
     * noise never steers the pitch (measured: +0.2 … +0.5 % for seconds after a pause). */
    static UINT32 g_still;
    g_still = g_frames ? 0 : g_still + 1;
    if (g_still > 25) { eg_long = ew_long = 0; warm = 0; }
    else { eg_long += ((double)g_frames - eg_long) * 0.00025; ew_long += ((double)w_frames - ew_long) * 0.00025; warm++; }
    double r_long = ew_long > 1.0 ? eg_long / ew_long : 1.0;
    if (warm < 4000) r_long = 1.0 + (r_long - 1.0) * (double)warm / 4000.0;

    if (!ws_on && r > WS_ENTER && f_level() >= WS_NEED) {
        ws_start();
        serial_printf("[audio] G/wall x%u.%02u -> time-stretch on\n", (UINT64)r, (UINT64)(r * 100) % 100);
    } else if (ws_on && r < WS_LEAVE && ws_stage_pos >= ws_stage_n) {
        ws_on = FALSE; ws_debt = 0; rs_frac = 0; primed = FALSE;
        eg_long = ew_long = 0; warm = 0;
        serial_printf("[audio] G/wall x%u.%02u -> time-stretch off\n", (UINT64)r, (UINT64)(r * 100) % 100);
    }

    UINT32 done = ws_on ? ws_pull(out, frames, r) : rs_pull(out, frames, r_long);
    if (f_level() < lvl_min) lvl_min = f_level();
    if (f_level() > lvl_max) lvl_max = f_level();
    if (done < frames) {
        if (primed || ws_on) n_pad += frames - done;
        for (UINT32 i = done * 2u; i < frames * 2u; i++) out[i] = 0;
    }

    if (log_on && (++n_ticks % 500u) == 0)       /* every ~2 s */
    {
        serial_printf("[audio-g] r=%u.%03u r_long=%u.%05u lvl=%u..%u avg=%u mode=%s drop=%u pad=%u\n",
                      (UINT64)r, (UINT64)(r * 1000) % 1000, (UINT64)r_long, (UINT64)(r_long * 100000) % 100000,
                      (UINT64)lvl_min, (UINT64)lvl_max, (UINT64)rs_avg,
                      ws_on ? "wsola" : "rs", n_drop, n_pad);
        lvl_min = ~0u; lvl_max = 0;
    }
}
