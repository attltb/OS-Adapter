/*
 * audio.c — Common audio output layer.
 *
 * Mixes registered sound sources and feeds the result to the host
 * HDA controller.  See audio.h for the design overview.
 */

#include "tools/hist.h"
#include "config/setup_cfg.h"
#include <string.h>
#include <unistd.h>
#include "config/host_cfg.h"   /* §host-vol */
#include "guest/sound/audio.h"
#include "guest/sound/audio_capture.h"
#include "guest/sound/audio_out.h"     /* §g-mix — G mix → wall-clock output */
#include "tools/vidcap.h"            /* §vidcap — the recording's tap on the G mix */
#include "tools/gtime.h"             /* §g-mix — the mixer renders on G */
#include "guest/sound/sb16.h"        /* sb16_copy_state — audio-diag dump */
#include "guest/pic/pic.h"           /* pic_debug_state / pic_copy_ring */
#include "guest/dma/dma.h"           /* dma_copy_state — audio-diag dump */
#include "guest/debug/devlog.h"      /* devlog_copy — audio-diag event ring */
#include "guest/debug/irqev.h"       /* irqev_dump_file — gated by DEBUG_IRQEV */
#include "fs/meta.h"                 /* meta_write_file — audio-diag dump */
#include "host/audio.h"
#include "tools/timer.h"
#include "guest/quiesce.h"   /* §quiesce — 정숙 ack 게이트 */
#include <stdlib.h>              /* getenv — §steer-check */
#include "tools/tsc.h"
#include "tools/serial.h"
#include "ui/ui.h"

/* ================================================================== */
/* Source table                                                         */
/* ================================================================== */

typedef struct {
    audio_render_fn render;
    void           *ctx;
    UINT32          gain_q8_8;   /* Q8.8 mix-down multiplier */
    BOOLEAN         active;
} audio_src_t;

static audio_src_t sources[AUDIO_MAX_SOURCES];
static int source_count;

/* ================================================================== */
/* Mixing buffers                                                      */
/* ================================================================== */

/*
 * Maximum frames we ever render in a single tick.
 * Nominal is AUDIO_FRAMES_PER_TICK (192), but drift compensation may
 * request slightly more.  256 gives comfortable headroom.
 */
#define MAX_FRAMES  256

/* §g-mix — G frames one tick may render (0.25 s): Fast Forward ×8 is 1536 per 4 ms tick;
 * a longer gap is a jump the sources' cursors re-anchor across. */
#define G_MAX_FRAMES  (AUDIO_RATE / 4)

/* Per-source render target (interleaved stereo INT16) */
static INT16 src_buf[MAX_FRAMES * AUDIO_CHANNELS];

/* Summation buffer (INT32 to avoid intermediate clipping) */
static INT32 mix_buf32[MAX_FRAMES * AUDIO_CHANNELS];

/* Final INT16 output after clipping */
static INT16 out_buf[MAX_FRAMES * AUDIO_CHANNELS];

#if DEBUG_AUDIODBG
/* ---- Self-contained mixed-output capture ring (Ctrl+Alt+A) ---------- *
 * The shared audio_capture.c ring is PMM-backed and stubbed out in the
 * dev-box link (machine_stubs.c), so the audio-diag hotkey carries its own
 * plain-.bss ring: the last OUTCAP_SECONDS of post-clip mixed output, which
 * audio_diag_capture() linearizes into /AUDIO.WAV.  This is the waveform we
 * actually hand to ALSA — the ground truth for "is our output the cut+repeat,
 * or is it after us". */
#define OUTCAP_SECONDS  4
#define OUTCAP_SAMPLES  (OUTCAP_SECONDS * AUDIO_RATE * AUDIO_CHANNELS)
static INT16  outcap[OUTCAP_SAMPLES];
static UINT32 outcap_widx;
static UINT64 outcap_total;

static void outcap_push(const INT16 *s, UINT32 frames)
{
    UINT32 n = frames * AUDIO_CHANNELS;
    for (UINT32 i = 0; i < n; i++) {
        outcap[outcap_widx] = s[i];
        if (++outcap_widx >= OUTCAP_SAMPLES) outcap_widx = 0;
    }
    outcap_total += n;
}

