/*
 * src/host/alsa.c — ALSA host-audio backend
 * (DESIGN-LINUX-KVM-PIVOT §5.1 hda.c REMOVE → ALSA, §5.4 audio host backend).
 *
 * Linux-hosted (libasound), excluded from the freestanding EFI build (SOURCES
 * filter-out in the top Makefile) like the other src/host_* backends.
 *
 * The bare-metal sound path is: guest sound devices (sb16/OPL/pcspk/cdda) render
 * PCM, audio.c (KEEP) mixes them, and the mix is pushed to the host HDA
 * controller driver (driver/hda.c — host HW, §5.1 REMOVE).  audio.c drives that
 * sink through a small HDA ring-buffer contract (host_audio_setup_output / host_audio_write /
 * host_audio_get_buf_size / host_audio_get_play_pos / host_audio_flush_silence / host_audio_start_output /
 * host_audio_set_volume / host_audio_found).  This file satisfies that exact contract over
 * libasound, so audio.c links unchanged.
 *
 * Unlike display (SDL→DRM) and input (SDL→evdev), audio uses ALSA for BOTH dev
 * and final: libasound's "default" PCM routes to ALSA directly or via the
 * PipeWire/Pulse ALSA-compat layer.  So this is the real backend, slated to move
 * to src/ when the product entry lands; it lives in the dev-box for now.
 *
 * Ring model mapping: audio.c keeps its software write_pos ~3 ticks ahead of the
 * hardware play position.  We expose ALSA's buffer as that ring: buf_size =
 * ALSA buffer in bytes, play_pos = (frames_written - snd_pcm_delay) i.e. what
 * the DAC has consumed.  host_audio_write does a NON-BLOCKING snd_pcm_writei so audio.c
 * paces the producer (its drift comp keeps the ALSA buffer ~3 ticks full); an
 * underrun is recovered in-place rather than looped (ALSA XRUNs, it doesn't
 * replay stale ring data the way HDA DMA did).
 *
 * audio_tick runs on a worker thread (§2.4), so all libasound calls here are on
 * that one thread — no extra locking needed for the PCM handle.
 */
#define _GNU_SOURCE
#include "host/usbdev.h"
#include "host/seat.h"
#include "host/audio_mix.h"          /* §multi — a card another machine plays on */
#include "tools/tsc.h"
#include "guest/sound/audio.h"
#include "tools/debug/config.h"   /* DEBUG_AUDIODBG — host_audio_get_diag gate */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_ALSA */
#include "host/audio.h"             /* host_audio_diag_t — audio-diag dump */
#include "config/setup_cfg.h"        /* audio_out — Host Audio ▶ Output Device */
#include "config/host_cfg.h"         /* … and this computer's (its (auto)) */

#include <alsa/asoundlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

#define FRAME_BYTES 4                    /* S16_LE stereo */

/* host_audio_found is read by audio_init() BEFORE it calls host_audio_setup_output(); declare
 * a device always present and let host_audio_setup_output() report a real open failure
 * (audio_init() then disables audio gracefully). */
BOOLEAN host_audio_found = TRUE;

static snd_pcm_t *g_pcm;
static unsigned long g_buf_frames;       /* ALSA ring size (frames) */
static unsigned long g_buf_bytes;
static UINT64 g_written_frames;          /* total frames handed to ALSA */
/* §steer-check — audio.c 의 write_pos 와 이 누적값은 congruent 해야 한다
 * (write_pos ≡ g_written_frames·FRAME_BYTES mod ring).  그 불변식을 밖에서
 * 검사할 수 있게 연다. */
UINT64 host_audio_written_frames(void) { return g_written_frames; }
static unsigned long g_target_frames;    /* cushion audio.c is steered to hold */
static int g_started;                    /* snd_pcm_start issued (deferred to cushion) */
static int g_tee_fd = -1;                /* AUDIO_WAV raw-PCM tee (s16le) */
static UINT64 g_xruns, g_eagains, g_flushes, g_writes;   /* DIAG */

/* Set whenever an XRUN recover (real or forced) zeroes g_written_frames.  audio.c
 * consumes it and resyncs its own write_pos to 0, restoring the steering
 * congruence (audio.c's write_pos must track g_written_frames*FRAME_BYTES mod the
 * ring, because get_play_pos() synthesizes play_pos from g_written_frames).
 * Without the resync the post-recover buffered level audio.c computes is garbage
 * and it can stall the cushion forever — the lag-induced cut+repeat. */
static int g_xrun_reset;

/* What audio.c's pacing reads as "buffered": 3 ticks == its nominal target
 * (steady production) when the real cushion is built, 1 tick (< target/2) when
 * it's low so audio.c's drift comp tops it back up.  Both are < its 4-tick
 * flush threshold, so flush_silence never fires.  This decouples audio.c's tiny
 * hardcoded 3-tick target from the larger ALSA cushion we actually keep, which
 * is what absorbs the dev-box's bursty audio_tick delivery (the wheel is only
 * serviced between vmexits, so ticks arrive in clumps). */
#define REPORT_TARGET_BYTES (AUDIO_FRAMES_PER_TICK * FRAME_BYTES * 3)   /* == audio.c target → nominal */
#define REPORT_LOW_BYTES    (AUDIO_FRAMES_PER_TICK * FRAME_BYTES * 1)   /* < target/2 → audio.c +8 (fill) */
/* > target, < 4-tick flush threshold → audio.c -8 (drain an overshoot) */
#define REPORT_HIGH_BYTES   (AUDIO_FRAMES_PER_TICK * FRAME_BYTES * 7 / 2)

