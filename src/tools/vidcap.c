/*
 * vidcap.c — §vidcap: guest-screen video capture on the guest time axis.
 * Design: docs/host/DESIGN-VIDEO-CAPTURE.md (§4 video path · §6 encoding · §7 events).
 *
 *   render worker ── vidcap_frame (after each publish) ── copy at the guest's own size ──▶ queue
 *   encoder thread ── RGB → Y'CbCr (BT.709 limited) at source size ── scale each plane onto
 *                     the canvas (Sharp · Nearest · Bilinear) ── x264 ── Matroska (tools/mkv.c)
 *
 * The render worker pays one memcpy per frame; everything else is the encoder thread's, which
 * runs (with x264's own threads) off the vCPU core at nice +5.  A full queue drops the frame —
 * the recording must never slow the guest down (§6.3).
 *
 *   audio thread ── vidcap_audio (the G mix, DESIGN §5) ──▶ audio queue ── FLAC (libFLAC) ──┘
 *
 * Both tracks are on G: a video frame's pts is the G at the top of its scan-out, an audio
 * sample's is the G the mixer rendered it for (gaps the mixer skipped are filled with silence).
 *
 * Stages 3–4 (§10): Fixed Canvas · 4:3 · Sharp · Guest Refresh (VFR) · High · MKV — the other
 * Setup choices are wired through vc_cfg_t but not yet exposed.
 */
#define _GNU_SOURCE
#include "host/mono_wait.h"
#include "tools/vidcap.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include "tools/avlib.h"       /* x264 · libFLAC · FFmpeg — dlopen on first use (§avlib) */

#include "tools/mkv.h"
#include "tools/mp4.h"
#include "tools/tsc.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "fs/meta.h"
#include "host/cpu_pin.h"
#include "render/guest_view.h"
#include "guest/sound/audio.h"      /* AUDIO_RATE · AUDIO_CHANNELS — the G mix's format */
#include "config/setup_cfg.h"
#include "config/devcfg.h"
#include "render/scale_geom.h"   /* the CRT strengths — Display Effects */

/* The Fast Forward rate in effect — under the ledger pacer (JIT_PACE 4/5) it is the JIT's own,
 * gtime_ff_rate() is the clock-scaling path (HV · no pacer).  jit_plan_run.inc. */
extern UINT32 jit_ff_get(void);

/* ---- settings (DESIGN §3 · Setup ▶ Tools ▶ Video Capture) — taken at the start ------------ */
typedef enum { VC_ASPECT_43 = 0, VC_ASPECT_SQUARE } vc_aspect_t;
typedef enum { VC_SCALE_SHARP = 0, VC_SCALE_NEAREST, VC_SCALE_BILINEAR } vc_scale_t;
typedef enum { VC_Q_HIGH = 0, VC_Q_STANDARD, VC_Q_LOSSLESS } vc_quality_t;
typedef enum { VC_FIXED = 0, VC_FOLLOW_NEW_FILE, VC_FOLLOW_ONE_FILE } vc_frame_t;
typedef struct {
    vc_frame_t   frame;
    UINT32       canvas_w, canvas_h;   /* Fixed Canvas */
    vc_aspect_t  aspect;
    vc_scale_t   scale;
    vc_quality_t quality;
    UINT32       fps;                  /* 0 = Guest Refresh (VFR) · 60 · 30 = the G grid */
    INT32        card;                 /* the recorded card · −1 = the one on screen (auto) */
    BOOLEAN      mp4;                  /* File Format MP4 (H.264 + AAC) · else MKV (H.264 + FLAC) */
    BOOLEAN      effects;              /* Display Effects = Same as Display — and that monitor has them on */
    UINT32       crt[3][2][3];         /*   Q.16 gain [R,G,B][row parity][column mod 3] (postfx.c's) */
} vc_cfg_t;

static vc_cfg_t vc_cfg_from_setup(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    vcap_cfg_t vr;
    setup_cfg_vcap(sc, &vr);                 /* (auto) → the user's (§4.2) */
    const vcap_cfg_t *v = &vr;
    static const UINT32 cw[] = { 1440, 960, 1920, 2880 }, ch[] = { 1080, 720, 1440, 2160 };
    vc_cfg_t c;
    c.frame    = v->frame_size == VCAP_FRAME_FOLLOW_NEW ? VC_FOLLOW_NEW_FILE
               : v->frame_size == VCAP_FRAME_FOLLOW_ONE ? VC_FOLLOW_ONE_FILE : VC_FIXED;
    c.canvas_w = cw[v->canvas < 4 ? v->canvas : 0]; c.canvas_h = ch[v->canvas < 4 ? v->canvas : 0];
    c.aspect   = v->aspect == VCAP_ASPECT_SQUARE ? VC_ASPECT_SQUARE : VC_ASPECT_43;
    c.scale    = v->scaling == VCAP_SCALE_NEAREST ? VC_SCALE_NEAREST
               : v->scaling == VCAP_SCALE_BILINEAR ? VC_SCALE_BILINEAR : VC_SCALE_SHARP;
    c.quality  = v->quality == VCAP_Q_LOSSLESS ? VC_Q_LOSSLESS : v->quality == VCAP_Q_STANDARD ? VC_Q_STANDARD : VC_Q_HIGH;
    c.fps      = v->frame_rate == VCAP_RATE_60 ? 60 : v->frame_rate == VCAP_RATE_30 ? 30 : 0;
    c.mp4      = v->file_format == VCAP_FMT_MP4;
    /* Monitor-N → the card cabled to it (Devices ▶ Display — video_monitor = card 0's monitor) */
    c.card = -1;
    if ((v->source == VCAP_SRC_MON1 || v->source == VCAP_SRC_MON2) && devcfg_video2_present(&sc->devs)) {
        UINT32 mon = v->source == VCAP_SRC_MON2 ? 1 : 0;
        c.card = (INT32)(CARD_MON_IDX(*sc, 0) == mon ? 0 : 1);
    }
    /* Display Effects = Same as Display: that monitor's CRT · Scanline · RGB Mask (Main ▶ Host
     * Displays) — the CPU presenter's gains (render/postfx.c postfx_set_display_policy).
     * Stretch · Scale Cap · AA do not follow (§3.1). */
    c.effects = FALSE;
    if (v->effects == VCAP_FX_SAME) {
        const guest_monitor_cfg_t *g = &sc->mon[CARD_MON_IDX(*sc, c.card >= 0 ? (UINT32)c.card : guest_view_card())];
        UINT32 sd = scale_geom_scanline_dim(g->crt_scanline), md = scale_geom_mask_dim(g->crt_mask);
        if (g->crt_enabled && (sd != 256 || md != 256)) {
            const UINT32 sc2[2] = { 256, sd };
            const UINT32 mk[3][3] = { { 256, md, md }, { md, 256, md }, { md, md, 256 } };   /* [channel][column] */
            for (int ch = 0; ch < 3; ch++)
                for (int r = 0; r < 2; r++)
                    for (int m = 0; m < 3; m++) c.crt[ch][r][m] = sc2[r] * mk[ch][m];
            c.effects = TRUE;
        }
    }
    /* bench knob: VIDCAP_CANVAS=WxH (Fixed Canvas of any size) */
    const char *e = getenv("VIDCAP_CANVAS");
    unsigned w, h;
    if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 64 && h >= 64 && w <= 3840 && h <= 2160) {
        c.frame = VC_FIXED; c.canvas_w = w & ~1u; c.canvas_h = h & ~1u;
    }
    return c;
}

/* ---- the queue: one producer (render worker) · one consumer (encoder) ------------- */
#define Q_BYTES   (256ull << 20)        /* reserved, not committed — pages appear as frames do */
#define Q_HDR     64u
#define Q_FRAME   1u
#define Q_WRAP    2u
typedef struct {
    UINT32 kind, w, h, card;
    UINT64 g;
    UINT64 bytes;                       /* whole entry incl. header */
    UINT8  pad[Q_HDR - 32];
} q_hdr_t;
_Static_assert(sizeof(q_hdr_t) == Q_HDR, "queue header");

static UINT8           *q_mem;
static volatile UINT64  q_head, q_tail;   /* monotonic byte counters */
static sem_t            q_sem;

/* ---- the audio queue: one producer (audio thread) · one consumer (encoder) --------- */
#define A_FRAMES   (1u << 21)          /* 2 Mi stereo frames = 43.7 s at 48 kHz (8 MB) */
#define A_PAD_MIN  (AUDIO_RATE / 100)  /* a G stretch ≥ 10 ms the mixer did not render → silence */
static INT16           *a_mem;
static volatile UINT64  a_head, a_tail;   /* monotonic frame counters */
static volatile int     a_started;        /* the anchor below is set */
static UINT64           a_anchor_g;       /* G of the first recorded audio frame */
static UINT64           a_written;        /* producer: frames due accounted for (incl. silence) */
static UINT64           st_a_pad, st_a_drop, st_a_frames;

/* ---- shared state -------------------------------------------------------------- */
volatile int            g_vidcap_on;
static volatile int     vc_inflight;      /* producers inside vidcap_frame_slow */
static volatile int     vc_stop_req;
static volatile int     vc_thread_live;
static pthread_t        vc_thread;
static vc_cfg_t         vc_cfg;
static char             vc_rel[32];       /* "/VIDEO/VID007.MKV" */
static char             vc_host[1024];
static UINT64           vc_start_g;
static volatile UINT64  vc_stop_g;        /* G at the stop request / the failure (0 = running) */
static char             vc_reason[64];    /* why it stopped when the user did not ask («Snapshot loaded») */
static INT64            st_dur_ms;        /* the file's length (G span) */
static pthread_mutex_t  vc_ui_lock = PTHREAD_MUTEX_INITIALIZER;   /* start · stop · poll — any thread */

/* producer-side stats (render worker writes, UI reads after join) */
static UINT64 st_pub, st_drop, st_thin, st_ff_g, st_settle, st_copied, st_t_copy;
static UINT64 pr_last_g, pr_last_acc_g, pr_per;

/* encoder-side result */
static volatile int vc_err;               /* 0 · errno-ish */
static char         vc_err_what[96];
static UINT64       st_enc, st_bytes, st_same, st_rows, st_rows_all, st_in, st_dup;
static UINT64       st_t_prep, st_t_x264, st_t_same;     /* tsc spent: convert+scale · x264 */
static INT64        st_last_pts;
static const char  *vc_preset_now;