static void wav44(UINT8 *h, UINT32 payload)
{
    UINT32 rate = AUDIO_RATE, ch = AUDIO_CHANNELS;
    UINT32 byterate = rate * ch * 2; UINT32 blockalign = ch * 2;
    UINT32 riff = 36 + payload;
    h[0]='R';h[1]='I';h[2]='F';h[3]='F';
    h[4]=riff;h[5]=riff>>8;h[6]=riff>>16;h[7]=riff>>24;
    h[8]='W';h[9]='A';h[10]='V';h[11]='E';
    h[12]='f';h[13]='m';h[14]='t';h[15]=' ';
    h[16]=16;h[17]=0;h[18]=0;h[19]=0; h[20]=1;h[21]=0;
    h[22]=ch;h[23]=0;
    h[24]=rate;h[25]=rate>>8;h[26]=rate>>16;h[27]=rate>>24;
    h[28]=byterate;h[29]=byterate>>8;h[30]=byterate>>16;h[31]=byterate>>24;
    h[32]=blockalign;h[33]=blockalign>>8; h[34]=16;h[35]=0;
    h[36]='d';h[37]='a';h[38]='t';h[39]='a';
    h[40]=payload;h[41]=payload>>8;h[42]=payload>>16;h[43]=payload>>24;
}
#endif /* DEBUG_AUDIODBG */

/* ================================================================== */
/* HDA output state                                                    */
/* ================================================================== */

static BOOLEAN host_audio_running;     /* TRUE after first host_audio_start_output() */
static UINT32  write_pos;       /* Software write position in ring buf */

/* ================================================================== */
/* Helpers                                                             */
/* ================================================================== */

static inline INT16 clip16(INT32 v)
{
    if (v > 32767)  return 32767;
    if (v < -32768) return -32768;
    return (INT16)v;
}

/* ================================================================== */
/* Tick callback (BSP timer, runs every AUDIO_TICK_US)                  */
/* ================================================================== */

/* Track audio_tick wall-clock interval to detect "we were just delayed"
 * — when our own VM/QEMU was slow and audio_tick couldn't fire on
 * schedule.  Guest vs host TSC comparison would NOT work for this
 * because KVM typically passes TSC through (both equal host wall
 * clock); this catches the missed-deadline case from our own
 * perspective regardless of cause. */
static UINT64 audio_tick_last_host_tsc;

/* Re-entry guard for audio_tick.  audio_tick is registered as a non-BSP
 * host timer (timer_register_host), so it may dispatch to any idle AP.
 * The inner lock serializes execution, but a serialized second call
 * would still advance pcm_buf, HDA write_pos, OPL3 envelope by an
 * extra tick worth — drop the second one. */
static volatile UINT32 audio_tick_running = 0;

/* §quiesce — 스냅샷의 「정숙 ack」 (guest/quiesce.h).  audio_tick 은 게스트
 * 정지 중에도 도는 HOST 도메인이고, 만지는 것이 SB16 · 8237 · OPL3 · cdda ·
 * PIC(IRQ5) 다 — 저장이 진행되는 동안 바뀌면 교환 이미지가 «한 번도 존재한 적
 * 없는 기계» 가 된다.  ★본문이 아니라 등록 지점을 감싼다: 본문은 이른 return 이
 * 넷이라 하나만 빠뜨려도 게이트가 열린 채 남는다.  래퍼는 출구가 하나다. */
static UINT32 g_alarm_frames, g_alarm_pos;   /* 경보음 — 남은 프레임 · 파형 위치 */
void audio_alarm(UINT32 ms)
{
    const UINT32 n = (UINT32)(((UINT64)ms * AUDIO_RATE) / 1000u);
    if (__atomic_load_n(&g_alarm_frames, __ATOMIC_RELAXED) < n) __atomic_store_n(&g_alarm_frames, n, __ATOMIC_RELAXED);
}
static void audio_tick(void *arg, UINT64 sched);
extern void host_pin_keep_wide(void);    /* host/cpu_pin.h */
#ifdef _WIN32
extern void osa_thread_sound(void);      /* host/win/compat.c */
#endif
static void audio_tick_quiesceable(void *arg, UINT64 sched)
{
#ifdef _WIN32
    { static __thread int up; if (!up) { up = 1; osa_thread_sound(); } }
#endif
    host_pin_keep_wide();                /* §multi-cores — not onto the virtual CPU's core: other machines may play through us */
    guest_dev_enter();
    audio_tick(arg, sched);
    guest_dev_leave();
}