/* ---- HDA contract over libasound ---------------------------------- */

/* Open the playback PCM with launch-tier parity (DESIGN target-parity invariant):
 * "default" routes to the user's PipeWire/Pulse session on a desktop (make new),
 * but a VT-as-root or the PID 1 appliance (make new-drm / new-qemu) has no such
 * user session, so "default" fails there.  Fall back to the raw ALSA hardware
 * (plughw:N) so all three deliver audio identically with one code path.
 * AUDIO_DEVICE overrides the whole chain.  Returns 0 on success (g_pcm set). */
static void alsa_unmute_card(int card);

/* Is a user PipeWire/Pulse session actually reachable?  Probing the "default" PCM
 * with no session (root, appliance/VT, or env stripped by sudo) makes the pulse
 * ALSA plugin BLOCK for seconds on a connection timeout ("Host is down") before
 * failing — a multi-second boot stall on the POST screen.  Only try "default" when
 * a session socket exists, so the no-session path goes straight to the hardware. */
static int alsa_session_reachable(void)
{
    if (getenv("PULSE_SERVER") || getenv("PIPEWIRE_REMOTE")) return 1;
    const char *xrd = getenv("XDG_RUNTIME_DIR");
    if (!xrd || !*xrd) return 0;
    char p[512];
    snprintf(p, sizeof p, "%s/pulse/native", xrd);
    if (access(p, F_OK) == 0) return 1;
    snprintf(p, sizeof p, "%s/pipewire-0", xrd);
    return access(p, F_OK) == 0;
}

int host_audio_devices(int capture, host_audio_dev_t *out, int max)
{
    int n = 0, card = -1;
    while (n < max && snd_card_next(&card) == 0 && card >= 0) {
        char hw[16];
        snprintf(hw, sizeof hw, "hw:%d", card);
        snd_ctl_t *ctl;
        if (snd_ctl_open(&ctl, hw, 0) < 0) continue;
        snd_ctl_card_info_t *ci;
        snd_ctl_card_info_alloca(&ci);
        if (snd_ctl_card_info(ctl, ci) < 0) { snd_ctl_close(ctl); continue; }
        int dev = -1;
        while (n < max && snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev >= 0) {
            snd_pcm_info_t *pi;
            snd_pcm_info_alloca(&pi);
            snd_pcm_info_set_device(pi, (unsigned)dev);
            snd_pcm_info_set_subdevice(pi, 0);
            snd_pcm_info_set_stream(pi, capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl, pi) < 0) continue;      /* not this direction */
            snprintf(out[n].id, sizeof out[n].id, "plughw:CARD=%s,DEV=%d",
                     snd_ctl_card_info_get_id(ci), dev);
            snprintf(out[n].label, sizeof out[n].label, "%s: %s",
                     snd_ctl_card_info_get_name(ci), snd_pcm_info_get_name(pi));
            n++;
        }
        snd_ctl_close(ctl);
    }
    return n;
}

static char g_out_id[64];
const char *host_audio_output_id(void) { return g_out_id; }

int host_audio_output_card(void)
{
    snd_pcm_info_t *pi;
    snd_pcm_info_alloca(&pi);
    if (!g_pcm) return -2;
    return snd_pcm_info(g_pcm, pi) < 0 ? -1 : snd_pcm_info_get_card(pi);
}

/* §multi — the device a PCM name means, card << 8 | device; -1 = not a card's */
static int pcm_key(const char *name)
{
    const char *c = strstr(name, "CARD="), *d = strstr(name, "DEV=");
    int card = -1, dev = d ? atoi(d + 4) : 0;
    if (c) {
        char id[32]; int i = 0;
        for (c += 5; *c && *c != ',' && i < 31; c++) id[i++] = *c;
        id[i] = 0;
        card = snd_card_get_index(id);
    } else if (sscanf(name, "plughw:%d,%d", &card, &dev) < 1 && sscanf(name, "hw:%d,%d", &card, &dev) < 1) return -1;
    return card < 0 ? -1 : card << 8 | dev;
}
static int g_key = -1;                   /* the device we play on (or, joined, that the other one does) */
static int g_joined;
static UINT64 g_join_moved;              /* when the other one last took from our ring (µs) */
static UINT32 g_join_q;
static UINT64 us_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (UINT64)t.tv_sec * 1000000ull + (UINT64)t.tv_nsec / 1000; }
static int busy_join(int err, const char *name)
{
    if (err != -EBUSY || !mix_join(pcm_key(name))) return 0;
    g_joined = 1; g_key = pcm_key(name); g_pcm = NULL; g_join_moved = us_now(); g_join_q = 0;
    fprintf(stderr, "[alsa] %s: another machine plays there - our sound goes with its own\n", name);
    return 1;
}