static UINT64 tsc_per_ms(void) { UINT64 t = tsc_per_us * 1000ull; return t ? t : 1; }

/* ================================================================================ */
/* Producer                                                                         */
/* ================================================================================ */


void vidcap_frame_slow(UINT32 card, const surface_t *pub, UINT64 g, BOOLEAN settling)
{
    __atomic_add_fetch(&vc_inflight, 1, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE)) goto out;
    if (card != (vc_cfg.card >= 0 ? (UINT32)vc_cfg.card : guest_view_card())) goto out;   /* Source Monitor ((auto) = the head on screen) */

    const UINT64 tpm = tsc_per_ms();
    st_pub++;
    /* the guest's frame period, from consecutive publishes (a still screen publishes nothing) */
    if (pr_last_g && g > pr_last_g) {
        UINT64 d = g - pr_last_g;
        if (d < 50 * tpm) pr_per = pr_per ? (pr_per * 7 + d) / 8 : d;
        if (jit_ff_get() > 1) st_ff_g += d;
    }
    pr_last_g = g;

    if (settling) { st_settle++; goto out; }             /* §4 — the blank mode-change window */
    if (!pub->pixels || !pub->used.w || !pub->used.h) goto out;

    /* §6.3 — Fast Forward ×N: keep one frame per N guest frame periods */
    const UINT32 ff = jit_ff_get();
    if (ff > 1 && pr_last_acc_g && pr_per && g > pr_last_acc_g &&
        (g - pr_last_acc_g) + pr_per / 2 < (UINT64)ff * pr_per) { st_thin++; goto out; }

    const UINT32 w = pub->used.w, h = pub->used.h;
    const UINT64 need = Q_HDR + (((UINT64)w * h * 4 + 63) & ~63ull);
    const UINT64 head = q_head, tail = __atomic_load_n(&q_tail, __ATOMIC_ACQUIRE);
    const UINT64 pos = head % Q_BYTES, rem = Q_BYTES - pos;
    const UINT64 skip = need > rem ? rem : 0;
    if ((head - tail) + skip + need > Q_BYTES) { st_drop++; goto out; }   /* full — drop, never wait */

    UINT64 at = head;
    if (skip) {
        q_hdr_t *wh = (q_hdr_t *)(q_mem + pos);
        wh->kind = Q_WRAP; wh->bytes = rem;
        at += rem;
    }
    q_hdr_t *e = (q_hdr_t *)(q_mem + at % Q_BYTES);
    e->kind = Q_FRAME; e->w = w; e->h = h; e->card = card; e->g = g; e->bytes = need;
    UINT32 *dst = (UINT32 *)(e + 1);
    const UINT64 tc = tsc_rdtsc();
    /* ~0.35 ms for a 640×400 frame — bound by READING it: the renderer writes frames with streaming
     * stores, so the published frame is not in cache (non-temporal stores here measured no gain). */
    for (UINT32 y = 0; y < h; y++)
        memcpy(dst + (UINTN)y * w, pub->pixels + (UINTN)(pub->used.y + y) * pub->stride + pub->used.x,
               (size_t)w * 4);
    st_t_copy += tsc_rdtsc() - tc; st_copied++;
    __atomic_store_n(&q_head, at + need, __ATOMIC_RELEASE);
    pr_last_acc_g = g;
    sem_post(&q_sem);
out:
    __atomic_sub_fetch(&vc_inflight, 1, __ATOMIC_ACQ_REL);
}

/* ---- audio (the audio thread) ---- */
static void a_put(const INT16 *buf, UINT32 n)       /* buf NULL = silence */
{
    const UINT64 head = a_head, tail = __atomic_load_n(&a_tail, __ATOMIC_ACQUIRE);
    UINT64 room = A_FRAMES - (head - tail);
    UINT32 m = n < room ? n : (UINT32)room;
    for (UINT32 done = 0; done < m; ) {
        UINT32 at = (UINT32)((head + done) % A_FRAMES), run = A_FRAMES - at;
        if (run > m - done) run = m - done;
        INT16 *d = a_mem + (size_t)at * AUDIO_CHANNELS;
        if (buf) memcpy(d, buf + (size_t)done * AUDIO_CHANNELS, (size_t)run * AUDIO_CHANNELS * 2);
        else     memset(d, 0, (size_t)run * AUDIO_CHANNELS * 2);
        done += run;
    }
    /* A full queue drops: those frames are not counted as written, so the next tick's G check
     * pads them back as silence once there is room — the track stays on G. */
    if (m < n) st_a_drop += n - m;
    a_written += m;
    __atomic_store_n(&a_head, head + m, __ATOMIC_RELEASE);
}

void vidcap_audio_tick_slow(UINT64 g, UINT32 g_frames)
{
    __atomic_add_fetch(&vc_inflight, 1, __ATOMIC_ACQ_REL);
    if (!__atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE) || !a_mem) goto out;
    const UINT64 hz = tsc_per_us * 1000000ull;
    if (!hz) goto out;
    if (!a_started) {                                   /* the first tick: its span starts the track */
        UINT64 span = (UINT64)g_frames * hz / AUDIO_RATE;
        a_anchor_g = g > span ? g - span : 0;
        a_written = 0;
        __atomic_store_n(&a_started, 1, __ATOMIC_RELEASE);
        goto out;
    }
    /* frames due before this tick's own span — what the mixer skipped becomes silence */
    UINT64 due = g > a_anchor_g ? (UINT64)((unsigned __int128)(g - a_anchor_g) * AUDIO_RATE / hz) : 0;
    due = due > g_frames ? due - g_frames : 0;
    while (due > a_written + A_PAD_MIN) {
        UINT64 gap = due - a_written;
        UINT32 n = gap > AUDIO_RATE ? AUDIO_RATE : (UINT32)gap;
        UINT64 before = a_written;
        a_put(NULL, n);
        st_a_pad += a_written - before;
        if (a_written == before) break;                 /* full — try again next tick */
    }
out:
    __atomic_sub_fetch(&vc_inflight, 1, __ATOMIC_ACQ_REL);
}

void vidcap_audio_slow(const INT16 *buf, UINT32 frames)
{
    __atomic_add_fetch(&vc_inflight, 1, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE) && a_mem &&
        __atomic_load_n(&a_started, __ATOMIC_ACQUIRE))
        a_put(buf, frames);
    __atomic_sub_fetch(&vc_inflight, 1, __ATOMIC_ACQ_REL);
}

/* ================================================================================ */
/* Encoder thread                                                                   */
/* ================================================================================ */

/* One axis of a separable resample: output i takes (a[i]·(256−w[i]) + b[i]·w[i]) / 256. */
typedef struct { UINT32 n; UINT32 *a, *b; UINT16 *w; } axis_t;

static void axis_free(axis_t *x) { free(x->a); free(x->b); free(x->w); memset(x, 0, sizeof *x); }

/* Sharp = nearest up to the largest integer multiple k, then bilinear for the rest
 * (sharp-bilinear).  k = 1 is plain bilinear (also the downscale case). */
static BOOLEAN axis_build(axis_t *x, UINT32 in, UINT32 out, vc_scale_t mode)
{
    axis_free(x);
    x->n = out;
    x->a = malloc(out * sizeof *x->a); x->b = malloc(out * sizeof *x->b); x->w = malloc(out * sizeof *x->w);
    if (!x->a || !x->b || !x->w) return FALSE;
    UINT32 k = (mode == VC_SCALE_SHARP && out >= in) ? out / in : 1;
    const double V = (double)in * k;                     /* the integer-scaled virtual line */
    for (UINT32 o = 0; o < out; o++) {
        if (mode == VC_SCALE_NEAREST) {
            UINT32 s = (UINT32)(((UINT64)o * 2 + 1) * in / (2ull * out));
            x->a[o] = x->b[o] = s < in ? s : in - 1; x->w[o] = 0;
            continue;
        }
        double u = (o + 0.5) * V / out - 0.5;
        if (u < 0) u = 0;
        UINT32 v0 = (UINT32)u;
        if (v0 > (UINT32)V - 1) v0 = (UINT32)V - 1;
        UINT32 v1 = v0 + 1 < (UINT32)V ? v0 + 1 : v0;
        UINT32 s0 = v0 / k, s1 = v1 / k;
        x->a[o] = s0; x->b[o] = s1;
        x->w[o] = (s0 == s1) ? 0 : (UINT16)((u - v0) * 256.0 + 0.5);
        if (x->w[o] >= 256) { x->a[o] = s1; x->w[o] = 0; }
    }
    return TRUE;
}

/* src (sw×sh, stride sw) → dst (ax.n × ay.n at dst, stride ds) through tmp (sh × ax.n).
 * Incremental: only source rows marked in `dirty` are resampled across, only output rows that
 * read one of them are rewritten — `tmp` and `dst` keep the rest from earlier frames. */
static void plane_scale(const UINT8 *src, UINT32 sw, UINT32 sh, const axis_t *ax, const axis_t *ay,
                        UINT8 *tmp, const UINT8 *dirty, UINT8 *dst, UINT32 ds)
{
    for (UINT32 y = 0; y < sh; y++) {
        if (!dirty[y]) continue;
        const UINT8 *s = src + (size_t)y * sw;
        UINT8 *t = tmp + (size_t)y * ax->n;
        for (UINT32 o = 0; o < ax->n; o++) {
            UINT32 w = ax->w[o];
            t[o] = (UINT8)((s[ax->a[o]] * (256 - w) + s[ax->b[o]] * w + 128) >> 8);
        }
    }
    for (UINT32 o = 0; o < ay->n; o++) {
        UINT32 w = ay->w[o];
        if (!dirty[ay->a[o]] && !(w && dirty[ay->b[o]])) continue;
        UINT8 *d = dst + (size_t)o * ds;
        const UINT8 *r0 = tmp + (size_t)ay->a[o] * ax->n;
        if (!w) { memcpy(d, r0, ax->n); continue; }
        const UINT8 *r1 = tmp + (size_t)ay->b[o] * ax->n;
        for (UINT32 i = 0; i < ax->n; i++) d[i] = (UINT8)((r0[i] * (256 - w) + r1[i] * w + 128) >> 8);
    }
}

