/*
 * sb16.c — Sound Blaster 16 guest device emulation.
 *
 * Emulates DSP v4.05 (CT1745 mixer), 8/16-bit DMA audio, and
 * integrates OPL3 FM synthesis via the opl3 module.
 *
 * Reference:
 *   - Bochs iodev/sound/sb16.cc (DSP commands, mixer, DMA)
 *   - SB16 hardware programming guide
 *   - docs/ref/opl3-dosbox-reference.md
 */

#include "tools/hist.h"
#include "tools/selfcheck.h"
#include "tools/tsc.h"
#include "guest/sound/sb16.h"
#include "tools/snapshot.h"
#include "fs/meta.h"
#include "guest/sound/audio.h"
#include "guest/sound/opl3.h"
#include "guest/sound/mpu401.h"
#include "guest/ioport.h"
#include "guest/dma/dma.h"
#include "guest/debug/devlog.h"   /* devlog_rec — audio-diag event ring */
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "guest/command.h"
#include "lock.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "tools/timer.h"
#include "tools/gtime.h"
#include "host/audio.h"          /* §audio-in — the host jack the ADC samples */
#include <pthread.h>
#include <math.h>

/* Cluster B per-device locking (docs/device/DESIGN-DEVICE-LOCKING.md).  SB16 state is
 * cross-thread: BSP (guest DSP/mixer port I/O) + the audio worker (sb16_render
 * DMA consume).  Route the delineated critical sections to a dedicated always-on
 * NON-recursive sb16 mutex.  Heavy opl3_render runs OUTSIDE the lock (only the
 * guest-coupled PCM/DMA section is held — see sb16_render).  Ordering: sb16_lock
 * → dma_lock (sb16_render→dma_set_drq) → pic_lock (dsp_dma_done→pic_spark);
 * acyclic.  No self-nesting (the string-I/O handler calls per-byte io_read/write
 * which each lock individually).  The lock_t arg is vestigial. */
static pthread_mutex_t sb16_mtx = PTHREAD_MUTEX_INITIALIZER;
static UINT64 sb16_lk_acq;   /* §lock-cycles — 뮤텍스 안에서만 증가 */
#if DEBUG_FREEZE
pthread_mutex_t *sb16_watchdog_mutex(void) { return &sb16_mtx; }
/* §lock-cycles — 획득 «횟수».  워치독이 «지금 잡혀 있다»(trylock 실패)와
 * «계속 잡혔다 풀렸다»(정상 부하)를 가르는 유일한 신호다.  이 값이 틱 사이에
 * 늘었으면 그 락은 돌고 있는 것이지 물린 것이 아니다 (freeze.c §lock-deadlock). */
UINT64 sb16_watchdog_acq(void) { return sb16_lk_acq; }  /* freeze.c lock-deadlock probe */
#endif

#undef lock_acquire
#undef lock_release
#define lock_acquire(lkp) do { (void)(lkp); pthread_mutex_lock(&sb16_mtx); sb16_lk_acq++; } while (0)
#define lock_release(lkp) do { (void)(lkp); pthread_mutex_unlock(&sb16_mtx); } while (0)

/* The card this device is, and its jumpers (sb16_init).  Fixed for the run. */
static sb_card_cfg_t g_card = {
    .enabled = TRUE, .opl = TRUE, .model = SB_MODEL_SB16, .base = SB16_BASE,
    .irq = SB16_IRQ_DEFAULT, .dma8 = SB16_DMA8_DEFAULT, .dma16 = SB16_DMA16_DEFAULT,
};
#define SB_IS_PRO (g_card.model == SB_MODEL_SBPRO2)
/* DSP 4.xx minor (86Box SBAWE32_DSP_412 / _413) */
#define SB_MINOR (g_card.model == SB_MODEL_AWE64 ? 13 : g_card.model == SB_MODEL_AWE32 ? 12 : SB16_DSP_VER_MINOR)

/* ================================================================== */
/* Copyright string (exact text required by Windows driver)            */
/* ================================================================== */

static const char sb16_copyright[] =
    "COPYRIGHT (C) CREATIVE TECHNOLOGY LTD, 1992.";

/* ================================================================== */
/* DSP output FIFO (device → guest)                                    */
/* ================================================================== */

#define FIFO_SIZE 64

typedef struct {
    UINT8 data[FIFO_SIZE];
    UINT8 head;
    UINT8 tail;
    UINT8 count;
} fifo_t;

static void fifo_reset(fifo_t *f)
{
    f->head = f->tail = f->count = 0;
}

static BOOLEAN fifo_put(fifo_t *f, UINT8 val)
{
    if (f->count >= FIFO_SIZE) return FALSE;
    f->data[f->tail] = val;
    f->tail = (f->tail + 1) % FIFO_SIZE;
    f->count++;
    return TRUE;
}

static BOOLEAN fifo_get(fifo_t *f, UINT8 *val)
{
    if (f->count == 0) return FALSE;
    *val = f->data[f->head];
    f->head = (f->head + 1) % FIFO_SIZE;
    f->count--;
    return TRUE;
}

static void fifo_puts(fifo_t *f, const char *s)
{
    while (*s)
        fifo_put(f, (UINT8)*s++);
}

/* ================================================================== */
/* DSP command buffer (guest → device)                                 */
/* ================================================================== */

typedef struct {
    UINT8   cmd;
    UINT8   args[8];
    UINT8   args_received;
    UINT8   args_needed;
    BOOLEAN has_cmd;
} dsp_cmd_t;

static void cmd_reset(dsp_cmd_t *c)
{
    c->has_cmd = FALSE;
    c->cmd = 0;
    c->args_received = 0;
    c->args_needed = 0;
}

/* ================================================================== */
/* DMA state                                                           */
/* ================================================================== */

typedef struct {
    UINT8   mode;           /* 0=inactive, 1=single-cycle, 2=auto-init */
    UINT8   bits;           /* 8 or 16 */
    UINT8   format;         /* raw DSP mode byte — [4]=signed, [5]=stereo, plus
                             * the ADPCM codes.  THE ledger: channels/is_signed
                             * below are decoded from it, never set on their own
                             * (86Box keeps the same byte as sb_N_format). */
    UINT8   channels;       /* 1=mono, 2=stereo   — derived from format bit 5 */
    BOOLEAN is_signed;      /*                    — derived from format bit 4 */
    BOOLEAN is_output;      /* TRUE=playback (DAC), FALSE=capture (ADC) */
    UINT32  sample_rate;
    UINT16  block_length;   /* length the running block started at (samples - 1) */
    UINT16  count;          /* remaining transfer count */
    BOOLEAN active;         /* DMA transfer in progress */
    BOOLEAN highspeed;
    /* §coast — a single-cycle block just ended inside a pull and the guest
     * has not re-armed yet.  Host-only (never snapshotted; a load resets the
     * staging).  See sb16_render / sb16_dma_read8. */
    BOOLEAN coast;
    UINT32  coast_pulled;   /* samples pulled past the block end while coasting */
} sb16_dma_t;

/* §coast — how far past a single-cycle block end we keep pulling while the
 * guest's re-arm is in flight: one render tick's worth.  The guest re-arms in
 * 50-100 µs (measured, Second Reality), so this is never reached in the
 * streaming case; it bounds the tail if a guest ends a stream by simply not
 * re-arming while its 8237 channel is auto-init. */
#define COAST_MAX_SAMPLES 256
/* Short streaming blocks need it too: the stream stops at each block end until the re-arm,
 * so the staged FIFO falls behind the mixer's clock by the re-arm gap every block — at
 * 129-byte blocks about 2 %, past the mixer's ± 0.5 % trim, and it ran dry and rebuilt its
 * 10 ms cushion (an audible 8 ms hole every half second).  Below this size a block is card
 * DETECTION (5 samples), which must not loop into a note; a stream's coast is capped at one
 * block, so a guest that stops re-arming gets at most that much tail. */
#define COAST_MIN_BLOCK   32

/* Lifetime activity counters (diagnostic).  The devlog ring only survives as
 * long as it isn't overrun; these answer the coarse question a wedge dump needs
 * — did the guest ever program playback, and did the block IRQ ever fire —
 * across an arbitrarily long run. */
static UINT32 sb16_n_cmd, sb16_n_dmastart, sb16_n_irq, sb16_n_ack;

/* ================================================================== */
/* §sb16-irq-rate — 상시 자가검사                                       */
/*                                                                     */
/* 블록 끝 IRQ5 는 게스트가 «다 재생된 반쪽을 다시 채우는» 신호다.       */
/* 실기에서 그 주기는 오직 클럭에서 나온다: rate / (block_length+1).     */
/* 우리는 오디오 워커가 `dma_set_drq` 한 번에 **블록을 통째로** 끌어오고 */
/* (sb16_render 주석), 그래서 블록 완료가 워커 tick 에 **몰려서** 난다.  */
/* IRR 은 한 비트이므로 몰린 N 개는 1 개로 병합된다 — 세션 첫머리의       */
/* Tyrian 결함(엣지 버스트 → IRR 병합)과 같은 모양이고, 다른 것은 원인이  */
/* 게스트 마스크 창이 아니라 «우리 워커의 덩어리 소비» 라는 점뿐이다.     */
/*                                                                     */
/* 그래서 세 수를 나란히 찍는다:                                         */
/*   올림  — 우리가 IRR 을 세운 횟수                                     */
/*   ack   — 게스트가 실제로 받아 확인한 횟수 (0x22E 읽기)               */
/*   기대  — rate/(block+1), 실기라면 나왔을 수                          */
/* 「올림 ≈ 기대 인데 ack ≪ 올림」이면 병합으로 잃은 것이고,             */
/* 「올림 ≠ 기대」면 우리 생산 케이던스 자체가 틀린 것이다.               */
/*                                                                     */
/* 트리거는 60 초 «또는» 512 회 — 재생이 1 초짜리여도 한 줄은 남게.      */
/* ================================================================== */
static void sb16_selfcheck_note(void);   /* 정의는 sb16 상태 정의 뒤 */

/* ================================================================== */
/* PCM buffer and resampler                                            */
/* ================================================================== */

/* Small, fixed-rate-independent staging buffer between DMA pulls and
 * the resampler.  Real SB16 has a 16-32 byte DSP FIFO; we keep a few
 * audio-tick periods of slack so the resampler doesn't underrun if a
 * single tick is delayed.  At our 4 ms tick and the highest rate
 * PoP-era games use (~22 kHz), one tick is ~88 samples, so 256
 * gives ≥3 ticks headroom while keeping the discard-on-dsp_start_dma
 * loss to ~30 ms even at the lowest rates (was 4096 → up to ~500 ms
 * of audible tail loss, which made 0.5-1 s sound effects sound much
 * shorter than the source).
 *
 * ★256 was sized for ~22 kHz MONO (~88 samples a tick).  It also has to hold ONE
 * tick of the fastest stream: audio_tick hands up to MAX_FRAMES (256) output
 * frames, and 44.1 kHz STEREO needs 256 × 44100/48000 × 2 ≈ 470 samples for that
 * (65535 Hz stereo ≈ 700).  At 256 the per-tick pull was clipped, so a 44.1 kHz
 * stereo stream was consumed at about half speed — the 8237 count a DirectSound
 * driver reads moved 44.1k words/s instead of 88.2k (BM98 HIGH-QUALITY: an
 * octave low, slow and smeared; NORMAL = 8-bit 22 kHz fit and played right).
 * The size is only a ceiling: pulls stop at the tick's need (+headroom, see
 * pcm_target) and §restart-keep keeps the staged samples across a same-format
 * restart, so a larger buffer prefetches nothing more than before. */
#define PCM_BUF_SIZE 16384   /* §g-clock — the FIFO between the guest-time pull and the host mixer (≈ 186 ms of 44.1 kHz stereo) */

/* §dma-pace — the 8237 count a guest reads must move with time, sample by
 * sample, as on the card (and 86Box: one byte per sample clock).  Ours moves
 * only when the audio worker pulls (one tick = 4 ms, in bursts), so a driver
 * that starts playback and then polls the channel's current count for it to
 * change saw it frozen and gave up: Win98 SB16.VXD does exactly that on the
 * first wave open after boot — channel masked, DSP C6/B6 start, unmask, then
 * ~1800 count reads (8-bit ch1, then 16-bit ch5) — and our JIT runs that loop
 * in well under a tick.  MCIAVI then played neither sound nor video (Koei
 * 공명전 Win95, first 640x480 movie; HV_ONLY passed only because every port
 * read there is a VM exit and the loop outlasted a tick).
 *
 * So a count/address read on the active channel catches the DSP up to «now»
 * (sb16_dma_progress): rate × time since the start, plus the FIFO.  And a pull
 * nobody asked for — the 8237 servicing a DRQ latched under the mask the moment
 * the guest unmasks it, on the BSP — takes nothing: it used to grab a whole
 * PCM_BUF_SIZE at once (the count jumped 256 and then froze), and it touched
 * pcm_buf without sb16_mtx. */
static BOOLEAN g_pull_ctx;                 /* inside sb16_render / sb16_dma_progress */
static UINT32  g_pull_cap = PCM_BUF_SIZE;  /* pcm_buf fill limit for this pull */
#define START_FIFO_SAMPLES 16u             /* real SB16 DSP FIFO: 16-32 bytes (above) */
static UINT64  g_pace_t0;                  /* G (guest_now) at the running start (host-only) */
static UINT64  g_pace_pulled;              /* samples taken from the 8237 since then */

/* ★§g-clock — who moves the DSP through the 8237: GUEST time, nothing else (86Box: one
 * byte per sample clock on the emulated timeline).  `sb16_advance` takes what is due by G
 * — rate × (G − start) + the DSP FIFO — and it is the only puller.  It runs on a 1 ms
 * guest-domain timer while a stream (or a 0x80 pause) is live, on every guest read of the
 * channel (§dma-pace), at a short block's end (§blk-end), and at the top of each mixer
 * tick.  The mixer (host, ALSA-clocked) only drains `pcm_buf`: it keeps a cushion,
 * nudges the resample step by the cushion error (± 0.5 %), drops the oldest samples when
 * the FIFO overflows and pads silence when it runs dry.
 *
 * Before, the mixer tick itself decided how much to pull (frames × rate, steered to the
 * ALSA buffer, a missed deadline emitting one nominal tick) and a count read caught up
 * by host time from the last pull: two host clocks moved the position the guest sees.
 * A host hiccup then shifted where the card read the guest's ring relative to where the
 * game had mixed — the previous lap played again (Doom2 185.8 ms repeat, Duke3D «Come
 * Get Some» stutter that survived a game restart but not a snapshot load).  Now a host
 * stall can only drop or delay output; the guest-visible position never moves for it. */
#define STREAM_TICK_US    1000u   /* guest-time pull period while a stream is live */
#define PCM_CUSHION_US   10000u   /* what the mixer keeps buffered behind the guest position */
#define PCM_DROP_US      60000u   /* above cushion + this, the oldest samples are dropped */
static int     g_stream_timer = -1;
static BOOLEAN g_primed;                   /* mixer has its cushion; FALSE = output silence until it does */
static UINT64  g_pcm_drops, g_pcm_unders;  /* diagnostic: overflow drops · dry ticks */

typedef struct {
    UINT32 step;        /* in_rate / out_rate * 65536 (16.16 fixed) */
    UINT32 frac;
    INT16  prev[2];     /* previous sample (L, R) */
    UINT32 in_rate;     /* rate `step` was derived from — §restart-keep */
} resampler_t;

static void lpf_set_rate(UINT32 in_rate, UINT32 out_rate);

static void resample_set_rate(resampler_t *r, UINT32 in_rate, UINT32 out_rate)
{
    r->step = (UINT32)((UINT64)in_rate * 65536ULL / out_rate);
    r->in_rate = in_rate;
    r->frac = 0;
    r->prev[0] = 0;
    r->prev[1] = 0;
    lpf_set_rate(in_rate, out_rate);
}

/* §dac-lpf — the SB16's output filter follows the sample rate: nothing above half of it leaves
 * the card (86Box recalc_sb16_filter «cutoff = playback / 2» · DOSBox Staging's SB16 «dynamic
 * brickwall filter»).  Straight lines between the samples left the images there — an 8.4 kHz
 * song hissed above 4.2 kHz (Prehistorik 2).  One windowed sinc does the resampling and the
 * cut.  LPF_TAPS input samples of history, output in their middle: LPF_TAPS / 2 samples late.
 * The Pro has its own fixed filter (sbpro_filter) and keeps the straight lines.
 * Host-side output only — not in the snapshot. */
#define LPF_TAPS   32u
#define LPF_PHASES 512u
static float  g_lpf_h[LPF_PHASES + 1][LPF_TAPS];
static float  g_lpf_x[2][LPF_TAPS * 2];    /* history, written twice: always one straight run */
static UINT32 g_lpf_pos;                   /* the oldest sample of the run */
static UINT32 g_lpf_tail;                  /* input steps until the history is silence */
static double g_lpf_fc;                    /* cutoff the table was made for, × half the input rate */

static void lpf_set_rate(UINT32 in_rate, UINT32 out_rate)
{
    memset(g_lpf_x, 0, sizeof g_lpf_x);
    g_lpf_pos = g_lpf_tail = 0;
    double fc = in_rate > out_rate ? 0.95 * out_rate / in_rate : 0.95;
    if (fc == g_lpf_fc) return;
    g_lpf_fc = fc;
    for (UINT32 p = 0; p <= LPF_PHASES; p++) {
        double sum = 0, h[LPF_TAPS];
        for (UINT32 k = 0; k < LPF_TAPS; k++) {
            double u = (double)k - (LPF_TAPS / 2 - 1) - (double)p / LPF_PHASES;   /* sample k − the output point */
            double x = M_PI * fc * u, w = M_PI * u / (LPF_TAPS / 2);
            h[k] = (fabs(x) < 1e-9 ? 1.0 : sin(x) / x) * (0.42 + 0.5 * cos(w) + 0.08 * cos(2 * w));
            sum += h[k];
        }
        for (UINT32 k = 0; k < LPF_TAPS; k++)
            g_lpf_h[p][k] = (float)(h[k] / sum);          /* a level comes out as it went in */
    }
}

static void lpf_push(INT16 l, INT16 r)
{
    g_lpf_x[0][g_lpf_pos] = g_lpf_x[0][g_lpf_pos + LPF_TAPS] = l;
    g_lpf_x[1][g_lpf_pos] = g_lpf_x[1][g_lpf_pos + LPF_TAPS] = r;
    g_lpf_pos = (g_lpf_pos + 1) % LPF_TAPS;
}

/* `ch` = samples per input frame (1 or 2).  `in` NULL = silence follows (the stream stopped or ran
 * dry): what the filter still holds plays out, until g_lpf_tail is 0. */
static UINT32 resample_lpf(resampler_t *r, UINT32 ch, const INT16 *in, UINT32 in_frames,
                           INT16 *out, UINT32 out_frames, UINT32 *in_consumed)
{
    UINT32 in_pos = 0, n = 0;
    while (n < out_frames && (in ? in_pos < in_frames : g_lpf_tail > 0)) {
        UINT32 f = r->frac & 0xFFFF, p = f / (65536u / LPF_PHASES);
        float  t = (float)(f % (65536u / LPF_PHASES)) / (65536u / LPF_PHASES), v[2] = { 0, 0 };
        const float *h0 = g_lpf_h[p], *h1 = g_lpf_h[p + 1];
        for (UINT32 c = 0; c < ch; c++) {
            const float *x = &g_lpf_x[c][g_lpf_pos];
            for (UINT32 k = 0; k < LPF_TAPS; k++)
                v[c] += x[k] * (h0[k] + t * (h1[k] - h0[k]));
        }
        if (ch == 1) v[1] = v[0];
        for (UINT32 c = 0; c < 2; c++) {                  /* the cut overshoots at a full-scale step */
            if (v[c] > 32767.0f) v[c] = 32767.0f;
            if (v[c] < -32767.0f) v[c] = -32767.0f;
            out[n * 2 + c] = (INT16)lrintf(v[c]);
        }
        n++;
        r->frac += r->step;
        while (r->frac >= 0x10000 && (in ? in_pos < in_frames : g_lpf_tail > 0)) {
            if (in) {
                lpf_push(in[in_pos * ch], in[in_pos * ch + ch - 1]);
                in_pos++;
                g_lpf_tail = LPF_TAPS;
            } else {
                lpf_push(0, 0);
                g_lpf_tail--;
            }
            r->frac -= 0x10000;
        }
    }
    if (in_consumed) *in_consumed = in_pos;
    return n;
}

/*
 * Resample mono/stereo PCM from input rate to output rate (linear jit).
 * Returns number of output frames actually produced.
 */
static UINT32 resample_mono_to_stereo(resampler_t *r,
                                       const INT16 *in, UINT32 in_frames,
                                       INT16 *out, UINT32 out_frames,
                                       UINT32 *in_consumed)
{
    UINT32 in_pos = 0;
    UINT32 out_pos = 0;

    while (out_pos < out_frames && in_pos < in_frames) {
        UINT32 frac = r->frac & 0xFFFF;
        INT32 s0 = r->prev[0];
        INT32 s1 = (in_pos < in_frames) ? in[in_pos] : s0;
        INT32 sample = s0 + (INT32)(((INT64)(s1 - s0) * frac) >> 16);
        /* Clamp before INT16 cast — the linear interpolation can land
         * outside INT16 range when s0/s1 are near the rails, and the
         * raw cast would wrap (e.g. +32768 → -32768), audible as
         * scratchy noise on otherwise-clean tones (S31-S37 round). */
        if (sample > 32767)  sample = 32767;
        if (sample < -32767) sample = -32767;

        out[out_pos * 2]     = (INT16)sample;  /* L */
        out[out_pos * 2 + 1] = (INT16)sample;  /* R (mono → stereo dup) */
        out_pos++;

        r->frac += r->step;
        while (r->frac >= 0x10000 && in_pos < in_frames) {
            r->prev[0] = in[in_pos];
            in_pos++;
            r->frac -= 0x10000;
        }
    }
    if (in_consumed) *in_consumed = in_pos;
    return out_pos;
}