static int alsa_open_playback(void)
{
    if (g_joined) { mix_leave(); g_joined = 0; }
    g_key = -1;
    static int again;                                       /* §out-live (host/audio.h) */
    const char *dev = again ? NULL : getenv("AUDIO_DEVICE");
    again = 1;
    g_out_id[0] = 0;
    if (g_pcm) { snd_pcm_drop(g_pcm); snd_pcm_close(g_pcm); }   /* first: the new one may be the same hardware */
    g_pcm = NULL;
    /* No env: Main ▶ Host Audio ▶ Output Device — the machine's own, then this
     * computer's (its (auto) — host_cfg.h); one that is not here (another computer)
     * falls through to the next and finally to (auto) below. */
    if (!dev || !*dev) {
        const setup_cfg_t *c = setup_cfg_get();
        const char *try[2] = { c ? c->audio_out : "", host_cfg_get()->audio_out };
        for (int t = 0; t < 2; t++) {
            const char *want = try[t];
            if (!want[0] || (t == 1 && !strcmp(want, try[0]))) continue;
            const int we = snd_pcm_open(&g_pcm, want, SND_PCM_STREAM_PLAYBACK, 0);
            if (busy_join(we, want)) return 0;
            if (we >= 0) {
                g_key = pcm_key(want);
                snprintf(g_out_id, sizeof g_out_id, "%s", want);
                fprintf(stderr, "[alsa] using %s (%s)\n", want, t ? "this computer's Host Audio" : "Host Audio");
                const char *k = strstr(want, "CARD=");   /* unmute a real card, as below */
                if (k) {
                    char id[32]; int i = 0;
                    for (k += 5; *k && *k != ',' && i < 31; k++) id[i++] = *k;
                    id[i] = 0;
                    int idx = snd_card_get_index(id);
                    if (idx >= 0) alsa_unmute_card(idx);
                }
                return 0;
            }
            fprintf(stderr, "[alsa] Host Audio device '%s' not here\n", want);
            g_pcm = NULL;
        }
    }
    if (dev && *dev) {
        int e = snd_pcm_open(&g_pcm, dev, SND_PCM_STREAM_PLAYBACK, 0);
        if (e < 0) { fprintf(stderr, "[alsa] open '%s' failed: %s\n", dev, snd_strerror(e)); return e; }
        int card;                                   /* unmute if it names a real card */
        if (sscanf(dev, "plughw:%d", &card) == 1 || sscanf(dev, "hw:%d", &card) == 1)
            alsa_unmute_card(card);
        return 0;
    }
    int e = -1;
    if (alsa_session_reachable()) {
        e = snd_pcm_open(&g_pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
        if (e >= 0) return 0;
        fprintf(stderr, "[alsa] open default failed (%s) — falling back to hardware\n",
                snd_strerror(e));
    } else {
        fprintf(stderr, "[alsa] no user audio session — using hardware directly\n");
    }
    for (int c = 0; c < 4; c++) {
        char hw[16];
        if (usbdev_card_is_guests(c)) continue;      /* §usb-iso */
        snprintf(hw, sizeof hw, "plughw:%d", c);
        e = snd_pcm_open(&g_pcm, hw, SND_PCM_STREAM_PLAYBACK, 0);
        if (busy_join(e, hw)) return 0;
        if (e >= 0) {
            g_key = pcm_key(hw);
            fprintf(stderr, "[alsa] using %s\n", hw);
            alsa_unmute_card(c);                     /* QEMU/real codec boots muted */
            return 0;
        }
    }
    fprintf(stderr, "[alsa] no playback device (default + plughw:0-3 all failed)\n");
    g_pcm = NULL;
    return e;
}

/* Unmute + set the OUTPUT path of a real ALSA card (hw:<card>) to unity gain.
 * QEMU's hda-duplex codec (and a real codec) boots with its output amp MUTED;
 * on a desktop PipeWire/Pulse unmutes via UCM, but the bare appliance / VT has
 * nobody to do it — so the emulated codec amp stays muted, QEMU mirrors that to
 * the host PCM stream (born muted at 0%), and the guest's audio is silently
 * dropped with no error.  Only called on the plughw fallback (appliance/VT own
 * the card); the dev-box "default" path routes to the user's session mixer and
 * is left untouched.
 *
 * ★§alsa-unity (2026-11-01) — this used to put EVERY active playback element at
 *   90 % of its raw range.  On an HDA codec the output is a chain (Master → PCM →
 *   Front …) and 90 % raw is ~-7 dB on each 1 dB-step 0-64 control, so the chain
 *   came out ~20 dB down: the DRM tier / appliance was barely audible at full
 *   guest volume while the desktop (PipeWire keeps the hardware at 0 dB and does
 *   volume in software) was normal.  It also switched ON the codec's input-monitor
 *   playback controls (Front Mic, Line … at +6 dB), mixing the mic/line jacks into
 *   the speakers.  Now: output controls go to 0 dB (their max when that is below
 *   0 dB; max raw when the control has no dB scale), input monitors are left as
 *   they are.  The guest's own mixer (SB16) sets the level, like on real hardware. */
static int alsa_is_input_monitor(const char *name)
{
    static const char *const in[] = { "Mic", "Line", "CD", "Aux", "Beep", "Loopback",
                                      "Phone", "Video", "Capture", "Input", "Digital In" };
    for (unsigned i = 0; i < sizeof in / sizeof in[0]; i++)
        if (strstr(name, in[i])) return 1;
    return 0;
}

static void alsa_unmute_card(int card)
{
    char hwname[16];
    snprintf(hwname, sizeof hwname, "hw:%d", card);

    snd_mixer_t *mix = NULL;
    if (snd_mixer_open(&mix, 0) < 0) return;
    if (snd_mixer_attach(mix, hwname) < 0 ||
        snd_mixer_selem_register(mix, NULL, NULL) < 0 ||
        snd_mixer_load(mix) < 0) {
        snd_mixer_close(mix);
        return;
    }
    int touched = 0;
    for (snd_mixer_elem_t *e = snd_mixer_first_elem(mix); e; e = snd_mixer_elem_next(e)) {
        if (!snd_mixer_selem_is_active(e)) continue;
        const char *name = snd_mixer_selem_get_name(e);
        if (!name || alsa_is_input_monitor(name)) continue;
        if (snd_mixer_selem_has_playback_volume(e)) {
            long lo = 0, hi = 0, dlo = 0, dhi = 0;
            snd_mixer_selem_get_playback_volume_range(e, &lo, &hi);
            if (snd_mixer_selem_get_playback_dB_range(e, &dlo, &dhi) == 0 && dhi > dlo)
                snd_mixer_selem_set_playback_dB_all(e, dhi < 0 ? dhi : 0, 1);   /* 0 dB (centi-dB), round up */
            else if (hi > lo)
                snd_mixer_selem_set_playback_volume_all(e, hi);
            touched++;
        }
        if (snd_mixer_selem_has_playback_switch(e))
            snd_mixer_selem_set_playback_switch_all(e, 1);   /* 1 = unmuted */
    }
    snd_mixer_close(mix);
    fprintf(stderr, "[alsa] %s output path at 0 dB, unmuted (%d control%s; input monitors untouched)\n",
            hwname, touched, touched == 1 ? "" : "s");
}

BOOLEAN host_audio_setup_output(UINT32 sample_rate, UINT8 bits, UINT8 channels)
{
    if (bits != 16 || channels != 2) return FALSE;

    if (alsa_open_playback() < 0) {
        g_pcm = NULL;
        return FALSE;
    }

    /* Cushion (AUDIO_LATENCY_MS, default 80) absorbs audio_tick burst delay;
     * the ALSA buffer is sized 2× so it can hold the cushion plus overshoot. */
    unsigned cushion_ms = 80;
    const char *lm = getenv("AUDIO_LATENCY_MS");
    if (lm && atoi(lm) > 0) cushion_ms = (unsigned)atoi(lm);
    g_target_frames = (unsigned long)sample_rate * cushion_ms / 1000;

    if (g_joined) {
        if (g_target_frames > sample_rate * 60 / 1000) g_target_frames = sample_rate * 60 / 1000;     /* (the other one's cushion comes on top) */
        g_buf_frames = g_target_frames * 2;
        g_buf_bytes  = g_buf_frames * FRAME_BYTES;
        g_written_frames = 0;
        g_started = 0;
        return TRUE;
    }
    int err = snd_pcm_set_params(g_pcm, SND_PCM_FORMAT_S16_LE,
                             SND_PCM_ACCESS_RW_INTERLEAVED,
                             channels, sample_rate, 1 /*soft_resample*/,
                             cushion_ms * 2000 /*latency us*/);
    if (err < 0) {
        fprintf(stderr, "[alsa] set_params failed: %s\n", snd_strerror(err));
        snd_pcm_close(g_pcm); g_pcm = NULL; g_out_id[0] = 0;
        return FALSE;
    }

    mix_have(g_key);
    snd_pcm_uframes_t buf = 0, per = 0;
    snd_pcm_get_params(g_pcm, &buf, &per);
    g_buf_frames = buf ? buf : sample_rate / 10;
    g_buf_bytes  = g_buf_frames * FRAME_BYTES;
    g_written_frames = 0;
    g_started = 0;
    if (g_target_frames > g_buf_frames - AUDIO_FRAMES_PER_TICK)
        g_target_frames = g_buf_frames - AUDIO_FRAMES_PER_TICK;   /* keep room for one batch */

    snd_pcm_nonblock(g_pcm, 1);                       /* audio.c paces; never block the worker */

    const char *wav = getenv("AUDIO_WAV");
    if (wav && *wav && g_tee_fd < 0)
        g_tee_fd = open(wav, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    printf("[alsa] output: %u Hz S16 stereo, ring %lu frames, cushion %u ms (%lu frames)%s\n",
           sample_rate, g_buf_frames, cushion_ms, g_target_frames,
           g_tee_fd >= 0 ? ", PCM tee on" : "");
    fflush(stdout);
    return TRUE;
}

void host_audio_set_volume(UINT8 vol) { (void)vol; }        /* ALSA mixer left at default */

UINT32 host_audio_get_buf_size(void) { return (UINT32)g_buf_bytes; }

/* Real frames currently queued in ALSA (pre-start: everything written). */
static UINT64 queued_frames(void)
{
    if (g_joined) return mix_queued();
    if (!g_started) return g_written_frames;
    snd_pcm_sframes_t d = 0;
    if (snd_pcm_delay(g_pcm, &d) < 0 || d < 0) d = 0;
    if ((UINT64)d > g_written_frames) d = (snd_pcm_sframes_t)g_written_frames;
    return (UINT64)d;
}

UINT32 host_audio_get_play_pos(void)
{
    if (!g_pcm && !g_joined) return 0;
    /* Report a synthetic buffered level (see REPORT_* above): steer audio.c to
     * converge on g_target_frames regardless of its own tiny 3-tick target —
     * fill below, drain above, hold within a one-tick deadband. */
    UINT64 q = queued_frames();
    UINT32 db = AUDIO_FRAMES_PER_TICK;
    UINT32 report;
    if (q + db < g_target_frames)        report = REPORT_LOW_BYTES;
    else if (q > g_target_frames + db)   report = REPORT_HIGH_BYTES;
    else                                 report = REPORT_TARGET_BYTES;
    UINT32 wp = (UINT32)((g_written_frames * FRAME_BYTES) % g_buf_bytes);
    return (UINT32)(((UINT64)wp + g_buf_bytes - report) % g_buf_bytes);
}

void host_audio_start_output(void) { /* deferred — started in host_audio_write once cushion built */ }

/* §multi — into the ring of the one that has the device; it is gone when nothing is taken for a tenth of a second: ours now */
static UINT32 joined_write(const void *data, UINT32 frames)
{
    const UINT32 n = mix_put(data, frames, (UINT32)g_buf_frames), q = mix_queued();
    const UINT64 t = us_now();
    g_written_frames += n;
    if (q < g_join_q + n || q < g_target_frames) g_join_moved = t;
    g_join_q = q;
    if (t - g_join_moved > 100000) {
        g_join_moved = t;
        if (!host_audio_setup_output(AUDIO_RATE, 16, 2)) { g_pcm = NULL; return 0; }
        if (!g_joined) fprintf(stderr, "[alsa] the other machine is gone: the device is ours\n");
        g_xrun_reset = 1;
        return 0;
    }
    return n * FRAME_BYTES;
}

UINT32 host_audio_write(const void *data, UINT32 size)
{
    if (g_joined && size) return joined_write(data, size / FRAME_BYTES);
    if (!g_pcm || !size) return 0;
    snd_pcm_uframes_t frames = size / FRAME_BYTES;
    static INT16 mixed[8192 * 2];
    if (seat_on() && frames <= 8192 && snd_pcm_avail_update(g_pcm) >= (snd_pcm_sframes_t)frames) {
        memcpy(mixed, data, size);
        mix_add(g_key, mixed, (UINT32)frames);
        data = mixed;
    }

    snd_pcm_sframes_t r = snd_pcm_writei(g_pcm, data, frames);
    if (r == -EAGAIN) { g_eagains++; return 0; }      /* buffer full — retry next tick */
    if (r < 0) {                                      /* XRUN / suspend — recover in place */
        g_xruns++;
        if (snd_pcm_recover(g_pcm, (int)r, 1) == 0) {
            /* Recover put the PCM back to PREPARED with an EMPTY buffer.  Re-arm the
             * deferred start AND reset the cushion accounting: the deferred-start gate
             * and the pre-start queued_frames() both read g_written_frames as "frames
             * since (re)prepare" (it starts at 0 at init).  Leaving it at the lifetime
             * cumulative total makes (g_written_frames >= g_target_frames) instantly
             * true, so the very next batch restarts the DAC on a near-empty buffer
             * with NO cushion → immediate re-underrun → permanent XRUN loop (the
             * "once it breaks it never recovers" sound bug).  Reset to 0 so the cushion
             * is rebuilt before restart, exactly like the initial start. */
            g_started = 0;
            g_written_frames = 0;
            g_xrun_reset = 1;             /* steering resync: audio.c zeroes write_pos too */
        }
        return 0;
    }

    g_written_frames += (UINT64)r;
    if (g_tee_fd >= 0) { ssize_t w = write(g_tee_fd, data, (size_t)r * FRAME_BYTES); (void)w; }

    /* Defer the DAC start until the cushion is filled — starting on the first
     * batch (as the HDA model did) would immediately underrun on this jittery
     * feed.  Pre-start nothing drains, so the cushion fills at full tick rate. */
    if (!g_started && g_written_frames >= g_target_frames &&
        snd_pcm_state(g_pcm) == SND_PCM_STATE_PREPARED) {
        snd_pcm_start(g_pcm);
        g_started = 1;
    }

    /* DBG_CLASSES=ALSA: periodic pacing health (underruns must stay 0). */
    if ((++g_writes % 500) == 0)
        debug_printf(DBG_CLS_ALSA, "[alsa-diag] writes=%d xrun=%d eagain=%d flush=%d q=%d/%d\n",
                     (UINT64)g_writes, (UINT64)g_xruns, (UINT64)g_eagains,
                     (UINT64)g_flushes, (UINT64)queued_frames(), (UINT64)g_target_frames);

    return (UINT32)r * FRAME_BYTES;
}

/* One-shot: returns (and clears) TRUE once after an XRUN recover zeroed
 * g_written_frames.  audio.c consumes it each tick to resync write_pos=0. */
int host_audio_consume_xrun_reset(void) { int r = g_xrun_reset; g_xrun_reset = 0; return r; }

UINT32 host_audio_flush_silence(UINT32 lead_bytes)
{
    g_flushes++;
    if (g_joined) mix_drop();
    if (g_pcm) {
        snd_pcm_drop(g_pcm);
        snd_pcm_prepare(g_pcm);
    }
    g_written_frames = lead_bytes / FRAME_BYTES;       /* play_pos == write_pos == lead */
    g_started = 0;                                      /* re-fill cushion before restart */
    return lead_bytes;
}


#if DEBUG_AUDIODBG
/* Read-only diagnostic snapshot (Ctrl+Alt+A hotkey).  snd_pcm_status does not
 * advance the ring or change state, so capturing this never perturbs the bug. */
void host_audio_get_diag(host_audio_diag_t *out)
{
    out->written_frames = g_written_frames;
    out->started        = (UINT32)g_started;
    out->target_frames  = (UINT32)g_target_frames;
    out->buf_frames     = (UINT32)g_buf_frames;
    out->xruns = g_xruns; out->eagains = g_eagains;
    out->flushes = g_flushes; out->writes = g_writes;
    out->pcm_state = -1; out->pcm_avail = 0; out->pcm_delay = 0;
    if (g_pcm) {
        snd_pcm_status_t *st;
        snd_pcm_status_alloca(&st);
        if (snd_pcm_status(g_pcm, st) == 0) {
            out->pcm_state = (INT32)snd_pcm_status_get_state(st);
            out->pcm_avail = (INT64)snd_pcm_status_get_avail(st);
            out->pcm_delay = (INT64)snd_pcm_status_get_delay(st);
        }
    }
}
#endif /* DEBUG_AUDIODBG */

/* ==================================================================== */
/* §audio-in — host sound input, one stream per card input jack          */
/* ==================================================================== */

#include "tools/tsc.h"
#include <pthread.h>
#include <time.h>

/* Per jack: a ring with a single producer (the capture thread) and a single
 * consumer (the vCPU side, under the SB16 lock).  Free-running frame counters;
 * the producer owns w, the consumer r.  ~340 ms of 48 kHz stereo. */
#define IN_RING_FRAMES  16384u
#define IN_CUSHION      (HOST_AUDIO_IN_RATE * 30u / 1000u)   /* jitter cushion before the guest takes any */
#define IN_MAX_LAG      (HOST_AUDIO_IN_RATE * 90u / 1000u)   /* above this, drop back to the cushion */
#define IN_IDLE_US      1500000ull                            /* close a device this long after the last want */
#define IN_PERIOD       480u                                  /* frames per read (10 ms) */
#define IN_MAXDEV       HOST_IN_JACKS                         /* open devices at most: one per jack */
#define IN_EV_MAX       8

static const char *const in_jack_name[HOST_IN_JACKS] = { "Mic In", "Line In" };

typedef struct {
    INT16   ring[IN_RING_FRAMES * 2];
    UINT32  w, r;                  /* frames, free-running */
    UINT64  want_tsc;              /* last host_audio_in_want (raw TSC) */
    int     reset;                 /* producer → consumer: drop what is buffered */
    int     primed;                /* consumer: cushion built */
    char    cfg[96];               /* "auto" · "none" · ALSA name (host_audio_in_config) */
    int     dev;                   /* thread: g_in_dev index, -1 = not attached */
    int     failed;                /* thread: no device for this recording — retry after it ends */
    UINT64  unders, drops, trims;  /* diagnostic: dry pulls · ring full (no pull) · latency trims */
    /* where in the recording a trim / underrun happened (raw TSC; printed at close) */
    struct { char kind; UINT32 avail; UINT64 tsc; } ev[IN_EV_MAX];
    UINT32  nev;
} in_jack_t;

typedef struct {
    snd_pcm_t *pcm;
    char       id[96];
    int        refs;               /* jacks attached */
    UINT64     open_tsc;
} in_dev_t;

static in_jack_t g_in_jack[HOST_IN_JACKS] = { { .cfg = "auto", .dev = -1 }, { .cfg = "none", .dev = -1 } };
static in_dev_t  g_in_dev[IN_MAXDEV];
static pthread_mutex_t g_in_cfg_mtx = PTHREAD_MUTEX_INITIALIZER;   /* cfg strings (init path · thread) */
static int g_in_thread_up;

void host_audio_in_config(int jack, const char *dev)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return;
    pthread_mutex_lock(&g_in_cfg_mtx);
    snprintf(g_in_jack[jack].cfg, sizeof g_in_jack[jack].cfg, "%s", dev && *dev ? dev : "none");
    if (jack == HOST_IN_LINE && !strcmp(g_in_jack[jack].cfg, "auto"))   /* no (auto) for Line In */
        snprintf(g_in_jack[jack].cfg, sizeof g_in_jack[jack].cfg, "none");
    pthread_mutex_unlock(&g_in_cfg_mtx);
}

BOOLEAN host_audio_in_plugged(int jack)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return FALSE;
    if (jack == HOST_IN_LINE) { const char *e = getenv("AUDIO_LINE_IN_DEVICE"); if (e && *e) return TRUE; }
    return strcmp(g_in_jack[jack].cfg, "none") != 0;
}