/* XRGB → Y'CbCr BT.709 limited range, full resolution for all three. */
static void rgb_to_yuv(const UINT32 *px, UINT32 n, UINT8 *Y, UINT8 *U, UINT8 *V)
{
    for (UINT32 i = 0; i < n; i++) {
        INT32 r = (px[i] >> 16) & 255, g = (px[i] >> 8) & 255, b = px[i] & 255;
        Y[i] = (UINT8)(((  47 * r + 157 * g +  16 * b + 128) >> 8) + 16);
        U[i] = (UINT8)(((- 26 * r -  87 * g + 113 * b + 128) >> 8) + 128);
        V[i] = (UINT8)((( 112 * r - 102 * g -  10 * b + 128) >> 8) + 128);
    }
}

typedef struct {
    x264_t         *x;
    x264_picture_t  pic;
    mkv_t          *mkv;                /* File Format MKV — or: */
    mp4_t          *mp4;                /*   MP4 */
    UINT32          track;
    UINT32          W, H;               /* the canvas (= the x264 picture) */
    BOOLEAN         opened;             /* the file is out (Follow Guest: from the first frame) */
    UINT64          seg_g0;             /* G of this file's pts 0 (a new file per mode restarts it) */
    UINT32          seg_no;             /* 1 = VID007.MKV · 2 = VID007-02.MKV … */
    BOOLEAN         reheader;           /* Follow Guest (One File): x264 reopened at another size */
    /* fixed rate (60 / 30) — the G grid */
    UINT64          cfr_k;              /* the next grid slot */
    BOOLEAN         have_pic;           /* the canvas holds a guest frame */
    /* geometry of the current source size */
    UINT32          sw, sh, cx, cy, cw, ch;
    axis_t          yx, yy, cxa, cya;
    UINT8          *pY, *pU, *pV;       /* the source in Y'CbCr, full resolution */
    UINT8          *tY, *tU, *tV;       /* horizontal-pass rows, kept across frames */
    UINT8          *dirty;              /* per source row: changed since the last encoded frame */
    /* Display Effects: the source as R · G · B planes (in pY/pU/pV), scaled to the canvas in RGB,
     * the CRT gains applied there, then Y'CbCr — the effects live at canvas resolution */
    UINT8          *cR, *cG, *cB;       /* the content rectangle in RGB (cw × ch) */
    size_t          cap_c;
    size_t          plane_cap, tmp_cap;
    UINT32         *prev; size_t prev_cap;   /* the last encoded source frame */
    BOOLEAN         all;                /* geometry changed — every row is new */
    INT64           last_pts;
    int             preset_i;
    UINT64          hi_since;           /* wall tsc since the queue sat above half */
    /* audio */
    FLAC__StreamEncoder *fl;
    UINT32          atrack;
    UINT8           apriv[4096]; UINT32 apriv_n;   /* "fLaC" + metadata = CodecPrivate */
    BOOLEAN         abegun;             /* the MKV header is out — metadata writes are ignored */
    UINT64          a_seg0;             /* the audio queue's sample index this file's FLAC starts at */
    UINT64          a_skip;             /* samples below this belong to an earlier file — dropped */
    INT64           a_anchor_ms;        /* sample a_seg0 on this file's ms axis */
    BOOLEAN         a_anchored;
    INT32          *a_cvt;              /* INT16 → FLAC__int32, interleaved */
    /* AAC (MP4) — libavcodec's encoder, fed whole 1024-sample frames */
    AVCodecContext *aac;
    AVFrame        *af;
    AVPacket       *apk;
    UINT32          af_n;               /* samples in af so far */
    INT64           aac_in;             /* samples sent to the encoder (its pts) */
    INT64           a_anchor_smp;       /* sample a_seg0 on this file's sample axis (MP4) */
    /* encoded, waiting for the video: pts = this file's ms (the interleave order) · tpts/tdur =
     * the track's own units (MP4 audio: samples) */
    struct ablk { INT64 pts, tpts, tdur; UINT32 len; UINT8 *data; } *ab;
    UINT32          ab_h, ab_n, ab_cap;
    INT64           a_last_end_ms;
    INT64           v_written_pts;      /* highest video pts written */
} enc_t;

#define FLAC_BLOCK 4096u               /* fixed — a frame's first sample = frame number × this */

static const char *const k_presets[] = { "veryfast", "superfast", "ultrafast" };

static UINT32 st_files;                /* files this recording made (Follow Guest · New File per Mode) */

static void enc_fail(const char *what, int err)
{
    if (!vc_err) {
        vc_err = err ? err : EIO;
        snprintf(vc_err_what, sizeof vc_err_what, "%s", what);
        if (!vc_stop_g) vc_stop_g = guest_now();         /* the file ends here */
    }
    __atomic_store_n(&g_vidcap_on, 0, __ATOMIC_RELEASE);
}

/* G → this file's ms axis */
static INT64 seg_ms(const enc_t *E, UINT64 g, BOOLEAN round)
{
    if (g <= E->seg_g0) return 0;
    return (INT64)((g - E->seg_g0 + (round ? tsc_per_ms() / 2 : 0)) / tsc_per_ms());
}

/* ---- the container: MKV (tools/mkv.c) or MP4 (tools/mp4.c) ---- */
static int ctr_errno(const enc_t *E)
{
    return E->mp4 ? mp4_errno(E->mp4) : E->mkv ? mkv_errno(E->mkv) : 0;
}
static void ctr_fail(enc_t *E) { int e = ctr_errno(E); enc_fail("write failed", e ? e : errno); }
static BOOLEAN ctr_video(enc_t *E, INT64 pts, INT64 dts, BOOLEAN key, const UINT8 *d, UINT32 n)
{
    return E->mp4 ? mp4_packet(E->mp4, E->track, pts, dts, 0, key, d, n)
                  : mkv_block(E->mkv, E->track, pts, key, d, n);
}

/* Audio blocks wait until the video has caught up to them, so the file interleaves in time
 * (a player reads one stream ahead of the other otherwise).  `limit` = write all ≤ it. */
static BOOLEAN audio_flush(enc_t *E, INT64 limit)
{
    while (E->ab_h < E->ab_n && E->ab[E->ab_h].pts <= limit) {
        struct ablk *b = &E->ab[E->ab_h];
        BOOLEAN ok = E->mp4 ? mp4_packet(E->mp4, E->atrack, b->tpts, b->tpts, b->tdur, TRUE, b->data, b->len)
                            : mkv_block(E->mkv, E->atrack, b->pts, TRUE, b->data, b->len);
        free(b->data); b->data = NULL;
        E->ab_h++;
        if (!ok) { ctr_fail(E); return FALSE; }
    }
    if (E->ab_h == E->ab_n) E->ab_h = E->ab_n = 0;
    return TRUE;
}

/* One encoded audio frame into the waiting list. */
static BOOLEAN ab_push(enc_t *E, INT64 pts, INT64 tpts, INT64 tdur, const UINT8 *buf, size_t bytes)
{
    if (E->ab_n == E->ab_cap) {
        if (E->ab_h) {                                  /* compact the consumed head first */
            memmove(E->ab, E->ab + E->ab_h, (E->ab_n - E->ab_h) * sizeof *E->ab);
            E->ab_n -= E->ab_h; E->ab_h = 0;
        }
        if (E->ab_n == E->ab_cap) {
            UINT32 nc = E->ab_cap ? E->ab_cap * 2 : 64;
            struct ablk *q = realloc(E->ab, nc * sizeof *q);
            if (!q) return FALSE;
            E->ab = q; E->ab_cap = nc;
        }
    }
    UINT8 *d = malloc(bytes ? bytes : 1);
    if (!d) return FALSE;
    memcpy(d, buf, bytes);
    E->ab[E->ab_n++] = (struct ablk){ pts, tpts, tdur, (UINT32)bytes, d };
    return TRUE;
}

static FLAC__StreamEncoderWriteStatus flac_write(const FLAC__StreamEncoder *fl, const FLAC__byte buf[],
                                                 size_t bytes, uint32_t samples, uint32_t frame, void *cd)
{
    (void)fl;
    enc_t *E = cd;
    if (!samples) {                                     /* metadata — the header, before any audio */
        if (E->abegun) return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
        if (E->apriv_n + bytes > sizeof E->apriv) return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
        memcpy(E->apriv + E->apriv_n, buf, bytes); E->apriv_n += (UINT32)bytes;
        return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
    }
    UINT64 first = (UINT64)frame * FLAC_BLOCK;
    INT64 pts = E->a_anchor_ms + (INT64)((first * 1000 + AUDIO_RATE / 2) / AUDIO_RATE);
    if (!ab_push(E, pts, pts, 0, buf, bytes)) return FLAC__STREAM_ENCODER_WRITE_STATUS_FATAL_ERROR;
    E->a_last_end_ms = E->a_anchor_ms + (INT64)(((first + samples) * 1000) / AUDIO_RATE);
    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}

/* AAC packets out of the encoder → the waiting list (pts on this file's sample axis). */
static BOOLEAN aac_collect(enc_t *E)
{
    for (;;) {
        int r = avcodec_receive_packet(E->aac, E->apk);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return TRUE;
        if (r < 0) { enc_fail("AAC encode failed", EIO); return FALSE; }
        INT64 tp = E->a_anchor_smp + E->apk->pts;
        INT64 ms = (tp * 1000) / AUDIO_RATE;
        BOOLEAN ok = ab_push(E, ms, tp, E->apk->duration, E->apk->data, (size_t)E->apk->size);
        E->a_last_end_ms = ((tp + E->apk->duration) * 1000) / AUDIO_RATE;
        av_packet_unref(E->apk);
        if (!ok) { enc_fail("out of memory", ENOMEM); return FALSE; }
    }
}

static BOOLEAN aac_send(enc_t *E, BOOLEAN last)
{
    if (last && !E->af_n) return avcodec_send_frame(E->aac, NULL) >= 0 && aac_collect(E);
    if (E->af_n) {
        int fs = E->aac->frame_size;
        if ((int)E->af_n < fs) {                        /* a short last frame */
            if (E->aac->codec->capabilities & AV_CODEC_CAP_SMALL_LAST_FRAME) E->af->nb_samples = (int)E->af_n;
            else for (int c = 0; c < AUDIO_CHANNELS; c++)
                memset((float *)E->af->data[c] + E->af_n, 0, (size_t)(fs - (int)E->af_n) * sizeof(float));
        }
        E->af->pts = E->aac_in;
        if (avcodec_send_frame(E->aac, E->af) < 0) { enc_fail("AAC encode failed", EIO); return FALSE; }
        E->aac_in += E->af->nb_samples;
        E->af->nb_samples = fs;
        E->af_n = 0;
        if (!aac_collect(E)) return FALSE;
    }
    if (last) { avcodec_send_frame(E->aac, NULL); return aac_collect(E); }
    return TRUE;
}

