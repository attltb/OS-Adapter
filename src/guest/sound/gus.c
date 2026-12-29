/*
 * gus.c — Gravis UltraSound GF1.  See gus.h.
 *
 * ★Two clocks, one owner.  The chip state belongs to the BSP and is advanced to G
 * (gus_sync) on every port access and from a one-shot timer aimed at the next thing
 * the guest could notice (voice/ramp IRQ, timer overflow, DMA end) or at most 1 ms
 * away while voices run.  gus_sync leaves 48 kHz frames in a ring, each slot tied to
 * one instant of G; the audio worker reads them 20 ms behind G, as the OPL and the
 * direct DAC do (§opl-gtime).  The worker never touches the chip.
 */

#include "guest/sound/gus.h"
#include "guest/sound/audio.h"
#include "guest/sound/mpu401.h"
#include "guest/ioport.h"
#include "guest/dma/dma.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/timer.h"
#include "tools/tsc.h"
#include "fs/meta.h"
#include <math.h>
#include <stdlib.h>

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

#define GUS_VOICES     32
#define GUS_MIN_VOICES 14
#define GUS_MIX_CHANS  6
#define ICS_MASTER     5
#define ICS_GF1        3

/* The chip's programming model: flat, no pointers, saved as it is. */
typedef struct {
    UINT32 start[GUS_VOICES], end[GUS_VOICES], cur[GUS_VOICES];   /* 20.9 sample position */
    INT32  rstart[GUS_VOICES], rend[GUS_VOICES], rcur[GUS_VOICES];/* 12.10 volume index */
    UINT16 freq[GUS_VOICES], rfreq[GUS_VOICES];
    UINT8  ctrl[GUS_VOICES], rctrl[GUS_VOICES];
    UINT8  pan[GUS_VOICES];
    UINT32 wave_irq, ramp_irq;       /* one bit per voice */

    UINT32 dram_addr, dma_addr;
    UINT8  voice, global, voices, reset;
    UINT8  dma_ctrl;
    UINT8  irq_status;               /* 2X6h: 01 MIDI tx · 02 MIDI rx · 04 T1 · 08 T2 · 80 DMA TC
                                      * (10 · 20 · 40 are derived on read) */
    UINT8  tctrl;                    /* reg 45h */
    UINT8  t_val[2], t_on[2];
    UINT64 t_due[2];                 /* G of the next overflow */

    UINT8  ad_cmd, ad_data, ad_status, ad_timer_ctrl;
    UINT8  mix_ctrl;                 /* 2X0h */
    UINT8  latch_armed;              /* 2XBh takes the very next IOW only (SDK §2.13) */
    UINT8  reg_ctrl, jumper;         /* 2XFh · 2XBh/6 */
    UINT8  gp[4];                    /* 2XBh/1-4 */
    UINT8  sb_2xa, sb_2xc, sb_2xe, sb_ctrl, sb_nmi;
    INT8   irq, irq_midi, dma, dma2; /* −1 = none */
    UINT8  joy_trim;

    UINT8  midi_ctrl, midi_status, midi_data;

    UINT8  dma_running;              /* a transfer waits on the 8237 */
    UINT64 poll_due;                 /* G: DMA TC / MIDI flags land here, 0 = none */
    UINT8  tc_pending;               /* 1 = TC lands at poll_due · 2 = ask the 8237 again there */
    INT8   line_irq, line_midi;      /* the wire currently driven, −1 = low */

    UINT8  ics_addr;
    UINT8  ics_ctrl[GUS_MIX_CHANS][2];
    UINT8  ics_pan[GUS_MIX_CHANS];
    UINT8  ics_att[GUS_MIX_CHANS][2];     /* register value; gain tables derive from it */
    UINT8  ics_att_mode[GUS_MIX_CHANS][2];/* which formula it was written under */
} gf1_t;

static gf1_t  g;
static UINT8 *g_ram;
static UINT32 g_ram_size;
static gus_card_cfg_t g_cfg;
static BOOLEAN g_on;
static INT32  g_vol_q16[4096];
static INT32  g_ics_att_q16[128];
static INT32  g_ics_level[GUS_MIX_CHANS][2];   /* Q16, derived from ics_att */

/* Host-side time keeping: where the chip has got to, and the output grid. */
static UINT64 g_chip_t, g_chip_frac;
static UINT32 g_rate;
static INT32  g_out_l, g_out_r;

#define RING_FRAMES 16384u            /* 341 ms */
#define RING_MASK   (RING_FRAMES - 1u)
static INT16  g_ring[RING_FRAMES][2];
static volatile UINT64 g_ring_head;   /* absolute slot, BSP-advanced */
static UINT64 g_ring_t0;              /* G of slot 0 */
static UINT64 g_out_t, g_out_frac;    /* G of slot g_ring_head */

static UINT64 g_rd;                   /* worker's read slot */
static INT16  g_hold[2];
#define GUS_LAG_US  20000u
#define GUS_SLIP_US 60000u
static volatile UINT8 g_render_busy, g_frozen;

static int    g_timer = -1;
static UINT64 g_timer_due;

static void gus_arm(void);

/* ================================================================== */
/* Interrupts                                                          */
/* ================================================================== */

static void drive(INT8 *line, INT8 irq, BOOLEAN high)
{
    INT8 want = high ? irq : (INT8)-1;
    if (*line == want)
        return;
    if (*line >= 0) {
        gsi_lower((UINT8)(*line == 2 ? 9 : *line));
        gsi_revoke((UINT8)(*line == 2 ? 9 : *line));
    }
    *line = want;
    if (want >= 0)                       /* IRQ 2 on the ISA bus is IRQ 9 on the AT */
        gsi_spark((UINT8)(want == 2 ? 9 : want));
}

static UINT32 voice_mask(void)
{
    return g.voices >= 32 ? 0xFFFFFFFFu : (1u << g.voices) - 1u;
}

/* Master IRQ enable (reset reg bit 2) gates the voices; the latches (2X0h bit 3) gate
 * the card's line (SDK; Staging CheckIrq).  86Box checks neither. */
static void gus_irq_update(void)
{
    BOOLEAN gf1 = FALSE, midi;

    if ((g.reset & 4) && ((g.wave_irq | g.ramp_irq) & voice_mask()))
        gf1 = TRUE;
    if ((g.tctrl & 4) && (g.irq_status & 0x04)) gf1 = TRUE;
    if ((g.tctrl & 8) && (g.irq_status & 0x08)) gf1 = TRUE;
    if ((g.irq_status & 0x80) && (g.dma_ctrl & 0x20)) gf1 = TRUE;

    midi = (g.midi_status & 0x80) != 0;
    if (!(g.mix_ctrl & 0x08))
        gf1 = midi = FALSE;

    if (g.irq == g.irq_midi) {
        drive(&g.line_irq, g.irq, gf1 || midi);
        drive(&g.line_midi, -1, FALSE);
    } else {
        drive(&g.line_irq, g.irq, gf1);
        drive(&g.line_midi, g.irq_midi, midi);
    }
}