static void in_ev(in_jack_t *jk, char kind, UINT32 avail)
{
    UINT32 n = __atomic_load_n(&jk->nev, __ATOMIC_ACQUIRE);
    if (n < IN_EV_MAX) {
        jk->ev[n].kind = kind; jk->ev[n].avail = avail; jk->ev[n].tsc = tsc_rdtsc();
        __atomic_store_n(&jk->nev, n + 1, __ATOMIC_RELEASE);
    }
}

static int in_wanted(int j)
{
    UINT64 t = __atomic_load_n(&g_in_jack[j].want_tsc, __ATOMIC_ACQUIRE);
    return t && tsc_per_us && tsc_to_us(tsc_rdtsc() - t) < IN_IDLE_US;
}

static void in_sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* The devices a jack may use, in order.  Returns the count; *off = "none". */
static int in_candidates(int j, char cand[][96], int max, int *off)
{
    int n = 0;
    *off = 0;
    #define CAND(s) do { if (n < max) snprintf(cand[n++], 96, "%s", (s)); } while (0)
    char cfg[96];
    pthread_mutex_lock(&g_in_cfg_mtx);
    snprintf(cfg, sizeof cfg, "%s", g_in_jack[j].cfg);
    pthread_mutex_unlock(&g_in_cfg_mtx);

    if (j == HOST_IN_LINE) {
        const char *e = getenv("AUDIO_LINE_IN_DEVICE");   /* tests: tools/sb16rec-run.sh */
        if (e && *e) { CAND(e); return n; }
        if (!strcmp(cfg, "none")) { *off = 1; return 0; }
        CAND(cfg);                     /* a Line In device that is not here = unplugged */
        return n;
    }
    const char *e = getenv("AUDIO_IN_DEVICE");
    if (e && *e) { CAND(e); return n; }
    if (!strcmp(cfg, "none")) { *off = 1; return 0; }
    if (strcmp(cfg, "auto")) CAND(cfg);   /* the jack's own device; not here → (auto), as Output Device */
    const setup_cfg_t *c = setup_cfg_get();
    const char *mic[2] = { c ? c->audio_in : "", host_cfg_get()->audio_in };   /* Host Audio ▶ Microphone */
    for (int t = 0; t < 2; t++) {
        if (!mic[t][0] || (t == 1 && !strcmp(mic[t], mic[0]))) continue;
        if (!strcmp(mic[t], "none")) { if (!n) *off = 1; return n; }
        CAND(mic[t]);
        break;                         /* the machine's choice hides this computer's */
    }
    if (alsa_session_reachable()) CAND("default");
    host_audio_dev_t ad[8];
    int na = host_audio_devices(1, ad, 8);
    for (int i = 0; i < na; i++) {
        char id[32];
        if (sscanf(ad[i].id, "plughw:CARD=%31[^,]", id) == 1 && usbdev_card_is_guests(snd_card_get_index(id))) continue;   /* §usb-iso */
        CAND(ad[i].id);
    }
    #undef CAND
    return n;
}