static void aac_free(enc_t *E)
{
    if (E->aac) avcodec_free_context(&E->aac);
    if (E->af) av_frame_free(&E->af);
    if (E->apk) av_packet_free(&E->apk);
}

static BOOLEAN audio_open(enc_t *E)
{
    E->apriv_n = 0; E->abegun = FALSE; E->a_anchored = FALSE; E->a_last_end_ms = 0;
    if (E->mp4) {                                       /* AAC — FFmpeg's own encoder (LGPL) */
        const AVCodec *c = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!c || !(E->aac = avcodec_alloc_context3(c))) return FALSE;
        E->aac->sample_fmt  = AV_SAMPLE_FMT_FLTP;
        E->aac->sample_rate = AUDIO_RATE;
        av_channel_layout_default(&E->aac->ch_layout, AUDIO_CHANNELS);
        E->aac->bit_rate    = 192000;
        E->aac->time_base   = (AVRational){ 1, AUDIO_RATE };
        E->aac->flags      |= AV_CODEC_FLAG_GLOBAL_HEADER;   /* the AudioSpecificConfig → the track */
        if (avcodec_open2(E->aac, c, NULL) < 0) return FALSE;
        E->af = av_frame_alloc(); E->apk = av_packet_alloc();
        if (!E->af || !E->apk) return FALSE;
        E->af->format = AV_SAMPLE_FMT_FLTP; E->af->sample_rate = AUDIO_RATE;
        E->af->nb_samples = E->aac->frame_size;
        av_channel_layout_copy(&E->af->ch_layout, &E->aac->ch_layout);
        if (av_frame_get_buffer(E->af, 0) < 0) return FALSE;
        E->af_n = 0; E->aac_in = 0;
        E->atrack = mp4_add_audio_aac(E->mp4, AUDIO_RATE, AUDIO_CHANNELS, 192000, E->aac->initial_padding,
                                      E->aac->extradata, (UINT32)E->aac->extradata_size);
        return E->atrack != 0;
    }
    E->fl = FLAC__stream_encoder_new();
    if (!E->a_cvt) E->a_cvt = malloc(sizeof(INT32) * AUDIO_CHANNELS * 8192);
    if (!E->fl || !E->a_cvt) return FALSE;
    FLAC__stream_encoder_set_channels(E->fl, AUDIO_CHANNELS);
    FLAC__stream_encoder_set_bits_per_sample(E->fl, 16);
    FLAC__stream_encoder_set_sample_rate(E->fl, AUDIO_RATE);
    FLAC__stream_encoder_set_compression_level(E->fl, 5);
    FLAC__stream_encoder_set_blocksize(E->fl, FLAC_BLOCK);
    FLAC__stream_encoder_set_streamable_subset(E->fl, true);
    if (FLAC__stream_encoder_init_stream(E->fl, flac_write, NULL, NULL, NULL, E) != FLAC__STREAM_ENCODER_INIT_STATUS_OK)
        return FALSE;
    if (E->apriv_n < 4 + 4 + 34) return FALSE;          /* "fLaC" + STREAMINFO at least */
    E->atrack = mkv_add_audio(E->mkv, "A_FLAC", AUDIO_RATE, AUDIO_CHANNELS, 16, E->apriv, E->apriv_n);
    return E->atrack != 0;
}

/* The audio encoder's tail (FLAC's short last frame · AAC's last frame and delay). */
static void audio_finish(enc_t *E)
{
    if (E->fl) FLAC__stream_encoder_finish(E->fl);
    if (E->aac) aac_send(E, TRUE);
}

static void audio_free(enc_t *E)
{
    if (E->fl) { FLAC__stream_encoder_delete(E->fl); E->fl = NULL; }
    aac_free(E);
}

/* Feed the audio queue to FLAC up to sample index `upto` (UINT64_MAX = all there is);
 * finished frames land in E->ab. */
static void audio_drain(enc_t *E, UINT64 upto)
{
    if ((!E->fl && !E->aac) || !__atomic_load_n(&a_started, __ATOMIC_ACQUIRE)) return;
    if (!E->a_anchored) {
        const UINT64 hz = tsc_per_us * 1000000ull;
        UINT64 g0 = a_anchor_g + (hz ? (UINT64)((unsigned __int128)E->a_seg0 * hz / AUDIO_RATE) : 0);
        E->a_anchor_ms = seg_ms(E, g0, TRUE);
        E->a_anchor_smp = (hz && g0 > E->seg_g0) ? (INT64)((unsigned __int128)(g0 - E->seg_g0) * AUDIO_RATE / hz) : 0;
        E->a_anchored = TRUE;
    }
    for (;;) {
        UINT64 head = __atomic_load_n(&a_head, __ATOMIC_ACQUIRE), tail = a_tail;
        if (tail < E->a_skip) {                         /* an earlier file's tail that came late */
            UINT64 k = (head < E->a_skip ? head : E->a_skip) - tail;
            if (!k) break;
            __atomic_store_n(&a_tail, tail + k, __ATOMIC_RELEASE);
            continue;
        }
        if (head > upto) head = upto;
        if (head <= tail) break;
        UINT32 at = (UINT32)(tail % A_FRAMES), n = (UINT32)(head - tail);
        if (n > A_FRAMES - at) n = A_FRAMES - at;
        if (n > 8192) n = 8192;
        const INT16 *src = a_mem + (size_t)at * AUDIO_CHANNELS;
        if (E->aac) {
            const UINT32 fs = (UINT32)E->aac->frame_size;
            for (UINT32 i = 0; i < n; ) {
                UINT32 k = fs - E->af_n; if (k > n - i) k = n - i;
                for (int c = 0; c < AUDIO_CHANNELS; c++) {
                    float *d = (float *)E->af->data[c] + E->af_n;
                    for (UINT32 j = 0; j < k; j++) d[j] = (float)src[(size_t)(i + j) * AUDIO_CHANNELS + c] * (1.0f / 32768.0f);
                }
                E->af_n += k; i += k;
                if (E->af_n == fs && !aac_send(E, FALSE)) return;
            }
        } else {
            for (UINT32 i = 0; i < n * AUDIO_CHANNELS; i++) E->a_cvt[i] = src[i];
            if (!FLAC__stream_encoder_process_interleaved(E->fl, E->a_cvt, n)) { enc_fail("FLAC encode failed", EIO); return; }
        }
        st_a_frames += n;
        __atomic_store_n(&a_tail, tail + n, __ATOMIC_RELEASE);
    }
}

static BOOLEAN write_nals(enc_t *E, x264_nal_t *nal, int nn, int bytes, const x264_picture_t *out)
{
    if (bytes <= 0 || nn <= 0) return TRUE;
    INT64 pts = out->i_pts;
    if (!audio_flush(E, pts)) return FALSE;
    if (!ctr_video(E, pts, out->i_dts, out->b_keyframe ? TRUE : FALSE, nal[0].p_payload, (UINT32)bytes)) {
        ctr_fail(E);
        return FALSE;
    }
    st_enc++;
    if (pts > E->v_written_pts) E->v_written_pts = pts;
    return TRUE;
}

static void param_fill(const enc_t *E, x264_param_t *p, int preset_i)
{
    x264_param_default_preset(p, k_presets[preset_i], NULL);
    p->i_width  = (int)E->W;
    p->i_height = (int)E->H;
    p->i_csp    = X264_CSP_I420;
    p->i_timebase_num = 1; p->i_timebase_den = 1000;   /* pts in ms — the MKV scale */
    if (vc_cfg.fps) {                                  /* the G grid — constant rate */
        p->b_vfr_input = 0;
        p->i_fps_num = vc_cfg.fps; p->i_fps_den = 1;
    } else {
        p->b_vfr_input = 1;
        p->i_fps_num = 60; p->i_fps_den = 1;           /* nominal, for rate control only */
    }
    p->i_keyint_max = 300;
    /* MP4: no B-frames — decode order = display order, dts = pts ≥ 0.  With them x264's first dts
     * are negative and the mov muxer shifts the video track alone (measured: picture 140 ms late);
     * editors are happier without them too.  MKV keeps them (it stores pts only). */
    if (vc_cfg.mp4) p->i_bframe = 0;
    /* SPS/PPS live in the avcC — except after a size change inside one file (Follow Guest ·
     * One File): the new size's go in-band, before each keyframe */
    p->b_repeat_headers = E->reheader ? 1 : 0;
    p->b_annexb = 0;                                   /* 4-byte lengths — what MKV wants */
    p->i_log_level = X264_LOG_WARNING;
    p->vui.i_colorprim = 1; p->vui.i_transfer = 1; p->vui.i_colmatrix = 1;
    p->vui.b_fullrange = 0;
    switch (vc_cfg.quality) {
    case VC_Q_LOSSLESS: p->rc.i_rc_method = X264_RC_CQP; p->rc.i_qp_constant = 0; break;
    case VC_Q_STANDARD: p->rc.i_rc_method = X264_RC_CRF; p->rc.f_rf_constant = 23; break;
    default:            p->rc.i_rc_method = X264_RC_CRF; p->rc.f_rf_constant = 16; break;
    }
    x264_param_apply_profile(p, vc_cfg.quality == VC_Q_LOSSLESS ? "high444" : "high");
}

static void canvas_black(enc_t *E)
{
    const int H = (int)E->H;
    memset(E->pic.img.plane[0], 16,  (size_t)E->pic.img.i_stride[0] * H);
    memset(E->pic.img.plane[1], 128, (size_t)E->pic.img.i_stride[1] * (H / 2));
    memset(E->pic.img.plane[2], 128, (size_t)E->pic.img.i_stride[2] * (H / 2));
}