static UINT32 resample_stereo(resampler_t *r,
                               const INT16 *in, UINT32 in_frames,
                               INT16 *out, UINT32 out_frames,
                               UINT32 *in_consumed)
{
    UINT32 in_pos = 0;
    UINT32 out_pos = 0;

    while (out_pos < out_frames && in_pos < in_frames) {
        UINT32 frac = r->frac & 0xFFFF;
        INT32 s0l = r->prev[0];
        INT32 s0r = r->prev[1];
        INT32 s1l = (in_pos < in_frames) ? in[in_pos * 2] : s0l;
        INT32 s1r = (in_pos < in_frames) ? in[in_pos * 2 + 1] : s0r;

        INT32 ls = s0l + (INT32)(((INT64)(s1l - s0l) * frac) >> 16);
        INT32 rs = s0r + (INT32)(((INT64)(s1r - s0r) * frac) >> 16);
        if (ls > 32767)  ls = 32767;  else if (ls < -32767) ls = -32767;
        if (rs > 32767)  rs = 32767;  else if (rs < -32767) rs = -32767;
        out[out_pos * 2]     = (INT16)ls;
        out[out_pos * 2 + 1] = (INT16)rs;
        out_pos++;

        r->frac += r->step;
        while (r->frac >= 0x10000 && in_pos < in_frames) {
            r->prev[0] = in[in_pos * 2];
            r->prev[1] = in[in_pos * 2 + 1];
            in_pos++;
            r->frac -= 0x10000;
        }
    }
    if (in_consumed) *in_consumed = in_pos;
    return out_pos;
}

/* ================================================================== */
/* SB16 device state                                                   */
/* ================================================================== */

static struct {
    /* DSP */
    fifo_t      dsp_out;        /* DSP → guest read data */
    dsp_cmd_t   dsp_cmd;        /* guest → DSP command state */
    UINT8       reset_state;    /* last value written to reset port */
    UINT8       speaker;        /* speaker on/off */
    UINT8       test_reg;       /* 0xE4/0xE8 test register */
    BOOLEAN     irq_pending;
    UINT8       prostereo;      /* SBPro stereo mode */
    UINT8       last_read;      /* last byte handed out of dsp_out (86Box sbreaddat).
                                 * Carried in the snapshot; what an EMPTY read
                                 * returns is still 0xFF here — see
                                 * INVESTIGATION-86box-sb16-mapping.md §2.8. */

    /* DMA */
    sb16_dma_t  dma;
    UINT16      time_constant;
    /* DSP block transfer size (0x48, and the length argument of Bx/Cx).  Kept
     * apart from dma.block_length: auto-init reloads from HERE, so a single-
     * cycle 0x14 or a 0x80 silence period must not clobber it (86Box keeps the
     * same split as sb_N_autolen vs sb_N_origlength). */
    UINT16      autolen;

    /* Mixer (CT1745) */
    UINT8       mix_index;
    UINT8       mix_reg[256];

    /* Derived from mixer regs 0x80/0x81 */
    UINT8       irq;
    UINT8       dma8;
    UINT8       dma16;

    /* SB16 8051 scratch RAM — DSP 0xF9 reads it, 0xFA writes it, and command
     * dispatch mirrors the current/last command byte and the sample rate into
     * fixed slots (dosbox-x #1044, same slots 86Box uses). */
    UINT8       ram8051[256];

    /* ASP/CSP.  We are an SB16 without the chip (0x08 → 0xFF), so 0x0E
     * latches nothing and 0x0F reads back the untouched register file.
     * asp_ram[] / asp_ram_index stay only because the snapshot payload (and
     * the 86Box marshalling, whose card has the chip) carries them. */
    UINT8       asp_regs[256];
    UINT8       asp_ram[2048];
    UINT16      asp_ram_index;
    UINT8       asp_mode;
    /* DSP 0x01 arms a run of raw bytes the ASP swallows before the next command
     * byte is recognised again. */
    UINT16      asp_data_len;

    /* SB-MIDI UART mode (DSP 0x34-0x37): every 0x22C write is a MIDI byte, not
     * a command, until a DSP reset (Creative guide 3461-3470). */
    BOOLEAN     uart_midi;

    /* DSP 0x80 — the DAC pauses for (silence+1) sample times, then the 8-bit
     * IRQ; -1 = idle.  Its own counter, not the transfer's: a transfer that
     * was running sits out the pause and carries on (86Box sb_pausetime). */
    INT32       silence;

    /* PCM DMA buffer (raw guest samples) */
    INT16       pcm_buf[PCM_BUF_SIZE];
    UINT32      pcm_buf_len;

    /* Resampler (guest rate → 48 kHz) */
    resampler_t resamp;

    /* Fractional sample accumulator for DMA pacing */
    UINT32      dma_frac;   /* 16.16 fixed, guest samples owed */

    /* Audio source handle */
    int         audio_handle;

    /* DSP 0xE2 — see dsp_e2() */
    UINT8       e2_value;
    UINT8       e2_count;
    BOOLEAN     e2_pending;     /* a byte waiting for the 8237 write cycle */
} sb16;

/* ★SB Pro stereo is a mixer switch (0Eh bit 1), not a transfer format: the DSP keeps
 * taking one byte per sample clock and the bytes alternate between the channels, so
 * the time constant is programmed at TWICE the per-channel rate (guide: stereo
 * transfers; 86Box pollsb `dsp->stereo`).  Hence two rates:
 *   samples/s  — what leaves the 8237        (SB16 stereo: rate × 2 · Pro: rate)
 *   frames/s   — what reaches each channel   (SB16: rate · Pro stereo: rate / 2) */
static BOOLEAN sbpro_stereo(void)
{
    return SB_IS_PRO && (sb16.mix_reg[0x0E] & 0x02);
}

static UINT32 sb16_samples_per_sec(void)
{
    UINT32 ch = sb16.dma.channels ? sb16.dma.channels : 1u;
    return SB_IS_PRO ? sb16.dma.sample_rate : sb16.dma.sample_rate * ch;
}

static UINT32 sb16_frame_rate(void)
{
    return sbpro_stereo() ? sb16.dma.sample_rate / 2u : sb16.dma.sample_rate;
}

static void sb16_selfcheck_note(void)
{
    if (!selfcheck_on()) return;   /* §selfcheck — 기본 OFF (초당 2 줄 + IRQ 당 rdtsc) */
    static UINT64 prev_raw;
    static UINT32 prev_irq, prev_ack;
    if (!tsc_per_us) return;

    UINT64 now = tsc_rdtsc();
    if (!prev_raw) { prev_raw = now; prev_irq = sb16_n_irq; prev_ack = sb16_n_ack; return; }

    UINT32 d_irq = sb16_n_irq - prev_irq;
    UINT64 dt_us = (now - prev_raw) / tsc_per_us;
    if (dt_us < 60000000ULL && d_irq < 512) return;
    if (dt_us == 0) return;

    UINT32 d_ack = sb16_n_ack - prev_ack;
    /* 기대 = rate / (블록의 «프레임» 수).  block_length 는 «샘플» 이므로 스테레오
     * 에서는 채널 수로 나눠야 프레임이 된다 — 안 그러면 스테레오만 기대치가 절반
     * 으로 찍혀 「우리가 2 배 낸다」는 오독을 만든다(실제로 한 번 만들었다). */
    UINT32 blk    = (UINT32)sb16.dma.block_length + 1u;
    UINT32 ch     = sb16.dma.channels ? sb16.dma.channels : 1u;
    UINT32 frames = blk / ch ? blk / ch : 1u;
    UINT64 exp_s  = (UINT64)sb16_frame_rate() / frames;
    static UINT32 prev_lost;
    UINT32 lost = pic_merge_lost(sb16.irq), d_lost = lost - prev_lost;
    prev_lost = lost;
    serial_printf("[sb16-selfcheck] %d ms: 블록끝 IRQ 올림=%d/s  게스트 ack=%d/s  "
                  "★IRR 병합손실=%d/s  기대=%d/s (rate=%d blk=%d ch=%d)  PCM 구멍=%lu 버림=%lu (누적)\n",
                  (INT64)(dt_us / 1000),
                  (INT64)((UINT64)d_irq * 1000000ULL / dt_us),
                  (INT64)((UINT64)d_ack * 1000000ULL / dt_us),
                  (INT64)((UINT64)d_lost * 1000000ULL / dt_us),
                  (INT64)exp_s, (INT64)sb16.dma.sample_rate,
                  (INT64)blk, (INT64)ch, (UINT64)g_pcm_unders, (UINT64)g_pcm_drops);
    prev_raw = now; prev_irq = sb16_n_irq; prev_ack = sb16_n_ack;
}

/* ================================================================== */
/* Mixer helpers                                                       */
/* ================================================================== */

static UINT16 sb16_dma_read8(UINT8 *buf, UINT16 maxlen);
static UINT16 sb16_dma_write8(UINT8 *buf, UINT16 maxlen);
static void   dac_push(UINT8 byte);      /* DSP 0x10 — see sb16_render */
static UINT16 sb16_dma_read16(UINT16 *buf, UINT16 maxwords);
static UINT16 sb16_dma_write16(UINT16 *buf, UINT16 maxwords);

/* §dma-follow — the 8237 channels the DSP pulls from are the ones mixer 0x81
 * names, so our callbacks must sit on THOSE channels, not on the power-on
 * defaults.  Win95's SB16 driver writes 0x81 = 0x82 (DMA 1 + HDMA 7): the DSP
 * pulled 16-bit blocks from channel 7 while the callback sat on 5, so not one
 * byte of a 16-bit stream moved (koumei Win95 edition: the 16-bit opening never
 * played, 16-bit clips were silent).  86Box has no such step only because its
 * DSP reads the channel by number (sb_dsp_setdma16).  Host-only state — the
 * snapshot carries mixer 0x81 and the load path re-derives through here. */
static BOOLEAN g_dma_owned;              /* sb16_init enabled the card */

/* §dma16-translate — mixer 0x81 with NO 16-bit channel bit: the card moves its
 * 16-bit transfers over the selected 8-bit channel, two bytes per sample (86Box
 * sb_16_read_dma: "Disabling all 16-bit DMA channel bits enables translation of
 * 16-bit DMA requests to 8-bit ones, using the selected 8-bit DMA channel").
 * We used to fall back to channel 5 instead.  A sample split across two 8237
 * pulls leaves its low byte in g_xl_lo; host-only, dropped at a new stream. */
#define SB16_DMA16_NONE 4
static UINT8   g_xl_lo;
static BOOLEAN g_xl_have;
static UINT8   g_dma8_on  = 0xFF;        /* channel our callback is on, 0xFF = none */
static UINT8   g_dma16_on = 0xFF;

/* §dma-want — the most bytes sb16_dma_read8/16 take in one call: one sample per free pcm_buf slot below
 * g_pull_cap, 2 bytes a sample at most, + one byte of a split 16-bit sample (§dma16-translate) and a pair
 * of slack.  Outside a pull (g_pull_ctx) they take nothing. */
static UINT32 sb16_dma_want(void)
{
    if (!g_pull_ctx) return 0;
    UINT32 room = sb16.pcm_buf_len < g_pull_cap ? g_pull_cap - sb16.pcm_buf_len : 0u;
    return room * 2u + 4u;
}

static void sb16_follow_dma_channels(void)
{
    if (!g_dma_owned) return;
    if (sb16.dma8 != g_dma8_on) {
        if (g_dma8_on != 0xFF) dma_unregister_channel(g_dma8_on);
        g_dma8_on = dma_register_channel(sb16.dma8, sb16_dma_read8, sb16_dma_write8) ? sb16.dma8 : 0xFF;
        if (g_dma8_on != 0xFF) dma_set_read_want(g_dma8_on, sb16_dma_want);
        if (g_dma8_on == 0xFF)
            serial_printf("[SB16] DMA %d is taken by another device — 8-bit DMA has no channel\n",
                          (UINT64)sb16.dma8);
    }
    UINT8 want16 = (sb16.dma16 == SB16_DMA16_NONE) ? 0xFF : sb16.dma16;
    if (want16 != g_dma16_on) {
        if (g_dma16_on != 0xFF) dma_unregister_channel(g_dma16_on);
        g_dma16_on = (want16 == 0xFF) ? 0xFF
                   : dma_register_channel16(want16, sb16_dma_read16, sb16_dma_write16) ? want16 : 0xFF;
        if (g_dma16_on != 0xFF) dma_set_read_want(g_dma16_on, sb16_dma_want);
        if (want16 != 0xFF && g_dma16_on == 0xFF)
            serial_printf("[SB16] DMA %d is taken by another device — 16-bit DMA has no channel\n",
                          (UINT64)sb16.dma16);
    }
}

static void mixer_update_irq_dma(void)
{
    UINT8 irqreg = sb16.mix_reg[0x80];
    if      (irqreg & 0x08) sb16.irq = 10;
    else if (irqreg & 0x04) sb16.irq = 7;
    else if (irqreg & 0x02) sb16.irq = 5;
    else if (irqreg & 0x01) sb16.irq = 9;   /* ISA IRQ 2 reaches an AT's PIC as IRQ 9 (86Box picint_common) */
    else                    sb16.irq = SB16_IRQ_DEFAULT;

    UINT8 dmareg = sb16.mix_reg[0x81];
    UINT8 lo = dmareg & 0x0F;
    if      (lo & 0x08) sb16.dma8 = 3;
    else if (lo & 0x02) sb16.dma8 = 1;
    else if (lo & 0x01) sb16.dma8 = 0;
    else                sb16.dma8 = SB16_DMA8_DEFAULT;

    UINT8 hi = (dmareg >> 4) & 0x0F;
    if      (hi & 0x08) sb16.dma16 = 7;
    else if (hi & 0x04) sb16.dma16 = 6;
    else if (hi & 0x02) sb16.dma16 = 5;
    else                sb16.dma16 = SB16_DMA16_NONE;   /* §dma16-translate */

    sb16_follow_dma_channels();
}

/*
 * Mixer 0x84 — MPU Control (86Box snd_sb.c:1289/1495, itself taken from the
 * Linux driver).  Bits 2-1 place the MPU-401 window, bit 0 reports the
 * gameport.
 *
 * ★The oracle SYNTHESISES this on read from where the MPU actually decodes
 * instead of handing back a stored register byte, and so do we: the window
 * is the machine's fact and a second copy of it would rot
 * (feedback_a_copy_of_the_machine_rots_silently).  The stored byte is kept
 * in step only because the snapshot payload carries "what the guest reads".
 *
 * ★Bit 0 reads 1 = "no gameport".  We emulate no joystick port at all; the
 * oracle's SB16 has one but ships it DISABLED (86Box snd_sb.c device config
 * `gameport`, default_int = 0), so both chassis answer 1 here — measured
 * 2026-08-16, mpu401t mix84.*.raw identical on both axes.  Wire a gameport up
 * one day and this bit moves on our side only.
 */
static UINT8 mixer_derive_84(void)
{
    UINT16 a = mpu401_get_addr();
    UINT8  v = (a == MPU401_BASE_DEFAULT) ? 0x00
             : (a == MPU401_BASE_ALT)     ? 0x04
             :                              0x02;   /* 0 = decoded nowhere */
    return v | 0x01;
}

/* The Pro's stereo switch moved: what is staged has the old frame shape. */
static void sbpro_apply_stereo(void)
{
    UINT8 ch = sbpro_stereo() ? 2 : 1;
    if (sb16.dma.channels == ch)
        return;
    sb16.dma.channels = ch;
    sb16.pcm_buf_len  = 0;
    g_primed          = FALSE;
    resample_set_rate(&sb16.resamp, sb16_frame_rate(), AUDIO_RATE);
}

/* ---- CT1345 (86Box sb_ct1345_mixer_write / _read) ----
 * mix_reg[] is the register file; 80h-83h stay the card's internal jumper and IRQ
 * state (nothing on the CT1345 reads or writes them from the guest side). */
static void sbpro_mixer_reset(void)
{
    UINT8 irqsel = sb16.mix_reg[0x80], dmasel = sb16.mix_reg[0x81];
    for (int i = 0; i < 256; i++)
        sb16.mix_reg[i] = 0;
    /* «Changed default from -11dB to 0dB» — same reasoning as §mix-reset-86box. */
    sb16.mix_reg[0x04] = sb16.mix_reg[0x22] = 0xEE;
    sb16.mix_reg[0x26] = sb16.mix_reg[0x28] = 0xEE;
    sb16.mix_reg[0x80] = irqsel;
    sb16.mix_reg[0x81] = dmasel;
    sb16.mix_reg[0x83] = 0xFF;
    sb16.mix_index = 0;
    mixer_update_irq_dma();
    sbpro_apply_stereo();
}

static void sbpro_mixer_write(UINT8 val)
{
    UINT8 idx = sb16.mix_index;
    if (idx == 0x00) {
        UINT8 keep = idx;
        sbpro_mixer_reset();
        sb16.mix_index = keep;
        return;
    }
    if (idx >= 0x80)                     /* unreadable here, and our 80h-83h are internal */
        return;
    sb16.mix_reg[idx] = val;
    switch (idx) {
    /* SB2-layout masters chain onto the stereo registers, and back. */
    case 0x02: case 0x06: case 0x08:
        sb16.mix_reg[idx + 0x20] = (UINT8)(((val & 0x0E) << 4) | (val & 0x0E));
        break;
    case 0x22: case 0x26: case 0x28:
        sb16.mix_reg[idx - 0x20] = val & 0x0E;
        break;
    /* «SoundBlaster Pro selects register 020h for 030h, 022h for 032h, 026h for
     * 036h, and 028h for 038h.» */
    case 0x30: case 0x32: case 0x36: case 0x38:
        sb16.mix_reg[idx - 0x10] = val & 0xEE;
        break;
    case 0x0E:
        sbpro_apply_stereo();
        break;
    default:
        break;
    }
}

static UINT8 sbpro_mixer_read(void)
{
    switch (sb16.mix_index) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x0A: case 0x0C: case 0x0E:
    case 0x22: case 0x26: case 0x28: case 0x2E:
    case 0x30: case 0x32: case 0x36: case 0x38:
        return sb16.mix_reg[sb16.mix_index];
    default:
        return 0xFF;
    }
}

/* 16.16 for a CT1345 3-bit level, 4 dB steps (86Box sb_att_4dbstep_3bits ×2). */
static const UINT32 sbpro_vol_q16[8] = { 328, 4134, 6552, 10386, 16460, 26090, 41350, 65534 };
#define SBPRO_VOL_L(r) sbpro_vol_q16[((r) >> 5) & 7]
#define SBPRO_VOL_R(r) sbpro_vol_q16[((r) >> 1) & 7]

/* Output filter (0Eh bit 5 clear = on) — 86Box sb_iir, fc = 3.2 kHz at 48 kHz, whose
 * voice path also divides by 3.9 instead of 3.0 when it is on.  Host-side state. */
static double g_pro_x[2][2], g_pro_y[2][2];
#define SBPRO_FILTER_GAIN (3.0 / 3.9)

static INT32 sbpro_filter(int c, INT32 in)
{
    double x = (double)in;
    double y = 0.03356837051492005100 * x
             + 0.06713674102984010200 * g_pro_x[c][0]
             + 0.03356837051492005100 * g_pro_x[c][1]
             + 1.41898265221812010000 * g_pro_y[c][0]
             - 0.55326988968868285000 * g_pro_y[c][1];
    g_pro_x[c][1] = g_pro_x[c][0]; g_pro_x[c][0] = x;
    g_pro_y[c][1] = g_pro_y[c][0]; g_pro_y[c][0] = y;
    return (INT32)(y * SBPRO_FILTER_GAIN);
}