static void in_attach(int j)
{
    in_jack_t *jk = &g_in_jack[j];
    char cand[16][96];
    int off, n = in_candidates(j, cand, 16, &off);
    for (int k = 0; k < n; k++) {
        for (int d = 0; d < IN_MAXDEV; d++)          /* already open for the other jack: share it */
            if (g_in_dev[d].pcm && !strcmp(g_in_dev[d].id, cand[k])) {
                g_in_dev[d].refs++;
                jk->dev = d;
                __atomic_store_n(&jk->nev, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&jk->reset, 1, __ATOMIC_RELEASE);
                fprintf(stderr, "[alsa-in] %s: %s (shared)\n", in_jack_name[j], cand[k]);
                return;
            }
        int d = 0;
        while (d < IN_MAXDEV && g_in_dev[d].pcm) d++;
        if (d == IN_MAXDEV) break;
        snd_pcm_t *pcm;
        if (snd_pcm_open(&pcm, cand[k], SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK) < 0) {
            fprintf(stderr, "[alsa-in] %s: '%s' not here\n", in_jack_name[j], cand[k]);
            continue;
        }
        int err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                     2, HOST_AUDIO_IN_RATE, 1 /*soft_resample*/, 40000 /*us*/);
        if (err < 0) {
            fprintf(stderr, "[alsa-in] %s: %s set_params failed: %s\n", in_jack_name[j], cand[k], snd_strerror(err));
            snd_pcm_close(pcm);
            continue;
        }
        snd_pcm_uframes_t ibuf = 0, iper = 0;
        snd_pcm_get_params(pcm, &ibuf, &iper);
        snd_pcm_start(pcm);
        g_in_dev[d].pcm = pcm;
        snprintf(g_in_dev[d].id, sizeof g_in_dev[d].id, "%s", cand[k]);
        g_in_dev[d].refs = 1;
        g_in_dev[d].open_tsc = tsc_rdtsc();
        jk->dev = d;
        __atomic_store_n(&jk->nev, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&jk->reset, 1, __ATOMIC_RELEASE);   /* nothing stale from a past recording */
        fprintf(stderr, "[alsa-in] %s: using %s — %u Hz S16 stereo, buffer %lu frames, period %lu frames\n",
                in_jack_name[j], cand[k], HOST_AUDIO_IN_RATE, (unsigned long)ibuf, (unsigned long)iper);
        return;
    }
    jk->failed = 1;
    fprintf(stderr, "[alsa-in] %s: %s — the guest records silence there\n", in_jack_name[j],
            off ? "(none)" : "no input device");
}