/* x264 for a W×H canvas.  `avcc` = also build the track's avcC and add the video track. */
static BOOLEAN x264_open_canvas(enc_t *E, UINT32 W, UINT32 H, BOOLEAN avcc_track)
{
    E->W = W; E->H = H;
    x264_param_t p;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    E->preset_i = (cores >= 6 || (UINT64)W * H <= 960ull * 720) ? 0 : 1;
    param_fill(E, &p, E->preset_i);
    vc_preset_now = k_presets[E->preset_i];
    E->x = x264_encoder_open(&p);
    if (!E->x) { enc_fail("x264 open failed", EINVAL); return FALSE; }
    if (x264_picture_alloc(&E->pic, X264_CSP_I420, p.i_width, p.i_height) < 0) {
        enc_fail("out of memory", ENOMEM); return FALSE;
    }
    canvas_black(E);                                    /* borders stay black (16/128/128) */
    E->sw = E->sh = 0;                                  /* the next frame rebuilds the geometry */
    E->cx = E->cy = E->cw = E->ch = 0;
    if (!avcc_track) return TRUE;

    /* avcC from SPS + PPS */
    x264_nal_t *nal; int nn;
    if (x264_encoder_headers(E->x, &nal, &nn) < 0) { enc_fail("x264 headers failed", EINVAL); return FALSE; }
    const UINT8 *sps = NULL, *pps = NULL; UINT32 sl = 0, pl = 0;
    for (int i = 0; i < nn; i++) {
        if (nal[i].i_type == NAL_SPS) { sps = nal[i].p_payload + 4; sl = (UINT32)nal[i].i_payload - 4; }
        if (nal[i].i_type == NAL_PPS) { pps = nal[i].p_payload + 4; pl = (UINT32)nal[i].i_payload - 4; }
    }
    if (!sps || !pps || sl < 4) { enc_fail("x264 headers missing", EINVAL); return FALSE; }
    UINT8 avcc[512]; UINT32 n = 0;
    if (11 + sl + pl > sizeof avcc) { enc_fail("x264 headers too big", EINVAL); return FALSE; }
    avcc[n++] = 1; avcc[n++] = sps[1]; avcc[n++] = sps[2]; avcc[n++] = sps[3];
    avcc[n++] = 0xFF;                                  /* 4-byte NAL lengths */
    avcc[n++] = 0xE1; avcc[n++] = (UINT8)(sl >> 8); avcc[n++] = (UINT8)sl;
    memcpy(avcc + n, sps, sl); n += sl;
    avcc[n++] = 1; avcc[n++] = (UINT8)(pl >> 8); avcc[n++] = (UINT8)pl;
    memcpy(avcc + n, pps, pl); n += pl;
    E->track = E->mp4 ? mp4_add_video_avc(E->mp4, W, H, avcc, n) : mkv_add_video_avc(E->mkv, W, H, avcc, n);
    return E->track != 0;
}

static void x264_close_canvas(enc_t *E)
{
    if (E->x) { x264_picture_clean(&E->pic); x264_encoder_close(E->x); E->x = NULL; }
}

/* The file's name: VID007.MKV, then VID007-02.MKV … (Follow Guest · New File per Mode) */
static void seg_rel(char *o, UINTN cap, UINT32 seg_no)
{
    if (seg_no <= 1) { snprintf(o, cap, "%s", vc_rel); return; }
    size_t n = strlen(vc_rel);                            /* "/VIDEO/VID007.MKV" */
    snprintf(o, cap, "%.*s-%02u%s", (int)(n > 4 ? n - 4 : n), vc_rel, (unsigned)seg_no, n > 4 ? vc_rel + n - 4 : "");
}

/* A new file: Matroska · x264 at W×H · FLAC, its pts 0 = E->seg_g0. */
static BOOLEAN file_open(enc_t *E, UINT32 W, UINT32 H)
{
    char rel[48], host[1100];
    seg_rel(rel, sizeof rel, E->seg_no);
    if (E->seg_no <= 1) snprintf(host, sizeof host, "%s", vc_host);
    else if (!meta_host_path(rel, host, sizeof host)) { enc_fail("path too long", ENAMETOOLONG); return FALSE; }
    if (vc_cfg.mp4) E->mp4 = mp4_create(host, meta_machine_name());
    else            E->mkv = mkv_create(host, meta_machine_name());
    if (!E->mkv && !E->mp4) { enc_fail("cannot create file", errno); return FALSE; }
    E->reheader = FALSE;
    E->last_pts = -1; E->v_written_pts = 0; E->cfr_k = 0; E->have_pic = FALSE;
    if (!x264_open_canvas(E, W, H, TRUE)) return FALSE;
    if (!audio_open(E)) { enc_fail("FLAC init failed", EINVAL); return FALSE; }
    if (!(E->mp4 ? mp4_begin(E->mp4) : mkv_begin(E->mkv))) { ctr_fail(E); return FALSE; }
    E->abegun = TRUE;
    E->opened = TRUE;
    st_files++;
    if (E->seg_no > 1) serial_printf("[vidcap] new file %a (%ux%u)\n", rel, (UINT64)W, (UINT64)H);
    return TRUE;
}

/* Content rectangle for a sw×sh guest frame on the canvas (§3.1 Aspect). */
static void fit(const enc_t *E, UINT32 sw, UINT32 sh, UINT32 *x, UINT32 *y, UINT32 *w, UINT32 *h)
{
    const UINT32 W = E->W, H = E->H;
    UINT64 cw, ch;
    if (vc_cfg.aspect == VC_ASPECT_43) {                 /* every mode on a 4:3 screen */
        cw = W; ch = cw * 3 / 4;
        if (ch > H) { ch = H; cw = ch * 4 / 3; }
    } else {                                             /* square pixels */
        cw = W; ch = (UINT64)W * sh / sw;
        if (ch > H) { ch = H; cw = (UINT64)H * sw / sh; }
    }
    cw &= ~1ull; ch &= ~1ull;
    if (cw < 2) cw = 2;
    if (ch < 2) ch = 2;
    *w = (UINT32)cw; *h = (UINT32)ch;
    *x = ((W - *w) / 2) & ~1u; *y = ((H - *h) / 2) & ~1u;
}

/* Follow Guest: the canvas for a sw×sh mode — the guest's own size, enlarged only as much as
 * the aspect needs (4:3: 320×200 → 320×240 · 640×400 → 640×480 · 720×400 → 720×540). */
static void follow_canvas(UINT32 sw, UINT32 sh, UINT32 *W, UINT32 *H)
{
    if (vc_cfg.aspect == VC_ASPECT_43) {
        UINT32 w = sw, w43 = (sh * 4 + 2) / 3;
        if (w43 > w) w = w43;
        w = (w + 7) & ~7u;                               /* ×3/4 stays whole and even */
        *W = w; *H = w * 3 / 4;
    } else {
        *W = (sw + 1) & ~1u; *H = (sh + 1) & ~1u;
    }
    if (*W < 16) *W = 16;
    if (*H < 16) *H = 16;
}

static BOOLEAN enc_geometry(enc_t *E, UINT32 sw, UINT32 sh)
{
    if (E->sw == sw && E->sh == sh) return TRUE;
    UINT32 ox = E->cx, oy = E->cy, ow = E->cw, oh = E->ch;
    E->sw = sw; E->sh = sh;
    fit(E, sw, sh, &E->cx, &E->cy, &E->cw, &E->ch);
    if (ow && (ox != E->cx || oy != E->cy || ow != E->cw || oh != E->ch)) canvas_black(E);   /* re-blacken the old rect */
    size_t pn = (size_t)sw * sh;
    if (pn > E->plane_cap) {
        free(E->pY); free(E->pU); free(E->pV); free(E->dirty); free(E->prev);
        E->pY = malloc(pn); E->pU = malloc(pn); E->pV = malloc(pn);
        E->dirty = malloc(sh > 4096 ? sh : 4096); E->prev = malloc(pn * 4);
        E->plane_cap = (E->pY && E->pU && E->pV && E->dirty && E->prev) ? pn : 0;
        if (!E->plane_cap) return FALSE;
    }
    size_t tn = (size_t)sh * E->cw;
    if (tn > E->tmp_cap) {
        free(E->tY); free(E->tU); free(E->tV);
        E->tY = malloc(tn); E->tU = malloc(vc_cfg.effects ? tn : tn / 2 + 1); E->tV = malloc(vc_cfg.effects ? tn : tn / 2 + 1);
        E->tmp_cap = (E->tY && E->tU && E->tV) ? tn : 0;
        if (!E->tmp_cap) return FALSE;
    }
    if (vc_cfg.effects) {
        size_t cn = (size_t)E->cw * E->ch;
        if (cn > E->cap_c) {
            free(E->cR); free(E->cG); free(E->cB);
            E->cR = malloc(cn); E->cG = malloc(cn); E->cB = malloc(cn);
            E->cap_c = (E->cR && E->cG && E->cB) ? cn : 0;
            if (!E->cap_c) return FALSE;
        }
    }
    E->all = TRUE;
    return axis_build(&E->yx, sw, E->cw, vc_cfg.scale) && axis_build(&E->yy, sh, E->ch, vc_cfg.scale) &&
           axis_build(&E->cxa, sw, E->cw / 2, vc_cfg.scale) && axis_build(&E->cya, sh, E->ch / 2, vc_cfg.scale);
}

/* The canvas, as it stands, to x264 at `pts` (ms). */
static BOOLEAN enc_push(enc_t *E, INT64 pts)
{
    if (pts <= E->last_pts) pts = E->last_pts + 1;      /* x264 wants strictly rising pts */
    E->last_pts = pts;
    E->pic.i_pts = pts;
    E->pic.i_type = X264_TYPE_AUTO;
    x264_nal_t *nal; int nn; x264_picture_t out;
    UINT64 t1 = tsc_rdtsc();
    int bytes = x264_encoder_encode(E->x, &nal, &nn, &E->pic, &out);
    st_t_x264 += tsc_rdtsc() - t1;
    if (bytes < 0) { enc_fail("x264 encode failed", EIO); return FALSE; }
    if (pts > st_last_pts) st_last_pts = pts;
    return write_nals(E, nal, nn, bytes, &out);
}

/* Frame Rate 60 / 30: every grid slot before `until_ms` gets the picture shown at it — the
 * canvas as it is now, since the next guest frame's pts is not before the slot. */
static BOOLEAN cfr_emit(enc_t *E, INT64 until_ms)
{
    if (!vc_cfg.fps || !E->have_pic) return TRUE;
    for (;;) {
        INT64 t = (INT64)((E->cfr_k * 1000 + vc_cfg.fps / 2) / vc_cfg.fps);
        if (t >= until_ms) return TRUE;
        E->cfr_k++;
        if (t <= E->last_pts) continue;                 /* a slot the canvas missed (before its first frame) */
        st_in++;
        if (!enc_push(E, t)) return FALSE;
    }
}