static void mixer_reset(void)
{
    if (SB_IS_PRO) {
        sbpro_mixer_reset();
        return;
    }
    /* 0x80/0x81 (IRQ/DMA select) are resources, not levels — a mixer reset
     * leaves them (86Box: "Unaffected by mixer reset or soft reboot").  Power-on
     * values come from sb16_reset_state. */
    UINT8 irqsel = sb16.mix_reg[0x80], dmasel = sb16.mix_reg[0x81];

    /* CT1745 reset defaults (Bochs sb16.cc:1617-1633) */
    for (int i = 0; i < 256; i++)
        sb16.mix_reg[i] = 0;

    sb16.mix_reg[0x04] = 0xCC;
    sb16.mix_reg[0x0A] = 0x00;
    sb16.mix_reg[0x22] = 0xCC;
    sb16.mix_reg[0x26] = 0xCC;
    sb16.mix_reg[0x28] = 0x00;
    sb16.mix_reg[0x2E] = 0x00;
    sb16.mix_reg[0x3C] = 0x1F;
    sb16.mix_reg[0x3D] = 0x15;
    sb16.mix_reg[0x3E] = 0x0B;

    /* §mix-reset-86box — 마스터 · 음성 · FM · CD 레벨 (30h-37h) 은 86Box 값 F8h (31 = 0 dB).  스펙 (C0h = −14 dB ·
     *   CD 0 = −62 dB) 대로면 믹서를 안 건드리는 AdLib 게임 (Cosmo) 의 FM 이 마스터와 겹쳐 −28 dB 로 나오고, 믹서를
     *   안 거치는 PC 스피커만 그대로라 효과음이 압도적으로 컸다.  86Box snd_sb.c 리셋도 «defaults from -14dB to 0dB». */
    for (int i = 0x30; i <= 0x37; i++)
        sb16.mix_reg[i] = 0xF8;
    for (int i = 0x38; i <= 0x3B; i++)
        sb16.mix_reg[i] = 0x00;
    for (int i = 0x3F; i <= 0x43; i++)
        sb16.mix_reg[i] = 0x00;
    for (int i = 0x44; i <= 0x47; i++)
        sb16.mix_reg[i] = 0x80;

    sb16.mix_reg[0x80] = irqsel;
    sb16.mix_reg[0x81] = dmasel;

    /* 0x82 = IRQ status.  Bits 0-2 are the pending 8-bit/16-bit/MPU sources;
     * the upper bit identifies the DSP revision (0x10 = 4.04, 0x20 = 4.05,
     * 0x80 = >=4.11).  We report 4.05 through DSP 0xE1, so 0x20 belongs here —
     * it used to read back 0 because we only ever ORed the source bits in. */
    sb16.mix_reg[0x82] = 0x20;
    /* 0x83 = IRQ mask, one bit per source, 1 = enabled.  All enabled at reset. */
    sb16.mix_reg[0x83] = 0xFF;
    /* 0x84 is derived on read; the stored byte exists only so the snapshot
     * payload carries what a guest would read.  A mixer reset does NOT move
     * the MPU window (86Box's ct1745 reset leaves mpu401_change_addr alone),
     * so re-derive rather than pick a default. */
    sb16.mix_reg[0x84] = mixer_derive_84();

    sb16.mix_index = 0;

    mixer_update_irq_dma();
}

/* The card's output stage, Q8.8: what a 0 dB mixer path comes out at.  Set to
 * 86Box's level, measured — tools/tests/device/sb16lvl.c full-scale square at
 * master/voice 31: 86Box −10.85 dBFS, ours at unity −1.43 → −9.4 dB = 87/256
 * (86Box divides voice, FM and CD by 3 in sb16_get_buffer / the CD filter).
 * It replaced a ×2 tuned by ear to QEMU in May 2026 (user: SB16 always sounded
 * too loud next to a host video, Second Reality).  CD audio passes the same
 * stage (sb16_cd_gain_q16). */
/* §vol-staging (user, 2026-11-05: volumes follow DOSBox Staging, a practical choice, not 86Box):
 * sb16lvl at voice 24, below Staging's master compressor: ours −24.81 dBFS, Staging −21.74.
 * 87 × +3.07 dB = 124.  Staging's compressor also holds a full-scale signal down, which we do
 * not have: a full-scale square here is −7.74 dBFS, there −9.52. */
#define SB16_LINE_OUT_Q8_8 124

/* SB16 present (not an AdLib-only machine).  An AdLib card has no mixer, so
 * its FM is not scaled by the CT1745 registers that sb16_reset_state still
 * leaves at their defaults. */
static BOOLEAN g_sb16_present;

/*
 * 16.16 multiplier for a CT1745 5-bit level (bits 7:3).  «0 to 31 ⇒ −62 dB to
 * 0 dB, in 2 dB steps» (guide 2684-2689, 2702-2705): 65536 · 10^((v−31)/10).
 * 0 is −62 dB, not silence.  This used to be linear (v/31), so the reset value
 * 24 played at −2.2 dB instead of −14 dB and the steps a game sets between
 * music and effects barely moved the balance.  86Box: sb_att_2dbstep_5bits.
 */
static const UINT32 vol_2db_q16[32] = {
       52,    66,    83,   104,   131,   165,   207,   261,   328,   414,
      521,   655,   825,  1039,  1308,  1646,  2072,  2609,  3285,  4135,
     5206,  6554,  8250, 10387, 13076, 16462, 20724, 26090, 32846, 41350,
    52057, 65536
};

static UINT32 vol_from_reg(UINT8 regval)
{
    if (!g_sb16_present) return 65536;
    return vol_2db_q16[(regval >> 3) & 0x1F];
}

/* CD audio enters the CT1745 on its CD input: CD volume (36h/37h), the output
 * mixer switch (3Ch bit 2 = CD.L, bit 1 = CD.R — guide 2706-2711), master
 * (30h/31h) and the card's output stage.  Called by cdda.c on the audio worker; the register bytes are
 * read without the SB16 lock (each is one byte, a stale one only lags a tick). */
void sb16_fm_master_gain_q16(UINT32 out[2])
{
    UINT32 fl, fr, ml, mr;
    fl = vol_from_reg(__atomic_load_n(&sb16.mix_reg[0x34], __ATOMIC_RELAXED));
    fr = vol_from_reg(__atomic_load_n(&sb16.mix_reg[0x35], __ATOMIC_RELAXED));
    ml = vol_from_reg(__atomic_load_n(&sb16.mix_reg[0x30], __ATOMIC_RELAXED));
    mr = vol_from_reg(__atomic_load_n(&sb16.mix_reg[0x31], __ATOMIC_RELAXED));
    out[0] = (UINT32)(((UINT64)fl * ml) >> 16);
    out[1] = (UINT32)(((UINT64)fr * mr) >> 16);
}

void sb16_cd_gain_q16(UINT32 out[2])
{
    if (!g_sb16_present) { out[0] = out[1] = 65536; return; }
    const UINT64 stage = (UINT64)SB16_LINE_OUT_Q8_8 << 8;   /* Q8.8 → Q16 */
    if (SB_IS_PRO) {                     /* no output switch on the CT1345 (86Box sbpro_filter_cd_audio) */
        UINT8 cd  = __atomic_load_n(&sb16.mix_reg[0x28], __ATOMIC_RELAXED);
        UINT8 mst = __atomic_load_n(&sb16.mix_reg[0x22], __ATOMIC_RELAXED);
        out[0] = (UINT32)((((UINT64)SBPRO_VOL_L(cd) * SBPRO_VOL_L(mst) >> 16) * stage) >> 16);
        out[1] = (UINT32)((((UINT64)SBPRO_VOL_R(cd) * SBPRO_VOL_R(mst) >> 16) * stage) >> 16);
        return;
    }
    UINT8 sw = __atomic_load_n(&sb16.mix_reg[0x3C], __ATOMIC_RELAXED);
    for (int c = 0; c < 2; c++) {
        UINT8 cd  = __atomic_load_n(&sb16.mix_reg[0x36 + c], __ATOMIC_RELAXED);
        UINT8 mst = __atomic_load_n(&sb16.mix_reg[0x30 + c], __ATOMIC_RELAXED);
        BOOLEAN on = (sw & (c == 0 ? 0x04 : 0x02)) != 0;
        UINT64 g = ((UINT64)vol_2db_q16[(cd >> 3) & 0x1F] * vol_2db_q16[(mst >> 3) & 0x1F]) >> 16;
        out[c] = on ? (UINT32)((g * stage) >> 16) : 0;
    }
}

static void mixer_write_data(UINT8 val)
{
    if (SB_IS_PRO) {
        sbpro_mixer_write(val);
        return;
    }
    switch (sb16.mix_index) {
    case 0x00:  /* Reset */
        mixer_reset();
        return;

    /* SB Pro compatibility: 4-bit L/R packed into one byte */
    case 0x04:  /* DAC volume */
        sb16.mix_reg[0x32] = (val & 0xF0) | 0x08;
        sb16.mix_reg[0x33] = ((val & 0x0F) << 4) | 0x08;
        break;
    case 0x0A:  /* Mic volume */
        sb16.mix_reg[0x3A] = (val << 5) | 0x18;
        break;
    case 0x22:  /* Master volume */
        sb16.mix_reg[0x30] = (val & 0xF0) | 0x08;
        sb16.mix_reg[0x31] = ((val & 0x0F) << 4) | 0x08;
        break;
    case 0x26:  /* FM volume */
        sb16.mix_reg[0x34] = (val & 0xF0) | 0x08;
        sb16.mix_reg[0x35] = ((val & 0x0F) << 4) | 0x08;
        break;
    case 0x28:  /* CD audio volume */
        sb16.mix_reg[0x36] = (val & 0xF0) | 0x08;
        sb16.mix_reg[0x37] = ((val & 0x0F) << 4) | 0x08;
        break;
    case 0x2E:  /* Line-in volume */
        sb16.mix_reg[0x38] = (val & 0xF0) | 0x08;
        sb16.mix_reg[0x39] = ((val & 0x0F) << 4) | 0x08;
        break;

    /* SB16 extended: 5-bit, sync back to SBPro regs */
    case 0x30: sb16.mix_reg[0x22] = (sb16.mix_reg[0x22] & 0x0F) | (val & 0xF0); break;
    case 0x31: sb16.mix_reg[0x22] = (sb16.mix_reg[0x22] & 0xF0) | (val >> 4);   break;
    case 0x32: sb16.mix_reg[0x04] = (sb16.mix_reg[0x04] & 0x0F) | (val & 0xF0); break;
    case 0x33: sb16.mix_reg[0x04] = (sb16.mix_reg[0x04] & 0xF0) | (val >> 4);   break;
    case 0x34: sb16.mix_reg[0x26] = (sb16.mix_reg[0x26] & 0x0F) | (val & 0xF0); break;
    case 0x35: sb16.mix_reg[0x26] = (sb16.mix_reg[0x26] & 0xF0) | (val >> 4);   break;
    case 0x36: sb16.mix_reg[0x28] = (sb16.mix_reg[0x28] & 0x0F) | (val & 0xF0); break;
    case 0x37: sb16.mix_reg[0x28] = (sb16.mix_reg[0x28] & 0xF0) | (val >> 4);   break;
    case 0x38: sb16.mix_reg[0x2E] = (sb16.mix_reg[0x2E] & 0x0F) | (val & 0xF0); break;
    case 0x39: sb16.mix_reg[0x2E] = (sb16.mix_reg[0x2E] & 0xF0) | (val >> 4);   break;
    case 0x3A: sb16.mix_reg[0x0A] = val >> 5; break;

    /* Misc writable regs */
    case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x44: case 0x45: case 0x46: case 0x47:
        break;

    case 0x80:  /* IRQ select */
    case 0x81:  /* DMA select */
        sb16.mix_reg[sb16.mix_index] = val;
        mixer_update_irq_dma();
        return;

    /* 0x83 = IRQ mask (bit 0 = 8-bit DMA, 1 = 16-bit DMA, 2 = MPU-401;
     * 1 = source may drive the line).  Used to be dropped by the `default`
     * below, so a driver that masked an IRQ still got it. */
    case 0x83:
        break;

    /* 0x84 = MPU control.  Bits 2-1 move the MIDI window; the encoding is
     * NOT a straight address field — 0x02 means "decoded nowhere" and 0x06
     * is reserved, which 86Box leaves alone (snd_sb.c:1300 has no branch for
     * it), so a guest writing 0x06 keeps whatever window it had.  Bit 0
     * would disable the gameport, which we do not emulate. */
    case 0x84:
        switch (val & 0x06) {
        case 0x00: mpu401_set_addr(MPU401_BASE_DEFAULT); break;
        case 0x04: mpu401_set_addr(MPU401_BASE_ALT);     break;
        case 0x02: mpu401_set_addr(0);                   break;
        default:   /* 0x06 reserved — no change */       break;
        }
        sb16.mix_reg[0x84] = mixer_derive_84();
        return;

    /* Undocumented registers Creative's own drivers write and read back.
     * 86Box stores all of these; we used to answer 0 no matter what was
     * written. */
    case 0x49: case 0x4A: case 0x8C: case 0x8E:
    case 0x90: case 0xFD: case 0xFE:
        break;

    default:
        return; /* read-only or unused */
    }

    if (sb16.mix_index != 0)
        sb16.mix_reg[sb16.mix_index] = val;
}

/* ================================================================== */
/* §audio-in — the ADC side                                            */
/* ================================================================== */

/* The card's input jacks — Mic In and Line In — are each plugged into a host
 * capture device (host/audio.h, 48 kHz S16 stereo; Devices ▶ Audio ▶ the card's
 * Mic In / Line In).  On the CT1745 they reach the ADC through
 *   mic volume 3Ah (5-bit, 2 dB steps — the same scale as the output levels),
 *     a mic is mono: the host's L and R are averaged
 *   line volume 38h (L) / 39h (R), stereo
 *   → input mixer switches 3Dh (to the left ADC) / 3Eh (to the right ADC):
 *     bit 0 Mic · bit 4 Line.L · bit 3 Line.R  (2·1 CD, 6·5 MIDI)
 *   → input gain 3Fh / 40h bits 7:6 (×1 ×2 ×4 ×8)
 * (Creative SB16 guide, mixer chapter).  Mic AGC (43h) is not modelled: the
 * level is the host's.
 * The card's own sources reach the same input mixer (§rec-tap): CD (36h/37h,
 * switch bits 2 CD.L · 1 CD.R) and «MIDI» = the FM chip (34h/35h, bits 6 · 5) —
 * 86Box records the OPL there too (not the AWE's EMU8000, nor an MPU-401 synth).
 * CT1345 (SB Pro 2): input select 0Ch bits 2:1 (0 or 2 = mic, 1 = CD, 3 = line);
 * its volumes do not reach the ADC (86Box sbpro notes: «mic volume does not
 * affect recording»).
 *
 * The ADC runs on GUEST time like the DAC (§g-clock): sb16_advance writes
 * rate × (G − start) samples through the 8237 write cycle, and a block end
 * raises the IRQ exactly as playback does.  Host frames are box-averaged down
 * to the guest's rate (an 8 kHz recording does not alias the 48 kHz jack).
 * Host-only state; a snapshot taken mid-recording resumes on fresh input. */
/* Every input the mixer can record: the two jacks (host devices) and the card's taps. */
enum { SRC_MIC = HOST_IN_MIC, SRC_LINE = HOST_IN_LINE,
       SRC_CD = HOST_IN_JACKS + SB_TAP_CD, SRC_FM = HOST_IN_JACKS + SB_TAP_FM,
       SRC_N  = HOST_IN_JACKS + SB_TAPS };
typedef struct {
    INT32   last[2];              /* last guest frame (a rate above 48 kHz repeats it) */
    INT16   hb[64 * 2];           /* source frames read ahead */
    UINT32  hn, hi;
} sb_jack_t;

/* §rec-tap — a single-producer (audio worker) / single-consumer (the ADC, under the
 * SB16 lock) ring per internal source, read with the host jacks' rules (host/alsa.c):
 * a 30 ms cushion before taking any, trimmed back to it past 90 ms (the producer runs
 * on the host audio clock, the ADC on G), silence when dry.  Fed only while a
 * recording wants it; the first push after an idle spell tells the consumer to drop
 * what is left from the previous recording. */
#define TAP_FRAMES    8192u
#define TAP_CUSHION   (48000u * 30u / 1000u)
#define TAP_MAX_LAG   (48000u * 90u / 1000u)
#define TAP_IDLE_US   1500000ull
typedef struct {
    INT16   ring[TAP_FRAMES * 2];
    UINT32  w, r;                 /* frames, free-running: producer owns w, consumer r */
    int     reset;                /* producer → consumer: drop what is buffered */
    int     primed;               /* consumer */
    BOOLEAN feeding;              /* producer: pushed last time (idle → feeding = reset) */
} rec_tap_t;
static rec_tap_t g_tap[SB_TAPS];
static UINT64    g_tap_want_tsc;  /* last ADC pull (raw TSC) */
static UINT64    g_tap_trims, g_tap_unders;
static INT32     g_rec_peak_src[HOST_IN_JACKS + SB_TAPS], g_rec_peak_out;   /* diagnostic, per recording */
static UINT8     g_rec_peak_mix[6];   /* 3Dh 3Eh 3Fh 40h 36h 37h when the ADC peak was taken */

void sb16_rec_tap_push(int tap, const INT16 *lr, UINT32 frames)
{
    if (tap < 0 || tap >= SB_TAPS) return;
    rec_tap_t *t = &g_tap[tap];
    UINT64 w0 = __atomic_load_n(&g_tap_want_tsc, __ATOMIC_ACQUIRE);
    if (!w0 || !tsc_per_us || tsc_to_us(tsc_rdtsc() - w0) >= TAP_IDLE_US) {
        if (t->feeding && tap == SB_TAP_CD)   /* one line per recording (diagnostic) */
            serial_printf("[rec-tap] recording ended: trims %lu · dry %lu · peaks mic %d line %d cd %d fm %d → ADC %d (at 3D=%x 3E=%x 3F=%x 40=%x CD=%x/%x) · fmt bits %d ch %d · at end 3D=%x 3E=%x 3F=%x 40=%x CD=%x/%x FM=%x/%x mic=%x line=%x/%x\n",
                          g_tap_trims, g_tap_unders,
                          (INT64)g_rec_peak_src[0], (INT64)g_rec_peak_src[1], (INT64)g_rec_peak_src[2],
                          (INT64)g_rec_peak_src[3], (INT64)g_rec_peak_out,
                          (UINT64)g_rec_peak_mix[0], (UINT64)g_rec_peak_mix[1], (UINT64)g_rec_peak_mix[2],
                          (UINT64)g_rec_peak_mix[3], (UINT64)g_rec_peak_mix[4], (UINT64)g_rec_peak_mix[5],
                          (INT64)sb16.dma.bits, (INT64)sb16.dma.channels,
                          (UINT64)sb16.mix_reg[0x3D], (UINT64)sb16.mix_reg[0x3E],
                          (UINT64)sb16.mix_reg[0x3F], (UINT64)sb16.mix_reg[0x40],
                          (UINT64)sb16.mix_reg[0x36], (UINT64)sb16.mix_reg[0x37],
                          (UINT64)sb16.mix_reg[0x34], (UINT64)sb16.mix_reg[0x35],
                          (UINT64)sb16.mix_reg[0x3A], (UINT64)sb16.mix_reg[0x38], (UINT64)sb16.mix_reg[0x39]);
        if (t->feeding && tap == SB_TAP_CD) {
            for (int k = 0; k < HOST_IN_JACKS + SB_TAPS; k++) g_rec_peak_src[k] = 0;
            g_rec_peak_out = 0;
        }
        t->feeding = FALSE;
        return;
    }
    if (!t->feeding) {
        t->feeding = TRUE;
        __atomic_store_n(&t->reset, 1, __ATOMIC_RELEASE);
    }
    UINT32 w = t->w, rd = __atomic_load_n(&t->r, __ATOMIC_ACQUIRE);
    UINT32 room = TAP_FRAMES - (w - rd);
    UINT32 n = frames < room ? frames : room;
    for (UINT32 i = 0; i < n; i++) {
        UINT32 k = (w + i) % TAP_FRAMES;
        t->ring[k * 2]     = lr ? lr[i * 2]     : 0;
        t->ring[k * 2 + 1] = lr ? lr[i * 2 + 1] : 0;
    }
    __atomic_store_n(&t->w, w + n, __ATOMIC_RELEASE);
}

static UINT32 tap_read(int tap, INT16 *lr, UINT32 frames)
{
    rec_tap_t *t = &g_tap[tap];
    UINT32 w = __atomic_load_n(&t->w, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&t->reset, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&t->reset, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&t->r, w, __ATOMIC_RELEASE);
        t->primed = 0;
    }
    UINT32 avail = w - t->r;
    if (!t->primed) {
        if (avail < TAP_CUSHION) return 0;
        t->primed = 1;
    }
    if (avail > TAP_MAX_LAG) {
        __atomic_store_n(&t->r, t->r + (avail - TAP_CUSHION), __ATOMIC_RELEASE);
        avail = TAP_CUSHION;
        g_tap_trims++;
    }
    UINT32 n = frames < avail ? frames : avail, r = t->r;
    for (UINT32 i = 0; i < n; i++) {
        UINT32 k = (r + i) % TAP_FRAMES;
        lr[i * 2]     = t->ring[k * 2];
        lr[i * 2 + 1] = t->ring[k * 2 + 1];
    }
    __atomic_store_n(&t->r, r + n, __ATOMIC_RELEASE);
    if (n < frames) { t->primed = 0; g_tap_unders++; }
    return n;
}

/* §ct5880 — the on-board CT5880 records the CD input from the same tap when no Blaster is fitted
 * (the cable goes to the board's CD_IN).  One consumer at a time: machine.c gives the cables to one card. */
UINT32 sb16_rec_tap_take(int tap, INT16 *lr, UINT32 frames)
{
    if (tap < 0 || tap >= SB_TAPS) return 0;
    __atomic_store_n(&g_tap_want_tsc, tsc_rdtsc(), __ATOMIC_RELEASE);
    return tap_read(tap, lr, frames);
}

static struct {
    UINT32    rate, step, frac;   /* guest frame rate · 48k/rate in 16.16 · position */
    sb_jack_t jack[SRC_N];
    BOOLEAN   plugged[SRC_N];
    INT32     half_r;             /* stereo: the right half of the frame whose left went out */
    BOOLEAN   have_r;
    UINT64    dadc_t;             /* DSP 0x20 — G at the previous direct sample */
} g_in;
static UINT32 g_in_budget;        /* samples the running pull may still write */
static UINT32 g_in_bytes;         /* bytes handed to the 8237 (progress check) */

/* Does the input mixer route this jack to the ADC right now?  A jack whose switches
 * are off cannot be recorded, so its host device is not opened for it (recording
 * the CD must not light the host's microphone indicator). */