static void in_detach(int j)
{
    in_jack_t *jk = &g_in_jack[j];
    in_dev_t *dv = &g_in_dev[jk->dev];
    /* What is left belongs to the recording that just ended: the next one must not
     * start with its tail (it would, until the device reopens and resets again). */
    __atomic_store_n(&jk->reset, 1, __ATOMIC_RELEASE);
    for (UINT32 i = 0; i < __atomic_load_n(&jk->nev, __ATOMIC_ACQUIRE); i++)
        fprintf(stderr, "[alsa-in]   %s %s at %llu ms after open (had %u frames)\n", in_jack_name[j],
                jk->ev[i].kind == 'u' ? "underrun" : "trim",
                (unsigned long long)tsc_to_us(jk->ev[i].tsc - dv->open_tsc) / 1000ull, jk->ev[i].avail);
    fprintf(stderr, "[alsa-in] %s: guest stopped recording (underruns %llu · ring-full %llu · trims %llu)\n",
            in_jack_name[j], (unsigned long long)jk->unders, (unsigned long long)jk->drops,
            (unsigned long long)jk->trims);
    jk->dev = -1;
    if (--dv->refs == 0) {
        snd_pcm_close(dv->pcm);
        dv->pcm = NULL;
        fprintf(stderr, "[alsa-in] %s closed\n", dv->id);
    }
}