static void gus_midi_update(void)
{
    g.midi_status &= (UINT8)~0x80;
    if ((g.midi_ctrl & 0x60) == 0x20 && (g.midi_status & 0x02)) {
        g.midi_status |= 0x80;
        g.irq_status |= 0x01;
    } else
        g.irq_status &= (UINT8)~0x01;
    if ((g.midi_ctrl & 0x80) && (g.midi_status & 0x01)) {
        g.midi_status |= 0x80;
        g.irq_status |= 0x02;
    } else
        g.irq_status &= (UINT8)~0x02;
}

/* ================================================================== */
/* The chip, one output sample at a time                               */
/* ================================================================== */

static inline INT32 ram_s8(UINT32 a)
{
    a &= 0xFFFFF;
    return a < g_ram_size ? (INT32)(INT8)g_ram[a] << 8 : 0;
}

/* 16-bit voices address words: bits 19:18 pick the bank, the rest shift left. */
static inline INT32 ram_s16(UINT32 w)
{
    UINT32 a = (w & 0xC0000) | ((w << 1) & 0x3FFFE);
    INT32 lo = a < g_ram_size ? g_ram[a] : 0;
    INT32 hi = (a + 1) < g_ram_size ? (INT8)g_ram[a + 1] : 0;
    return (hi << 8) | lo;
}

/* One sample, one voice.  Returns TRUE if an IRQ flag went up. */
static inline BOOLEAN voice_step(UINT32 d, INT32 *l, INT32 *r)
{
    BOOLEAN irq = FALSE;
    const UINT32 bit = 1u << d;

    if (!(g.ctrl[d] & 3)) {
        const UINT32 pos = g.cur[d] >> 9, frac = g.cur[d] & 511;
        INT32 s;
        /* 86Box reads only the high byte of a 16-bit sample; the card has all 16 (Staging). */
        if (g.ctrl[d] & 4) {
            s = ram_s16(pos);
            if (!(g.freq[d] >> 10))
                s = (INT32)(((INT64)s * (INT32)(511 - frac) + (INT64)ram_s16(pos + 1) * (INT32)frac) >> 9);
        } else {
            s = ram_s8(pos);
            if (!(g.freq[d] >> 10))
                s = (INT32)(((INT64)s * (INT32)(511 - frac) + (INT64)ram_s8(pos + 1) * (INT32)frac) >> 9);
        }
        /* 86Box: 8-bit sample × 24 × volume, i.e. ×24/256 on our 16-bit scale. */
        {
            INT32 idx = g.rcur[d] >> 10;
            if (idx > 4095 || idx < 0) idx = idx < 0 ? 0 : 4095;
            s = (INT32)(((INT64)s * 24 * g_vol_q16[idx]) >> 24);
        }
        {   /* the 86Box pan law: 15 − p and p, over 7 */
            const INT32 p = g.pan[d];
            *l += (s * (15 - p)) / 7;
            *r += (s * p) / 7;
        }

        if (g.ctrl[d] & 0x40) {
            g.cur[d] -= (UINT32)(g.freq[d] >> 1);
            if (g.cur[d] <= g.start[d]) {
                UINT32 diff = g.start[d] - g.cur[d];
                if (g.ctrl[d] & 8) {
                    if (g.ctrl[d] & 0x10) g.ctrl[d] ^= 0x40;
                    g.cur[d] = (g.ctrl[d] & 0x40) ? g.end[d] - diff : g.start[d] + diff;
                } else if (!(g.rctrl[d] & 4)) {      /* 04 = rollover: keep going */
                    g.ctrl[d] |= 1;
                    g.cur[d] = g.start[d];
                }
                if ((g.ctrl[d] & 0x20) && !(g.wave_irq & bit)) { g.wave_irq |= bit; irq = TRUE; }
            }
        } else {
            g.cur[d] += (UINT32)(g.freq[d] >> 1);
            if (g.cur[d] >= g.end[d]) {
                UINT32 diff = g.cur[d] - g.end[d];
                if (g.ctrl[d] & 8) {
                    if (g.ctrl[d] & 0x10) g.ctrl[d] ^= 0x40;
                    g.cur[d] = (g.ctrl[d] & 0x40) ? g.end[d] - diff : g.start[d] + diff;
                } else if (!(g.rctrl[d] & 4)) {
                    g.ctrl[d] |= 1;
                    g.cur[d] = g.end[d];
                }
                if ((g.ctrl[d] & 0x20) && !(g.wave_irq & bit)) { g.wave_irq |= bit; irq = TRUE; }
            }
        }
    }

    if (!(g.rctrl[d] & 3)) {
        BOOLEAN hit;
        INT32 diff;
        if (g.rctrl[d] & 0x40) {
            g.rcur[d] -= g.rfreq[d];
            hit = g.rcur[d] <= g.rstart[d];
            diff = g.rstart[d] - g.rcur[d];
        } else {
            g.rcur[d] += g.rfreq[d];
            hit = g.rcur[d] >= g.rend[d];
            diff = g.rcur[d] - g.rend[d];
        }
        if (hit) {
            if (!(g.rctrl[d] & 8)) {
                g.rctrl[d] |= 1;
                g.rcur[d] = (g.rctrl[d] & 0x40) ? g.rstart[d] : g.rend[d];
            } else {
                if (g.rctrl[d] & 0x10) g.rctrl[d] ^= 0x40;
                g.rcur[d] = (g.rctrl[d] & 0x40) ? g.rend[d] - diff : g.rstart[d] + diff;
            }
            if ((g.rctrl[d] & 0x20) && !(g.ramp_irq & bit)) { g.ramp_irq |= bit; irq = TRUE; }
        }
    }
    return irq;
}

/* ICS2101: per-channel then master.  86Box gus_ics2101_filter, in Q16. */
static inline void ics_filter(INT32 *pl, INT32 *pr)
{
    const INT64 il = *pl, ir = *pr;
    const UINT8 cl = g.ics_ctrl[ICS_GF1][0], cr = g.ics_ctrl[ICS_GF1][1];
    const INT32 *lv = g_ics_level[ICS_GF1];
    INT64 tl = 0, tr = 0, ml = 0, mr = 0;

    if (!(cl & 0xC)) {
        if (cl & 1) tl += (il * lv[0]) >> 16;
        if (cl & 2) tr += (il * lv[0]) >> 16;
        if (cr & 1) tl += (ir * lv[1]) >> 16;
        if (cr & 2) tr += (ir * lv[1]) >> 16;
    } else if (cl & 2) {
        const INT64 m = (il + ir) / 2;
        tl = (m * lv[cl & 1]) >> 16;
        tr = (m * lv[!(cl & 1)]) >> 16;
    } else {
        tl = (((cl & 1) ? il : ir) * lv[cl & 1]) >> 16;
        tr = (((cl & 1) ? ir : il) * lv[!(cl & 1)]) >> 16;
    }

    {
        const UINT8 ml_c = g.ics_ctrl[ICS_MASTER][0], mr_c = g.ics_ctrl[ICS_MASTER][1];
        const INT32 *mv = g_ics_level[ICS_MASTER];
        if (!(ml_c & 0xC)) {
            if (ml_c & 1) ml += (tl * mv[0]) >> 16;
            if (ml_c & 2) mr += (tl * mv[0]) >> 16;
            if (mr_c & 1) ml += (tr * mv[1]) >> 16;
            if (mr_c & 2) mr += (tr * mv[1]) >> 16;
        } else {
            ml = (((ml_c & 1) ? tl : tr) * mv[ml_c & 1]) >> 16;
            mr = (((ml_c & 1) ? tr : tl) * mv[!(ml_c & 1)]) >> 16;
        }
    }
    *pl = (INT32)ml;
    *pr = (INT32)mr;
}