static BOOLEAN x264_drain(enc_t *E)
{
    while (!vc_err && E->x && x264_encoder_delayed_frames(E->x) > 0) {
        x264_nal_t *nal; int nn; x264_picture_t out;
        int bytes = x264_encoder_encode(E->x, &nal, &nn, NULL, &out);
        if (bytes < 0) { enc_fail("x264 encode failed", EIO); return FALSE; }
        if (!write_nals(E, nal, nn, bytes, &out)) return FALSE;
    }
    return !vc_err;
}

/* Display Effects: R · G · B → the canvas (the rows that changed) → CRT gains at canvas pixels
 * (scanline by row parity · RGB mask by column mod 3, as the presenter does on the host screen)
 * → Y' per pixel, Cb/Cr from each 2×2 block's mean. */
static void fx_frame(enc_t *E, UINT32 w, UINT32 h, x264_image_t *im)
{
    const UINT32 cw = E->cw, ch = E->ch;
    plane_scale(E->pY, w, h, &E->yx, &E->yy, E->tY, E->dirty, E->cR, cw);
    plane_scale(E->pU, w, h, &E->yx, &E->yy, E->tU, E->dirty, E->cG, cw);
    plane_scale(E->pV, w, h, &E->yx, &E->yy, E->tV, E->dirty, E->cB, cw);
    for (UINT32 y0 = 0; y0 + 1 < ch; y0 += 2) {
        BOOLEAN ch0 = E->dirty[E->yy.a[y0]] || (E->yy.w[y0] && E->dirty[E->yy.b[y0]]);
        BOOLEAN ch1 = E->dirty[E->yy.a[y0 + 1]] || (E->yy.w[y0 + 1] && E->dirty[E->yy.b[y0 + 1]]);
        if (!ch0 && !ch1) continue;
        UINT8 *Y0 = im->plane[0] + (size_t)(E->cy + y0) * im->i_stride[0] + E->cx;
        UINT8 *Y1 = Y0 + im->i_stride[0];
        UINT8 *U = im->plane[1] + (size_t)((E->cy + y0) / 2) * im->i_stride[1] + E->cx / 2;
        UINT8 *V = im->plane[2] + (size_t)((E->cy + y0) / 2) * im->i_stride[2] + E->cx / 2;
        const UINT32 p0 = (E->cy + y0) & 1, p1 = p0 ^ 1;    /* the canvas row's parity — the scanline */
        for (UINT32 x = 0; x + 1 < cw; x += 2) {
            INT32 sr = 0, sg = 0, sb = 0;
            for (UINT32 k = 0; k < 4; k++) {
                UINT32 xx = x + (k & 1), yy = y0 + (k >> 1), par = (k >> 1) ? p1 : p0, m = (E->cx + xx) % 3;
                size_t i = (size_t)yy * cw + xx;
                INT32 r = (INT32)((E->cR[i] * vc_cfg.crt[0][par][m]) >> 16);
                INT32 g = (INT32)((E->cG[i] * vc_cfg.crt[1][par][m]) >> 16);
                INT32 b = (INT32)((E->cB[i] * vc_cfg.crt[2][par][m]) >> 16);
                ((k >> 1) ? Y1 : Y0)[xx] = (UINT8)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
                sr += r; sg += g; sb += b;
            }
            sr = (sr + 2) >> 2; sg = (sg + 2) >> 2; sb = (sb + 2) >> 2;
            U[x / 2] = (UINT8)(((-26 * sr - 87 * sg + 113 * sb + 128) >> 8) + 128);
            V[x / 2] = (UINT8)((( 112 * sr - 102 * sg - 10 * sb + 128) >> 8) + 128);
        }
    }
}

static BOOLEAN enc_frame(enc_t *E, const q_hdr_t *e)
{
    UINT64 t0 = tsc_rdtsc();
    const INT64 pts = seg_ms(E, e->g, TRUE);
    if (!cfr_emit(E, pts)) return FALSE;                /* the slots the previous picture covers */
    if (!enc_geometry(E, e->w, e->h)) { enc_fail("out of memory", ENOMEM); return FALSE; }

    /* Which source rows changed since the last encoded frame.  None → the frame adds nothing
     * (VFR: the last one stays longer — SVGA renderers republish a still desktop every refresh).
     * Only the changed rows are converted and rescaled; the canvas keeps the rest. */
    const UINT32 w = e->w, h = e->h;
    const UINT32 *px = (const UINT32 *)(e + 1);
    UINT32 nd = 0;
    for (UINT32 y = 0; y < h; y++) {
        const UINT32 *row = px + (size_t)y * w;
        UINT32 *pr = E->prev + (size_t)y * w;
        E->dirty[y] = E->all || memcmp(pr, row, (size_t)w * 4) != 0;
        if (!E->dirty[y]) continue;
        nd++;
        memcpy(pr, row, (size_t)w * 4);
        if (vc_cfg.effects) {                           /* R · G · B planes */
            UINT8 *R = E->pY + (size_t)y * w, *G = E->pU + (size_t)y * w, *B = E->pV + (size_t)y * w;
            for (UINT32 x = 0; x < w; x++) { R[x] = (UINT8)(row[x] >> 16); G[x] = (UINT8)(row[x] >> 8); B[x] = (UINT8)row[x]; }
        } else
            rgb_to_yuv(row, w, E->pY + (size_t)y * w, E->pU + (size_t)y * w, E->pV + (size_t)y * w);
    }
    E->all = FALSE;
    if (!nd) { st_same++; st_t_same += tsc_rdtsc() - t0; return TRUE; }
    st_rows += nd; st_rows_all += h;

    x264_image_t *im = &E->pic.img;
    if (vc_cfg.effects) fx_frame(E, w, h, im);
    else {
    plane_scale(E->pY, w, h, &E->yx, &E->yy, E->tY, E->dirty,
                im->plane[0] + (size_t)E->cy * im->i_stride[0] + E->cx, (UINT32)im->i_stride[0]);
    plane_scale(E->pU, w, h, &E->cxa, &E->cya, E->tU, E->dirty,
                im->plane[1] + (size_t)(E->cy / 2) * im->i_stride[1] + E->cx / 2, (UINT32)im->i_stride[1]);
    plane_scale(E->pV, w, h, &E->cxa, &E->cya, E->tV, E->dirty,
                im->plane[2] + (size_t)(E->cy / 2) * im->i_stride[2] + E->cx / 2, (UINT32)im->i_stride[2]);
    }
    st_t_prep += tsc_rdtsc() - t0;
    if (!E->have_pic && vc_cfg.fps)                     /* the grid starts at this picture, not at 0 */
        E->cfr_k = ((UINT64)(pts < 0 ? 0 : pts) * vc_cfg.fps + 999) / 1000;
    E->have_pic = TRUE;
    if (vc_cfg.fps) return TRUE;                        /* the grid takes it from here */
    st_in++;
    return enc_push(E, pts);
}

/* §6.3 — queue above half for 2 s → the next faster preset (x264 takes what it can live). */
static void enc_pace(enc_t *E)
{
    if (!E->x) return;
    UINT64 used = __atomic_load_n(&q_head, __ATOMIC_ACQUIRE) - q_tail;
    UINT64 now = tsc_rdtsc();
    if (used < Q_BYTES / 2) { E->hi_since = 0; return; }
    if (!E->hi_since) { E->hi_since = now; return; }
    if (now - E->hi_since < 2000 * tsc_per_ms()) return;
    if (E->preset_i + 1 >= (int)(sizeof k_presets / sizeof k_presets[0])) return;
    x264_param_t p;
    param_fill(E, &p, ++E->preset_i);
    x264_encoder_reconfig(E->x, &p);
    vc_preset_now = k_presets[E->preset_i];
    E->hi_since = 0;
    serial_printf("[vidcap] encoder behind - preset %a\n", vc_preset_now);
}

/* Nothing new on screen.  Two things still have to move:
 *  - x264 holds its last frames (lookahead · B-frames · frame threads) until more come — on a
 *    still screen they would sit there, and the audio behind them with them.  Feeding the
 *    unchanged canvas again (pts a little behind G now — a frame still being scanned has an
 *    earlier top) pushes them out; a repeated picture costs x264 next to nothing.  At a fixed
 *    rate that is simply the grid slots up to then.
 *  - audio: with x264 empty nothing can come before the audio we hold, so write it. */
static void enc_idle(enc_t *E)
{
    if (!E->x || vc_err) return;
    INT64 now_ms = seg_ms(E, guest_now(), FALSE);
    if (vc_cfg.fps) {
        if (!cfr_emit(E, now_ms - 100)) return;
    } else if (x264_encoder_delayed_frames(E->x) > 0 && E->last_pts >= 0) {
        INT64 pts = now_ms - 100;
        if (pts > E->last_pts + 100) {
            st_dup++;
            if (!enc_push(E, pts)) return;
        }
    }
    if (x264_encoder_delayed_frames(E->x) == 0) audio_flush(E, INT64_MAX);
    else if (E->ab_n > E->ab_h && E->ab[E->ab_n - 1].pts - E->ab[E->ab_h].pts > 3000)
        audio_flush(E, E->ab[E->ab_n - 1].pts - 3000);  /* never hold more than ~3 s */
}

/* Close this file at G `cut`: the grid up to it, x264's delayed frames, the audio up to the
 * sample of that G (UINT64_MAX = all of it — the recording's end), Cues · Duration. */
static void file_close(enc_t *E, UINT64 cut, BOOLEAN all_audio)
{
    if (!E->opened) return;
    const INT64 cut_ms = seg_ms(E, cut, FALSE);
    if (!vc_err) cfr_emit(E, cut_ms);
    UINT64 split = UINT64_MAX;
    if (!all_audio && __atomic_load_n(&a_started, __ATOMIC_ACQUIRE)) {
        const UINT64 hz = tsc_per_us * 1000000ull;
        split = (hz && cut > a_anchor_g) ? (UINT64)((unsigned __int128)(cut - a_anchor_g) * AUDIO_RATE / hz) : 0;
        /* the mixer renders a few ms behind — wait for the cut's sample (≤ 0.5 s) */
        for (int i = 0; i < 250 && __atomic_load_n(&a_head, __ATOMIC_ACQUIRE) < split; i++) {
            struct timespec ts = { 0, 2 * 1000000L }; nanosleep(&ts, NULL);
        }
    }
    if (!vc_err) {
        audio_drain(E, split);
        audio_finish(E);                                /* the encoder's last frame */
    }
    x264_drain(E);
    if (!vc_err) audio_flush(E, INT64_MAX);
    INT64 dur = cut_ms;
    if (dur < E->last_pts + 1) dur = E->last_pts + 1;
    if (dur < E->a_last_end_ms) dur = E->a_last_end_ms;
    if (E->mp4) {
        st_bytes += mp4_bytes(E->mp4);
        int e = mp4_errno(E->mp4);
        if (vc_err) mp4_abort(E->mp4);                  /* the fragments on disk stay playable (§6.2) */
        else if (!mp4_finish(E->mp4)) enc_fail("write failed", e ? e : EIO);
        E->mp4 = NULL;
    } else {
        st_bytes += mkv_bytes(E->mkv);
        if (vc_err) mkv_abort(E->mkv);                  /* the clusters on disk stay playable (§6.2) */
        else if (!mkv_finish(E->mkv, dur)) ctr_fail(E);
        E->mkv = NULL;
    }
    x264_close_canvas(E);
    audio_free(E);
    for (UINT32 i = E->ab_h; i < E->ab_n; i++) free(E->ab[i].data);
    E->ab_h = E->ab_n = 0;
    E->opened = FALSE;
    if (split != UINT64_MAX) { E->a_seg0 = split; E->a_skip = split; }
}