static BOOLEAN in_routed(int j)
{
    if (SB_IS_PRO) {
        UINT8 sel = (sb16.mix_reg[0x0C] >> 1) & 3;
        return j == SRC_LINE ? sel == 3 : (sel == 0 || sel == 2);
    }
    UINT8 sw = sb16.mix_reg[0x3D] | sb16.mix_reg[0x3E];
    return j == SRC_LINE ? (sw & 0x18) != 0 : (sw & 0x01) != 0;
}

/* The guest is recording: keep the devices of the plugged, routed jacks open (host side). */
static void in_want(void)
{
    for (int j = 0; j < HOST_IN_JACKS; j++)
        if (g_in.plugged[j] && in_routed(j)) host_audio_in_want(j);
    __atomic_store_n(&g_tap_want_tsc, tsc_rdtsc(), __ATOMIC_RELEASE);   /* §rec-tap */
}

static BOOLEAN in_host_frame(int j, INT32 out[2])
{
    sb_jack_t *jk = &g_in.jack[j];
    if (!g_in.plugged[j]) { out[0] = out[1] = 0; return FALSE; }
    if (jk->hi >= jk->hn) {
        jk->hn = j < HOST_IN_JACKS ? host_audio_in_read(j, jk->hb, 64)
                                   : tap_read(j - HOST_IN_JACKS, jk->hb, 64);
        jk->hi = 0;
        if (!jk->hn) { out[0] = out[1] = 0; return FALSE; }   /* nothing at the jack: silence */
    }
    out[0] = jk->hb[jk->hi * 2];
    out[1] = jk->hb[jk->hi * 2 + 1];
    jk->hi++;
    return TRUE;
}

/* One guest frame at each jack: the host frames its sample period covers, averaged. */
static void in_frame(INT32 lr[SRC_N][2])
{
    UINT32 rate = sb16_frame_rate();
    if (!rate) rate = 11025;
    if (rate != g_in.rate) {
        g_in.rate = rate;
        g_in.step = (UINT32)((UINT64)HOST_AUDIO_IN_RATE * 65536u / rate);
    }
    UINT32 acc = g_in.frac + g_in.step;
    UINT32 n = acc >> 16;
    g_in.frac = acc & 0xFFFF;
    for (int j = 0; j < SRC_N; j++) {
        sb_jack_t *jk = &g_in.jack[j];
        if (n && g_in.plugged[j]) {
            INT64 sl = 0, sr = 0;
            for (UINT32 i = 0; i < n; i++) {
                INT32 f[2];
                in_host_frame(j, f);
                sl += f[0]; sr += f[1];
            }
            jk->last[0] = (INT32)(sl / n);
            jk->last[1] = (INT32)(sr / n);
        }
        lr[j][0] = jk->last[0];
        lr[j][1] = jk->last[1];
    }
}

static INT32 in_clip(INT64 v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (INT32)v;
}

/* The jacks through the input mixer to the ADC (see above). */
/* A source's level through its 5-bit mixer volume (2 dB steps). */
static INT64 in_vol(INT32 s, UINT8 reg)
{
    return ((INT64)s * vol_2db_q16[(sb16.mix_reg[reg] >> 3) & 0x1F]) >> 16;
}

static void in_mix(INT32 jk[SRC_N][2], INT32 out[2])
{
    INT32 mic = (jk[SRC_MIC][0] + jk[SRC_MIC][1]) / 2;   /* a mic input is mono */
    if (SB_IS_PRO) {
        UINT8 sel = (sb16.mix_reg[0x0C] >> 1) & 3;
        int   src = sel == 3 ? SRC_LINE : sel == 1 ? SRC_CD : -1;
        if (src >= 0) { out[0] = jk[src][0]; out[1] = jk[src][1]; }
        else          out[0] = out[1] = mic;
        return;
    }
    INT64 m   = in_vol(mic, 0x3A);
    INT64 lnl = in_vol(jk[SRC_LINE][0], 0x38), lnr = in_vol(jk[SRC_LINE][1], 0x39);
    INT64 cdl = in_vol(jk[SRC_CD][0],   0x36), cdr = in_vol(jk[SRC_CD][1],   0x37);
    INT64 fml = in_vol(jk[SRC_FM][0],   0x34), fmr = in_vol(jk[SRC_FM][1],   0x35);
    for (int c = 0; c < 2; c++) {
        UINT8 sw = sb16.mix_reg[0x3D + c];   /* the same bit layout for both ADCs */
        INT64 v = ((sw & 0x01) ? m   : 0)
                + ((sw & 0x10) ? lnl : 0) + ((sw & 0x08) ? lnr : 0)
                + ((sw & 0x04) ? cdl : 0) + ((sw & 0x02) ? cdr : 0)
                + ((sw & 0x40) ? fml : 0) + ((sw & 0x20) ? fmr : 0);
        out[c] = in_clip(v << (sb16.mix_reg[0x3F + c] >> 6));
    }
}

/* The next sample the DSP hands the 8237.  Mono records the LEFT input only
 * («as the manual says», 86Box sb_poll_i); stereo alternates L, R. */
static INT32 in_next_sample(void)
{
    INT32 j[SRC_N][2], o[2];
    if (sb16.dma.channels == 2 && g_in.have_r) {
        g_in.have_r = FALSE;
        return g_in.half_r;
    }
    in_frame(j);
    in_mix(j, o);
    for (int k = 0; k < SRC_N; k++) {      /* diagnostic peaks (§rec-tap line) */
        INT32 a = j[k][0] < 0 ? -j[k][0] : j[k][0];
        if (a > g_rec_peak_src[k]) g_rec_peak_src[k] = a;
    }
    { INT32 a = o[0] < 0 ? -o[0] : o[0];
      if (a > g_rec_peak_out) {
          static const UINT8 r[6] = { 0x3D, 0x3E, 0x3F, 0x40, 0x36, 0x37 };
          g_rec_peak_out = a;
          for (int k = 0; k < 6; k++) g_rec_peak_mix[k] = sb16.mix_reg[r[k]];
      } }
    if (sb16.dma.channels == 2) {
        g_in.half_r = o[1];
        g_in.have_r = TRUE;
    }
    return o[0];
}

static UINT8 in_byte(INT32 s)
{
    return sb16.dma.is_signed ? (UINT8)(INT8)(s >> 8) : (UINT8)((s >> 8) + 128);
}

static UINT16 in_word(INT32 s)
{
    UINT16 w = (UINT16)(INT16)s;
    return sb16.dma.is_signed ? w : (UINT16)(w ^ 0x8000);
}

/* DSP 0x20 — one 8-bit sample of what is at the jacks NOW: each stream advances
 * by the guest time since the previous 0x20 (a gap over 100 ms starts afresh). */
static UINT8 in_direct_adc(void)
{
    in_want();
    UINT64 g  = guest_now();
    UINT64 us = (g_in.dadc_t && g > g_in.dadc_t) ? tsc_to_us(g - g_in.dadc_t) : 0;
    g_in.dadc_t = g;
    if (us > 100000u) us = 0;
    UINT32 n0 = (UINT32)(us * HOST_AUDIO_IN_RATE / 1000000u);
    INT32 f[SRC_N][2];
    for (int j = 0; j < SRC_N; j++) {
        sb_jack_t *jk = &g_in.jack[j];
        f[j][0] = jk->last[0]; f[j][1] = jk->last[1];
        for (UINT32 n = n0; n--; )
            if (!in_host_frame(j, f[j])) { f[j][0] = jk->last[0]; f[j][1] = jk->last[1]; break; }
        jk->last[0] = f[j][0]; jk->last[1] = f[j][1];
    }
    INT32 o[2];
    in_mix(f, o);
    return (UINT8)((o[0] >> 8) + 128);
}

/* ================================================================== */
/* DMA                                                                 */
/* ================================================================== */

/* DBG_CLASSES=SB: log the sb16.dma.count (DSP block) vs 8237 channel
 * (transfer addr/count/mask) relationship at the points where the two
 * independent counters can diverge — the suspected "permanent noise"
 * mechanism: the SB block ends while the 8237 channel is left mid-transfer
 * and unmasked, so the next stream renders from a stale guest address.
 * Logs only anomalies (not every call) to stay low-noise. */
static int sb16_desync_trace(void)
{
    /* Opt-in with the SB class.  Default-OFF again now that the cluster-B
     * per-device locks (dma_mtx/sb16_mtx) serialize the BSP↔audio-worker 8237
     * access — the stale-channel READ is no longer race-torn.  The STALE flag
     * still fires on a *legitimate* cur!=base (e.g. Second Reality streams tiny
     * DSP blocks over a larger 8237 count, so the channel is mid-transfer at the
     * next start) which is not a bug, so leaving it on just produces noise. */
    return debug_class_is_on(DBG_CLS_SB16);
}

UINT8 sb16_active_dma_channel(void)
{
    return (sb16.dma.bits == 16 && sb16.dma16 != SB16_DMA16_NONE) ? sb16.dma16 : sb16.dma8;
}

static void sb16_raise_src(UINT8 src);

/* §g-clock — re-anchor the guest-time pull: «now» owes nothing yet. */
static void sb16_pace_anchor(void)
{
    g_pace_t0 = guest_now();
    g_pace_pulled = 0;
}

/* §fifo-resume — a start that CONTINUES the stream (single-cycle streamers re-issue the
 * DSP start every block) keeps the anchor: the DSP FIFO is already as full as the time
 * since the last pull left it.  Only what played out during the gap is refilled; the gap
 * itself is not owed.  Re-anchoring here took a fresh START_FIFO lead on every block —
 * 16 extra samples per restart, so the block IRQs ran early (Prehistorik 2, ~54 ms
 * blocks at 8.5 kHz: +3.5 %) and the mixer saturated its trim and dropped 60 ms chunks. */
static void sb16_pace_resume(void)
{
    UINT64 g = guest_now();
    if (!sb16.dma.sample_rate || !tsc_per_us || g < g_pace_t0) {
        sb16_pace_anchor();
        return;
    }
    UINT64 played = tsc_to_us(g - g_pace_t0) * sb16_samples_per_sec() / 1000000ull;
    if (g_pace_pulled < played)
        g_pace_pulled = played;            /* the FIFO ran empty in the gap: refill, no debt */
}

/* §audio-in — the ADC's half of §g-clock: write to the 8237 what the DSP has sampled
 * by G.  A channel that takes nothing (masked, not programmed) loses those samples —
 * an overrun, as on the card; the position still follows G. */
static void sb16_advance_in(UINT64 us)
{
    UINT64 due = us * sb16_samples_per_sec() / 1000000ull;
    if (due <= g_pace_pulled)
        return;
    in_want();
    UINT64 want = due - g_pace_pulled;
    UINT64 most = (UINT64)sb16_samples_per_sec() * 2u;    /* a host stall over 2 s: the rest is lost */
    if (want > most) want = most;
    g_in_budget = (UINT32)want;
    UINT8 dch = sb16_active_dma_channel();
    g_pull_ctx = TRUE;
    while (sb16.dma.active && g_in_budget) {
        UINT32 before = g_in_bytes;
        dma_set_drq(dch, TRUE);
        if (g_in_bytes == before)
            break;
    }
    g_pull_ctx = FALSE;
    g_in_budget = 0;
    if (g_pace_pulled < due)
        g_pace_pulled = due;
}

/* §g-clock — take from the 8237 what the DSP has taken by G, or end a 0x80 pause that is
 * over.  Caller holds the global lock.  The only place that pulls. */
static void sb16_advance(void)
{
    if (!sb16.dma.sample_rate || !tsc_per_us)
        return;
    UINT64 g = guest_now();
    if (g < g_pace_t0)                     /* a published G older than the vCPU's anchor */
        return;
    UINT64 us = tsc_to_us(g - g_pace_t0);

    if (sb16.silence >= 0) {               /* DSP 0x80: (length+1) sample times, then the 8-bit IRQ */
        UINT64 due = us * sb16.dma.sample_rate / 1000000ull;
        if (due > g_pace_pulled) {
            UINT64 take = due - g_pace_pulled;
            g_pace_pulled = due;
            if ((INT64)take > sb16.silence) {
                sb16.silence = -1;
                sb16_raise_src(0x01);
                devlog_rec(DEVLOG_SB16, SB16EV_IRQ, sb16.irq, 0);
                sb16_pace_anchor();        /* a running transfer resumes from here */
            } else {
                sb16.silence -= (INT32)take;
            }
        }
        return;
    }
    if (!(sb16.dma.active || sb16.dma.coast))
        return;
    if (!sb16.dma.is_output) {
        sb16_advance_in(us);
        return;
    }

    UINT32 ch  = sb16.dma.channels ? sb16.dma.channels : 1u;
    UINT64 due = us * sb16_samples_per_sec() / 1000000ull + START_FIFO_SAMPLES;
    if (due <= g_pace_pulled)
        return;
    UINT64 want = due - g_pace_pulled;

    /* Overflow: the mixer stalled.  The guest position moves on regardless — the
     * oldest staged samples go (whole frames), never the 8237's. */
    if (want > PCM_BUF_SIZE - sb16.pcm_buf_len) {
        UINT64 drop = want - (PCM_BUF_SIZE - sb16.pcm_buf_len);
        drop = (drop + ch - 1) / ch * ch;
        if (drop > sb16.pcm_buf_len) drop = sb16.pcm_buf_len - sb16.pcm_buf_len % ch;
        if (drop) {
            UINT32 keep = sb16.pcm_buf_len - (UINT32)drop;
            for (UINT32 i = 0; i < keep; i++)
                sb16.pcm_buf[i] = sb16.pcm_buf[drop + i];
            sb16.pcm_buf_len = keep;
            g_pcm_drops++;
        }
    }
    UINT64 cap = sb16.pcm_buf_len + want;
    if (cap > PCM_BUF_SIZE) cap = PCM_BUF_SIZE;

    UINT8  dch   = sb16_active_dma_channel();
    UINT32 guard = 0;
    g_pull_ctx = TRUE; g_pull_cap = (UINT32)cap;
    while ((sb16.dma.active || sb16.dma.coast) && sb16.pcm_buf_len < cap && guard < PCM_BUF_SIZE) {
        UINT32 prev = sb16.pcm_buf_len;
        dma_set_drq(dch, TRUE);
        if (sb16.pcm_buf_len == prev) {
            sb16.dma.coast = FALSE;        /* channel dry: nothing to coast on */
            break;
        }
        guard++;
    }
    g_pull_cap = PCM_BUF_SIZE; g_pull_ctx = FALSE;
    /* A channel that gave nothing (masked, not yet programmed) does not leave a debt
     * to be paid in one burst on unmask: the DSP just did not get its bytes (86Box:
     * a failed sample-clock read moves nothing). */
    if (sb16.pcm_buf_len < cap && g_pace_pulled < due)
        g_pace_pulled = due;
}

static void sb16_stream_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    lock_t lk;
    lock_acquire(&lk);
    sb16_advance();
    BOOLEAN live = sb16.silence >= 0 || sb16.dma.active || sb16.dma.coast;   /* DAC or ADC */
    lock_release(&lk);
    if (!live && g_stream_timer >= 0) {    /* nothing to pace: off the wheel (re-armed by the next start) */
        timer_unregister(g_stream_timer);
        g_stream_timer = -1;
    }
}

/* §g-clock — pace a stream (or pause) that just became live.  vCPU-side callers only. */
/* ★§win-spin-late (12-30) — this tick being 1–3 ms late only delays a block's end IRQ: the position is counted from G, a count
 * read and the mixer catch it up by themselves, and the mixer keeps PCM_CUSHION_US.  But on Windows its 1 ms period made the
 * timer wheel spin a host core at TIME_CRITICAL for as long as anything played (HV · HYBRID; JIT_ONLY fires its guest timers on
 * the vCPU), and on a 4-core PC the Voodoo's threads were left two cores: Win98 Test Drive 6 at the start line 18.7 new pictures/s
 * ↔ JIT_ONLY 26.  Blocks shorter than STREAM_SPIN_US keep the exact edge (two ends could merge).  SB16_SPIN=1 = as before. */
#define STREAM_SPIN_US    8000u
static void sb16_stream_arm(void)
{
    static int always = -1;
    if (always < 0) { const char *e = getenv("SB16_SPIN"); always = e && e[0] == '1'; }
    if (g_stream_timer < 0)
        g_stream_timer = timer_register_bsp(sb16_stream_fire, NULL, STREAM_TICK_US);
    const UINT32 sps = sb16_samples_per_sec();
    timer_set_nospin(g_stream_timer, !always && sb16.dma.active && sps
                     && ((UINT64)sb16.dma.block_length + 1u) * 1000000ull / sps >= STREAM_SPIN_US);
}

/* §dma-pace — the guest is about to read where `channel` is: bring the DSP up to
 * G first.  dma.c calls this outside dma_mtx. */
static void sb16_dma_progress(UINT8 channel)
{
    lock_t lk;
    lock_acquire(&lk);
    if (channel == sb16_active_dma_channel())
        sb16_advance();
    lock_release(&lk);
}

/* §blk-end — a short single-cycle output block ends on the guest's sample clock.
 * Without a guest-time deadline its end (and the block IRQ) waits for the audio
 * worker's next pull — up to a 4 ms tick — or for a guest read of the 8237 count
 * (§dma-pace above).  A driver that starts a 1-byte block and polls a MEMORY flag
 * its ISR sets reads neither: CT-VOICE.DRV v1.x (1989-90, Prehistorik) gives up
 * after `mov cx,2000h / loop` — ~100 µs at PII-300 — and reports «Sound Blaster
 * not detected»; 86Box, one byte per sample clock, IRQs at 156 µs (6410 Hz) and
 * passes.  So a block that fits the staging buffer arms a one-shot at its end
 * that catches the DSP up exactly as a count read would.  Longer blocks keep the
 * worker's pacing (the buffer could not take them to the end anyway). */
#define BLKEND_MAX_SAMPLES 128u   /* was PCM_BUF_SIZE / 2 at 256 — kept when the staging buffer grew */
static int g_blkend_timer = -1;

static void sb16_blkend_fire(void *arg, UINT64 sched)
{
    (void)sched;
    if (g_blkend_timer >= 0) {           /* one-shot: off the wheel first (mpu401.c) */
        timer_unregister(g_blkend_timer);
        g_blkend_timer = -1;
    }
    if ((UINT32)(UINTN)arg == sb16_n_dmastart)   /* still the block that armed it */
        sb16_dma_progress(sb16_active_dma_channel());
}

static void sb16_blkend_arm(void)
{
    if (g_blkend_timer >= 0) {
        timer_unregister(g_blkend_timer);
        g_blkend_timer = -1;
    }
    if (sb16.dma.mode != 1 || !sb16.dma.sample_rate ||
        sb16.dma.block_length >= BLKEND_MAX_SAMPLES)
        return;
    UINT64 us = ((UINT64)sb16.dma.block_length + 1u) *
                (SB_IS_PRO || !sb16.dma.channels ? 1u : sb16.dma.channels) * 1000000ull
              / sb16.dma.sample_rate;
    g_blkend_timer = timer_register_bsp(sb16_blkend_fire, (void *)(UINTN)sb16_n_dmastart,
                                        us ? us : 1u);
}

/* Mixer 0x83 gates which sources may drive the IRQ line.  The STATUS bit in
 * 0x82 latches either way — a masked source is still visible to a driver that
 * polls the status register, it just does not raise IRQ (same split 86Box makes
 * in sb_update_status: sb_irqN is assigned unconditionally, irq_update is not). */
static BOOLEAN irq_source_enabled(UINT8 status_bit)
{
    return (sb16.mix_reg[0x83] & status_bit) != 0;
}

/*
 * The MPU-401 block's interrupt request, arriving from mpu401.c.
 * 86Box sb_update_status(dsp, bit = 2, set).
 *
 * ★A DMA interrupt already pending WINS: 86Box returns early when sb_irq8 or
 * sb_irq16 is set, so an MPU request raised while a block-completion IRQ is
 * still unacknowledged is dropped entirely — not queued behind it, not
 * latched in 0x82.  Reproduced rather than improved: the card has one line
 * and one status register, and a driver that has not yet acked its DMA IRQ
 * is not in a position to service MIDI either.
 */
void sb16_mpu_irq_update(BOOLEAN set)
{
    lock_t lk;
    lock_acquire(&lk);

    if (sb16.mix_reg[0x82] & 0x03) {
        lock_release(&lk);
        return;
    }

    if (set) {
        sb16.mix_reg[0x82] |= 0x04;
        /* Latch always, drive the line only when unmasked — the same split
         * dsp_dma_done() makes for the DMA sources. */
        if (irq_source_enabled(0x04)) {
            sb16.irq_pending = TRUE;
            gsi_spark(sb16.irq);
            sb16_n_irq++;
        }
    } else {
        sb16.mix_reg[0x82] &= ~0x04;
        if (sb16.irq_pending && (sb16.mix_reg[0x82] & 0x07) == 0) {
            sb16.irq_pending = FALSE;
            gsi_lower(sb16.irq);
        }
    }

    lock_release(&lk);
}

/* Latch an interrupt source in 82h (bit 0 = 8-bit, 1 = 16-bit) and raise the
 * line if 83h lets it. */
static void sb16_raise_src(UINT8 src)
{
    sb16.mix_reg[0x82] |= src;
    sb16.irq_pending = TRUE;
    if (irq_source_enabled(src))
        gsi_spark(sb16.irq);  /* queue-driven — latch unconditionally (see dsp_dma_done) */
    sb16_n_irq++;
}