static inline INT16 clip16(INT32 v)
{
    return (INT16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

/* One 48 kHz slot, holding the chip's latest output (86Box gus_update does the same). */
static inline void ring_emit(void)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    const UINT64 h = g_ring_head;
    INT32 l = g_out_l, r = g_out_r;

    if (g_cfg.model == GUS_MODEL_V37)
        ics_filter(&l, &r);
    g_ring[h & RING_MASK][0] = clip16(l);
    g_ring[h & RING_MASK][1] = clip16(r);
    __atomic_store_n(&g_ring_head, h + 1, __ATOMIC_RELEASE);

    {
        const UINT64 fr = num % AUDIO_RATE + g_out_frac;
        g_out_t += num / AUDIO_RATE + fr / AUDIO_RATE;
        g_out_frac = fr % AUDIO_RATE;
    }
}

static BOOLEAN gus_chip_idle(void)
{
    if ((g.reset & 3) != 3)
        return TRUE;
    for (UINT32 d = 0; d < g.voices; d++)
        if (!(g.ctrl[d] & 3) || !(g.rctrl[d] & 3))
            return FALSE;
    return TRUE;
}

/* Bring voices and the output ring up to `now`. */
static void chip_catch_up(UINT64 now)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    const UINT64 q = num / g_rate, r = num % g_rate;
    BOOLEAN irq = FALSE;

    if (gus_chip_idle()) {
        /* Nothing can change without a port write: silence up to now, without stepping. */
        g_out_l = g_out_r = 0;
        if (now > g_out_t) {
            UINT64 slots = (now - g_out_t) / (num / AUDIO_RATE);
            if (slots > RING_FRAMES) {
                UINT64 skip = slots - RING_FRAMES;
                __atomic_store_n(&g_ring_head, g_ring_head + skip, __ATOMIC_RELEASE);
                g_out_t += (UINT64)(((unsigned __int128)skip * num) / AUDIO_RATE);
            }
            while (g_out_t <= now)
                ring_emit();
        }
        g_chip_t = now;
        g_chip_frac = 0;
        return;
    }

    /* A stall longer than the ring is not worth synthesising sample by sample in one go
     * on the vCPU, but the guest does read the voice position, so it must be stepped. */
    while (g_chip_t + q <= now) {
        INT32 l = 0, r2 = 0;
        const UINT32 n = g.voices;

        while (g_out_t <= g_chip_t)
            ring_emit();

        for (UINT32 d = 0; d < n; d++)
            irq |= voice_step(d, &l, &r2);
        g_out_l = l;
        g_out_r = r2;

        {
            const UINT64 fr = r + g_chip_frac;
            g_chip_t += q + fr / g_rate;
            g_chip_frac = fr % g_rate;
        }
    }
    if (irq)
        gus_irq_update();
}

static void timers_catch_up(UINT64 now)
{
    BOOLEAN flag = FALSE;
    for (int t = 0; t < 2; t++) {
        const UINT64 unit = (t ? 320ull : 80ull) * tsc_per_us;
        if (!g.t_on[t])
            continue;
        while (g.t_due[t] <= now) {
            const UINT64 per = (UINT64)(256u - g.t_val[t]) * unit;
            g.ad_status |= t ? 0x20 : 0x40;
            if (g.tctrl & (t ? 8 : 4)) {
                g.ad_status |= t ? 0x02 : 0x04;
                g.irq_status |= t ? 0x08 : 0x04;
                flag = TRUE;
            }
            g.t_due[t] += per;
            if (now - g.t_due[t] < 0x8000000000000000ull && now - g.t_due[t] > 2 * per)
                g.t_due[t] += ((now - g.t_due[t]) / per) * per;   /* a long stall: flags are sticky */
        }
    }
    if (flag)
        gus_irq_update();
}

static void gus_sync(void)
{
    const UINT64 now = guest_now();
    chip_catch_up(now);
    timers_catch_up(now);
    if (g.poll_due && g.poll_due <= now) {
        g.poll_due = 0;
        if (g.tc_pending == 1)
            g.irq_status |= 0x80;
        else if (g.tc_pending == 2 && g.dma_running && g.dma >= 0) {
            g.tc_pending = 0;
            dma_set_drq((UINT8)g.dma, TRUE);
        }
        g.tc_pending = 0;
        gus_midi_update();
        gus_irq_update();
    }
}

/* ================================================================== */
/* The one-shot                                                        */
/* ================================================================== */

static UINT64 samples_to(UINT32 dist, UINT32 step)
{
    return step ? (UINT64)(dist / step) + 1u : ~0ull;
}

/* G of the next instant the guest could notice anything; 0 = nothing pending. */
static UINT64 next_event(UINT64 now)
{
    UINT64 due = 0;
#define AT(t) do { if (!due || (t) < due) due = (t); } while (0)

    for (int t = 0; t < 2; t++)
        if (g.t_on[t] && (g.tctrl & (t ? 8 : 4)))
            AT(g.t_due[t]);
    if (g.poll_due)
        AT(g.poll_due);

    if (!gus_chip_idle()) {
        const UINT64 per = tsc_per_us * 1000000ull / g_rate + 1u;
        UINT64 best = ~0ull;
        AT(now + 1000ull * tsc_per_us);    /* frames for the ring, at most 1 ms old */
        for (UINT32 d = 0; d < g.voices; d++) {
            if (!(g.ctrl[d] & 3) && (g.ctrl[d] & 0x20) && !(g.wave_irq & (1u << d))) {
                UINT32 dist = (g.ctrl[d] & 0x40) ? (g.cur[d] > g.start[d] ? g.cur[d] - g.start[d] : 0)
                                                 : (g.end[d] > g.cur[d] ? g.end[d] - g.cur[d] : 0);
                UINT64 n = samples_to(dist, (UINT32)(g.freq[d] >> 1));
                if (n < best) best = n;
            }
            if (!(g.rctrl[d] & 3) && (g.rctrl[d] & 0x20) && !(g.ramp_irq & (1u << d))) {
                INT32 dist = (g.rctrl[d] & 0x40) ? g.rcur[d] - g.rstart[d] : g.rend[d] - g.rcur[d];
                UINT64 n = samples_to(dist > 0 ? (UINT32)dist : 0, g.rfreq[d]);
                if (n < best) best = n;
            }
        }
        if (best != ~0ull && best < 100000u)
            AT(g_chip_t + best * per);
    }
#undef AT
    return due;
}