/* Follow Guest: the guest changed size.  New File per Mode → close this file at the frame's G
 * and open the next; One File → a new x264 at the new size inside the same file. */
static BOOLEAN follow_resize(enc_t *E, UINT32 W, UINT32 H, UINT64 g)
{
    if (vc_cfg.frame == VC_FOLLOW_NEW_FILE) {
        file_close(E, g, FALSE);
        if (vc_err) return FALSE;
        E->seg_no++;
        E->seg_g0 = g;
        return file_open(E, W, H);
    }
    if (!cfr_emit(E, seg_ms(E, g, TRUE)) || !x264_drain(E)) return FALSE;
    x264_close_canvas(E);
    E->reheader = TRUE;                                 /* SPS/PPS in-band from here on */
    if (!x264_open_canvas(E, W, H, FALSE)) return FALSE;
    E->have_pic = FALSE;
    serial_printf("[vidcap] size %ux%u (one file)\n", (UINT64)W, (UINT64)H);
    return TRUE;
}

static void *enc_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "osa-vidcap");
    host_pin_to_others(0);                               /* off the vCPU core — x264's threads inherit */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 5);

    enc_t E; memset(&E, 0, sizeof E);
    E.seg_g0 = vc_start_g; E.seg_no = 1;
    /* Fixed Canvas opens now; Follow Guest when the first frame tells the size */
    if (vc_cfg.frame == VC_FIXED && !file_open(&E, vc_cfg.canvas_w, vc_cfg.canvas_h)) goto done;

    for (;;) {
        if (E.opened) audio_drain(&E, UINT64_MAX);
        UINT64 head = __atomic_load_n(&q_head, __ATOMIC_ACQUIRE);
        if (q_tail == head) {
            if (__atomic_load_n(&vc_stop_req, __ATOMIC_ACQUIRE) || vc_err) break;
            enc_idle(&E);
            struct timespec ts = mono_deadline(50);
            sem_wait_until(&q_sem, &ts);
            continue;
        }
        const q_hdr_t *e = (const q_hdr_t *)(q_mem + q_tail % Q_BYTES);
        if (e->kind == Q_FRAME && !vc_err) {
            if (vc_cfg.frame != VC_FIXED) {
                UINT32 W, H;
                follow_canvas(e->w, e->h, &W, &H);
                if (!E.opened) { if (!file_open(&E, W, H)) goto done; }
                else if (W != E.W || H != E.H) { if (!follow_resize(&E, W, H, e->g)) goto done; }
            }
            enc_pace(&E);
            enc_frame(&E, e);
        }
        __atomic_store_n(&q_tail, q_tail + e->bytes, __ATOMIC_RELEASE);
    }