static void dsp_dma_done(void)
{
    /* Set IRQ status bits */
    UINT8 src = (sb16.dma.bits == 8) ? 0x01 : 0x02;
    sb16.mix_reg[0x82] |= src;

    sb16.irq_pending = TRUE;
    /* QUEUE-DRIVEN source: each block-completion IRQ is a distinct event the
     * guest must service (it refills the just-played half), so it must latch
     * unconditionally — pic_spark_irq, like the kbd/FDC/ATA queues.  pic_raise_irq
     * (the held-line, line_level edge-gated path) DROPPED a block IRQ raised while
     * a previous one was still in-service: the line stayed high so no 0->1 edge
     * set IRR, the guest stopped getting IRQ5, the DMA buffer was never refilled,
     * and the same buffer looped forever (the permanent cut+repeat sound bug,
     * triggered by two block-IRQs close together). */
    if (irq_source_enabled(src))
        gsi_spark(sb16.irq);
    sb16_n_irq++;
    sb16_selfcheck_note();
    devlog_rec(DEVLOG_SB16, SB16EV_IRQ, sb16.irq, sb16.dma.count);
    /* vcpu_run's pre-VMRUN try_irq_dispatch handles injection — and this
     * function can run on AP (audio_tick is non-BSP), where direct VMCS
     * access would fault. */

    if (sb16.dma.mode == 2) {
        /* Auto-init: reload from the DSP block transfer size, not from the
         * length the last block happened to run with (86Box reloads both
         * sb_N_length and sb_N_origlength from sb_N_autolen). */
        sb16.dma.count = sb16.dma.block_length = sb16.autolen;
    } else {
        /* Single-cycle: stop */
        sb16.dma.mode = 0;
        sb16.dma.active = FALSE;
    }
}

/*
 * After one sample entered pcm_buf: charge it to the DSP block and run the block
 * end.  Returns FALSE when the pull must stop here.  Shared by the 8-bit, the
 * 16-bit and the translated-16-bit callbacks — the block accounting is the DSP's,
 * not the channel's.
 */
static BOOLEAN sb16_sample_taken(void)
{
    g_pace_pulled++;                       /* §dma-pace */
    if (sb16.dma.coast) {
        UINT32 cap = (UINT32)sb16.dma.block_length + 1u;
        if (cap > COAST_MAX_SAMPLES) cap = COAST_MAX_SAMPLES;
        if (++sb16.dma.coast_pulled >= cap) {
            sb16.dma.coast = FALSE;      /* guest never re-armed: stop here */
            return FALSE;
        }
    } else if (sb16.dma.count == 0) {
        dsp_dma_done();
        if (!sb16.dma.active) {
            /* §coast — only a real STREAMING block coasts.  A block longer
             * than the coast window is one the guest re-arms every cycle
             * (music), so keep the tick fed across the 50-100 us re-arm
             * gap.  A tiny single-cycle block (SB card DETECTION plays
             * 5-sample blocks with an autoinit 8237) must NOT — coasting
             * would loop that 5-byte buffer 50x into a loud rail-hitting
             * note the guest never meant to play, so stop the pull here
             * exactly as the pre-coast code did (break on block end). */
            if (sb16.dma.is_output && sb16.dma.block_length >= COAST_MIN_BLOCK) {   /* the ADC just stops */
                sb16.dma.coast = TRUE;
                sb16.dma.coast_pulled = 0;
            } else {
                return FALSE;
            }
        }
    } else {
        sb16.dma.count--;
    }
    return TRUE;
}

static INT16 sb16_word_sample(UINT16 w)
{
    return sb16.dma.is_signed ? (INT16)w : (INT16)(w ^ 0x8000);
}

/*
 * DMA read callback (8-bit): DMA controller read guest memory → SB16.
 * Used for DAC playback — and for 16-bit playback when mixer 0x81 names no
 * 16-bit channel (§dma16-translate: little-endian byte pairs).
 */
/* DSP 0xE2 — Creative's identification / protection (86Box snd_sb_dsp.c, table
 * and accumulator verbatim).  Each argument bit adds or subtracts a weight from a
 * running byte that a reset sets to 0xAA, and the result is WRITTEN TO MEMORY by
 * an 8237 write cycle on the 8-bit channel.  CT-VOICE.DRV v1.x uses it to
 * un-scramble its own dispatch table: entry 6 (voice output) ships as 0x6B06,
 * the driver programs ch1 at that entry and sends E2 06 / E2 6B, and a real card
 * writes back 3A 08 = 0x083A.  Without it the first sound jumped to cs:6B06
 * (Prehistorik froze on the first jump: garbage-exec, #UD).  If the channel
 * takes no write the byte goes to the read queue instead (86Box: undocumented,
 * the NT 3.1 SB Pro driver relies on it). */
static const INT16 sb_e2_table[4][9] = {
    {  0x01, -0x02, -0x04,  0x08, -0x10,  0x20,  0x40, -0x80, -106 },
    { -0x01,  0x02, -0x04,  0x08,  0x10, -0x20,  0x40, -0x80,  165 },
    { -0x01,  0x02,  0x04, -0x08,  0x10, -0x20, -0x40,  0x80, -151 },
    {  0x01, -0x02,  0x04, -0x08, -0x10,  0x20, -0x40,  0x80,   90 }
};

static UINT16 sb16_dma_write8(UINT8 *buf, UINT16 maxlen)
{
    if (maxlen == 0)
        return 0;
    if (sb16.e2_pending) {
        buf[0] = sb16.e2_value;
        sb16.e2_pending = FALSE;
        return 1;
    }
    /* §audio-in — the ADC's 8237 write cycles (8-bit, and 16-bit translated
     * over the 8-bit channel: low byte first, §dma16-translate). */
    if (!sb16.dma.active || sb16.dma.is_output || !g_pull_ctx)
        return 0;
    UINT16 n = 0;
    if (sb16.dma.bits == 16) {
        while (n < maxlen) {
            if (!g_xl_have) {
                if (!g_in_budget) break;
                UINT16 w = in_word(in_next_sample());
                buf[n++] = (UINT8)w;
                g_xl_lo = (UINT8)(w >> 8); g_xl_have = TRUE;   /* the high byte goes next */
                continue;
            }
            buf[n++] = g_xl_lo; g_xl_have = FALSE;
            g_in_budget--;
            if (!sb16_sample_taken()) break;
        }
    } else {
        while (n < maxlen && g_in_budget) {
            buf[n++] = in_byte(in_next_sample());
            g_in_budget--;
            if (!sb16_sample_taken()) break;
        }
    }
    g_in_bytes += n;
    return n;
}

static void dsp_e2(UINT8 arg)
{
    const INT16 *w = sb_e2_table[sb16.e2_count & 3];
    INT32 v = sb16.e2_value;
    for (UINT32 c = 0; c < 8; c++)
        if (arg & (1u << c))
            v += w[c];
    sb16.e2_value = (UINT8)(v + w[8]);
    sb16.e2_count++;

    sb16.e2_pending = TRUE;
    if (g_dma8_on != 0xFF)
        dma_set_drq(g_dma8_on, TRUE);    /* serviced now when unmasked and a write */
    if (sb16.e2_pending) {               /* the channel took nothing */
        sb16.e2_pending = FALSE;
        if (g_dma8_on != 0xFF)
            dma_set_drq(g_dma8_on, FALSE);   /* no request left latched under a mask */
        fifo_put(&sb16.dsp_out, sb16.e2_value);
    }
}

static UINT16 sb16_dma_read8(UINT8 *buf, UINT16 maxlen)
{
    if (!(sb16.dma.active || sb16.dma.coast) || !sb16.dma.is_output || !g_pull_ctx)
        return 0;

    UINT16 transferred = 0;
    if (sb16.dma.bits == 16) {
        for (UINT16 i = 0; i < maxlen; i++) {
            if (!g_xl_have) {
                if (sb16.pcm_buf_len >= g_pull_cap)
                    break;
                g_xl_lo = buf[i]; g_xl_have = TRUE;
                transferred++;
                continue;
            }
            g_xl_have = FALSE;
            sb16.pcm_buf[sb16.pcm_buf_len++] = sb16_word_sample((UINT16)(g_xl_lo | (buf[i] << 8)));
            transferred++;
            if (!sb16_sample_taken())
                break;
        }
        return transferred;
    }

    for (UINT16 i = 0; i < maxlen; i++) {
        if (sb16.pcm_buf_len >= g_pull_cap)
            break;

        /* 8-bit → INT16 with -32768 boundary fix.
         *
         * Standard (u8 - 128) << 8 maps u8=0 → -32768 = INT16 min,
         * the lower wall.  Downstream resample interpolation can then
         * round below -32768 and wrap (or trip the clip16 saturator
         * in audio.c — measured as 36% clip ratio in S32).
         *
         * Computing in INT32 and clipping to [-32767, +32767] keeps
         * one LSB of headroom from the negative wall; +32767 stays
         * reachable from u8=255 unchanged.  Inaudible amplitude
         * change, but removes the boundary-driven clipping artifact
         * downstream. */
        INT32 scaled;
        if (sb16.dma.is_signed)
            scaled = (INT32)(INT8)buf[i] << 8;
        else
            scaled = ((INT32)buf[i] - 128) << 8;
        if (scaled < -32767) scaled = -32767;
        INT16 sample = (INT16)scaled;

        sb16.pcm_buf[sb16.pcm_buf_len++] = sample;
        transferred++;
        if (!sb16_sample_taken())
            break;
    }
    return transferred;
}

/*
 * DMA read callback (16-bit): DMA controller read guest memory → SB16.
 */
static UINT16 sb16_dma_read16(UINT16 *buf, UINT16 maxwords)
{
    if (!(sb16.dma.active || sb16.dma.coast) || !sb16.dma.is_output || !g_pull_ctx)
        return 0;

    UINT16 transferred = 0;
    for (UINT16 i = 0; i < maxwords; i++) {
        if (sb16.pcm_buf_len >= g_pull_cap)
            break;
        sb16.pcm_buf[sb16.pcm_buf_len++] = sb16_word_sample(buf[i]);
        transferred += 2;  /* return bytes, not words */
        if (!sb16_sample_taken())
            break;
    }
    return transferred;
}

/*
 * DMA write callback (16-bit): SB16 ADC → DMA controller → guest memory (§audio-in).
 */
static UINT16 sb16_dma_write16(UINT16 *buf, UINT16 maxwords)
{
    if (!sb16.dma.active || sb16.dma.is_output || !g_pull_ctx)
        return 0;
    UINT16 n = 0;
    while (n < maxwords && g_in_budget) {
        buf[n++] = in_word(in_next_sample());
        g_in_budget--;
        if (!sb16_sample_taken())
            break;
    }
    g_in_bytes += (UINT32)n * 2u;
    return (UINT16)(n * 2u);   /* bytes, as the read side */
}
/* ================================================================== */
/* DSP command processing                                              */
/* ================================================================== */

/*
 * Start a DMA transfer.
 * command: 0xB?=16-bit, 0xC?=8-bit.  Bochs semantic (sb16.cc:1245):
 *   output = 1 - ((cmd >> 3) & 1)   — bit3=0 means OUTPUT (playback)
 *                                    — bit3=1 means INPUT (record).
 * Comment in early header said the opposite; the callers (case 0x14
 * → 0xC0 for playback, case 0x24 → 0xC8 for ADC) make it clear which
 * polarity is real.
 * mode: [5]=stereo, [4]=signed
 * length: block length in samples - 1
 */
/* format is the ledger; channels/is_signed are its decode.  Keeping the raw byte
 * matters for the snapshot (86Box stores sb_N_format) and for the ADPCM codes,
 * which have no bit in the two decoded fields. */
static void sb16_dma_set_format(UINT8 format)
{
    sb16.dma.format    = format;
    sb16.dma.channels  = SB_IS_PRO ? (sbpro_stereo() ? 2 : 1) : ((format >> 5) & 1) + 1;
    sb16.dma.is_signed = (format >> 4) & 1;
}

static void dsp_start_dma(UINT8 command, UINT8 mode, UINT16 length)
{
    /* §restart-keep — is this start a CONTINUATION of the stream already
     * staged in pcm_buf?  Same width, same format byte, same direction, same
     * rate: then the bytes we already pulled from the 8237 are the next bytes
     * of this very stream and must not be thrown away (below). */
    UINT16  prev_block = sb16.dma.block_length;
    UINT8   new_bits = (command & 0xF0) == 0xB0 ? 16 : 8;
    BOOLEAN new_out  = !((command >> 3) & 1);
    BOOLEAN continues = sb16.dma.bits == new_bits && sb16.dma.format == mode &&
                        sb16.dma.is_output == new_out && sb16.dma.sample_rate != 0 &&
                        sb16.resamp.in_rate == sb16_frame_rate();

    sb16.dma.bits = new_bits;
    if (!continues) g_xl_have = FALSE;        /* §dma16-translate: no half sample carries over */
    sb16.dma.is_output = new_out;
    sb16.dma.mode = ((command >> 2) & 1) ? 2 : 1;  /* auto-init or single */
    sb16_dma_set_format(mode);
    sb16.dma.block_length = length;
    sb16.dma.count = length;
    /* §coast — samples pulled past the previous block end are the head of
     * THIS block (the 8237 is already past them), so the new block's end
     * comes that much sooner; charging them keeps the IRQ on the true
     * 8237 boundary. */
    if (continues && sb16.dma.coast_pulled)
        sb16.dma.count = (sb16.dma.coast_pulled < length)
                       ? (UINT16)(length - sb16.dma.coast_pulled) : 0;
    sb16.dma.coast = FALSE;
    sb16.dma.coast_pulled = 0;
    sb16.dma.active = TRUE;
    BOOLEAN was_paused = sb16.silence >= 0;
    sb16.silence = -1;                    /* a start ends a 0x80 pause (86Box sb_start_dma) */
    if (continues && !was_paused)
        sb16_pace_resume();               /* §fifo-resume */
    else
        sb16_pace_anchor();               /* §g-clock */
    sb16_n_dmastart++;
    devlog_rec(DEVLOG_SB16, SB16EV_START, sb16.dma.mode, length);

    /* If no sample rate set yet, use default */
    if (sb16.dma.sample_rate == 0)
        sb16.dma.sample_rate = 11025;
    if (!continues) hist_ev(HIST_SOUND, 1, (UINT32)sb16.dma.sample_rate | (UINT32)new_bits << 20 | (sb16.dma.channels == 2 ? 1u << 26 : 0u) | (new_out ? 0u : 1u << 27), 0, 0);
    sb16_blkend_arm();                    /* §blk-end */
    sb16_stream_arm();                    /* §g-clock */

    /* §restart-keep — the staging buffer survives a start that merely
     * continues the stream.
     *
     * Streamers that use SINGLE-CYCLE blocks re-issue the DSP start on every
     * block IRQ (Second Reality/STMIK: 0x91, 65001 samples, every 1.625 s).
     * Our pull loop prefetches up to PCM_BUF_SIZE samples ahead of playback,
     * so at the block end pcm_buf holds 35-74 samples that the 8237 has
     * already handed over (its current address is past them — the guest
     * sees them as transferred).  Zeroing pcm_buf here lost exactly those
     * samples on every restart: a ~1.5 ms skip, one click per block
     * (measured: the ALSA tee fell 50-83 output frames behind a continuous
     * resample of the DMA byte stream at each block boundary).  Resetting
     * the resampler (prev=0, frac=0) added a zero-ramp on top.  86Box has
     * no staging at all (pollsb takes one byte per sample clock), so it
     * cannot lose anything here; keeping what we prefetched is the closest
     * we can get with a prefetching pull.
     *
     * A start that changes width/format/direction/rate IS a fresh stream —
     * the staged bytes are in the old format — so that case still discards. */
    /* ★Pro stereo: a byte left without its partner normally IS the first half of the next
     * block's first frame — the byte stream runs on across restarts.  Second Reality/STMIK
     * re-arms 65001-byte (odd) blocks; dropping the byte here (86Box sb_start_dma resets
     * its L/R toggle the same way) swapped the channels every 1.625 s.  Only the guide's
     * «one silent byte» is forgotten (DOSBox Staging: first_transfer && samples == 1). */
    if (continues && sbpro_stereo() && prev_block == 0 && (sb16.pcm_buf_len & 1u))
        sb16.pcm_buf_len--;
    if (!new_out)
        g_in.have_r = FALSE;              /* §audio-in — every input start begins a frame on the left
                                           * (a half frame left by the previous transfer must not
                                           * shift this one's L/R: measured R[i] = L[i+1]) */
    if (!continues) {
        resample_set_rate(&sb16.resamp, sb16_frame_rate(), AUDIO_RATE);
        sb16.pcm_buf_len = 0;
        sb16.dma_frac    = 0;
        g_primed         = FALSE;        /* §g-clock — a fresh stream builds its cushion first */
    }

    /* Flight recorder: log every DMA start with the 8237 channel snapshot, so a
     * repro session captures the exact "two sounds close together" sequence that
     * precedes the permanent noise.  STALE = the channel is mid-transfer at
     * start (current != base) — a previous stream left it un-reprogrammed, so
     * this one renders from a stale guest address (the leading hypothesis). */
    if (sb16_desync_trace()) {
        dma_chan_snapshot_t d;
        dma_channel_snapshot(sb16_active_dma_channel(), &d);
        BOOLEAN stale = d.used && sb16.dma.is_output &&
                        (d.current_address != d.base_address ||
                         d.current_count != d.base_count);
        /* Only log the anomaly (STALE 8237 channel).  Every-start logging was
         * confirmed clean (cur==base, masked=0) for this workload, so the
         * per-sound spam is dropped — a STALE line now stands out if it ever
         * happens. */
        if (stale)
            serial_printf("[sb16-dma] start ch%d %d-bit %dch %s rate=%d blk=%x | "
                          "8237 cur_addr=%x base_addr=%x cur_cnt=%x base_cnt=%x "
                          "masked=%d  <<< STALE\n",
                          (INT64)sb16_active_dma_channel(), (INT64)sb16.dma.bits,
                          (INT64)sb16.dma.channels,
                          sb16.dma.mode == 2 ? "auto" : "single",
                          (INT64)sb16.dma.sample_rate, (INT64)sb16.dma.block_length,
                          (INT64)d.current_address, (INT64)d.base_address,
                          (INT64)d.current_count, (INT64)d.base_count,
                          (INT64)d.masked);
    }

    debug_printf(DBG_CLS_SB16, "DMA start: %d-bit %d Hz %s%s\n",
                 (INT64)sb16.dma.bits,
                 (INT64)sb16.dma.sample_rate,
                 sb16.dma.channels == 2 ? "stereo" : "mono",
                 sb16.dma.mode == 2 ? " auto-init" : " single");
}

void sb16_debug_snap(UINT32 out[8])
{
    out[0] = sb16_n_cmd;      out[1] = sb16_n_dmastart;
    out[2] = sb16_n_irq;      out[3] = sb16_n_ack;
    out[4] = sb16.dma.mode;   out[5] = sb16.dma.active ? 1u : 0u;
    out[6] = sb16.dma.count;  out[7] = sb16.dma.sample_rate;
}

/* DSP 3.xx: commands that only exist from 4.xx do nothing (their argument bytes are
 * still taken — 86Box sb_commands is one table).  TRUE = handled here. */
static BOOLEAN sbpro_dsp_cmd(UINT8 cmd)
{
    switch (cmd) {
    case 0x01: fifo_put(&sb16.dsp_out, 0); return TRUE;    /* 86Box sb_write: any model */
    case 0x03: case 0x04: case 0x05: case 0x08: case 0x0E: case 0x0F:
    case 0x41: case 0x42:
    case 0xD5: case 0xD6: case 0xD9:
    case 0xE3: case 0xF9: case 0xFA:
        return TRUE;
    case 0xF8: fifo_put(&sb16.dsp_out, 0); return TRUE;
    default:
        return cmd >= 0xB0 && cmd <= 0xCF;
    }
}