static void gus_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (g_timer >= 0) {                  /* one-shot: off the wheel first (mpu401.c) */
        timer_unregister(g_timer);
        g_timer = -1;
    }
    g_timer_due = 0;
    gus_sync();
    gus_arm();
}

/* Aim the one-shot; only ever earlier than what is armed (a late spurious fire is harmless). */
static void gus_arm(void)
{
    const UINT64 now = guest_now();
    UINT64 due = next_event(now);
    UINT64 us;

    if (!due)
        return;
    if (g_timer >= 0 && g_timer_due && g_timer_due <= due)
        return;
    if (g_timer >= 0) {
        timer_unregister(g_timer);
        g_timer = -1;
    }
    us = due > now ? (due - now) / tsc_per_us + 1u : 1u;
    g_timer = timer_register_bsp(gus_fire, NULL, us);
    g_timer_due = due;
}

/* ================================================================== */
/* DMA                                                                 */
/* ================================================================== */

/* The 8237 serves the request in one call of up to 64 KB, at once, as 86Box does.  End of
 * transfer shows up on the next 80 µs grid point (86Box gus_poll_timer_1 → irqnext). */
static void dma_after(UINT16 bytes)
{
    (void)bytes;
    if (dma_get_tc()) {
        g.dma_running = 0;               /* reg 41h keeps its bit 0, as on both oracles */
        g.tc_pending = 1;
    } else
        g.tc_pending = 2;
    g.poll_due = guest_now() + 80ull * tsc_per_us;
    gus_arm();
}

static UINT16 gus_dma_read8(UINT8 *buf, UINT16 maxlen)
{
    const UINT8 inv = (g.dma_ctrl & 0x80) ? 0x80 : 0;
    const BOOLEAN s16 = (g.dma_ctrl & 0x40) != 0;   /* Staging: only the high byte of a 16-bit sample */

    if (!g.dma_running || (g.dma_ctrl & 2))
        return 0;
    for (UINT32 i = 0; i < maxlen; i++) {
        UINT8 v = buf[i];
        if (inv && (!s16 || (g.dma_addr & 1)))
            v ^= inv;
        if (g.dma_addr < g_ram_size)
            g_ram[g.dma_addr] = v;
        g.dma_addr = (g.dma_addr + 1) & 0xFFFFF;
    }
    dma_after(maxlen);
    return maxlen;
}

static UINT16 gus_dma_write8(UINT8 *buf, UINT16 maxlen)
{
    const UINT8 inv = (g.dma_ctrl & 0x80) ? 0x80 : 0;
    const BOOLEAN s16 = (g.dma_ctrl & 0x40) != 0;

    if (!g.dma_running || !(g.dma_ctrl & 2))
        return 0;
    for (UINT32 i = 0; i < maxlen; i++) {
        UINT8 v = g.dma_addr < g_ram_size ? g_ram[g.dma_addr] : 0;
        if (inv && (!s16 || (g.dma_addr & 1)))
            v ^= inv;
        buf[i] = v;
        g.dma_addr = (g.dma_addr + 1) & 0xFFFFF;
    }
    dma_after(maxlen);
    return maxlen;
}

/* A 16-bit channel with reg 41h bit 2 set: the address counts words (86Box · Staging). */
static inline UINT32 dma_word_addr(void)
{
    return (g.dma_addr & 0xC0000) | ((g.dma_addr & 0x1FFFF) << 1);
}

static UINT16 gus_dma_read16(UINT16 *buf, UINT16 maxwords)
{
    const UINT16 inv = (g.dma_ctrl & 0x80) ? ((g.dma_ctrl & 0x40) ? 0x8000 : 0x8080) : 0;

    if (!g.dma_running || (g.dma_ctrl & 2))
        return 0;
    for (UINT32 i = 0; i < maxwords; i++) {
        UINT16 v = (UINT16)(buf[i] ^ inv);
        UINT32 a = (g.dma_ctrl & 4) ? dma_word_addr() : g.dma_addr;
        if (a < g_ram_size)     g_ram[a]     = (UINT8)v;
        if (a + 1 < g_ram_size) g_ram[a + 1] = (UINT8)(v >> 8);
        g.dma_addr = (g.dma_addr + ((g.dma_ctrl & 4) ? 1u : 2u)) & 0xFFFFF;
    }
    dma_after((UINT16)(maxwords * 2u));
    return (UINT16)(maxwords * 2u);
}

static UINT16 gus_dma_write16(UINT16 *buf, UINT16 maxwords)
{
    const UINT16 inv = (g.dma_ctrl & 0x80) ? ((g.dma_ctrl & 0x40) ? 0x8000 : 0x8080) : 0;

    if (!g.dma_running || !(g.dma_ctrl & 2))
        return 0;
    for (UINT32 i = 0; i < maxwords; i++) {
        UINT32 a = (g.dma_ctrl & 4) ? dma_word_addr() : g.dma_addr;
        UINT16 v = (UINT16)((a < g_ram_size ? g_ram[a] : 0) |
                            ((a + 1 < g_ram_size ? g_ram[a + 1] : 0) << 8));
        buf[i] = (UINT16)(v ^ inv);
        g.dma_addr = (g.dma_addr + ((g.dma_ctrl & 4) ? 1u : 2u)) & 0xFFFFF;
    }
    dma_after((UINT16)(maxwords * 2u));
    return (UINT16)(maxwords * 2u);
}

/* The latches can move the card to another channel; our callbacks follow (sb16 §dma-follow). */
static INT8 g_dma_on = -1;

static void dma_follow(void)
{
    if (g.dma == g_dma_on)
        return;
    if (g_dma_on >= 0)
        dma_unregister_channel((UINT8)g_dma_on);
    g_dma_on = -1;
    if (g.dma >= 0) {
        BOOLEAN ok = g.dma >= 4
                   ? dma_register_channel16((UINT8)g.dma, gus_dma_read16, gus_dma_write16)
                   : dma_register_channel((UINT8)g.dma, gus_dma_read8, gus_dma_write8);
        if (ok)
            g_dma_on = g.dma;
        else
            serial_printf("[GUS] DMA %d is taken by another device — uploads will not move\n", (INT64)g.dma);
    }
}

/* ================================================================== */
/* Ports                                                               */
/* ================================================================== */