/* `frames` of out_buf → the rings of the diagnostics and the host's device. */
static UINT32 speaker_out(UINT32 frames, BOOLEAN alarm)
{
    /* ---- Mirror to capture ring (DEBUG_MODE only — no-op otherwise) ---- */
    audio_capture_push(out_buf, frames);
#if DEBUG_AUDIODBG
    outcap_push(out_buf, frames);   /* dev-box mixed-output ring (Ctrl+Alt+A WAV) */
#endif /* DEBUG_AUDIODBG */

    /* ---- §host-vol — bare metal's volume: the speaker only (the recording and the rings above took the mix as it is),
     * a straight ramp over the tick so a step does not click; the alarm plays at full. */
    {
        static INT32 g_prev = -1;
        const INT32 g1 = alarm ? 32768 : (INT32)host_vol_gain_q15();
        const INT32 g0 = g_prev < 0 ? g1 : g_prev;
        g_prev = g1;
        if (g0 != 32768 || g1 != 32768)
            for (UINT32 f = 0; f < frames; f++) {
                const INT32 g = g0 + (INT32)((INT64)(g1 - g0) * (INT64)(f + 1) / (INT64)frames);
                for (UINT32 c = 0; c < AUDIO_CHANNELS; c++) {
                    INT16 *p = &out_buf[f * AUDIO_CHANNELS + c];
                    *p = (INT16)(((INT64)*p * g) / 32768);
                }
            }
    }

    /* ---- Write to HDA ---- */
    UINT32 bytes = frames * AUDIO_FRAME_SIZE;
    UINT32 written = host_audio_write(out_buf, bytes);
    if (!written && host_audio_consume_xrun_reset()) {   /* it had run dry: the stream is empty now, and takes this very batch */
        hist_ev(HIST_SOUND, 0, 0, 0, 0);
        write_pos = 0;
        written = host_audio_write(out_buf, bytes);
    }
    write_pos = (write_pos + written) % host_audio_get_buf_size();
    return written;
}