static void dsp_exec_cmd(void)
{
    UINT8 cmd = sb16.dsp_cmd.cmd;
    UINT8 *a = sb16.dsp_cmd.args;

    sb16_n_cmd++;
    /* SB: one line per DSP command.  A Win3.1 wave driver issues only a
     * handful per playback (rate, start, pause/continue), so this is a timeline,
     * not a flood — it says whether playback stopped because the GUEST paused it
     * or because our DMA engine dropped it. */
    debug_printf(DBG_CLS_SB16, "[SB16] t=%d cmd=%02x args=%02x %02x %02x | mode=%d active=%d count=%d rate=%d\n",
                 (UINT64)pic_debug_tick(), (UINT64)cmd, (UINT64)a[0], (UINT64)a[1], (UINT64)a[2],
                 (UINT64)sb16.dma.mode, (UINT64)(sb16.dma.active ? 1 : 0),
                 (UINT64)sb16.dma.count, (UINT64)sb16.dma.sample_rate);
    devlog_rec(DEVLOG_SB16, SB16EV_CMD, cmd,
               (UINT32)a[0] | ((UINT32)a[1] << 8) | ((UINT32)a[2] << 16));
    /* The DSP firmware keeps the command it is running at 8051 RAM 0x20 and the
     * one before it at 0x30 (dosbox-x #1044); 0xF9 is how a driver reads them. */
    sb16.ram8051[0x20] = cmd;
    if (SB_IS_PRO && sbpro_dsp_cmd(cmd))
        return;
    switch (cmd) {

    /* ---- ASP / CSP ----
     * No chip on this card.  86Box reports one (0x08 → 0x18, 0x83 a window onto
     * ASP RAM) but runs no microcode — a chip that is advertised but cannot
     * work: the SB16 installer then adds CSP.SYS to CONFIG.SYS (it does that
     * only "for cards that come with the ASP chip", its README says), and
     * CSP.SYS fails CSPSYS1006 on every boot.  We answer as an
     * SB16 with no ASP does instead (dosbox-x sblaster.cpp, enable_asp=false:
     * "what a SB16 ViBRA PnP card with no ASP returns"): 0x08 → 0xFF, 0x0E
     * ignored, so the 0x83 write/read-back probe (Linux sb16_csp.c) fails as
     * well.  0x0F still answers — the Win98 SB16 driver waits for that byte
     * whether or not the chip is there (dosbox-x #244). */
    case 0x01:  /* ASP: swallow the next (len+1) bytes written to 0x22C */
        sb16.asp_data_len = (UINT16)(((UINT16)a[0] | ((UINT16)a[1] << 8)) + 1);
        break;
    case 0x03:  /* ASP status */
        fifo_put(&sb16.dsp_out, 0);
        break;
    case 0x04:  /* ASP set mode register */
        sb16.asp_mode = a[0];
        break;
    case 0x05: break;  /* ASP set codec parameter — no observable state */
    case 0x08:  /* ASP get version — none */
        fifo_put(&sb16.dsp_out, 0xFF);
        break;
    case 0x0E: break;  /* ASP set register — nothing to latch it */
    case 0x0F:  /* ASP get register */
        fifo_put(&sb16.dsp_out, sb16.asp_regs[a[0]]);
        break;

    /* ---- Direct DAC ---- */
    case 0x10:  /* 8-bit direct mode — see dac_push */
        dac_push(a[0]);
        break;

    /* ---- 8-bit DMA (legacy commands) ---- */
    case 0x14:  /* 8-bit single-cycle, uncompressed */
        dsp_start_dma(0xC0, 0x00, (UINT16)a[0] | ((UINT16)a[1] << 8));
        break;
    case 0x16:  /* 2-bit ADPCM, no ref */
        dsp_start_dma(0xC0, 0x00, (UINT16)a[0] | ((UINT16)a[1] << 8));
        break;
    case 0x17:  /* 2-bit ADPCM, ref byte */
        dsp_start_dma(0xC0, 0x00, (UINT16)a[0] | ((UINT16)a[1] << 8));
        break;
    case 0x1C:  /* 8-bit auto-init */
        dsp_start_dma(0xC4, 0x00, sb16.autolen);
        break;
    case 0x1F:  /* 2-bit ADPCM, auto-init, ref */
        dsp_start_dma(0xC4, 0x00, sb16.autolen);
        break;

    /* ---- Direct ADC ---- */
    case 0x20:
        fifo_put(&sb16.dsp_out, in_direct_adc());   /* §audio-in */
        break;

    /* ---- 8-bit ADC DMA ---- */
    case 0x24:
        dsp_start_dma(0xC8, 0x00, (UINT16)a[0] | ((UINT16)a[1] << 8));
        break;
    case 0x2C:
        dsp_start_dma(0xCC, 0x00, sb16.autolen);
        break;

    /* ---- MIDI (stub) ---- */
    case 0x30: case 0x31: break;
    /* UART MIDI.  36h/37h only add time stamps to IN-bound data, and there is
     * no MIDI input, so all four are the same output mode here.  (86Box enters
     * UART on 34h/35h only and no-ops 36h/37h; the guide documents all four.) */
    case 0x34: case 0x35: case 0x36: case 0x37:
        sb16.uart_midi = TRUE;
        break;
    case 0x38:  /* MIDI output, one byte (non-UART) */
        mpu401_sb_midi_out(a[0]);
        break;

    /* ---- Set time constant ---- */
    case 0x40:
        sb16.time_constant = (UINT16)a[0] << 8;
        sb16.dma.sample_rate = 256000000UL / (65536UL - sb16.time_constant);
        break;

    /* ---- Set sample rate (SB16) ---- */
    case 0x41:  /* output rate */
    case 0x42:  /* input rate */
        sb16.dma.sample_rate = ((UINT32)a[0] << 8) | a[1];
        /* ★The rate here is two GUEST-supplied bytes, so it can be 0 — and this
         * used to divide by it, which raises #DE on the HOST and killed the VMM
         * (SIGFPE) on nothing more than a guest writing 0x41 00 00.  86Box does
         * the same arithmetic in floating point (snd_sb_dsp.c:1523), so a zero
         * there yields inf and that axis simply survives; the integer divide is
         * ours alone.
         *   time_constant is a DERIVED value, so guard it and leave
         * dma.sample_rate exactly as the guest wrote it — the register must not
         * be silently rewritten.  Every consumer of the rate already applies
         * this file's own 0 -> 11025 fallback (dsp_dma_start, block-length, the
         * mixer tick), so the audio path stays sane without lying about it. */
        sb16.time_constant = sb16.dma.sample_rate
                               ? (UINT16)(65536UL - 256000000UL / sb16.dma.sample_rate)
                               : 0;
        sb16.ram8051[0x13] = (UINT8)(sb16.dma.sample_rate & 0xFF);
        sb16.ram8051[0x14] = (UINT8)((sb16.dma.sample_rate >> 8) & 0xFF);
        break;

    /* ---- Set block length ----
     * The DSP block transfer size, NOT the length of whatever block is running:
     * a later 0x1C/0x90 uses this, and a single-cycle 0x14 in between must not
     * overwrite it. */
    case 0x48:
        sb16.autolen = (UINT16)a[0] | ((UINT16)a[1] << 8);
        break;

    /* ---- ADPCM legacy (4-bit/3-bit) ---- */
    case 0x74: case 0x75: case 0x76: case 0x77:
        dsp_start_dma(0xC0, 0x00, (UINT16)a[0] | ((UINT16)a[1] << 8));
        break;
    case 0x7D:
        dsp_start_dma(0xC4, 0x00, sb16.autolen);
        break;
    case 0x7F:
        dsp_start_dma(0xC4, 0x00, sb16.autolen);
        break;

    /* ---- Silence period ----
     * Wait (length+1) samples at the current sample rate, then assert the
     * 8-bit DMA IRQ.  No data is moved.  Single-cycle one-shot. */
    case 0x80: {
        UINT16 length = (UINT16)a[0] | ((UINT16)a[1] << 8);
        sb16.silence = length;
        if (sb16.dma.sample_rate == 0)
            sb16.dma.sample_rate = 11025;
        sb16_pace_anchor();               /* §g-clock — the pause runs on G */
        sb16_stream_arm();
        debug_printf(DBG_CLS_SB16, "DSP 0x80 silence: %d samples @ %d Hz\n",
                     (INT64)(length + 1), (INT64)sb16.dma.sample_rate);
        break;
    }

    /* ---- Highspeed DMA ---- */
    case 0x90: dsp_start_dma(0xC4, 0x00, sb16.autolen); sb16.dma.highspeed = TRUE; break;
    case 0x91: dsp_start_dma(0xC0, 0x00, sb16.autolen); sb16.dma.highspeed = TRUE; break;
    case 0x98: dsp_start_dma(0xCC, 0x00, sb16.autolen); sb16.dma.highspeed = TRUE; break;
    case 0x99: dsp_start_dma(0xC8, 0x00, sb16.autolen); sb16.dma.highspeed = TRUE; break;

    /* ---- SBPro stereo ---- */
    case 0xA0: sb16.prostereo = 1; break;
    case 0xA8: sb16.prostereo = 2; break;

    /* ---- 16-bit / 8-bit general DMA (0xB0-0xCF) ---- */
    case 0xB0: case 0xB1: case 0xB2: case 0xB3:
    case 0xB4: case 0xB5: case 0xB6: case 0xB7:
    case 0xB8: case 0xB9: case 0xBA: case 0xBB:
    case 0xBC: case 0xBD: case 0xBE: case 0xBF:
    case 0xC0: case 0xC1: case 0xC2: case 0xC3:
    case 0xC4: case 0xC5: case 0xC6: case 0xC7:
    case 0xC8: case 0xC9: case 0xCA: case 0xCB:
    case 0xCC: case 0xCD: case 0xCE: case 0xCF:
        dsp_start_dma(cmd, a[0], (UINT16)a[1] | ((UINT16)a[2] << 8));
        /* The general 4.xx transfer commands also (re)program the block size. */
        sb16.autolen = (UINT16)a[1] | ((UINT16)a[2] << 8);
        break;

    /* ---- DMA control ---- */
    case 0xD0:  /* Pause 8-bit DMA */
        if (sb16.dma.mode != 0) sb16.dma.active = FALSE;
        sb16.dma.coast = FALSE;
        break;
    case 0xD1:  /* Speaker on */
        sb16.speaker = 1;
        break;
    case 0xD3:  /* Speaker off */
        sb16.speaker = 0;
        break;
    case 0xD4:  /* Continue 8-bit DMA */
        if (sb16.dma.mode != 0) {
            sb16.dma.active = TRUE;
            sb16_pace_anchor();           /* §g-clock — the paused time is not owed */
            sb16_stream_arm();
        }
        break;
    case 0xD5:  /* Pause 16-bit DMA */
        if (sb16.dma.mode != 0) sb16.dma.active = FALSE;
        sb16.dma.coast = FALSE;
        break;
    case 0xD6:  /* Continue 16-bit DMA */
        if (sb16.dma.mode != 0) {
            sb16.dma.active = TRUE;
            sb16_pace_anchor();           /* §g-clock — the paused time is not owed */
            sb16_stream_arm();
        }
        break;
    case 0xD8:  /* Speaker status */
        fifo_put(&sb16.dsp_out, sb16.speaker ? 0xFF : 0x00);
        break;
    /* Exit auto-init: only the auto-init flag drops — the block in flight plays
     * to its end, and THAT end raises the IRQ and stops, as a single-cycle block
     * (86Box snd_sb_dsp.c 0xD9/0xDA clear sb_N_autoinit and nothing else).  This
     * used to finish the block on the spot: an IRQ at the command plus a stop.
     * Win98's SB16 DirectSound path issues D5 D9 41 B6 / D0 DA 41 C6 every ~12 ms
     * (BM98), so every restart got a block IRQ the card never raised. */
    case 0xD9:  /* Exit 16-bit auto-init DMA */
    case 0xDA:  /* Exit 8-bit auto-init DMA */
        if (sb16.dma.mode != 0)
            sb16.dma.mode = 1;
        break;

    /* ---- Identification ---- */
    case 0xE0:  /* DSP identification */
        fifo_put(&sb16.dsp_out, ~a[0]);
        break;
    case 0xE1:  /* Get version */
        fifo_put(&sb16.dsp_out, SB_IS_PRO ? 3 : SB16_DSP_VER_MAJOR);
        fifo_put(&sb16.dsp_out, SB_IS_PRO ? g_card.dsp_minor : SB_MINOR);
        break;
    case 0xE2:  /* Identification / protection */
        dsp_e2(a[0]);
        break;
    case 0xE3:  /* Copyright string */
        fifo_puts(&sb16.dsp_out, sb16_copyright);
        fifo_put(&sb16.dsp_out, 0);
        break;
    case 0xE4:  /* Write test register */
        sb16.test_reg = a[0];
        break;
    case 0xE8:  /* Read test register */
        fifo_put(&sb16.dsp_out, sb16.test_reg);
        break;

    /* ---- Trigger 8-bit IRQ ---- */
    /* No data byte: the guide (1409-1417 lists neither) and 86Box agree; this
     * used to queue an 0xAA that a later E1h read then found in front of the
     * version.  86Box raises it 10 µs later — inside the guest's next couple
     * of instructions either way.  F3h is the 16-bit twin (82h bit 1, 22Fh). */
    case 0xF2:
    case 0xF3:
        sb16_raise_src(cmd == 0xF2 ? 0x01 : 0x02);
        /* vcpu_run's pre-VMRUN dispatch handles injection. */
        break;

    /* ---- SB16 8051 scratch RAM ----
     * Used to be a three-entry lookup (0x0E/0x0F/0x37) with no write side.  It
     * is a real 256-byte RAM: the DSP mirrors the running and previous command
     * bytes and the programmed sample rate into it (dosbox-x #1044), 0xF9 reads
     * it and 0xFA writes it.  The three observed values that made Win98 happy
     * survive as the power-on contents of those slots (sb16_reset_state). */
    case 0xF9:
        fifo_put(&sb16.dsp_out, sb16.ram8051[a[0]]);
        break;
    case 0xFA:
        sb16.ram8051[a[0]] = a[1];
        break;

    default:
        serial_printf("[SB16] Unknown DSP cmd %x\n", (UINT64)cmd);
        break;
    }

    sb16.ram8051[0x30] = cmd;
}

static UINT8 dsp_args_needed(UINT8 cmd)
{
    if (SB_IS_PRO && cmd == 0x08)        /* 86Box sb_doreset: sb_commands[8] = -1 below 4.xx */
        return 0;
    switch (cmd) {
    /* 0x08 (ASP version) and 0xE2 take an argument on DSP 4.xx; we used to treat
     * both as zero-argument, so the argument byte was parsed as a command. */
    case 0x04: case 0x0F: case 0x10: case 0x40:
    case 0x38: case 0xE0: case 0xE2: case 0xE4:
    case 0x08: case 0xF9:
        return 1;
    case 0x05: case 0x0E: case 0x14: case 0x16:
    case 0x17: case 0x41: case 0x42: case 0x48:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x80: case 0x24: case 0x01: case 0xFA:
        return 2;
    default:
        if ((cmd >= 0xB0 && cmd <= 0xBF) || (cmd >= 0xC0 && cmd <= 0xCF))
            return 3;
        return 0;
    }
}

static void dsp_reset(UINT8 val)
{
    /* A reset in high-speed mode used to be a private "soft exit" (clear the
     * flag, return) that never queued the 0xAA ready byte and left
     * reset_state=1.  A guest leaving high-speed mode by the book (reset, then
     * wait for 0xAA) sat in its 0xAA timeout loop for a millisecond or more on
     * every block — a silence gap at each single-cycle restart (Second
     * Reality).  86Box sb_do_reset has no such case: reset is reset, 0xAA is
     * queued, and the high-speed state simply ends with it (sb_dsp_reset). */
    if (sb16.reset_state == 1 && val == 0 && sb16.uart_midi) {
        /* In UART mode the reset only ends UART mode: «restores all DSP
         * parameters to the states prior to entering MIDI UART mode» (guide
         * 3467-3470) — nothing could change them in between, so they stay.
         * The guide does not say whether 0xAA follows; it is queued, as 86Box
         * does (it runs a full reset there) and as the standard reset routine
         * a driver leaves UART mode with waits for. */
        sb16.uart_midi = FALSE;
        cmd_reset(&sb16.dsp_cmd);
        fifo_reset(&sb16.dsp_out);
        fifo_put(&sb16.dsp_out, 0xAA);
    } else if (sb16.reset_state == 1 && val == 0) {
        /* 1→0 transition: reset */
        if (sb16.irq_pending) {
            gsi_lower(sb16.irq);
            sb16.irq_pending = FALSE;
        }

        /* A transfer running at reset just stops — no block-end IRQ, and the
         * 82h interrupt status is cleared (86Box sb_dsp_reset: sb_finish_dma
         * drops DRQ, sb_irq8/16/401 = 0, irq_update(0); DOSBox-staging
         * PIC_DeActivateIRQ).  It used to call dsp_dma_done(), so every reset
         * mid-transfer handed the guest a spurious IRQ right after it. */
        sb16.mix_reg[0x82] &= (UINT8)~0x07;

        sb16.speaker = 0;
        sb16.prostereo = 0;
        sb16.dma.mode = 0;
        sb16.dma.active = FALSE;
        sb16.dma.coast = FALSE;
        sb16.dma.highspeed = FALSE;
        sb16.silence = -1;
        g_in.have_r = FALSE;              /* §audio-in — no half frame survives a reset */
        sb16.dma.channels = sbpro_stereo() ? 2 : 1;   /* the Pro's switch is the mixer's, not the DSP's */
        if (sbpro_stereo() && (sb16.pcm_buf_len & 1u))  /* a reset forgets the dangling byte (Staging) */
            sb16.pcm_buf_len--;
        sb16.dma.count = 0;
        sb16.asp_data_len = 0;
        /* DSP reset restores the maximum block transfer size, so a 0x1C with no
         * preceding 0x48 runs a full block instead of a one-sample IRQ storm
         * (86Box sb_dsp_reset: sb_8_autolen = 0x7fff). */
        sb16.autolen = 0x7FFF;
        /* §restart-keep — pcm_buf / dma_frac are NOT dropped here: the staged
         * samples were already taken from the 8237 and sb16_render drains
         * them while the stream is stopped.  A real reset flushes a 16-byte
         * DSP FIFO; dropping up to PCM_BUF_SIZE prefetched samples is the
         * click, not the model. */

        fifo_reset(&sb16.dsp_out);
        cmd_reset(&sb16.dsp_cmd);
        sb16.e2_value = 0xAA;            /* 86Box sb_dsp_reset: sbe2 = 0xAA, sbe2count = 0 */
        sb16.e2_count = 0;

        /* Ready signal */
        fifo_put(&sb16.dsp_out, 0xAA);
    }

    sb16.reset_state = val & 1;
}

static void dsp_write_cmd(UINT8 val)
{
    dsp_cmd_t *c = &sb16.dsp_cmd;

    /* DSP 0x01 armed a run of raw ASP bytes: they are not commands and not
     * arguments, the ASP just eats them and acknowledges the last one. */
    if (sb16.asp_data_len) {
        if (--sb16.asp_data_len == 0)
            fifo_put(&sb16.dsp_out, 0);
        return;
    }

    if (sb16.uart_midi) {
        mpu401_sb_midi_out(val);
        return;
    }

    if (c->has_cmd) {
        /* Collecting arguments */
        if (c->args_received < 8)
            c->args[c->args_received] = val;
        c->args_received++;

        if (c->args_received >= c->args_needed) {
            dsp_exec_cmd();
            cmd_reset(c);
        }
    } else {
        /* New command */
        c->cmd = val;
        c->args_needed = dsp_args_needed(val);
        c->args_received = 0;
        c->has_cmd = TRUE;

        if (c->args_needed == 0) {
            dsp_exec_cmd();
            cmd_reset(c);
        }
    }
}

/* ================================================================== */
/* I/O port handlers                                                   */
/* ================================================================== */

/* DSP write-buffer-status (0x2x0C read) poll counter — transient device-timing
 * state, deliberately NOT snapshotted (kept out of the sb16 struct so the
 * snapshot layout is unchanged).  Drives the periodic-"ready" behaviour. */
static UINT32 sb_wbuf_poll_counter;

/* Port → offset on the card.  AdLib ports fold onto the FM offsets; below the SB16
 * the DSP ports alias on bit 0 (86Box sb_read/sb_write).  0xFF = FM with no FM chip. */
static UINT16 sb_port_offset(UINT16 port)
{
    UINT16 off = (port >= SB16_ADLIB_BASE && port <= SB16_ADLIB_BASE + 3)
               ? (UINT16)(port - SB16_ADLIB_BASE) : (UINT16)(port - g_card.base);
    if (SB_IS_PRO && (off == 0x07 || off >= 0x0A))
        off &= (UINT16)~1u;
    if (g_card.enabled && !g_card.opl && (off <= 0x03 || off == 0x08 || off == 0x09))
        return 0xFF;
    return off;
}

static UINT8 sb16_io_read_unlocked(UINT16 port)
{
    switch (sb_port_offset(port)) {
    case 0x00:  /* FM Status (OPL2 primary) */
    case 0x08:  /* FM Status (alias) */
        return opl3_read(0);

    case 0x02:  /* FM Status (OPL3 secondary) */
        return opl3_read(2);

    case 0x04:  /* Mixer index: the CT1345 reads it back (86Box); the SB16 path never did */
        return SB_IS_PRO ? sb16.mix_index : 0xFF;

    case 0x05:  /* Mixer data read */
        if (SB_IS_PRO)
            return sbpro_mixer_read();
        /* 0x84 answers from the live decode, not from the stored byte —
         * see mixer_derive_84(). */
        if (sb16.mix_index == 0x84)
            return mixer_derive_84();
        return sb16.mix_reg[sb16.mix_index];

    case 0x0A:  /* DSP Read Data */
    {
        UINT8 val = 0xFF;
        if (fifo_get(&sb16.dsp_out, &val))
            sb16.last_read = val;
        return val;
    }

    case 0x0C:  /* DSP Write-Buffer Status */
    {
        /* Bit 7 = 1 means BUSY (not ready to accept a command/data write);
         * bit 7 = 0 means ready.  Hardcoding 0x7F (always ready) broke games
         * that watch this bit to detect an in-progress DMA and abort it:
         * Prince of Persia's death/door sound routine polls here and, on
         * seeing BUSY, issues OUT 0x2xC,0xD0 (pause 8-bit DMA) to cut the
         * currently-playing sample the instant a new event fires (the prince
         * landing, a door finishing).  Never reporting busy made PoP wait for
         * the sample's natural completion instead — a ~0.5-1 s frame freeze.
         * Mirror DOSBox-staging write_buffer_at_capacity() (soundblaster.cpp):
         * report busy while an active DMA still has more than ~3 ms of data
         * left, with a periodic "ready" every 8th poll so a driver that
         * legitimately waits to write the next block is not starved. */
        BOOLEAN busy;
        if ((++sb_wbuf_poll_counter & 7) == 0)
            busy = FALSE;                                    /* periodic room */
        else if (!sb16.dma.active || sb16.dma.mode == 0)
            busy = FALSE;                                    /* no DMA running */
        else {
            UINT32 rate = sb16.dma.sample_rate ? sb16.dma.sample_rate : 11025;
            UINT32 min  = (rate * 3) / 1000;                 /* ~3 ms of samples */
            busy = (sb16.dma.count > min);                   /* full until near end */
        }
        if (SB_IS_PRO)                   /* 2.01-3.xx undefined bits (86Box sb_read) */
            return busy ? 0xAA : 0x2A;
        return busy ? 0xFF : 0x7F;
    }

    case 0x0E:  /* DSP Read-Buffer Status / 8-bit IRQ Ack */
    {
        UINT8 result = SB_IS_PRO ? 0x2A : 0x7F;
        if (sb16.dsp_out.count > 0)
            result |= 0x80;

        /* Acknowledge 8-bit IRQ */
        if (sb16.irq_pending) {
            sb16.mix_reg[0x82] &= ~0x01;
            if ((sb16.mix_reg[0x82] & 0x07) == 0) {
                sb16.irq_pending = FALSE;
                gsi_lower(sb16.irq);
            }
            sb16_n_ack++;
            devlog_rec(DEVLOG_SB16, SB16EV_ACK, sb16.irq, sb16.mix_reg[0x82]);
        }
        return result;
    }

    case 0x0F:  /* 16-bit IRQ Ack */
        if (sb16.irq_pending) {
            sb16.mix_reg[0x82] &= ~0x02;
            if ((sb16.mix_reg[0x82] & 0x07) == 0) {
                sb16.irq_pending = FALSE;
                gsi_lower(sb16.irq);
            }
        }
        return 0xFF;

    default:
        return 0xFF;
    }
}