done:
    {
        /* the G span recorded — up to the stop request, not to now: a snapshot load moves G */
        UINT64 g_end = vc_stop_g ? vc_stop_g : guest_now();
        file_close(&E, g_end, TRUE);
        st_dur_ms = g_end > vc_start_g ? (INT64)((g_end - vc_start_g) / tsc_per_ms()) : 0;
    }
    if (E.mkv) { st_bytes += mkv_bytes(E.mkv); mkv_abort(E.mkv); }    /* a failed open */
    if (E.mp4) { st_bytes += mp4_bytes(E.mp4); mp4_abort(E.mp4); }
    x264_close_canvas(&E);
    audio_free(&E);
    for (UINT32 i = E.ab_h; i < E.ab_n; i++) free(E.ab[i].data);
    free(E.ab); free(E.a_cvt);
    axis_free(&E.yx); axis_free(&E.yy); axis_free(&E.cxa); axis_free(&E.cya);
    free(E.pY); free(E.pU); free(E.pV); free(E.tY); free(E.tU); free(E.tV); free(E.dirty); free(E.prev);
    free(E.cR); free(E.cG); free(E.cB);
    __atomic_store_n(&vc_thread_live, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* ================================================================================ */
/* UI side                                                                          */
/* ================================================================================ */

BOOLEAN vidcap_active(void)
{
    return __atomic_load_n(&g_vidcap_on, __ATOMIC_ACQUIRE) != 0;
}

vidcap_state_t vidcap_state(void)
{
    if (vidcap_active()) return VIDCAP_RECORDING;
    return __atomic_load_n(&vc_thread_live, __ATOMIC_ACQUIRE) ? VIDCAP_FINISHING : VIDCAP_IDLE;
}

UINT64 vidcap_elapsed_ms(void)
{
    if (!vidcap_active()) return 0;
    UINT64 g = guest_now();
    return g > vc_start_g ? (g - vc_start_g) / tsc_per_ms() : 0;
}

static void join_thread(void)
{
    if (!vc_thread) return;
    pthread_join(vc_thread, NULL);
    vc_thread = 0;
    /* a producer that loaded g_vidcap_on just before it dropped (stop · encoder failure) */
    while (__atomic_load_n(&vc_inflight, __ATOMIC_ACQUIRE)) sched_yield();
    if (q_mem) { munmap(q_mem, Q_BYTES); q_mem = NULL; }
    free(a_mem); a_mem = NULL;
    sem_destroy(&q_sem);
}

static void fmt_mmss(char *o, UINTN cap, UINT64 ms)
{
    UINT64 s = ms / 1000;
    if (s >= 3600) snprintf(o, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else           snprintf(o, cap, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static BOOLEAN start_locked(char *msg, UINTN cap)
{
    if (vidcap_active()) { snprintf(msg, cap, "Already recording: %s", vc_rel + 1); return FALSE; }
    join_thread();                                       /* the last recording, still finishing */

    if (!meta_is_mounted()) { snprintf(msg, cap, "No machine folder to save the video in."); return FALSE; }
    meta_mkdir("/VIDEO");
    vc_cfg = vc_cfg_from_setup();                        /* the settings this recording keeps */
    UINT32 idx;
    for (idx = 1; idx <= 999; idx++) {
        /* a number is free when neither format · nor a New-File-per-Mode follower uses it */
        static const char *const pat[] = { "/VIDEO/VID%03u.MKV", "/VIDEO/VID%03u.MP4", "/VIDEO/VID%03u-02.MKV", "/VIDEO/VID%03u-02.MP4" };
        BOOLEAN used = FALSE;
        for (UINTN k = 0; k < 4 && !used; k++) { char nx[32]; snprintf(nx, sizeof nx, pat[k], idx); used = meta_file_exists(nx); }
        if (!used) { snprintf(vc_rel, sizeof vc_rel, vc_cfg.mp4 ? "/VIDEO/VID%03u.MP4" : "/VIDEO/VID%03u.MKV", idx); break; }
    }
    if (idx > 999) { snprintf(msg, cap, "All 999 VID### names in VIDEO are in use."); return FALSE; }
    if (!meta_host_path(vc_rel, vc_host, sizeof vc_host)) { snprintf(msg, cap, "The machine folder's path is too long."); return FALSE; }

    q_mem = mmap(NULL, Q_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (q_mem == MAP_FAILED) { q_mem = NULL; snprintf(msg, cap, "Out of memory for the frame queue."); return FALSE; }
    sem_init(&q_sem, 0, 0);
    q_head = q_tail = 0;
    a_mem = malloc((size_t)A_FRAMES * AUDIO_CHANNELS * sizeof(INT16));
    if (!a_mem) { munmap(q_mem, Q_BYTES); q_mem = NULL; sem_destroy(&q_sem); snprintf(msg, cap, "Out of memory for the sound queue."); return FALSE; }
    a_head = a_tail = 0; a_started = 0; a_anchor_g = 0; a_written = 0;

    vc_err = 0; vc_err_what[0] = 0; vc_stop_req = 0; vc_stop_g = 0; vc_reason[0] = 0; st_dur_ms = 0;
    st_pub = st_drop = st_thin = st_ff_g = st_settle = st_copied = st_t_copy = 0;
    st_enc = st_bytes = st_same = st_t_prep = st_t_x264 = st_t_same = st_rows = st_rows_all = st_in = st_dup = 0; st_last_pts = 0; st_files = 0;
    st_a_pad = st_a_drop = st_a_frames = 0;
    pr_last_g = pr_last_acc_g = pr_per = 0;
    vc_start_g = guest_now();

    vc_thread_live = 1;
    /* ★explicit SCHED_OTHER — the caller may be the vCPU (main) thread, which runs realtime; an
     * encoder (and x264's threads, which inherit from it) at that priority would starve it. */
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_OTHER);
    { struct sched_param sp = { .sched_priority = 0 }; pthread_attr_setschedparam(&at, &sp); }
    int rc = pthread_create(&vc_thread, &at, enc_main, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        vc_thread = 0; vc_thread_live = 0;
        munmap(q_mem, Q_BYTES); q_mem = NULL; sem_destroy(&q_sem); free(a_mem); a_mem = NULL;
        snprintf(msg, cap, "Cannot start the encoder thread.");
        return FALSE;
    }
    __atomic_store_n(&g_vidcap_on, 1, __ATOMIC_RELEASE);
    snprintf(msg, cap, "Recording: %s", vc_rel + 1);
    serial_printf("[vidcap] start %a - %a %ux%u aspect %a scaling %a rate %a quality %a source %a\n", vc_rel,
                  (UINT64)(UINTN)(vc_cfg.frame == VC_FIXED ? "fixed" : vc_cfg.frame == VC_FOLLOW_NEW_FILE ? "follow/new-file" : "follow/one-file"),
                  (UINT64)vc_cfg.canvas_w, (UINT64)vc_cfg.canvas_h,
                  (UINT64)(UINTN)(vc_cfg.aspect == VC_ASPECT_43 ? "4:3" : "square"),
                  (UINT64)(UINTN)(vc_cfg.scale == VC_SCALE_SHARP ? "sharp" : vc_cfg.scale == VC_SCALE_NEAREST ? "nearest" : "bilinear"),
                  (UINT64)(UINTN)(vc_cfg.fps == 60 ? "60" : vc_cfg.fps == 30 ? "30" : "guest"),
                  (UINT64)(UINTN)(vc_cfg.quality == VC_Q_HIGH ? "high" : vc_cfg.quality == VC_Q_STANDARD ? "standard" : "lossless"),
                  (UINT64)(UINTN)(vc_cfg.card < 0 ? "auto" : vc_cfg.card == 0 ? "card0" : "card1"));
    serial_printf("[vidcap]   format %a · display effects %a\n", (UINT64)(UINTN)(vc_cfg.mp4 ? "mp4" : "mkv"),
                  (UINT64)(UINTN)(vc_cfg.effects ? "crt" : "off"));
    return TRUE;
}

BOOLEAN vidcap_start(char *msg, UINTN cap)
{
    /* §avlib: the encoders are loaded now, not at exec — the appliance carries them in
     * the install folder's boot/FFMPEG, not in the initramfs. */
    char why[160];
    if (!avlib_load(why, sizeof why)) {
        if (msg && cap) snprintf(msg, cap, "Video capture is not available: %s", why);
        return FALSE;
    }
    pthread_mutex_lock(&vc_ui_lock);
    BOOLEAN ok = start_locked(msg, cap);
    pthread_mutex_unlock(&vc_ui_lock);
    return ok;
}

/* Recording → finishing: no frame or sample is taken after this, and the file's length ends at
 * this G.  Returns at once — the encoder drains on its own thread; vidcap_poll reports it. */
static BOOLEAN request_stop_locked(const char *reason)
{
    if (!vidcap_active()) return FALSE;
    vc_stop_g = guest_now();
    if (reason) snprintf(vc_reason, sizeof vc_reason, "%s", reason);
    __atomic_store_n(&g_vidcap_on, 0, __ATOMIC_RELEASE);
    while (__atomic_load_n(&vc_inflight, __ATOMIC_ACQUIRE)) sched_yield();   /* a copy in flight */
    __atomic_store_n(&vc_stop_req, 1, __ATOMIC_RELEASE);
    sem_post(&q_sem);
    return TRUE;
}

BOOLEAN vidcap_request_stop(const char *reason)
{
    pthread_mutex_lock(&vc_ui_lock);
    BOOLEAN r = request_stop_locked(reason);
    pthread_mutex_unlock(&vc_ui_lock);
    if (r) serial_printf("[vidcap] stop requested%a%a\n", (UINT64)(UINTN)(reason ? " - " : ""), (UINT64)(UINTN)(reason ? reason : ""));
    return r;
}

/* Joined: the result line (toast or modal body) + the log line. */
static int result_locked(char *msg, UINTN cap)
{
    char len[16];
    fmt_mmss(len, sizeof len, (UINT64)(st_dur_ms > 0 ? st_dur_ms : 0));
    int r;
    if (vc_err) {
        /* modal body — what happened, and that the part before it is kept */
        snprintf(msg, cap, "%s%s: %s.  %s keeps the first %s.",
                 vc_reason[0] ? vc_reason : "", vc_reason[0] ? " - recording stopped" : "Recording stopped",
                 vc_err == ENOSPC ? "the disk is full" : vc_err_what[0] ? vc_err_what : "error",
                 vc_rel + 1, len);
        if (vc_err != ENOSPC && vc_err != EIO) {
            UINTN n = strlen(msg);
            snprintf(msg + n, cap > n ? cap - n : 0, "  (%s)", strerror(vc_err));
        }
        r = VIDCAP_POLL_FAILED;
    } else {
        /* toast — «Saved: VIDEO/VID007.MKV (3:42)» + what the file is missing (§6.3) */
        UINTN n;
        if (!st_files) n = (UINTN)snprintf(msg, cap, "%s%sVideo capture: no picture came - nothing saved", vc_reason, vc_reason[0] ? " - " : "");
        else if (st_files > 1)
            n = (UINTN)snprintf(msg, cap, "%s%sSaved: %s +%u more (%s)", vc_reason, vc_reason[0] ? " - " : "", vc_rel + 1, (unsigned)(st_files - 1), len);
        else n = (UINTN)snprintf(msg, cap, "%s%sSaved: %s (%s)", vc_reason, vc_reason[0] ? " - " : "", vc_rel + 1, len);
        if (st_thin && n < cap) {
            char ff[16]; fmt_mmss(ff, sizeof ff, st_ff_g / tsc_per_ms());
            n += (UINTN)snprintf(msg + n, cap - n, ", FF %s thinned", ff);
        }
        if (st_drop && n < cap)
            snprintf(msg + n, cap - n, ", %llu frames dropped", (unsigned long long)st_drop);
        r = VIDCAP_POLL_SAVED;
    }
    char line[640];
    snprintf(line, sizeof line,
             "[vidcap] stop %s (%s%s%s) - frames published %llu encoded %llu same %llu dropped %llu thinned %llu (FF %.1f s) "
             "settling %llu - dup %llu - audio %.1f s (silence %.1f s · dropped %llu) - render-worker copy %.3f ms - rows changed %.0f %% - per frame prep %.2f ms x264 %.2f ms (same %.2f ms) - %.1f MB - preset %s%s%s\n",
             vc_rel, len, vc_reason[0] ? " · " : "", vc_reason,
             (unsigned long long)st_pub, (unsigned long long)st_in, (unsigned long long)st_same,
             (unsigned long long)st_drop,
             (unsigned long long)st_thin, (double)st_ff_g / (double)(tsc_per_ms() * 1000),
             (unsigned long long)st_settle, (unsigned long long)st_dup,
             (double)st_a_frames / AUDIO_RATE, (double)st_a_pad / AUDIO_RATE, (unsigned long long)st_a_drop,
             st_copied ? (double)st_t_copy / (double)tsc_per_ms() / (double)st_copied : 0.0,
             st_rows_all ? 100.0 * (double)st_rows / (double)st_rows_all : 0.0,
             st_in ? (double)st_t_prep / (double)tsc_per_ms() / (double)st_in : 0.0,
             st_in ? (double)st_t_x264 / (double)tsc_per_ms() / (double)st_in : 0.0,
             st_same ? (double)st_t_same / (double)tsc_per_ms() / (double)st_same : 0.0,
             (double)st_bytes / 1048576.0,
             vc_preset_now ? vc_preset_now : "?", vc_err ? " - error: " : "", vc_err ? vc_err_what : "");
    serial_printf("%a", line);
    return r;
}

int vidcap_poll(char *msg, UINTN cap)
{
    if (!vc_thread || __atomic_load_n(&vc_thread_live, __ATOMIC_ACQUIRE)) return VIDCAP_POLL_NONE;   /* the cheap answer */
    pthread_mutex_lock(&vc_ui_lock);
    int r = VIDCAP_POLL_NONE;
    if (vc_thread && !__atomic_load_n(&vc_thread_live, __ATOMIC_ACQUIRE)) {
        join_thread();
        r = result_locked(msg, cap);
    }
    pthread_mutex_unlock(&vc_ui_lock);
    return r;
}

BOOLEAN vidcap_stop(char *msg, UINTN cap)
{
    pthread_mutex_lock(&vc_ui_lock);
    if (!vc_thread) { pthread_mutex_unlock(&vc_ui_lock); snprintf(msg, cap, "Not recording"); return FALSE; }
    request_stop_locked(NULL);
    join_thread();
    result_locked(msg, cap);
    pthread_mutex_unlock(&vc_ui_lock);
    return TRUE;
}

void vidcap_shutdown(const char *why)
{
    if (!vc_thread) return;
    char msg[256];
    pthread_mutex_lock(&vc_ui_lock);
    if (vc_thread) {
        request_stop_locked(why);
        join_thread();
        result_locked(msg, sizeof msg);
    }
    pthread_mutex_unlock(&vc_ui_lock);
}

/* ================================================================================ */
/* Open Video Folder… (ui_screenshot.c's video mode)                                */
/* ================================================================================ */

BOOLEAN vidcap_probe(const char *rel, UINT64 *dur_ms, UINT32 *w, UINT32 *h, char *fmt, UINTN cap)
{
    char host[1100];
    *dur_ms = 0; *w = *h = 0; if (cap) fmt[0] = 0;
    if (!avlib_load(NULL, 0)) return FALSE;          /* §avlib — no FFmpeg, nothing to read it with */
    if (!meta_host_path(rel, host, sizeof host)) return FALSE;
    AVFormatContext *ic = NULL;
    if (avformat_open_input(&ic, host, NULL, NULL) < 0) return FALSE;
    ic->probesize = 1 << 20;
    avformat_find_stream_info(ic, NULL);
    if (ic->duration > 0) *dur_ms = (UINT64)(ic->duration / (AV_TIME_BASE / 1000));
    const char *vn = NULL, *an = NULL;
    for (unsigned i = 0; i < ic->nb_streams; i++) {
        const AVCodecParameters *p = ic->streams[i]->codecpar;
        if (p->codec_type == AVMEDIA_TYPE_VIDEO && !vn) {
            *w = (UINT32)p->width; *h = (UINT32)p->height;
            vn = p->codec_id == AV_CODEC_ID_H264 ? "H.264" : avcodec_get_name(p->codec_id);
        } else if (p->codec_type == AVMEDIA_TYPE_AUDIO && !an)
            an = p->codec_id == AV_CODEC_ID_FLAC ? "FLAC" : p->codec_id == AV_CODEC_ID_AAC ? "AAC" : avcodec_get_name(p->codec_id);
    }
    if (cap) snprintf(fmt, cap, "%s%s%s", vn ? vn : "?", an ? " + " : "", an ? an : "");
    avformat_close_input(&ic);
    return TRUE;
}

BOOLEAN vidcap_file_in_use(const char *name)
{
    if (vidcap_state() == VIDCAP_IDLE) return FALSE;
    const char *b = strrchr(vc_rel, '/');                 /* "VID007" — the file and its followers */
    b = b ? b + 1 : vc_rel;
    return strncmp(name, b, 6) == 0;
}