static void audio_tick(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;

    if (__atomic_test_and_set(&audio_tick_running, __ATOMIC_ACQUIRE))
        return;

    if (!host_audio_found) {
        __atomic_clear(&audio_tick_running, __ATOMIC_RELEASE);
        return;
    }

    /* Measure real elapsed wall-clock UP FRONT — before any early return
     * (no-active / ring-flush) — so audio_tick_last_host_tsc always reflects
     * the TRUE inter-call interval.  A stale anchor (skipped on an early
     * return) would make a later call read a huge elapsed and over-produce
     * (frames ∝ Δt below).  Detect a missed deadline off the same Δt: a gap
     * > 2 ticks means we were descheduled → render silence, not a burst. */
    UINT64 cur_host   = tsc_rdtsc();
    UINT64 elapsed_us = AUDIO_TICK_US;      /* first-call / no-TSC fallback */
    BOOLEAN missed_deadline = FALSE;
    if (audio_tick_last_host_tsc != 0 && tsc_per_us > 0) {
        elapsed_us = (cur_host - audio_tick_last_host_tsc) / tsc_per_us;
        if (elapsed_us > (UINT64)AUDIO_TICK_US * 2)
            missed_deadline = TRUE;
    }
    audio_tick_last_host_tsc = cur_host;

    /* §g-mix — the sources render on GUEST time: this tick makes ΔG × AUDIO_RATE frames
     * (fraction carried), whatever the wall clock did.  Fast Forward ×N → N× the frames,
     * a UI pause (G frozen) → none.  The sources' G cursors, SB16's DMA cushion and the CD
     * position then move exactly as the guest's clocks do; audio_out.c turns the G mix into
     * wall-clock frames for the speaker.  Measured before any early return so the anchor
     * never goes stale. */
    UINT32 g_frames = 0, w_raw;
    {
        static UINT64 w_rem;                               /* the wall share, fraction carried too */
        const UINT64 num = (UINT64)elapsed_us * AUDIO_RATE + w_rem;
        w_raw = (UINT32)(num / 1000000ull);
        w_rem = num % 1000000ull;
    }
    {
        static UINT64 last_g, g_rem;
        const UINT64 g = guest_now(), hz = tsc_per_us * 1000000ull;
        UINT64 dg = (last_g && g > last_g) ? g - last_g : 0;
        last_g = g;
        if (ui_is_guest_paused() || !hz) { dg = 0; g_rem = 0; }
        if (dg > hz) dg = hz;                              /* > 1 s in one tick: a jump, not a stream */
        const UINT64 num = dg * AUDIO_RATE + g_rem;
        g_frames = (UINT32)(num / (hz ? hz : 1));
        g_rem    = num % (hz ? hz : 1);
        if (g_frames > G_MAX_FRAMES) { g_frames = G_MAX_FRAMES; g_rem = 0; }  /* the sources' cursors re-anchor past it */
        vidcap_audio_tick(g, g_frames);                    /* §vidcap — the recording keeps its track on G */
    }

    /* ---- Check if any source is active ---- */
    BOOLEAN any_active = FALSE;
    for (int i = 0; i < source_count; i++) {
        if (sources[i].active) {
            any_active = TRUE;
            break;
        }
    }
    if (!any_active) {
        __atomic_clear(&audio_tick_running, __ATOMIC_RELEASE);
        return;
    }

    /* ---- §g-mix: render and mix the sources for g_frames (G domain) ---- */
    for (UINT32 left = g_frames; left; ) {
        const UINT32 n = left < MAX_FRAMES ? left : MAX_FRAMES;   /* the sources' buffers are MAX_FRAMES */
        const UINT32 ns = n * AUDIO_CHANNELS;
        for (UINT32 i = 0; i < ns; i++)
            mix_buf32[i] = 0;
        for (int s = 0; s < source_count; s++) {
            if (!sources[s].active)
                continue;
            sources[s].render(sources[s].ctx, src_buf, n);
            UINT32 g = sources[s].gain_q8_8;
            if (g == AUDIO_GAIN_UNITY) {
                for (UINT32 i = 0; i < ns; i++)
                    mix_buf32[i] += (INT32)src_buf[i];
            } else {
                /* Q8.8 multiply with signed sample.  mix_buf32 is INT32
                 * so we have headroom for the gained value before the
                 * final clip16(). */
                for (UINT32 i = 0; i < ns; i++)
                    mix_buf32[i] += ((INT32)src_buf[i] * (INT32)g) >> 8;
            }
        }
        for (UINT32 i = 0; i < ns; i++)
            out_buf[i] = clip16(mix_buf32[i]);
        vidcap_audio(out_buf, n);                          /* §vidcap — the G mix, as recorded */
        aout_push(out_buf, n);
        left -= n;
    }

    /* The backend reset its frame counter to 0 after an XRUN recover.  write_pos
     * is a shadow of that counter (both advance by the same bytes per write) and
     * get_play_pos() synthesizes play_pos from it — so on a reset we must zero
     * write_pos too, or `buffered` below is computed against a stale lead and we
     * mis-steer the cushion permanently (the lag-induced cut+repeat). */
    if (host_audio_consume_xrun_reset()) {
        hist_ev(HIST_SOUND, 0, 0, 0, 0);
        write_pos = 0;
    }

    UINT32 buf_size = host_audio_get_buf_size();
    UINT32 play_pos = host_audio_get_play_pos();

    /* Bytes buffered (write_pos is always ahead of play_pos) */
    UINT32 buffered;
    if (write_pos >= play_pos)
        buffered = write_pos - play_pos;
    else
        buffered = buf_size - play_pos + write_pos;

    /*
     * Target: keep ~3 ticks worth of data buffered (≈2304 bytes).
     * If we already have more than 4 ticks worth, the ring is full of
     * data we can no longer overwrite at normal cadence.  Plain skip
     * is unsafe: HDA DMA loops the BDL indefinitely, so any stale
     * samples sitting in the ring just replay forever (observed as
     * "broken music never goes away").  Instead flush the whole ring
     * to silence and resync write_pos a safe lead ahead of play_pos.
     */
    UINT32 target_bytes  = AUDIO_FRAMES_PER_TICK * AUDIO_FRAME_SIZE * 3;
    UINT32 max_buffered  = AUDIO_FRAMES_PER_TICK * AUDIO_FRAME_SIZE * 4;

    if (buffered > max_buffered) {
        /* Land write_pos at target_bytes — comfortably below
         * max_buffered, so the next tick sees a normal buffer level
         * and doesn't re-flush. */
        write_pos = host_audio_flush_silence(target_bytes);
        __atomic_clear(&audio_tick_running, __ATOMIC_RELEASE);
        return;
    }

    /* ---- How many frames the speaker takes this tick: the wall clock ----
     * Only the host side is on the wall clock now — the sources already rendered their G
     * share above (§g-mix), so nothing here moves guest state. */
    UINT32 frames;
    if (missed_deadline) {
        /* ★§late-tick — the device played on meanwhile, out of its cushion, and the sources made the same stretch above (it is
         * guest time): hand it over now.  It used to be one nominal tick, and audio_out dropped the rest — so every late tick
         * took a bite out of the cushion, which only grows back by 2 ms in 50.  Real Windows · 4 cores · Win98 Quake II: ticks up
         * to 65 ms late, a few a second → the device ran dry 32 times in 45 s, holes of 80-190 ms (2027-01-01).
         * No more than the cushion lost, no more than there is: after a long stop (a load, a pause) nothing is made up. */
        static int on = -1;
        if (on < 0) { const char *e = getenv("AUDIO_LATE"); on = !(e && *e == '0'); }
        UINT32 owed = w_raw > AUDIO_FRAMES_PER_TICK ? w_raw - AUDIO_FRAMES_PER_TICK : 0;
        const UINT32 most = AUDIO_RATE / 10u;             /* 100 ms — past it the device ran dry long ago */
        if (owed > most) owed = most;
        while (on && owed) {
            const UINT32 n = aout_backlog(out_buf, owed < MAX_FRAMES ? owed : MAX_FRAMES);
            if (!n || !speaker_out(n, FALSE)) break;
            owed -= n;
        }
        frames = AUDIO_FRAMES_PER_TICK;
    } else {
        UINT64 f = ((UINT64)elapsed_us * AUDIO_RATE) / 1000000ull;
        if (f < 1) f = 1;
        frames = (UINT32)f;
        /* Secondary ring-level trim for host-side / ALSA jitter the Δt base
         * can't see: nudge toward the ~3-tick target fill. */
        if (buffered < target_bytes / 2 && frames < MAX_FRAMES)
            frames += 8;
        else if (buffered > target_bytes && frames > 64)
            frames -= 8;
    }
    if (frames > MAX_FRAMES) frames = MAX_FRAMES;   /* buffer bound */

    /* ---- Wall-clock frames for the speaker, from the G mix ---- */
    aout_pull(out_buf, frames, g_frames, w_raw);
    BOOLEAN alarm;
    {   /* 경보음 — 남은 프레임만큼 출력을 덮는다 (880 · 1320 Hz 를 0.25 초마다 번갈아 · 최대 음량) */
        UINT32 left = __atomic_load_n(&g_alarm_frames, __ATOMIC_RELAXED);
        alarm = left != 0;
        for (UINT32 f = 0; f < frames && left; f++, left--) {
            const UINT32 half = ((g_alarm_pos / (AUDIO_RATE / 4u)) & 1u) ? (AUDIO_RATE / 1320u / 2u) : (AUDIO_RATE / 880u / 2u);
            const INT16 v = ((g_alarm_pos / half) & 1u) ? (INT16)32767 : (INT16)-32767;
            for (UINT32 c = 0; c < AUDIO_CHANNELS; c++) out_buf[f * AUDIO_CHANNELS + c] = v;
            g_alarm_pos++;
        }
        __atomic_store_n(&g_alarm_frames, left, __ATOMIC_RELAXED);
    }

    const UINT32 written = speaker_out(frames, alarm);

    /* §steer-check — 세 계측(tee·xrun·큐)이 전부 정상인데 소리가 깨지는 경우가
     * 실재한다(2026-08-24, 스냅샷 중간 로드).  그때 남는 후보는 「내용은 맞는데
     * 놓이는 자리가 틀렸다」이므로, 조향의 불변식을 직접 본다:
     *     write_pos ≡ g_written_frames · FRAME_BYTES  (mod ring)
     * AUDIO_STEER=1 로 켠다(N틱마다 한 줄 + 어긋나면 즉시). */
    {
        static int on = -1;
        static UINT32 ticks;
        static int broken_shown;
        if (on < 0) { const char *e = getenv("AUDIO_STEER"); on = (e && *e && *e != '0'); }
        if (on) {
            extern UINT64 host_audio_written_frames(void);
            UINT32 expect = (UINT32)((host_audio_written_frames() * AUDIO_FRAME_SIZE) % buf_size);
            int bad = (expect != write_pos);
            if ((++ticks % 200) == 0 || (bad && broken_shown < 12)) {
                if (bad) broken_shown++;
                serial_printf("[steer] bad=%u wp=%u expect=%u diff=%d play=%u buffered=%u written=%u\n",
                              (UINT64)(bad ? 1 : 0), (UINT64)write_pos, (UINT64)expect,
                              (INT64)((INT32)write_pos - (INT32)expect),
                              (UINT64)play_pos, (UINT64)buffered, (UINT64)written);
            }
        }
    }

    /* ---- Start HDA on first write ---- */
    if (!host_audio_running && written > 0) {
        host_audio_start_output();
        host_audio_running = TRUE;
    }

    __atomic_clear(&audio_tick_running, __ATOMIC_RELEASE);
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

static void output_start(void);
static BOOLEAN g_ticking;             /* output_start has run */

void audio_init(void)
{
    host_audio_in_init();   /* §audio-in — idle until a guest records */
    if (!host_audio_found) {
        serial_print("[AUDIO] No HDA controller — audio disabled\n");
        return;
    }

    /* Configure HDA output: 48 kHz, 16-bit, stereo */
    if (!host_audio_setup_output(AUDIO_RATE, AUDIO_BITS, AUDIO_CHANNELS)) {
        serial_print("[AUDIO] HDA output setup failed\n");
        return;
    }

    output_start();
}

/* The host stream is open: from here audio_tick feeds it. */
static void output_start(void)
{
    host_audio_set_volume(100);
    aout_init();

    write_pos = 0;
    host_audio_running = FALSE;

    /* Register on HOST clock so we keep feeding the HDA ring through
     * guest pauses (UI overlay, processing-delay stalls).  Without this,
     * audio_tick on the GUEST clock freezes whenever the guest is paused
     * — the HDA hardware then keeps reading its ring buffer at its own
     * audio-clock rate and loops over the last samples we wrote.
     *
     * On HOST clock, audio_tick keeps writing the host ring while the
     * guest is paused: no G passes, so the sources render nothing and
     * audio_out.c plays out its FIFO, then fresh zeros (§g-mix).
     *
     * Non-BSP variant: dispatched to any idle AP, freeing BSP for guest
     * VMEXITs.  Safe under cross-CPU recursive spinlock; the
     * `audio_tick_running` guard above drops concurrent BSP-fallback
     * firings. */
    timer_register_host(audio_tick_quiesceable, NULL, AUDIO_TICK_US);
    g_ticking = TRUE;

    /* Initialize the off-host capture ring (DEBUG_MODE only). */
    audio_capture_init();

    serial_print("[AUDIO] Initialized, ");
    serial_print_dec(AUDIO_RATE);
    serial_print(" Hz / ");
    serial_print_dec(AUDIO_BITS);
    serial_print("-bit / ");
    serial_print_dec(AUDIO_CHANNELS);
    serial_print("ch, tick ");
    serial_print_dec(AUDIO_TICK_US / 1000);
    serial_print(" ms\n");
}

BOOLEAN audio_output_switch(void)
{
    const setup_cfg_t *c = setup_cfg_get();
    const char *want = c ? c->audio_out : "";
    if (!host_audio_found) return FALSE;

    /* Keep audio_tick out by its own guard: a tick that comes meanwhile is dropped, as when it overlaps itself. */
    int ms = 0;
    while (__atomic_test_and_set(&audio_tick_running, __ATOMIC_ACQUIRE)) {
        if (++ms > 2000) return FALSE;
        usleep(1000);
    }
    const BOOLEAN open = host_audio_setup_output(AUDIO_RATE, AUDIO_BITS, AUDIO_CHANNELS);
    const BOOLEAN ok   = open && (!want[0] || !strcmp(want, host_audio_output_id()));
    (void)host_audio_consume_xrun_reset();
    write_pos = 0;
    host_audio_running = FALSE;
    __atomic_clear(&audio_tick_running, __ATOMIC_RELEASE);

    if (open && !g_ticking) output_start();
    serial_printf("[AUDIO] output switched to '%s' — %s\n", want[0] ? want : "(auto)", ok ? "ok" : "not opened");
    return ok;
}

int audio_register_source(audio_render_fn fn, void *ctx, UINT32 gain_q8_8)
{
    if (source_count >= AUDIO_MAX_SOURCES)
        return -1;

    int h = source_count++;
    sources[h].render    = fn;
    sources[h].ctx       = ctx;
    sources[h].gain_q8_8 = gain_q8_8 ? gain_q8_8 : AUDIO_GAIN_UNITY;
    /* §mac-sound — a source can be added while the mixer runs (the macro engine, at its first sound): the fields
     * above are seen before `active` is. */
    __atomic_store_n(&sources[h].active, TRUE, __ATOMIC_RELEASE);
    return h;
}

void audio_unregister_source(int handle)
{
    if (handle < 0 || handle >= source_count)
        return;

    sources[handle].active = FALSE;
    sources[handle].render = NULL;
    sources[handle].ctx    = NULL;
}

#if DEBUG_AUDIODBG
/* ================================================================== */
/* Audio-diag hotkey dump (Ctrl+Alt+A)                                 */
/* ================================================================== */
void audio_diag_capture(void)
{
    /* irqev FIRST — it takes NO device lock (reads its ring directly), so the
     * comprehensive IRQ/PIC/ISR timeline is guaranteed on disk even if a later
     * section blocks on a device lock the wedged BSP still holds.  Everything
     * else (the heaviest possible state dump) still follows below. */
    irqev_dump_file();   /* no-op when DEBUG_IRQEV off (see guest/debug/irqev.h) */

    /* ---- /AUDIODBG.BIN : comprehensive point-in-time state (TLV v3) ---- *
     * File = "ADBG" + u32 ver, then sections {char tag[4]; u32 size; payload}. */
    static UINT8 blob[8192];
    UINT32 o = 0;
#define RAW(src, n) do { const UINT8 *_s=(const UINT8*)(src); UINT32 _n=(UINT32)(n); \
        for (UINT32 _i=0; _i<_n && o<sizeof(blob); _i++) blob[o++]=_s[_i]; } while (0)
#define U32(v) do { UINT32 _v=(UINT32)(v); RAW(&_v,4); } while (0)
#define BACKFILL(at,val) do { UINT32 _v=(UINT32)(val); blob[at]=(UINT8)_v; \
        blob[(at)+1]=(UINT8)(_v>>8); blob[(at)+2]=(UINT8)(_v>>16); blob[(at)+3]=(UINT8)(_v>>24); } while (0)

    RAW("ADBG", 4); U32(3);

    /* AUD: audio.c pacing + host_audio_diag_t (host ALSA backend) */
    { RAW("AUD ", 4); UINT32 at=o; U32(0); UINT32 s0=o;
      U32(write_pos); U32(host_audio_running?1:0); U32((UINT32)source_count);
      { UINT64 v=audio_tick_last_host_tsc; RAW(&v,8); }
      { UINT64 v=tsc_rdtsc();              RAW(&v,8); }
      { UINT64 v=tsc_per_us;               RAW(&v,8); }
      for (int s=0; s<AUDIO_MAX_SOURCES; s++) { U32(sources[s].active?1:0); U32(sources[s].gain_q8_8); }
      host_audio_diag_t hd; host_audio_get_diag(&hd); RAW(&hd, sizeof hd);
      BACKFILL(at, o-s0); }

    /* PIC: current 8259 state {m.irr,m.isr,m.imr, s.irr,s.isr,s.imr} */
    { RAW("PIC ", 4); U32(6); UINT8 p[6]; pic_debug_state(p); RAW(p, 6); }

    /* PRNG: PIC IRQ lifecycle ring (u32 count + records) */
    { RAW("PRNG", 4); UINT32 at=o; U32(0); UINT32 s0=o;
      o += pic_copy_ring(blob+o, (UINT32)sizeof(blob)-o); BACKFILL(at, o-s0); }

    /* DMA8: full 8237 state (both controllers, all channels) */
    { RAW("DMA8", 4); UINT32 at=o; U32(0); UINT32 s0=o;
      o += dma_copy_state(blob+o, (UINT32)sizeof(blob)-o); BACKFILL(at, o-s0); }

    /* SB16: raw device struct */
    { RAW("SB16", 4); UINT32 at=o; U32(0); UINT32 s0=o;
      o += sb16_copy_state(blob+o, (UINT32)sizeof(blob)-o); BACKFILL(at, o-s0); }

    /* GBUF: u32 phys, u32 len, then the guest DMA buffer the SB16 channel cycles */
    { RAW("GBUF", 4); UINT32 at=o; U32(0); UINT32 s0=o;
      U32(0); U32(0);                       /* phys, len placeholders at s0, s0+4 */
      UINT32 phys=0, len=0;
      o += sb16_copy_dma_buffer(blob+o, (UINT32)sizeof(blob)-o, &phys, &len);
      BACKFILL(s0, phys); BACKFILL(s0+4, len); BACKFILL(at, o-s0); }

    /* FLAG: irq-injection state */
    { RAW("FLAG", 4); U32(3);
      extern BOOLEAN g_suppress_irq_inj;
      extern volatile UINT32 __pic_irq_dirty;
      RAW(&(UINT8){ g_suppress_irq_inj?1:0 }, 1);
      RAW(&(UINT8){ pic_has_pending()?1:0 }, 1);
      RAW(&(UINT8){ (UINT8)__pic_irq_dirty }, 1); }