static UINT8 sb16_io_read(UINT16 port)
{
    lock_t lk;
    lock_acquire(&lk);
    UINT8 val = sb16_io_read_unlocked(port);
    lock_release(&lk);
    return val;
}

static void sb16_io_write(UINT16 port, UINT8 val);

static void sb16_io_write_unlocked(UINT16 port, UINT8 val)
{
    switch (sb_port_offset(port)) {
    case 0x00:  /* OPL2 Primary Index */
    case 0x08:  /* alias */
        opl3_write(0, val);
        break;
    case 0x01:  /* OPL2 Primary Data */
    case 0x09:  /* alias */
        opl3_write(1, val);
        break;
    case 0x02:  /* OPL3 Secondary Index */
        opl3_write(2, val);
        break;
    case 0x03:  /* OPL3 Secondary Data */
        opl3_write(3, val);
        break;

    case 0x04:  /* Mixer Index */
        sb16.mix_index = val;
        break;
    case 0x05:  /* Mixer Data */
        mixer_write_data(val);
        break;

    case 0x06:  /* DSP Reset */
        dsp_reset(val);
        break;

    case 0x0C:  /* DSP Write Command/Data */
        dsp_write_cmd(val);
        break;

    default:
        break;
    }
}

static void sb16_io_write(UINT16 port, UINT8 val)
{
    lock_t lk;
    lock_acquire(&lk);
    sb16_io_write_unlocked(port, val);
    lock_release(&lk);
}

/* ================================================================== */
/* Audio render callback                                               */
/* ================================================================== */

/* DSP 0x10 — 8-bit direct mode: the byte IS the DAC level from now until the next one
 * (86Box snd_sb_dsp.c `case 0x10`: sb_dsp_update fills the voice buffer up to «now» with the
 * old level, then sbdat = (byte ^ 0x80) << 8 — no speaker gate on the SB16, same voice channel
 * as DMA playback).  The guest paces it itself, one OUT per sample from its own timer IRQ
 * (Sango 삼국지무장쟁패: every sound effect), so the rate lives only in WHEN the bytes come.
 * We ignored the byte — every effect was silent.
 *
 * The vCPU stamps each byte with guest time (G) into an SPSC ring; the render walks a guest-time
 * cursor DAC_LAG_US behind G at the output rate and holds the latest level at or before each
 * output instant — 86Box's zero-order hold, read back in guest time.  The cursor re-anchors when
 * it is more than DAC_SLIP_US off (pause, snapshot load).
 *
 * The level then goes through a DC block, as the card's line output is AC-coupled: Sango parks
 * the DAC at 0x00 between effects (full-scale negative), and summed as DC that clipped up to 80 %
 * of the mix — the music vanished whenever an effect had played. */
#define DAC_EV_N     4096u
#define DAC_LAG_US   20000u
#define DAC_SLIP_US  60000u
static struct { UINT64 t; INT16 v; } g_dac_ev[DAC_EV_N];
static UINT32  g_dac_head, g_dac_tail;          /* consumer / producer */
static UINT64  g_dac_cur, g_dac_frac, g_dac_last_t;
static INT16   g_dac_level;
static BOOLEAN g_dac_on;
static INT32   g_dac_hp_x, g_dac_hp_y;          /* DC block: y = x - x1 + R*y1, R = 1 - 2*pi*20 Hz/48 kHz (Q16) */
#define DAC_HP_R_Q16  65365

static void dac_push(UINT8 byte)
{
    UINT32 t = g_dac_tail;
    if (t - __atomic_load_n(&g_dac_head, __ATOMIC_ACQUIRE) >= DAC_EV_N) return;   /* full: the render stalled */
    g_dac_ev[t & (DAC_EV_N - 1u)].t = guest_now();
    g_dac_ev[t & (DAC_EV_N - 1u)].v = (INT16)((byte ^ 0x80) << 8);
    __atomic_store_n(&g_dac_tail, t + 1u, __ATOMIC_RELEASE);
}

static void dac_reset(void)
{
    g_dac_head = g_dac_tail = 0;
    g_dac_level = 0; g_dac_on = FALSE; g_dac_cur = g_dac_frac = g_dac_last_t = 0;
    g_dac_hp_x = g_dac_hp_y = 0;
}

/* Fill `out` (mono level per frame) for `frames` output frames; FALSE = no direct-mode stream. */
static BOOLEAN dac_render(INT16 *out, UINT32 frames)
{
    UINT32 tail = __atomic_load_n(&g_dac_tail, __ATOMIC_ACQUIRE);
    UINT64 now = guest_now(), lag = gtime_lag_tsc(DAC_LAG_US), slip = (UINT64)DAC_SLIP_US * tsc_per_us;
    UINT64 target = now > lag ? now - lag : 0;
    if (!g_dac_on) {
        if (g_dac_head == tail) return FALSE;
        g_dac_on = TRUE; g_dac_cur = target; g_dac_frac = 0;
        g_dac_hp_x = g_dac_level; g_dac_hp_y = 0;   /* resume from the held level: no step */
    }
    if (g_dac_cur + slip < target || g_dac_cur > target + slip) { g_dac_cur = target; g_dac_frac = 0; }
    UINT64 num = tsc_per_us * 1000000ull, q = num / AUDIO_RATE, r = num % AUDIO_RATE;
    for (UINT32 i = 0; i < frames; i++) {
        while (g_dac_head != tail && g_dac_ev[g_dac_head & (DAC_EV_N - 1u)].t <= g_dac_cur) {
            g_dac_level  = g_dac_ev[g_dac_head & (DAC_EV_N - 1u)].v;
            g_dac_last_t = g_dac_ev[g_dac_head & (DAC_EV_N - 1u)].t;
            __atomic_store_n(&g_dac_head, g_dac_head + 1u, __ATOMIC_RELEASE);
        }
        {   INT32 x = g_dac_level;
            g_dac_hp_y = x - g_dac_hp_x + (INT32)(((INT64)g_dac_hp_y * DAC_HP_R_Q16) >> 16);
            g_dac_hp_x = x;
            out[i] = (INT16)(g_dac_hp_y > 32767 ? 32767 : g_dac_hp_y < -32768 ? -32768 : g_dac_hp_y); }
        g_dac_cur += q; g_dac_frac += r;
        if (g_dac_frac >= AUDIO_RATE) { g_dac_frac -= AUDIO_RATE; g_dac_cur++; }
    }
    /* idle: nothing queued, the level back at the midpoint for half a second → stream over */
    if (g_dac_head == tail && target > g_dac_last_t + 500000ull * tsc_per_us &&
        g_dac_hp_y > -64 && g_dac_hp_y < 64)
        g_dac_on = FALSE;                       /* nothing queued for half a second and the output settled */
    return TRUE;
}

static void sb16_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;

    /* ---- 1. OPL3 FM rendering (48 kHz stereo) — NO global lock ----
     * The Nuked synthesis is the expensive part (lockstat: avg 224 µs,
     * max 13 ms when it ran inside the lock) and the chip is owned by
     * this consumer side; guest register writes arrive through opl3.c's
     * SPSC queue, drained inside opl3_render.  Holding the global lock
     * across it stalled every BSP port access (PIT counter reads at
     * 122k/s in-game) for the full synthesis — the in-game hitch / PIT
     * fire-delay-tail mechanism. */
    INT16 fm_buf[256 * 2];  /* max frames from audio.c is MAX_FRAMES=256 */
    opl3_render(fm_buf, frames);
    sb16_rec_tap_push(SB_TAP_FM, fm_buf, frames);   /* §rec-tap — before the FM volume */

    /* ---- guest-coupled state below: global lock ---- */
    lock_t lk;
    lock_acquire(&lk);
    opl3_timers_tick(frames);   /* OPL timers are guest-visible wrapper state */

    /* ---- 2. PCM DMA: collect guest samples ---- */
    INT16 pcm_out[256 * 2];
    UINT32 pcm_frames = 0;

    /* §g-clock — bring the DSP up to G (pulls, block IRQs, the end of a 0x80 pause).
     * Everything below only drains what the guest-time pull staged. */
    sb16_advance();
    if (sb16.silence >= 0)
        goto mix;

    /* §restart-keep — keep rendering while the stream is stopped as long as
     * staged samples remain: a single-cycle block ends (dma.active=FALSE) the
     * moment its last sample is PULLED, not played, and what is still in
     * pcm_buf is audio the guest already handed over. */
    if (sb16.dma.is_output && sb16.pcm_buf_len > 0 && sb16.resamp.in_rate) {
        UINT32  ch      = sb16.dma.channels ? sb16.dma.channels : 1u;
        UINT32  rate    = sb16.resamp.in_rate;
        UINT32  lvl     = sb16.pcm_buf_len / ch;                       /* staged frames */
        UINT32  cushion = (UINT32)((UINT64)rate * (PCM_CUSHION_US + __atomic_load_n(&g_gtime_lag_us, __ATOMIC_RELAXED)) / 1000000ull) + 1u;   /* §audio-lag-debt */
        UINT32  high    = cushion + (UINT32)((UINT64)rate * PCM_DROP_US / 1000000ull);
        BOOLEAN live    = sb16.dma.active || sb16.dma.coast;

        /* Build the cushion before playing (a stopped stream just drains). */
        if (!g_primed && (lvl >= cushion || !live))
            g_primed = TRUE;

        if (g_primed) {
            /* Way behind the guest (the mixer stalled): drop the oldest down to the cushion. */
            if (live && lvl > high) {
                UINT32 drop = (lvl - cushion) * ch;
                UINT32 keep = sb16.pcm_buf_len - drop;
                for (UINT32 i = 0; i < keep; i++)
                    sb16.pcm_buf[i] = sb16.pcm_buf[drop + i];
                sb16.pcm_buf_len = keep;
                lvl = keep / ch;
                g_pcm_drops++;
            }
            /* Clock trim: G and the ALSA crystal differ by ppm — lean the step on the
             * cushion error, ± 0.5 % at most (inaudible), so the level holds. */
            INT64 base = (INT64)((UINT64)rate * 65536ULL / AUDIO_RATE);
            INT64 adj  = live ? base * ((INT64)lvl - (INT64)cushion) / ((INT64)cushion * 64) : 0;
            if (adj >  base / 200) adj =  base / 200;
            if (adj < -base / 200) adj = -base / 200;
            sb16.resamp.step = (UINT32)(base + adj);

            UINT32 in_consumed_samples = 0;
            if (!SB_IS_PRO) {
                UINT32 c = 0;
                pcm_frames = resample_lpf(&sb16.resamp, ch, sb16.pcm_buf, sb16.pcm_buf_len / ch,
                                          pcm_out, frames, &c);
                in_consumed_samples = c * ch;
            } else if (ch == 1) {
                UINT32 c = 0;
                pcm_frames = resample_mono_to_stereo(&sb16.resamp, sb16.pcm_buf, sb16.pcm_buf_len,
                                                     pcm_out, frames, &c);
                in_consumed_samples = c;
            } else {
                UINT32 c = 0;
                pcm_frames = resample_stereo(&sb16.resamp, sb16.pcm_buf, sb16.pcm_buf_len / 2,
                                             pcm_out, frames, &c);
                in_consumed_samples = c * 2;  /* stereo: 2 INT16 per frame */
                /* ★Pro: the first byte after a start goes RIGHT.  86Box pollsb (sbleftright 0 =
                 * sbdatr) and DOSBox Staging («emplace_back(right, left)» for SBPro1/2) agree —
                 * two lineages against the guide's figure 3-3 (left first).  Not checked on a real card. */
                if (SB_IS_PRO)
                    for (UINT32 i = 0; i < pcm_frames; i++) {
                        INT16 t = pcm_out[i * 2];
                        pcm_out[i * 2] = pcm_out[i * 2 + 1];
                        pcm_out[i * 2 + 1] = t;
                    }
            }
            /* Shift the unconsumed tail down: pcm_buf[0..len) stays the source stream in order. */
            if (in_consumed_samples > 0 && in_consumed_samples <= sb16.pcm_buf_len) {
                UINT32 leftover = sb16.pcm_buf_len - in_consumed_samples;
                for (UINT32 i = 0; i < leftover; i++)
                    sb16.pcm_buf[i] = sb16.pcm_buf[in_consumed_samples + i];
                sb16.pcm_buf_len = leftover;
            } else if (in_consumed_samples > sb16.pcm_buf_len) {
                sb16.pcm_buf_len = 0;
            }
            /* Ran dry: a gap (never a re-read), then a new cushion.  A stopped stream that has
             * drained too — the next start of the same format CONTINUES it (dsp_start_dma keeps
             * g_primed), and without a cushion its first 1-2 ms played, ran dry and resumed
             * ~9 ms later in mid-wave: two clicks at the head of every sound effect (Prince of
             * Persia's gate, one 0x14 block per clank). */
            if (pcm_frames < frames) {
                if (live) g_pcm_unders++;
                g_primed = FALSE;
            }
        }
    } else if (sb16.pcm_buf_len == 0) {
        g_primed = FALSE;                 /* drained exactly at the last tick's end */
    }
    /* §dac-lpf — nothing more to play for now: what the filter holds, then its fade to silence. */
    if (!SB_IS_PRO && !g_primed && pcm_frames < frames && g_lpf_tail)
        pcm_frames += resample_lpf(&sb16.resamp, sb16.dma.channels ? sb16.dma.channels : 1u, NULL, 0,
                                   pcm_out + pcm_frames * 2, frames - pcm_frames, NULL);

mix:
    /* ---- 2b. direct-mode DAC (DSP 0x10) ---- */
    INT16 dac_out[256];
    BOOLEAN dac_live = dac_render(dac_out, frames);

    /* ---- 3. Mix FM + PCM with volume ---- */
    UINT32 vol_fm_l  = vol_from_reg(sb16.mix_reg[0x34]);
    UINT32 vol_fm_r  = vol_from_reg(sb16.mix_reg[0x35]);
    UINT32 vol_dac_l = vol_from_reg(sb16.mix_reg[0x32]);
    UINT32 vol_dac_r = vol_from_reg(sb16.mix_reg[0x33]);
    UINT32 vol_mst_l = vol_from_reg(sb16.mix_reg[0x30]);
    UINT32 vol_mst_r = vol_from_reg(sb16.mix_reg[0x31]);
    if (SB_IS_PRO) {
        vol_fm_l  = SBPRO_VOL_L(sb16.mix_reg[0x26]); vol_fm_r  = SBPRO_VOL_R(sb16.mix_reg[0x26]);
        vol_dac_l = SBPRO_VOL_L(sb16.mix_reg[0x04]); vol_dac_r = SBPRO_VOL_R(sb16.mix_reg[0x04]);
        vol_mst_l = SBPRO_VOL_L(sb16.mix_reg[0x22]); vol_mst_r = SBPRO_VOL_R(sb16.mix_reg[0x22]);
    }
    BOOLEAN pro_filter = !(sb16.mix_reg[0x0E] & 0x20);

    /* All `(INT32)signed * UINT32` products promote to UINT32 in C and
     * wrap negatives, then the `>> 16` shift drags the wrong sign back
     * — visible as +32767 saturation on the negative half of any tone.
     * Cast through INT64 so the multiplication stays signed. */
    for (UINT32 i = 0; i < frames; i++) {
        INT32 l = (INT32)(((INT64)fm_buf[i * 2]     * (INT64)vol_fm_l) >> 16);
        INT32 r = (INT32)(((INT64)fm_buf[i * 2 + 1] * (INT64)vol_fm_r) >> 16);

        if (SB_IS_PRO) {
            /* One voice path: the speaker switch gates it (below 4.xx the DSP mutes its
             * DAC — guide, Staging; 86Box only after an explicit D3h), then the filter. */
            INT32 vl = 0, vr = 0;
            if (i < pcm_frames) { vl = pcm_out[i * 2]; vr = pcm_out[i * 2 + 1]; }
            if (dac_live)       { vl += dac_out[i];    vr += dac_out[i]; }
            if (!sb16.speaker)  vl = vr = 0;
            if (pro_filter)     { vl = sbpro_filter(0, vl); vr = sbpro_filter(1, vr); }
            l += (INT32)(((INT64)vl * (INT64)vol_dac_l) >> 16);
            r += (INT32)(((INT64)vr * (INT64)vol_dac_r) >> 16);
        } else if (i < pcm_frames) {
            l += (INT32)(((INT64)pcm_out[i * 2]     * (INT64)vol_dac_l) >> 16);
            r += (INT32)(((INT64)pcm_out[i * 2 + 1] * (INT64)vol_dac_r) >> 16);
        }
        if (dac_live && !SB_IS_PRO) {
            l += (INT32)(((INT64)dac_out[i] * (INT64)vol_dac_l) >> 16);
            r += (INT32)(((INT64)dac_out[i] * (INT64)vol_dac_r) >> 16);
        }

        /* Apply master volume */
        l = (INT32)(((INT64)l * (INT64)vol_mst_l) >> 16);
        r = (INT32)(((INT64)r * (INT64)vol_mst_r) >> 16);

        /* Clip */
        if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; else if (r < -32768) r = -32768;

        buf[i * 2]     = (INT16)l;
        buf[i * 2 + 1] = (INT16)r;
    }


    lock_release(&lk);
}

/* ================================================================== */
/* Initialization                                                      */
/* ================================================================== */

/* Wipe every SB16 register, FIFO and DMA-engine field but leave
 * audio_handle alone — that handle is owned by audio.c and cannot be
 * re-acquired on reset (audio_register_source allocates a slot once
 * per boot).  After wiping, reapply mixer defaults and the power-on
 * sample rate. */
static void sb16_reset_state(void)
{
    int saved_handle = sb16.audio_handle;
    dac_reset();
    for (UINTN i = 0; i < sizeof(sb16); i++)
        ((UINT8 *)&sb16)[i] = 0;
    sb16.audio_handle = saved_handle;
    sb16.silence = -1;

    fifo_reset(&sb16.dsp_out);
    cmd_reset(&sb16.dsp_cmd);
    /* Power-on resources, from the jumpers.  Defaults IRQ 5, DMA 1, HDMA 5 — what
     * 86Box's SB16 reads back (0x81 = 0x22).  We used to come up with no 16-bit
     * channel (0x02), which is what Win95 Setup then detected.  The Pro has no such
     * registers; the same bytes carry its jumpers into mixer_update_irq_dma. */
    sb16.mix_reg[0x80] = g_card.irq == 2 ? 0x01 : g_card.irq == 7 ? 0x04 : g_card.irq == 10 ? 0x08 : 0x02;
    sb16.mix_reg[0x81] = (UINT8)((g_card.dma8 == 0 ? 0x01 : g_card.dma8 == 3 ? 0x08 : 0x02) |
                                 (SB_IS_PRO || g_card.dma16 == SB16_DMA16_NONE ? 0x00 :
                                  g_card.dma16 == 6 ? 0x40 : g_card.dma16 == 7 ? 0x80 : 0x20));
    mixer_reset();

    /* Power-on contents of the three 8051 RAM slots a Win98 driver reads through
     * DSP 0xF9.  These values predate the RAM being modelled at all — they were
     * a hardcoded lookup — and are kept so that path answers exactly as before. */
    sb16.ram8051[0x0E] = 0xFF;
    sb16.ram8051[0x0F] = 0x07;
    sb16.ram8051[0x37] = 0x38;

    /* ASP register file power-on contents read back through DSP 0x0F: reg 5 =
     * 0x01, reg 9 = 0xF8 (86Box snd_sb_dsp.c sb_dsp_init · DOSBox the same,
     * with or without the chip).  The Win98 SB16.VXD reads reg 9 at device
     * start and gives up unless it is 0xF8 — measured 2026-10-27 on the Win98
     * install axis diff: ours 0x00 → «Starting Sound Blaster 16» with no
     * «Started», no volume icon; 86Box 0xF8 → F9 init and the device starts. */
    sb16.asp_regs[0x05] = 0x01;
    sb16.asp_regs[0x09] = 0xF8;

    /* ASP internal RAM powers on all-ones, not zero. */
    for (UINTN i = 0; i < sizeof(sb16.asp_ram); i++)
        sb16.asp_ram[i] = 0xFF;

    sb16.autolen = 0x7FFF;   /* see dsp_reset */
    sb16.e2_value = 0xAA;    /* see dsp_reset */

    sb16.dma.sample_rate = 22050;
    resample_set_rate(&sb16.resamp, 22050, AUDIO_RATE);
}