static const INT8 k_irqs[8] = { -1, 2, 5, 3, 7, 11, 12, 15 };
static const INT8 k_dmas[8] = { -1, 1, 3, 5, 6, 7, -1, -1 };

/* Power-on and reset leave 14 voices, 44.1 kHz. */
static void set_voices(UINT8 val)
{
    UINT32 n = (val & 63u) + 1u;
    if (n > GUS_VOICES) n = GUS_VOICES;
    if (n < GUS_MIN_VOICES) n = GUS_MIN_VOICES;
    g.voices = (UINT8)n;
    g_rate = 617400u / n;                /* 86Box gusfreqs[]: 44100 at 14 … 19293 at 32 */
}

/* Reg 4Ch bit 0 low resets the GF1, DRAM kept (SDK; Staging Gus::Reset — 86Box only stores
 * the byte).  The latches and the mixer survive. */
static void gf1_reset(void)
{
    for (UINT32 d = 0; d < GUS_VOICES; d++) {
        g.ctrl[d] = g.rctrl[d] = 1;
        g.rcur[d] = 0;
        g.rfreq[d] = 63u * 512u;
        g.pan[d] = 7;
    }
    g.wave_irq = g.ramp_irq = 0;
    g.irq_status = 0;
    g.dma_ctrl = 0;
    if (g.dma_running && g.dma >= 0)
        dma_set_drq((UINT8)g.dma, FALSE);
    g.dma_running = 0;
    g.tc_pending = 0;
    g.poll_due = 0;
    g.tctrl = 0;
    g.t_val[0] = g.t_val[1] = 0xFF;
    g.t_on[0] = g.t_on[1] = 0;
    g.ad_status = g.ad_timer_ctrl = 0;
    g.ad_cmd = 0;
    g.dram_addr = 0;
    g.dma_addr = 0;
    g.voice = 0;
    set_voices(13);
}

static void global_write_lo(UINT8 val)
{
    const UINT32 v = g.voice;
    switch (g.global) {
    case 0x00: g.ctrl[v] = val; break;
    case 0x01: g.freq[v] = (UINT16)((g.freq[v] & 0xFF00) | val); break;
    case 0x02: g.start[v] = (g.start[v] & 0x1F00FFFF) | ((UINT32)val << 16); break;
    case 0x03: g.start[v] = (g.start[v] & 0x1FFFFF00) | val; break;
    case 0x04: g.end[v] = (g.end[v] & 0x1F00FFFF) | ((UINT32)val << 16); break;
    case 0x05: g.end[v] = (g.end[v] & 0x1FFFFF00) | val; break;
    case 0x06: g.rfreq[v] = (UINT16)(((val & 63u) * 512u) >> (3u * (val >> 6))); break;
    case 0x09: g.rcur[v] = (g.rcur[v] & ~(0xFF << 6)) | ((INT32)val << 6); break;
    case 0x0A: g.cur[v] = (g.cur[v] & 0x1F00FFFF) | ((UINT32)val << 16); break;
    case 0x0B: g.cur[v] = (g.cur[v] & 0x1FFFFF00) | val; break;
    case 0x42: g.dma_addr = (g.dma_addr & 0xFF000) | ((UINT32)val << 4); break;
    case 0x43: g.dram_addr = (g.dram_addr & 0xFFF00) | val; break;
    case 0x45: g.tctrl = val; gus_irq_update(); break;
    default: break;
    }
}

static void global_write_hi(UINT8 val)
{
    const UINT32 v = g.voice;
    switch (g.global) {
    case 0x00: {
        const UINT32 bit = 1u << v;
        g.ctrl[v] = val & 0x7F;
        if ((val & 0xA0) == 0xA0) g.wave_irq |= bit; else g.wave_irq &= ~bit;
        gus_irq_update();
        break;
    }
    case 0x01: g.freq[v] = (UINT16)((g.freq[v] & 0xFF) | ((UINT16)val << 8)); break;
    case 0x02: g.start[v] = (g.start[v] & 0x00FFFFFF) | ((UINT32)(val & 0x1F) << 24); break;
    case 0x03: g.start[v] = (g.start[v] & 0x1FFF00FF) | ((UINT32)val << 8); break;
    case 0x04: g.end[v] = (g.end[v] & 0x00FFFFFF) | ((UINT32)(val & 0x1F) << 24); break;
    case 0x05: g.end[v] = (g.end[v] & 0x1FFF00FF) | ((UINT32)val << 8); break;
    case 0x06: g.rfreq[v] = (UINT16)(((val & 63u) * 1024u) >> (3u * (val >> 6))); break;
    case 0x07: g.rstart[v] = (INT32)val << 14; break;
    case 0x08: g.rend[v] = (INT32)val << 14; break;
    case 0x09: g.rcur[v] = (g.rcur[v] & ~(0xFF << 14)) | ((INT32)val << 14); break;
    case 0x0A: g.cur[v] = (g.cur[v] & 0x00FFFFFF) | ((UINT32)(val & 0x1F) << 24); break;
    case 0x0B: g.cur[v] = (g.cur[v] & 0x1FFF00FF) | ((UINT32)val << 8); break;
    case 0x0C: g.pan[v] = val & 0x0F; break;
    case 0x0D: {
        const UINT32 bit = 1u << v;
        g.rctrl[v] = val & 0x7F;
        if ((val & 0xA0) == 0xA0) g.ramp_irq |= bit; else g.ramp_irq &= ~bit;
        gus_irq_update();
        break;
    }
    case 0x0E:
        set_voices(val);
        g.global = val;                  /* both oracles: Jazz Jackrabbit reads it back */
        break;
    case 0x41:
        g.dma_ctrl = val;
        if (g.dma >= 0) {
            if ((val & 1) && !g.dma_running) {
                g.dma_running = 1;
                dma_set_drq((UINT8)g.dma, TRUE);   /* held until the 8237 channel is unmasked */
            } else if (!(val & 1) && g.dma_running) {
                g.dma_running = 0;
                dma_set_drq((UINT8)g.dma, FALSE);
            }
        }
        break;
    case 0x42: g.dma_addr = (g.dma_addr & 0x00FF0) | ((UINT32)val << 12); break;
    case 0x43: g.dram_addr = (g.dram_addr & 0xF00FF) | ((UINT32)val << 8); break;
    case 0x44: g.dram_addr = (g.dram_addr & 0x0FFFF) | ((UINT32)(val & 0x0F) << 16); break;
    case 0x45:
        if (!(val & 4)) g.irq_status &= (UINT8)~0x04;
        if (!(val & 8)) g.irq_status &= (UINT8)~0x08;
        if (!(val & 0x20)) g.ad_status &= (UINT8)~0x18;
        if (!(val & 0x02)) g.ad_status &= (UINT8)~0x01;
        g.tctrl = val;
        g.sb_ctrl = val;
        gus_irq_update();
        break;
    case 0x46: g.t_val[0] = val; break;    /* the count; 2X9h starts it (Staging · SDK) */
    case 0x47: g.t_val[1] = val; break;
    case 0x4B: g.joy_trim = val; break;
    case 0x4C:
        g.reset = val;
        if (!(val & 1)) {
            gf1_reset();
            gus_irq_update();
        }
        break;
    default: break;
    }
}