#undef RAW
#undef U32
#undef BACKFILL

    EFI_STATUS st = meta_write_file("/AUDIODBG.BIN", blob, o);
    serial_print("[audio-diag] /AUDIODBG.BIN bytes=");
    serial_print_dec(o); serial_print(" status="); serial_print_dec((UINT64)st); serial_print("\n");

    /* ---- /AUDIORING.BIN : TSC-stamped device-event timeline ---- *
     * "ARNG" + u32 lifetime-count + u64 tsc_per_us + raw 16-byte records. */
    {
        static UINT8 rb[16 + 8192 * 16];
        rb[0]='A'; rb[1]='R'; rb[2]='N'; rb[3]='G';
        UINT32 total = 0;
        UINT32 nb = devlog_copy(rb + 16, (UINT32)sizeof(rb) - 16, &total);
        rb[4]=(UINT8)total; rb[5]=(UINT8)(total>>8); rb[6]=(UINT8)(total>>16); rb[7]=(UINT8)(total>>24);
        { UINT64 tpu=tsc_per_us; for (int i=0;i<8;i++) rb[8+i]=(UINT8)(tpu>>(8*i)); }
        EFI_STATUS rs = meta_write_file("/AUDIORING.BIN", rb, 16 + nb);
        serial_print("[audio-diag] /AUDIORING.BIN events=");
        serial_print_dec(total); serial_print(" status="); serial_print_dec((UINT64)rs); serial_print("\n");
    }

    /* (The V86 delivery/IRET causal ring is now captured comprehensively in
     * /IRQEV.BIN — no per-entry [irqdbg] serial dump here: it only floods the
     * terminal and scrolls away the log above at capture time.) */

    /* Mixed-output ring → /AUDIO.WAV (the waveform we actually sent to ALSA),
     * linearized oldest-first.  Self-contained ring (outcap) — the shared
     * audio_capture path is stubbed in the dev-box link. */
    {
        static UINT8 wavbuf[44 + OUTCAP_SAMPLES * 2];
        BOOLEAN wrapped = outcap_total >= OUTCAP_SAMPLES;
        UINT32  valid   = wrapped ? OUTCAP_SAMPLES : (UINT32)outcap_total;
        UINT32  payload = valid * 2;
        wav44(wavbuf, payload);
        UINT8 *p = wavbuf + 44;
        if (wrapped) {
            UINT32 tail = (OUTCAP_SAMPLES - outcap_widx) * 2;
            for (UINT32 i = 0; i < tail; i++)
                p[i] = ((const UINT8 *)&outcap[outcap_widx])[i];
            UINT32 head = outcap_widx * 2;
            for (UINT32 i = 0; i < head; i++)
                p[tail + i] = ((const UINT8 *)&outcap[0])[i];
        } else {
            for (UINT32 i = 0; i < payload; i++)
                p[i] = ((const UINT8 *)&outcap[0])[i];
        }
        EFI_STATUS ws = meta_write_file("/AUDIO.WAV", wavbuf, 44 + payload);
        serial_print("[audio-diag] /AUDIO.WAV bytes=");
        serial_print_dec(44 + payload);
        serial_print(" status=");
        serial_print_dec((UINT64)ws);
        serial_print("\n");
    }
}
#endif /* DEBUG_AUDIODBG */