void sb16_init(const sb_card_cfg_t *cfg)
{
    extern snapshot_device_ops_t sb16_snap_ops;

    g_card = *cfg;
    if (SB_IS_PRO && g_card.base != 0x220 && g_card.base != 0x240) {
        serial_printf("[SB16] the Pro 2 jumpers only 0x220/0x240 — using 0x220, not %x\n",
                      (UINT64)g_card.base);
        g_card.base = 0x220;
    }
    if (!g_card.irq)
        g_card.irq = SB_IS_PRO ? 7 : SB16_IRQ_DEFAULT;
    BOOLEAN sb16_enabled  = g_card.enabled;
    BOOLEAN adlib_enabled = g_card.adlib && (g_card.opl || !sb16_enabled);

    /* §audio-in — what the input jacks are plugged into (no Blaster = nothing). */
    host_audio_in_config(HOST_IN_MIC,  sb16_enabled ? g_card.mic_in  : NULL);
    host_audio_in_config(HOST_IN_LINE, sb16_enabled ? g_card.line_in : NULL);
    for (int j = 0; j < SRC_N; j++) {
        g_in.plugged[j] = j < HOST_IN_JACKS ? host_audio_in_plugged(j)
                        : j == SRC_FM ? (sb16_enabled && g_card.opl)    /* §rec-tap: the card's own */
                        : sb16_enabled;
        g_in.jack[j].hn = g_in.jack[j].hi = 0;
        g_in.jack[j].last[0] = g_in.jack[j].last[1] = 0;
    }
    if (sb16_enabled)
        serial_printf("[SB16] Mic In = %s · Line In = %s\n",
                      g_card.mic_in  ? g_card.mic_in  : "none",
                      g_card.line_in ? g_card.line_in : "none");

    sb16.audio_handle = -1;   /* Real handle comes from audio.c below. */
    sb16_reset_state();

    /* The MPU-401 is a block on the SB16: no such card, no MIDI port.  Init it
     * even when it is switched off so the module's state is defined and its
     * ports are decoded nowhere. */
    mpu401_init(sb16_enabled && g_card.mpu401 && !SB_IS_PRO, g_card.mpu401_base);
    /* mixer_reset() ran before the window existed — refresh the stored copy
     * of the derived 0x84 byte now that it does. */
    if (!SB_IS_PRO)
        sb16.mix_reg[0x84] = mixer_derive_84();

    if (!sb16_enabled && !adlib_enabled) {
        serial_print("[SB16] disabled (sb16=off, adlib=off)\n");
        return;
    }

    /* OPL3 needed by either toggle: AdLib at 0x388 OR the mirror at base+8. */
    opl3_init(AUDIO_RATE);

    g_sb16_present = sb16_enabled;
    if (sb16_enabled) {
        /* Card I/O: byte-only rw per datasheet (base..base+0xF).  Some
         * sub-registers (e.g. DSP reset base+6 write-only, DSP data-
         * available base+E read-only) have direction constraints, but the
         * combined handler sb16_io_read/write internally branches per
         * port — keep the dual rw surface for simplicity. */
        for (UINT16 p = g_card.base; p < g_card.base + 16; p++) {
            ioport_set_read8 (p, sb16_io_read);
            ioport_set_write8(p, sb16_io_write);
        }
        g_dma_owned = TRUE;
        sb16_follow_dma_channels();     /* §dma-follow — mixer 0x81 decides */
        sb16.audio_handle = audio_register_source(sb16_render, NULL, SB16_LINE_OUT_Q8_8);
        dma_set_progress_hook(sb16_dma_progress);   /* §dma-pace */
        snapshot_register(&sb16_snap_ops);
        serial_printf("[SB16] %a DSP %d.%02d + mixer at %x, IRQ %d, DMA %d/%d, FM %a\n",
                      SB_IS_PRO ? "Sound Blaster Pro 2" : g_card.model == SB_MODEL_AWE32 ? "Sound Blaster AWE32" :
                      g_card.model == SB_MODEL_AWE64 ? "Sound Blaster AWE64" : "Sound Blaster 16",
                      (INT64)(SB_IS_PRO ? 3 : SB16_DSP_VER_MAJOR),
                      (INT64)(SB_IS_PRO ? g_card.dsp_minor : SB_MINOR),
                      (UINT64)g_card.base, (INT64)sb16.irq, (INT64)sb16.dma8, (INT64)sb16.dma16,
                      g_card.opl ? "on" : "off");
    }

    if (adlib_enabled) {
        /* AdLib / OPL3 FM ports: 0x388-0x38B byte rw. */
        for (UINT16 p = SB16_ADLIB_BASE; p < SB16_ADLIB_BASE + 4; p++) {
            ioport_set_read8 (p, sb16_io_read);
            ioport_set_write8(p, sb16_io_write);
        }
        serial_print("[SB16] AdLib/OPL3 at 0x388\n");
    }
}

/* ================================================================== */
/* Snapshot support — payload v2                                       */
/*                                                                     */
/* v1 was a raw `sizeof(sb16)` struct dump.  No other implementation    */
/* can produce that, so it could not be the exchange schema the 86Box   */
/* oracle marshals into (DESIGN-86BOX-SNAPSHOT.md D1) — the same reason */
/* VGA and FDC were re-defined before it.  v2 is the SB16 programming   */
/* model: DSP command/reset machine + read FIFO, the two independent    */
/* transfer channels, the CT1745 register space, and the 8051/ASP       */
/* register files.                                                     */
/*                                                                     */
/* Deliberately NOT carried, on both axes:                              */
/*   - pcm_buf / resamp / dma_frac — host staging between the 8237 pull */
/*     and the mixer, invisible to the guest.  86Box has the same thing */
/*     (dsp->buffer, dsp->pos) and it is equally host-side.  Losing it  */
/*     costs at most ~256 already-fetched samples, ≈5 ms of tail.       */
/*   - audio_handle — an audio.c slot index, re-acquired at init.       */
/*   - time_constant — written by DSP 0x40/0x41 and never read again;   */
/*     only the resulting frequency is observable.                      */
/*   - args_needed / is_signed / channels / irq / dma8 / dma16 /        */
/*     irq_pending — pure functions of command, format, mixer 0x80/0x81 */
/*     and mixer 0x82.  One ledger each; the loader re-derives.         */
/*                                                                     */
/* Field-by-field mapping and what the ratchet turned up:               */
/*   docs/oracle/INVESTIGATION-86box-sb16-mapping.md                           */
/* ================================================================== */

/* One transfer channel.  The SB16 has two of these and they are independent —
 * 86Box models that (sb_8_* / sb_16_*), we still have a single sb16.dma, so we
 * fill the record `dma.bits` selects and leave the other one disabled.  ★That
 * zero means "we do not model a concurrent second channel", NOT "zero is the
 * right answer" (notes §1.1).  86Box only ever lets ONE of the two be an
 * OUTPUT, so the gap is confined to full-duplex record, which we do not do. */
typedef struct {
    UINT8  enable;       /* transfer armed  (86Box sb_N_enable) */
    UINT8  pause;        /* halted by DSP 0xD0/0xD5 (sb_N_pause) */
    UINT8  autoinit;     /* reloads at end of block (sb_N_autoinit) */
    UINT8  output;       /* 1 = DAC playback, 0 = ADC record */
    UINT8  format;       /* raw DSP mode byte: [4] signed, [5] stereo, ADPCM */
    UINT8  reserved0[3];
    INT32  length;       /* remaining samples - 1 (86Box lets this reach -1) */
    INT32  origlength;   /* what the running block started at */
    INT32  autolen;      /* DSP block transfer size auto-init reloads from */
} sb16_chan_snap_t;

typedef struct {
    /* ---- DSP command / reset state machine ---- */
    UINT8  dsp_state;    /* 0 normal · 1 reset asserted · 2 released, 0xAA queued.
                          * We only have the reset line latch, so we never emit 2. */
    UINT8  command;      /* command byte being collected */
    INT8   data_stat;    /* -1 = no command latched, else arguments received */
    UINT8  speaker;
    UINT8  args[8];
    UINT8  test_reg;     /* DSP 0xE4 / 0xE8 */
    UINT8  last_read;    /* last byte handed out of the read FIFO (sbreaddat) */
    UINT8  highspeed;    /* our high-speed latch; 86Box has none → 0 */
    UINT8  prostereo;    /* our A0/A8 latch; 86Box no-ops those on SB16 → 0 */

    /* ---- DSP read FIFO, canonical form: unread bytes left-aligned ----
     * 86Box is a 256-entry ring with wp/rp, we are a 64-entry ring with
     * head/tail/count.  Neither representation is neutral, so the payload
     * carries the byte sequence a guest would read out, in order. */
    UINT16 out_count;
    UINT8  reserved0[2];
    UINT8  out_data[256];

    /* ---- transfer ---- */
    UINT32 freq;         /* current sample rate, Hz */
    INT32  pausetime;    /* DSP 0x80 silence countdown in samples, -1 = idle */
    sb16_chan_snap_t ch8;
    sb16_chan_snap_t ch16;

    /* ---- CT1745 mixer ----
     * 0x80/0x81/0x82 hold the value the GUEST READS, which on the 86Box side is
     * synthesised from the DSP (sb_irqnum / sb_N_dmanum / sb_irqN) rather than
     * taken from its regs[].  The read-visible value is the one that is a fixed
     * point on both axes. */
    UINT8  mix_index;
    UINT8  uart_midi;    /* DSP 0x34-0x37 UART mode (86Box uart_midi); was reserved, 0 */
    UINT8  reserved1[2];
    UINT8  mix_reg[256];

    /* ---- SB16 register files ---- */
    UINT8  ram8051[256]; /* DSP 0xF9 read / 0xFA write */
    UINT8  asp_regs[256];
    UINT8  asp_ram[2048];
    UINT16 asp_ram_index;
    UINT8  asp_mode;
    UINT8  reserved2;
    UINT16 asp_data_len; /* DSP 0x01 — raw bytes the ASP is still swallowing */
    UINT8  e2_value;     /* DSP 0xE2 identify accumulator (dsp_e2) */
    UINT8  e2_count;
} sb16_snap_v2_t;

/* Pin the layout on both axes: the 86Box mirror carries the same assertions, so
 * changing one side alone stops compiling instead of silently mis-decoding. */
_Static_assert(sizeof(sb16_chan_snap_t) == 20, "SB16 channel record must be 20 bytes");
_Static_assert(sizeof(sb16_snap_v2_t) == 3152, "SB16 payload must be 3152 bytes");

static UINT32 sb16_snap_size_fn(void) { return (UINT32)sizeof(sb16_snap_v2_t); }

/* The card and its base are not in the payload.  The stock card hashes to 0 — what
 * every snapshot written before this existed carries (and the 86Box marshalling). */
static UINT32 sb16_snap_fingerprint(void)
{
    if (!SB_IS_PRO && g_card.base == SB16_BASE)
        return 0;
    return ((UINT32)g_card.model << 16) | g_card.base;
}

/* The channel record our single engine channel currently corresponds to. */
static sb16_chan_snap_t *sb16_snap_active_rec(sb16_snap_v2_t *p)
{
    return (sb16.dma.bits == 16) ? &p->ch16 : &p->ch8;
}

static void sb16_snap_save(void *buf)
{
    sb16_snap_v2_t *out = (sb16_snap_v2_t *)buf;

    for (UINTN k = 0; k < sizeof(*out); k++)
        ((UINT8 *)out)[k] = 0;

    out->dsp_state = sb16.reset_state ? 1 : 0;
    out->e2_value  = sb16.e2_value;
    out->e2_count  = sb16.e2_count;
    out->command   = sb16.dsp_cmd.cmd;
    out->data_stat = sb16.dsp_cmd.has_cmd ? (INT8)sb16.dsp_cmd.args_received : (INT8)-1;
    out->speaker   = sb16.speaker;
    for (UINTN i = 0; i < 8; i++)
        out->args[i] = sb16.dsp_cmd.args[i];
    out->test_reg  = sb16.test_reg;
    out->last_read = sb16.last_read;
    out->highspeed = sb16.dma.highspeed ? 1 : 0;
    out->prostereo = sb16.prostereo;

    /* FIFO → left-aligned read order. */
    {
        UINT8 idx = sb16.dsp_out.head;
        UINT16 n  = sb16.dsp_out.count;
        if (n > sizeof(out->out_data)) n = (UINT16)sizeof(out->out_data);
        for (UINT16 i = 0; i < n; i++) {
            out->out_data[i] = sb16.dsp_out.data[idx];
            idx = (UINT8)((idx + 1) % FIFO_SIZE);
        }
        out->out_count = n;
    }

    out->freq = sb16.dma.sample_rate;

    {
        sb16_chan_snap_t *rec = sb16_snap_active_rec(out);
        /* The DSP block transfer size belongs to the channel whether or not a
         * transfer is running — a 0x48 with nothing playing is real state. */
        rec->autolen = (INT32)sb16.autolen;

        /* DSP 0x80 burns sample-times beside the channel, which keeps its
         * state; 86Box is the same (sb_pausetime alone, sb_N_* untouched). */
        out->pausetime  = sb16.silence;
        rec->enable     = (sb16.dma.mode != 0) ? 1 : 0;
        rec->pause      = (sb16.dma.mode != 0 && !sb16.dma.active) ? 1 : 0;
        rec->autoinit   = (sb16.dma.mode == 2) ? 1 : 0;
        rec->output     = sb16.dma.is_output ? 1 : 0;
        rec->format     = sb16.dma.format;
        rec->length     = (INT32)sb16.dma.count;
        rec->origlength = (INT32)sb16.dma.block_length;
    }

    out->mix_index = sb16.mix_index;
    out->uart_midi = sb16.uart_midi ? 1 : 0;
    for (UINTN i = 0; i < 256; i++) {
        out->mix_reg[i]  = sb16.mix_reg[i];
        out->ram8051[i]  = sb16.ram8051[i];
        out->asp_regs[i] = sb16.asp_regs[i];
    }
    for (UINTN i = 0; i < sizeof(sb16.asp_ram); i++)
        out->asp_ram[i] = sb16.asp_ram[i];
    out->asp_ram_index = sb16.asp_ram_index;
    out->asp_mode      = sb16.asp_mode;
    out->asp_data_len  = sb16.asp_data_len;
}

static EFI_STATUS sb16_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(sb16_snap_v2_t)) return EFI_COMPROMISED_DATA;
    const sb16_snap_v2_t *in = (const sb16_snap_v2_t *)buf;

    sb16.reset_state = in->dsp_state ? 1 : 0;
    /* Saves from before dsp_e2 carried 0/0; count 0 means «no E2 since reset»,
     * and that state's value is 0xAA. */
    sb16.e2_value   = (in->e2_count == 0 && in->e2_value == 0) ? 0xAA : in->e2_value;
    sb16.e2_count   = in->e2_count;
    sb16.e2_pending = FALSE;

    sb16.dsp_cmd.cmd           = in->command;
    sb16.dsp_cmd.has_cmd       = (in->data_stat >= 0) ? TRUE : FALSE;
    sb16.dsp_cmd.args_received = (in->data_stat >= 0) ? (UINT8)in->data_stat : 0;
    /* args_needed is a pure function of the command byte — re-derive rather than
     * keep a second ledger that could disagree with dsp_args_needed(). */
    sb16.dsp_cmd.args_needed   = dsp_args_needed(in->command);
    for (UINTN i = 0; i < 8; i++)
        sb16.dsp_cmd.args[i] = in->args[i];

    sb16.speaker        = in->speaker;
    sb16.test_reg       = in->test_reg;
    sb16.last_read      = in->last_read;
    sb16.prostereo      = in->prostereo;
    sb16.dma.highspeed  = in->highspeed ? TRUE : FALSE;

    fifo_reset(&sb16.dsp_out);
    for (UINT16 i = 0; i < in->out_count; i++)
        fifo_put(&sb16.dsp_out, in->out_data[i]);

    sb16.dma.sample_rate = in->freq;

    /* Pick the channel our single engine channel becomes.  An enabled OUTPUT
     * wins — 86Box guarantees at most one of those — then any enabled channel,
     * then whichever one carries block state at all. */
    {
        const sb16_chan_snap_t *rec;
        if      (in->ch16.enable && in->ch16.output) rec = &in->ch16;
        else if (in->ch8.enable  && in->ch8.output)  rec = &in->ch8;
        else if (in->ch16.enable)                    rec = &in->ch16;
        else if (in->ch8.enable)                     rec = &in->ch8;
        else if (in->ch16.autolen || in->ch16.origlength) rec = &in->ch16;
        else                                         rec = &in->ch8;

        sb16.dma.bits      = (rec == &in->ch16) ? 16 : 8;
        sb16.dma.mode      = rec->enable ? (rec->autoinit ? 2 : 1) : 0;
        sb16.dma.active    = (rec->enable && !rec->pause) ? TRUE : FALSE;
        sb16.dma.is_output = rec->output ? TRUE : FALSE;
        sb16_dma_set_format(rec->format);
        sb16.dma.block_length = (UINT16)(rec->origlength < 0 ? 0 : rec->origlength);
        sb16.dma.count        = (UINT16)(rec->length     < 0 ? 0 : rec->length);
        sb16.autolen          = (UINT16)(rec->autolen    < 0 ? 0 : rec->autolen);
    }

    /* A silence period runs beside the channel (on the 8-bit IRQ). */
    sb16.silence = (in->pausetime >= 0) ? in->pausetime : -1;

    sb16.mix_index = in->mix_index;
    sb16.uart_midi = in->uart_midi ? TRUE : FALSE;
    for (UINTN i = 0; i < 256; i++) {
        sb16.mix_reg[i]  = in->mix_reg[i];
        sb16.ram8051[i]  = in->ram8051[i];
        sb16.asp_regs[i] = in->asp_regs[i];
    }
    for (UINTN i = 0; i < sizeof(sb16.asp_ram); i++)
        sb16.asp_ram[i] = in->asp_ram[i];
    sb16.asp_ram_index = in->asp_ram_index;
    sb16.asp_mode      = in->asp_mode;
    sb16.asp_data_len  = in->asp_data_len;

    sb16_dma_set_format(sb16.dma.format);   /* the Pro's channel count reads mixer 0Eh, restored just now */

    /* Derived state.  The PIC line itself belongs to the PIC module (its IRR/ISR
     * already carry our contribution), so restore the flag without re-sparking. */
    mixer_update_irq_dma();
    sb16.irq_pending = (sb16.mix_reg[0x82] & 0x07) != 0;

    /* Host staging is not carried: start the resampler clean at the restored
     * rate and drop whatever samples were mid-flight (see the header comment). */
    resample_set_rate(&sb16.resamp,
                      sb16.dma.sample_rate ? sb16_frame_rate() : 22050,
                      AUDIO_RATE);
    sb16.pcm_buf_len = 0;
    sb16.dma_frac    = 0;
    g_primed         = FALSE;
    sb16_pace_anchor();                   /* §g-clock — the load's G owes nothing */
    g_in.have_r = FALSE;                  /* §audio-in — input staging is host-only too */
    for (int j = 0; j < SRC_N; j++) g_in.jack[j].hn = g_in.jack[j].hi = 0;
    if (sb16.silence >= 0 || sb16.dma.active)   /* DAC or ADC */
        sb16_stream_arm();
    return EFI_SUCCESS;
}

snapshot_device_ops_t sb16_snap_ops = {
    .name        = "sb16",
    .magic       = 0x36314253U,    /* 'SB16' */
    .version     = 2,              /* v1 = raw struct dump, retired */
    .size        = sb16_snap_size_fn,
    .fingerprint = sb16_snap_fingerprint,
    .save        = sb16_snap_save,
    .load        = sb16_snap_load,
};

#if DEBUG_AUDIODBG
/* Raw state copy for the Ctrl+Alt+A audio-diag dump (sb16.h). */
UINT32 sb16_copy_state(void *dst, UINT32 cap)
{
    UINT32 n = (UINT32)sizeof(sb16);
    if (n > cap) n = cap;
    for (UINT32 i = 0; i < n; i++)
        ((UINT8 *)dst)[i] = ((const UINT8 *)&sb16)[i];
    return n;
}

/* Copy the guest DMA buffer the active SB16 channel is cycling (the audio the
 * 8237 is feeding us) for the audio-diag dump — lets us see whether the guest is
 * refilling it or the same bytes are being replayed. */
UINT32 sb16_copy_dma_buffer(void *dst, UINT32 cap, UINT32 *out_phys, UINT32 *out_len)
{
    UINT32 phys = 0, len = 0;
    dma_channel_phys(sb16_active_dma_channel(), &phys, &len);
    if (out_phys) *out_phys = phys;
    if (out_len)  *out_len  = len;
    if (!guest_mem_base || (UINT64)phys + len > g_guest_ram_size) return 0;
    UINT32 n = len < cap ? len : cap;
    for (UINT32 i = 0; i < n; i++) ((UINT8 *)dst)[i] = guest_mem_base[phys + i];
    return n;
}
#endif /* DEBUG_AUDIODBG */