static void ad_timer_write(UINT8 val)
{
    if (val & 0x80) {
        g.ad_status &= (UINT8)~0x60;
        return;
    }
    g.ad_timer_ctrl = val;
    for (int t = 0; t < 2; t++) {
        const UINT8 run = t ? 2 : 1;
        if (val & run) {
            if (!g.t_on[t]) {
                g.t_on[t] = 1;
                g.t_due[t] = guest_now() + (UINT64)(256u - g.t_val[t]) * (t ? 320ull : 80ull) * tsc_per_us;
            }
        } else
            g.t_on[t] = 0;
    }
}

static void ics_recalc(UINT32 ch, UINT32 lr, UINT32 mode)
{
    const INT32 a = g_ics_att_q16[g.ics_att[ch][lr] & 0x7F];
    static const UINT16 pan_q16[17] = {   /* 86Box ics2101_pan × 65536 */
        23253, 23253, 23253, 24631, 31008, 34791, 39037, 43800, 46396,
        49145, 52057, 55142, 58409, 61870, 65535, 65535, 65535 };
    const UINT32 p = g.ics_pan[ch] & 0x0F;
    switch (mode) {
    case 0: g_ics_level[ch][lr] = a; break;
    case 4: g_ics_level[ch][0] = g_ics_level[ch][1] = a; break;
    case 8:
        g_ics_level[ch][0] = (INT32)(((INT64)a * pan_q16[p + 1]) >> 16);
        g_ics_level[ch][1] = (INT32)(((INT64)a * pan_q16[16 - p]) >> 16);
        break;
    default: break;
    }
}

static void ics_data(UINT8 val)
{
    const UINT32 ch = (g.ics_addr >> 3) & 7, lr = g.ics_addr & 1;
    if (ch >= GUS_MIX_CHANS)
        return;
    switch (g.ics_addr & 6) {
    case 0:
        g.ics_ctrl[ch][lr] = val & 0x0F;
        if (lr == 0 && (val & 0x0C))
            g.ics_ctrl[ch][1] = val & 0x0F;
        break;
    case 2: {
        const UINT32 mode = g.ics_ctrl[ch][lr] & 0x0C;
        g.ics_att[ch][lr] = val & 0x7F;
        g.ics_att_mode[ch][lr] = (UINT8)mode;
        if (mode != 0) {
            g.ics_att[ch][!lr] = val & 0x7F;
            g.ics_att_mode[ch][!lr] = (UINT8)mode;
        }
        ics_recalc(ch, lr, mode);
        break;
    }
    case 4:
        g.ics_pan[ch] = val & 0x0F;
        break;
    default: break;
    }
}

/* The SB-emulation interrupt.  SBOS would rather have an NMI; the machine has no NMI source,
 * so sb_nmi routes nowhere — reported once. */
static void sb_emu_irq(void)
{
    static BOOLEAN said;
    if (g.sb_nmi) {
        if (!said) {
            said = TRUE;
            serial_print("[GUS] SB-emulation NMI asked for; no NMI source — dropped\n");
        }
    } else if (g.irq >= 0 && (g.mix_ctrl & 0x08))
        gsi_spark((UINT8)(g.irq == 2 ? 9 : g.irq));
}

static UINT16 normal_port(UINT16 port)
{
    return (port == 0x388 || port == 0x389) ? port : (UINT16)(port & 0xF0F);
}

static void gus_io_write(UINT16 addr, UINT8 val)
{
    const UINT16 port = normal_port(addr);
    const UINT8 armed = g.latch_armed;

    gus_sync();
    if (port != 0x200)
        g.latch_armed = 0;

    switch (port) {
    case 0x300: {
        const UINT8 old = g.midi_ctrl;
        g.midi_ctrl = val;
        if ((val & 3) == 3)
            g.midi_status = 0;
        else if ((old & 3) == 3)
            g.midi_status |= 0x02;       /* out of master reset: transmitter empty */
        g.poll_due = guest_now() + 80ull * tsc_per_us;
        break;
    }
    case 0x301:
        g.midi_data = val;
        mpu401_sb_midi_out(val);
        g.midi_status |= (g.mix_ctrl & 0x20) ? 0x01 : 0x02;
        g.poll_due = guest_now() + 80ull * tsc_per_us;
        break;
    case 0x302: g.voice = val & 31; break;
    case 0x303: g.global = val; break;
    case 0x304: global_write_lo(val); break;
    case 0x305: global_write_hi(val); break;
    case 0x307:
        if (g.dram_addr < g_ram_size)
            g_ram[g.dram_addr] = val;
        break;
    case 0x306:
        if (g_cfg.model == GUS_MODEL_V37)
            ics_data(val);
        break;
    case 0x706:
        if (g_cfg.model == GUS_MODEL_V37)
            g.ics_addr = val & 0x3F;
        break;
    case 0x200:
        g.mix_ctrl = val;
        g.latch_armed = 1;
        gus_irq_update();
        break;
    case 0x206:
        g.ad_status |= 0x08;
        if (g.sb_ctrl & 0x20) sb_emu_irq();
        break;
    case 0x208:
    case 0x388:
        g.ad_cmd = val;
        break;
    case 0x209:
    case 0x389:
        if ((g.tctrl & 1) || g.ad_cmd != 4) {
            g.ad_data = val;
            g.ad_status |= 0x01;
            if (g.sb_ctrl & 0x02) sb_emu_irq();
        } else
            ad_timer_write(val);
        break;
    case 0x20A: g.sb_2xa = val; break;
    case 0x20B:
        switch (g_cfg.model == GUS_MODEL_V37 ? (g.reg_ctrl & 7) : 0) {
        case 0:
            if (!armed)
                break;
            if (g.mix_ctrl & 0x40) {
                g.irq = k_irqs[val & 7];
                if (val & 0x40) {
                    if (g.irq == -1)
                        g.irq = k_irqs[(val >> 3) & 7];
                    g.irq_midi = g.irq;
                } else
                    g.irq_midi = k_irqs[(val >> 3) & 7];
                g.sb_nmi = val & 0x80;
                gus_irq_update();
            } else {
                g.dma = k_dmas[val & 7];
                if (val & 0x40) {
                    if (g.dma == -1)
                        g.dma = k_dmas[(val >> 3) & 7];
                    g.dma2 = g.dma;
                } else
                    g.dma2 = k_dmas[(val >> 3) & 7];
                dma_follow();
            }
            break;
        case 1: case 2: case 3: case 4:
            g.gp[(g.reg_ctrl & 7) - 1] = val;
            break;
        case 6:
            g.jumper = val;              /* MIDI / game port decode: only the byte, for now */
            break;
        default: break;
        }
        break;
    case 0x20C:
        g.ad_status |= 0x10;
        if (g.sb_ctrl & 0x20) sb_emu_irq();
        g.sb_2xc = val;
        break;
    case 0x20D: g.sb_2xc = val; break;
    case 0x20E: g.sb_2xe = val; break;
    case 0x20F:
        if (g_cfg.model == GUS_MODEL_V37)
            g.reg_ctrl = val;
        break;
    default: break;
    }
    if (port != 0x307 && port != 0x302 && port != 0x303)   /* a PIO upload is all 0x307 */
        gus_arm();
}