static void in_push(in_jack_t *jk, const INT16 *src, UINT32 frames)
{
    UINT32 w  = jk->w;
    UINT32 rd = __atomic_load_n(&jk->r, __ATOMIC_ACQUIRE);
    UINT32 room = IN_RING_FRAMES - (w - rd);
    UINT32 n = frames < room ? frames : room;   /* full: the newest go (consumer stalled) */
    if (n < frames) jk->drops++;
    for (UINT32 i = 0; i < n; i++) {
        UINT32 k = (w + i) % IN_RING_FRAMES;
        jk->ring[k * 2]     = src[i * 2];
        jk->ring[k * 2 + 1] = src[i * 2 + 1];
    }
    __atomic_store_n(&jk->w, w + n, __ATOMIC_RELEASE);
}

static int g_in_rescan;
void host_audio_in_rescan(void) { __atomic_store_n(&g_in_rescan, 1, __ATOMIC_RELEASE); }

static void *in_thread(void *arg)
{
    (void)arg;
    INT16 tmp[IN_PERIOD * 2];
    for (;;) {
        if (__atomic_exchange_n(&g_in_rescan, 0, __ATOMIC_ACQ_REL))
            for (int j = 0; j < HOST_IN_JACKS; j++) {
                if (g_in_jack[j].dev >= 0) in_detach(j);
                g_in_jack[j].failed = 0;
            }
        /* The vCPU side signals nothing (no syscall there): poll the want stamps. */
        for (int j = 0; j < HOST_IN_JACKS; j++) {
            in_jack_t *jk = &g_in_jack[j];
            if (in_wanted(j)) {
                if (jk->dev < 0 && !jk->failed) in_attach(j);
            } else {
                if (jk->dev >= 0) in_detach(j);
                jk->failed = 0;
            }
        }
        int open = 0;
        for (int d = 0; d < IN_MAXDEV; d++) {
            if (!g_in_dev[d].pcm) continue;
            open = 1;
            for (;;) {
                /* Zeroed first: ALSA's `null` PCM reports frames read without writing
                 * them — the stack's leftovers then reached the guest as loud noise. */
                memset(tmp, 0, sizeof tmp);
                snd_pcm_sframes_t r = snd_pcm_readi(g_in_dev[d].pcm, tmp, IN_PERIOD);
                if (r == -EAGAIN) break;
                if (r < 0) {
                    if (snd_pcm_recover(g_in_dev[d].pcm, (int)r, 1) == 0) snd_pcm_start(g_in_dev[d].pcm);
                    break;
                }
                for (int j = 0; j < HOST_IN_JACKS; j++)
                    if (g_in_jack[j].dev == d) in_push(&g_in_jack[j], tmp, (UINT32)r);
                if ((UINT32)r < IN_PERIOD) break;
            }
        }
        in_sleep_ms(open ? 4 : 20);
    }
    return NULL;
}