static UINT8 global_read_lo(void)
{
    const UINT32 v = g.voice;
    switch (g.global) {
    case 0x82: return (UINT8)(g.start[v] >> 16);
    case 0x83: return (UINT8)g.start[v];
    case 0x89: return (UINT8)(g.rcur[v] >> 6);
    case 0x8A: return (UINT8)(g.cur[v] >> 16);
    case 0x8B: return (UINT8)g.cur[v];
    default:   return 0xFF;
    }
}

/* Reg 8Fh: bit 7 clear = wave IRQ pending, bit 6 clear = ramp, low bits = which voice;
 * reading clears that voice's flags.  (Staging; 86Box sets bit 7 when both pend.) */
static UINT8 irq_source_read(void)
{
    const UINT32 pend = (g.wave_irq | g.ramp_irq) & voice_mask();
    UINT8 val = 0xE0;
    if (pend) {
        const UINT32 d = (UINT32)__builtin_ctz(pend), bit = 1u << d;
        val = (UINT8)(0x20 | d);
        if (!(g.wave_irq & bit)) val |= 0x80;
        if (!(g.ramp_irq & bit)) val |= 0x40;
        g.wave_irq &= ~bit;
        g.ramp_irq &= ~bit;
        gus_irq_update();
    }
    return val;
}

static UINT8 global_read_hi(void)
{
    const UINT32 v = g.voice;
    switch (g.global) {
    case 0x80: return (UINT8)(g.ctrl[v] | ((g.wave_irq >> v) & 1u ? 0x80 : 0));
    case 0x82: return (UINT8)(g.start[v] >> 24);
    case 0x83: return (UINT8)(g.start[v] >> 8);
    case 0x89: return (UINT8)(g.rcur[v] >> 14);
    case 0x8A: return (UINT8)(g.cur[v] >> 24);
    case 0x8B: return (UINT8)(g.cur[v] >> 8);
    case 0x8C: return g.pan[v];
    case 0x8D: return (UINT8)(g.rctrl[v] | ((g.ramp_irq >> v) & 1u ? 0x80 : 0));
    case 0x8F: return irq_source_read();
    case 0x41: {
        UINT8 val = (UINT8)((g.dma_ctrl & ~0x40) | ((g.irq_status & 0x80) ? 0x40 : 0));
        g.irq_status &= (UINT8)~0x80;
        gus_irq_update();
        return val;
    }
    case 0x45: return g.tctrl;
    case 0x49: return 0;
    case 0x4B: return g.joy_trim;
    case 0x4C: return g.reset;
    default:   return 0xFF;
    }
}

static UINT8 gus_io_read(UINT16 addr)
{
    const UINT16 port = normal_port(addr);
    UINT8 val = 0xFF;

    gus_sync();
    switch (port) {
    case 0x300: val = g.midi_status; break;
    case 0x301: val = 0; break;
    case 0x200: val = 0; break;
    case 0x206: {
        const UINT32 m = voice_mask();
        val = g.irq_status & (UINT8)~0x70;
        if (g.ad_status & 0x19)  val |= 0x10;
        if (g.wave_irq & m)      val |= 0x20;
        if (g.ramp_irq & m)      val |= 0x40;
        break;
    }
    case 0x20F: val = g_cfg.model == GUS_MODEL_V37 ? g.jumper : 0xFF; break;
    case 0x302: val = g.voice; break;
    case 0x303: val = g.global; break;
    case 0x304: val = global_read_lo(); break;
    case 0x305: val = global_read_hi(); break;
    case 0x306:
    case 0x706: val = g_cfg.model == GUS_MODEL_V37 ? 0x06 : 0xFF; break;
    case 0x307: val = g.dram_addr < g_ram_size ? g_ram[g.dram_addr] : 0; break;
    case 0x309: val = 0; break;
    case 0x20B:
        if (g_cfg.model == GUS_MODEL_V37 && (g.reg_ctrl & 7) >= 1 && (g.reg_ctrl & 7) <= 4)
            val = g.gp[(g.reg_ctrl & 7) - 1];
        break;
    case 0x20C:
        val = g.sb_2xc;
        if (g.reg_ctrl & 0x20)
            g.sb_2xc &= 0x80;
        break;
    case 0x20E: val = g.sb_2xe; break;
    case 0x208:
    case 0x388:
        if (g.tctrl & 1)
            val = g.sb_2xa;
        else {
            val = g.ad_status & (UINT8)~(g.ad_timer_ctrl & 0x60);
            if (val & 0x60)
                val |= 0x80;
        }
        break;
    case 0x209:
        g.ad_status &= (UINT8)~0x01;
        val = g.ad_data;
        break;
    case 0x389: val = g.ad_data; break;
    case 0x20A: val = g.ad_cmd; break;
    default: break;
    }
    if (port != 0x307 && port != 0x302 && port != 0x303)
        gus_arm();
    return val;
}

/* ================================================================== */
/* Audio worker                                                        */
/* ================================================================== */

static void gus_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;
    if (__atomic_load_n(&g_frozen, __ATOMIC_ACQUIRE)) {
        for (UINT32 i = 0; i < frames * 2u; i++)
            buf[i] = 0;
        return;
    }
    __atomic_store_n(&g_render_busy, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_frozen, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_render_busy, 0, __ATOMIC_RELEASE);
        for (UINT32 i = 0; i < frames * 2u; i++)
            buf[i] = 0;
        return;
    }

    {
        const UINT64 now = guest_now(), lag = gtime_lag_tsc(GUS_LAG_US);
        const UINT64 t0 = g_ring_t0;
        const UINT64 num = tsc_per_us * 1000000ull;
        const UINT64 target_t = now > t0 + lag ? now - lag - t0 : 0;
        const UINT64 target = (UINT64)(((unsigned __int128)target_t * AUDIO_RATE) / num);
        const UINT64 slip = (UINT64)GUS_SLIP_US * AUDIO_RATE / 1000000u;
        const UINT64 head = __atomic_load_n(&g_ring_head, __ATOMIC_ACQUIRE);

        if (g_rd + slip < target || g_rd > target + slip)
            g_rd = target;
        for (UINT32 i = 0; i < frames; i++) {
            /* older than the ring holds (a long stall): jump to what is there */
            if (head - g_rd > RING_FRAMES && g_rd < head)
                g_rd = head - RING_FRAMES;
            if (g_rd < head) {
                g_hold[0] = g_ring[g_rd & RING_MASK][0];
                g_hold[1] = g_ring[g_rd & RING_MASK][1];
                g_rd++;
            } else {                     /* ran dry (nothing playing): ease off the last value */
                g_hold[0] = (INT16)(g_hold[0] - g_hold[0] / 64);
                g_hold[1] = (INT16)(g_hold[1] - g_hold[1] / 64);
            }
            buf[i * 2u]     = g_hold[0];
            buf[i * 2u + 1] = g_hold[1];
        }
    }
    __atomic_store_n(&g_render_busy, 0, __ATOMIC_RELEASE);
}

/* ================================================================== */
/* Snapshot                                                            */
/* ================================================================== */

typedef struct {
    UINT32 ram_size;
    UINT32 reserved;
    UINT64 chip_t, chip_frac;
    INT32  out_l, out_r;
    gf1_t  chip;
} gus_snap_t;

static UINT32 gus_snap_size(void)
{
    return (UINT32)sizeof(gus_snap_t) + g_ram_size;
}

static EFI_STATUS gus_snap_save(struct meta_file *f)
{
    static gus_snap_t m;
    EFI_STATUS st;
    m.ram_size = g_ram_size;
    m.reserved = 0;
    m.chip_t = g_chip_t;
    m.chip_frac = g_chip_frac;
    m.out_l = g_out_l;
    m.out_r = g_out_r;
    m.chip = g;
    st = meta_write(f, &m, sizeof(m));
    if (EFI_ERROR(st))
        return st;
    return meta_write(f, g_ram, g_ram_size);
}

static void ring_restart(UINT64 now)
{
    g_ring_t0 = now;
    g_out_t = now;
    g_out_frac = 0;
    g_rd = 0;
    __atomic_store_n(&g_ring_head, 0, __ATOMIC_RELEASE);
}

static EFI_STATUS gus_snap_load(struct meta_file *f, UINT32 size)
{
    static gus_snap_t m;
    UINTN got = 0;
    EFI_STATUS st;

    if (size != gus_snap_size())
        return EFI_COMPROMISED_DATA;
    st = meta_read(f, &m, sizeof(m), &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof(m) || m.ram_size != g_ram_size) return EFI_END_OF_FILE;

    __atomic_store_n(&g_frozen, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_render_busy, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();

    got = 0;
    st = meta_read(f, g_ram, g_ram_size, &got);
    if (!EFI_ERROR(st) && got != g_ram_size)
        st = EFI_END_OF_FILE;
    if (!EFI_ERROR(st)) {
        g = m.chip;
        g_chip_t = m.chip_t;
        g_chip_frac = m.chip_frac;
        g_out_l = m.out_l;
        g_out_r = m.out_r;
        set_voices((UINT8)(g.voices - 1u));
        ring_restart(guest_now());
        dma_follow();
        for (UINT32 ch = 0; ch < GUS_MIX_CHANS; ch++)
            for (UINT32 lr = 0; lr < 2; lr++)
                ics_recalc(ch, lr, g.ics_att_mode[ch][lr]);
        if (g_timer >= 0) {
            timer_unregister(g_timer);
            g_timer = -1;
        }
        g_timer_due = 0;
        gus_arm();
    }
    __atomic_store_n(&g_frozen, 0, __ATOMIC_RELEASE);
    return st;
}

static snapshot_device_ops_t gus_snap_ops = {
    .name        = "gus",
    .magic       = 0x31465347U,    /* 'GSF1' */
    .version     = 1,
    .size        = gus_snap_size,
    .fingerprint = NULL,
    .save_stream = gus_snap_save,
    .load_stream = gus_snap_load,
};

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

static void port_claim(UINT16 p)
{
    ioport_set_read8(p, gus_io_read);
    ioport_set_write8(p, gus_io_write);
}

void gus_init(const gus_card_cfg_t *cfg)
{
    double out = 1.0;

    if (g_on || !cfg)
        return;
    g_cfg = *cfg;
    g_ram_size = (UINT32)g_cfg.ram_kb * 1024u;
    g_ram = calloc(1, g_ram_size);
    if (!g_ram) {
        serial_print("[GUS] no memory for the card's DRAM\n");
        return;
    }

    /* 86Box vol16bit: 0.0235 dB steps down from 1.0. */
    for (int c = 4095; c >= 0; c--) {
        g_vol_q16[c] = (INT32)(out * 65536.0);
        out /= 1.002709201;
    }
    /* 86Box ics2101_att */
    for (int i = 0; i < 128; i++) {
        double gain = (127 - i) * -0.5;
        if (i < 16)
            for (int j = 0; j < 16 - i; j++)
                gain += -0.5 - 0.13603 * (j + 1);
        g_ics_att_q16[i] = (INT32)(pow(10.0, gain / 20.0) * 65536.0);
    }
    for (UINT32 ch = 0; ch < GUS_MIX_CHANS; ch++) {
        g.ics_ctrl[ch][0] = 1;
        g.ics_ctrl[ch][1] = 2;
        g.ics_pan[ch] = 7;
        g.ics_att[ch][0] = g.ics_att[ch][1] = 0x7F;
        g_ics_level[ch][0] = g_ics_level[ch][1] = 65536;
    }

    g.line_irq = g.line_midi = -1;
    g.irq = g.irq_midi = (INT8)g_cfg.irq;
    g.dma = g.dma2 = (INT8)g_cfg.dma;
    g.mix_ctrl = 0x0B;                   /* Staging MixControlRegisterDefaultState */
    g.jumper = 0x06;
    g.joy_trim = 29;
    gf1_reset();
    g.global = 0;

    ring_restart(guest_now());
    g_chip_t = guest_now();

    for (UINT16 p = g_cfg.base; p < g_cfg.base + 16; p++)
        port_claim(p);
    for (UINT16 p = g_cfg.base + 0x100; p < g_cfg.base + 0x110; p++)
        port_claim(p);
    port_claim((UINT16)(g_cfg.base + 0x506));
    if (g_cfg.adlib) {
        port_claim(0x388);
        port_claim(0x389);
    }
    dma_follow();
    /* §vol-staging: one centred voice, ours −25.9 dBFS (mean of L/R) · Staging −20.65: +5.2 dB.
     * Hard-panned voices end up about 3 dB over Staging: the pan law stays 86Box's. */
    audio_register_source(gus_render, NULL, 466);
    snapshot_register(&gus_snap_ops);
    g_on = TRUE;
    serial_printf("[GUS] %a at %x, IRQ %d, DMA %d, %d KB DRAM\n",
                  g_cfg.model == GUS_MODEL_V37 ? "UltraSound rev 3.7" : "UltraSound",
                  (UINT64)g_cfg.base, (INT64)g.irq, (INT64)g.dma, (INT64)g_cfg.ram_kb);
}