void host_audio_in_init(void)
{
    if (g_in_thread_up) return;
    pthread_t th;
    if (pthread_create(&th, NULL, in_thread, NULL) == 0) {
        pthread_detach(th);
        pthread_setname_np(th, "osa-audio-in");
        g_in_thread_up = 1;
    }
}

void host_audio_in_want(int jack)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return;
    __atomic_store_n(&g_in_jack[jack].want_tsc, tsc_rdtsc(), __ATOMIC_RELEASE);
}

/* Consumer side: honour a producer reset. */
static UINT32 in_avail(in_jack_t *jk)
{
    UINT32 w = __atomic_load_n(&jk->w, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&jk->reset, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&jk->reset, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&jk->r, w, __ATOMIC_RELEASE);
        jk->primed = 0;
    }
    return w - jk->r;
}

UINT32 host_audio_in_read(int jack, INT16 *lr, UINT32 frames)
{
    if (jack < 0 || jack >= HOST_IN_JACKS) return 0;
    in_jack_t *jk = &g_in_jack[jack];
    UINT32 avail = in_avail(jk);
    if (!jk->primed) {
        if (avail < IN_CUSHION) return 0;
        jk->primed = 1;
    }
    if (avail > IN_MAX_LAG) {              /* the guest clock fell behind the jack's: keep latency bounded */
        in_ev(jk, 't', avail);
        __atomic_store_n(&jk->r, jk->r + (avail - IN_CUSHION), __ATOMIC_RELEASE);
        avail = IN_CUSHION;
        jk->trims++;
    }
    UINT32 n = frames < avail ? frames : avail;
    UINT32 r = jk->r;
    for (UINT32 i = 0; i < n; i++) {
        UINT32 k = (r + i) % IN_RING_FRAMES;
        lr[i * 2]     = jk->ring[k * 2];
        lr[i * 2 + 1] = jk->ring[k * 2 + 1];
    }
    __atomic_store_n(&jk->r, r + n, __ATOMIC_RELEASE);
    if (n < frames) {                      /* ran dry: rebuild the cushion before taking more */
        in_ev(jk, 'u', avail);
        jk->primed = 0;
        jk->unders++;
    }
    return n;
}
