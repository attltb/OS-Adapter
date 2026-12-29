/*
 * midi_fluid.c — the module at the other end of the MIDI cable.
 *
 * A General MIDI synthesiser attached to the MPU-401 port (mpu401.h layer
 * ③).  Wavetable, not FM: FluidSynth renders a SoundFont, which is what
 * every reference implementation of this era's MIDI does — 86Box
 * `midi_fluidsynth.c`, DOSBox-Staging `midi/fluidsynth.cpp`.  Modelling it
 * as a *module plugged into the port* rather than as part of the card is
 * the honest arrangement: on real hardware an SB16's MIDI port produces no
 * sound by itself, and what a game hears is whatever module is on the DIN.
 *
 * ★LOADED WITH dlopen, NOT LINKED.  This mirrors how Mesa is treated
 * (tools/stage-mesa.sh): the DT_NEEDED half of a dependency must exist or
 * the VMM will not start at all, so anything large and optional is reached
 * by dlopen instead and its absence becomes a graceful degradation.
 * libfluidsynth drags libsndfile + FLAC + vorbis + opus behind it; making
 * that mandatory would mean the appliance refuses to boot on a machine
 * missing any of them, to gain a feature that is by nature optional.  So:
 * no library → no module on the wire → the port swallows the stream in
 * silence, exactly as it did before this file existed.  It also keeps
 * libfluidsynth's LGPL at arm's length and removes any build-time
 * dependency (no headers, no pkg-config — the prototypes are below).
 *
 * ★WE PARSE THE MIDI STREAM OURSELVES.  FluidSynth 2.x does not export
 * fluid_midi_parser_* (checked with nm against libfluidsynth.so.3), so the
 * byte stream has to be framed here before it can become synth calls.
 * 86Box does the same thing in its own midi.c.  The stream is raw: running
 * status, real-time bytes interleaved anywhere including mid-message, and
 * SysEx that the guest may simply abandon.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>

#include "guest/sound/midi_fluid.h"
#include "guest/sound/mpu401.h"
#include "guest/sound/audio.h"
#include "tools/serial.h"
#include "fs/meta.h"
#include "tools/gtime.h"   /* G — §midi-gtime */
#include "tools/tsc.h"        /* host_boot_stamp — this step is on the POST timeline */

/* ================================================================== */
/* The slice of FluidSynth we use, declared rather than included       */
/* ================================================================== */

typedef struct fluid_settings_t fluid_settings_t;
typedef struct fluid_synth_t    fluid_synth_t;

static struct {
    void *lib;

    char             *(*version_str)(void);
    fluid_settings_t *(*new_settings)(void);
    void              (*delete_settings)(fluid_settings_t *);
    int               (*set_num)(fluid_settings_t *, const char *, double);
    int               (*set_int)(fluid_settings_t *, const char *, int);
    int               (*set_str)(fluid_settings_t *, const char *, const char *);
    fluid_synth_t    *(*new_synth)(fluid_settings_t *);
    void              (*delete_synth)(fluid_synth_t *);
    int               (*sfload)(fluid_synth_t *, const char *, int);
    int               (*noteon)(fluid_synth_t *, int, int, int);
    int               (*noteoff)(fluid_synth_t *, int, int);
    int               (*cc)(fluid_synth_t *, int, int, int);
    int               (*program_change)(fluid_synth_t *, int, int);
    int               (*channel_pressure)(fluid_synth_t *, int, int);
    int               (*key_pressure)(fluid_synth_t *, int, int, int);
    int               (*pitch_bend)(fluid_synth_t *, int, int);
    int               (*sysex)(fluid_synth_t *, const char *, int, char *, int *, int *, int);
    int               (*system_reset)(fluid_synth_t *);
    int               (*write_s16)(fluid_synth_t *, int, void *, int, int, void *, int, int);
    int               (*active_voices)(fluid_synth_t *);
} fs;

static fluid_settings_t *settings;
static fluid_synth_t    *synth;
static int               audio_handle = -1;

/*
 * The SoundFont loads on a WORKER, not on the boot path.
 *
 * ★MEASURED, and it is the whole reason this thread exists: sfload of the
 * 39 MB Ogg-compressed sf3 costs ~1.3 s (boot stamps below), and before
 * this it sat inside guest_machine_init — so the POST screen's
 * "Initializing Virtual Device Backends" line waited 1.37 s instead of the
 * 40 ms everything else takes.  A user noticed.
 *
 * ★The obvious cheaper fix does NOT work: synth.dynamic-sample-loading=1
 * was measured at 1470/1510/1510 ms against a baseline of 1230/1300/1520 —
 * indistinguishable.  For a compressed bank the cost is decoding it, which
 * deferring sample residency does not avoid.  Do not re-try that setting
 * without new evidence.
 *
 * ★And it must NOT be lazy-on-first-byte.  That byte arrives on the vCPU
 * thread (an OUT to 0x330), so the load would stall the GUEST for 1.3 s
 * mid-game — trading a boot delay nobody is playing through for a hitch
 * exactly when they are.
 *
 * `ready` is the only cross-thread state: the loader publishes it with a
 * release store once sfload has returned, and both the render callback and
 * the queue drain acquire it.  Until then we do not call into FluidSynth at
 * all — not even to render silence — so sfload never races a synth call.
 */
static pthread_t         loader_thread;
static volatile int      ready;          /* 0 = loading/failed, 1 = usable */
static char              sf_path[512];

/* ================================================================== */
/* Guest → render-thread byte queue                                    */
/* ================================================================== */

/*
 * The guest writes MIDI from the vCPU thread; the synthesiser is driven
 * from the audio worker.  Rather than lock the synth on every byte, hand
 * bytes across a single-producer/single-consumer ring and let the CONSUMER
 * own the synth outright — the same split, for the same reason, that
 * opl3.c documents for its register queue (holding a lock across synthesis
 * stalled the guest's port writes for milliseconds).
 *
 * Entries are 16-bit so an out-of-band RESET marker can travel IN ORDER
 * with the data.  A separate flag would race: a reset that overtook the
 * bytes queued before it would silence notes that had not started yet.
 */
#define MQ_SIZE 4096u
#define MQ_RESET 0x100u

static struct { UINT64 t; UINT16 v; } mq[MQ_SIZE];   /* t = G at the guest's OUT (§midi-gtime) */
static volatile UINT32 mq_head;    /* consumer */
static volatile UINT32 mq_tail;    /* producer */
static UINT32          mq_dropped;

static void mq_put(UINT16 v)
{
    UINT32 tail = mq_tail;
    UINT32 next = (tail + 1) % MQ_SIZE;
    if (next == mq_head) {           /* full — drop, do not block the guest */
        mq_dropped++;
        return;
    }
    mq[tail].t = guest_now();
    mq[tail].v = v;
    __atomic_store_n(&mq_tail, next, __ATOMIC_RELEASE);
}

/* The next entry, if it is due at or before guest time `upto`. */
static BOOLEAN mq_get_due(UINT64 upto, UINT16 *out)
{
    UINT32 head = mq_head;
    if (head == __atomic_load_n(&mq_tail, __ATOMIC_ACQUIRE) || mq[head].t > upto)
        return FALSE;
    *out = mq[head].v;
    __atomic_store_n(&mq_head, (head + 1) % MQ_SIZE, __ATOMIC_RELEASE);
    return TRUE;
}
/* G of the next queued entry; FALSE when the queue is empty. */
static BOOLEAN mq_next_t(UINT64 *t)
{
    UINT32 head = mq_head;
    if (head == __atomic_load_n(&mq_tail, __ATOMIC_ACQUIRE)) return FALSE;
    *t = mq[head].t;
    return TRUE;
}

/* ================================================================== */
/* MIDI stream framing (runs on the consumer side)                     */
/* ================================================================== */

/*
 * How many data bytes follow each status byte.  Program Change and
 * Channel Pressure take one; everything else in the voice range takes two.
 */
static UINT8 midi_data_len(UINT8 status)
{
    switch (status & 0xF0) {
    case 0xC0: case 0xD0: return 1;
    case 0x80: case 0x90: case 0xA0: case 0xB0: case 0xE0: return 2;
    default: break;
    }
    switch (status) {
    case 0xF1: case 0xF3: return 1;   /* MTC quarter frame, song select */
    case 0xF2:            return 2;   /* song position */
    default:              return 0;
    }
}

#define SYSEX_MAX 512

static struct {
    UINT8  status;        /* running status, 0 = none */
    UINT8  data[2];
    UINT8  have;          /* data bytes collected */
    UINT8  need;
    BOOLEAN in_sysex;
    UINT16 sysex_len;
    UINT8  sysex[SYSEX_MAX];
} pr;

static void parser_reset(void)
{
    pr.status = 0;
    pr.have = pr.need = 0;
    pr.in_sysex = FALSE;
    pr.sysex_len = 0;
}

static void dispatch(void)
{
    UINT8 chan = pr.status & 0x0F;
    UINT8 d0 = pr.data[0], d1 = pr.data[1];

    switch (pr.status & 0xF0) {
    case 0x80: fs.noteoff(synth, chan, d0); break;
    /* ★Velocity 0 on Note On is Note Off.  Nearly every sequencer of the
     * era used it to keep running status alive across a whole phrase, so a
     * synth that took it literally would start a silent voice and never
     * release it — notes would pile up until the polyphony ran out. */
    case 0x90: if (d1 == 0) fs.noteoff(synth, chan, d0);
               else         fs.noteon(synth, chan, d0, d1);
               break;
    case 0xA0: fs.key_pressure(synth, chan, d0, d1); break;
    case 0xB0: fs.cc(synth, chan, d0, d1); break;
    case 0xC0: fs.program_change(synth, chan, d0); break;
    case 0xD0: fs.channel_pressure(synth, chan, d0); break;
    case 0xE0: fs.pitch_bend(synth, chan, (int)d0 | ((int)d1 << 7)); break;
    default: break;
    }
}

static void feed(UINT8 b)
{
    /* System real-time (0xF8-0xFF) may appear ANYWHERE, including between
     * the status byte and its data, and must not disturb running status or
     * an in-flight SysEx.  Handle and return before anything else. */
    if (b >= 0xF8) {
        if (b == 0xFF)                    /* System Reset */
            fs.system_reset(synth), parser_reset();
        return;                           /* clock/start/stop: no synth state */
    }

    if (pr.in_sysex) {
        if (b < 0x80) {                   /* payload */
            if (pr.sysex_len < SYSEX_MAX)
                pr.sysex[pr.sysex_len++] = b;
            return;
        }
        /* Any status byte terminates it — 0xF7 properly, anything else
         * because the guest abandoned the message. */
        pr.in_sysex = FALSE;
        if (b == 0xF7 && pr.sysex_len) {
            int handled = 0;
            /* Skip the leading 0xF0: fluid_synth_sysex wants the body. */
            fs.sysex(synth, (const char *)pr.sysex, (int)pr.sysex_len,
                     NULL, NULL, &handled, 0);
        }
        if (b == 0xF7)
            return;
        /* fall through: b is a real status byte */
    }

    if (b >= 0x80) {                      /* status */
        if (b == 0xF0) {
            pr.in_sysex = TRUE;
            pr.sysex_len = 0;
            return;
        }
        if (b >= 0xF0) {
            /* System common cancels running status (MIDI spec). */
            pr.status = 0;
            pr.have = 0;
            pr.need = midi_data_len(b);
            return;                       /* none of these reach the synth */
        }
        pr.status = b;
        pr.have = 0;
        pr.need = midi_data_len(b);
        if (pr.need == 0)
            dispatch();
        return;
    }

    /* data byte — running status supplies the command if none was sent */
    if (!pr.status)
        return;
    if (pr.have < 2)
        pr.data[pr.have] = b;
    pr.have++;
    if (pr.have >= pr.need) {
        dispatch();
        pr.have = 0;                      /* running status stays armed */
    }
}

/* ================================================================== */
/* The wire (layer ③ ops) — called on the guest thread                 */
/* ================================================================== */

static void midi_fluid_write(void *priv, UINT8 b)
{
    (void)priv;
    mq_put(b);
}

static void midi_fluid_wire_reset(void *priv)
{
    (void)priv;
    mq_put(MQ_RESET);
}

static const midi_dev_ops_t midi_fluid_ops = {
    .write = midi_fluid_write,
    .reset = midi_fluid_wire_reset,
};

/* ================================================================== */
/* Render — runs on the audio worker, owns the synth                   */
/* ================================================================== */

#define MIDI_IDLE_FRAMES (3u * AUDIO_RATE)   /* §fluid-idle — 3 s of quiet at the mixer rate */
#define MIDI_LAG_US   20000u   /* §midi-gtime — the OPL3 render's and the direct-mode DAC's lag and slip */
#define MIDI_SLIP_US  60000u
static void midi_fluid_render(void *ctx, INT16 *buf, UINT32 frames)
{
    (void)ctx;
    UINT16 v;

    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        /* Still loading.  Silence, and leave the queue ALONE — the bytes a
         * guest sent while the module was warming up are the program
         * changes and controllers that make the first phrase sound right,
         * and discarding them would leave every channel on the wrong
         * instrument.  The ring holds 4096; in practice nothing is queued
         * at all, because the load finishes long before SeaBIOS hands off. */
        for (UINT32 i = 0; i < frames * 2; i++) buf[i] = 0;
        return;
    }

    /* §midi-gtime — each byte carries the G of the guest's OUT and reaches
     * the synth at THAT instant of a guest-time cursor walking MIDI_LAG_US
     * behind G at the output rate, instead of all at the start of whichever
     * 4 ms mixer block drained it (the vCPU runs in bursts, so bytes the
     * guest spaced evenly arrive bunched in host time).  Same scheme as the
     * OPL3 render (opl3.c §opl-gtime) and the direct-mode DAC: re-anchor past
     * MIDI_SLIP_US, follow the target while idle with nothing queued.  The
     * block is rendered in runs split at the bytes' sample positions. */
    static UINT64 cur, frac;
    static UINT32 quiet_frames;   /* §fluid-idle */
    const UINT64 g = guest_now(), lag = gtime_lag_tsc(MIDI_LAG_US), slip = (UINT64)MIDI_SLIP_US * tsc_per_us;
    const UINT64 target = g > lag ? g - lag : 0;
    const UINT64 num = tsc_per_us * 1000000ull, q = num / AUDIO_RATE, r = num % AUDIO_RATE;
    UINT64 tn;
    BOOLEAN pending = mq_next_t(&tn);
    if (!pending && quiet_frames >= MIDI_IDLE_FRAMES) { cur = target; frac = 0; }
    else if (cur + slip < target || cur > target + slip) { cur = target; frac = 0; }

    UINT32 done = 0;
    while (done < frames) {
        BOOLEAN fed = FALSE;
        while (mq_get_due(cur, &v)) {
            fed = TRUE;
            if (v == MQ_RESET) {
                fs.system_reset(synth);
                parser_reset();
            } else {
                feed((UINT8)v);
            }
        }
        UINT32 run = frames - done;
        if (mq_next_t(&tn)) {
            const UINT64 k = q ? (tn - cur + q - 1u) / q : run;   /* tn > cur here */
            if (k < run) run = k ? (UINT32)k : 1u;
        }
        /* §fluid-idle — no MIDI and no voice sounding: the synth renders
         * silence, and doing so cost 22-30 µs every 4 ms tick (measured
         * 2026-11-04, games that never touch MIDI: Second Reality · Tyrian ·
         * Doom2 · Prehistorik 2).  Stop rendering once it has been quiet for
         * MIDI_IDLE_FRAMES — long enough for the reverb and chorus tails
         * after the last voice (they sound with no voice active).  The
         * synth's clock just pauses; the next MIDI byte resumes it exactly as
         * if it had kept running in silence. */
        if (fed || fs.active_voices(synth) > 0) quiet_frames = 0;
        if (quiet_frames >= MIDI_IDLE_FRAMES) {
            for (UINT32 i = 0; i < run * 2u; i++) buf[done * 2u + i] = 0;
        } else {
            quiet_frames += run;
            /* Interleaved stereo straight into the mixer's source buffer:
             * left at offset 0 stride 2, right at offset 1 stride 2. */
            fs.write_s16(synth, (int)run, buf + done * 2u, 0, 2, buf + done * 2u, 1, 2);
        }
        done += run;
        {   const UINT64 fr = (UINT64)run * r + frac;
            cur += (UINT64)run * q + fr / AUDIO_RATE; frac = fr % AUDIO_RATE; }
    }
}

/* ================================================================== */
/* SoundFont discovery                                                 */
/* ================================================================== */

/*
 * Search order, most specific first.  ★The appliance's own copy lives on
 * the META partition, not in the initramfs — same reasoning as Mesa's
 * dlopen half (tools/stage-mesa.sh): the initramfs is RAM-resident for the
 * whole session and a 39 MB SoundFont has no business being there.
 */
static const char *find_soundfont(char *buf, UINTN cap)
{
    static const char *fixed[] = {
        "/usr/share/sounds/sf3/MuseScore_General.sf3",
        "/usr/share/sounds/sf3/MuseScore_General_Lite.sf3",
        "/usr/share/sounds/sf2/MuseScore_General.sf2",
        "/usr/share/sounds/sf2/FluidR3_GM.sf2",
        "/usr/share/soundfonts/default.sf2",
        NULL
    };

    const char *env = getenv("SOUNDFONT");
    if (env && *env) {
        FILE *f = fopen(env, "rb");
        if (f) { fclose(f); return env; }
        serial_printf("[MIDI] SOUNDFONT=%a not readable — ignoring\n", env);
    }

    const char *meta = meta_asset_root();   /* $OSA_ASSETS | $META_MOUNT */
    if (meta && *meta) {
        static const char *names[] = { "/MIDI/GM.sf3", "/MIDI/GM.sf2", NULL };
        for (int i = 0; names[i]; i++) {
            UINTN n = 0;
            while (meta[n] && n < cap - 1) { buf[n] = meta[n]; n++; }
            for (const char *p = names[i]; *p && n < cap - 1; p++) buf[n++] = *p;
            buf[n] = 0;
            FILE *f = fopen(buf, "rb");
            if (f) { fclose(f); return buf; }
        }
    }

    for (int i = 0; fixed[i]; i++) {
        FILE *f = fopen(fixed[i], "rb");
        if (f) { fclose(f); return fixed[i]; }
    }
    return NULL;
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

static BOOLEAN load_lib(void)
{
    static const char *names[] = {
        "libfluidsynth.so.3", "libfluidsynth.so.2", "libfluidsynth.so", NULL
    };
    for (int i = 0; names[i]; i++) {
        fs.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (fs.lib) break;
    }
    if (!fs.lib) {
        serial_print("[MIDI] libfluidsynth not present — MIDI port stays silent\n");
        return FALSE;
    }

    /* ★Every symbol is required.  A partially-bound table would fault on
     * the first note instead of degrading, and the degradation is the
     * whole point of loading this way. */
#define SYM(field, name) do {                                                 \
        *(void **)(&fs.field) = dlsym(fs.lib, name);                          \
        if (!fs.field) {                                                      \
            serial_printf("[MIDI] libfluidsynth lacks %a — not using it\n",   \
                          name);                                              \
            dlclose(fs.lib); fs.lib = NULL; return FALSE;                     \
        }                                                                     \
    } while (0)

    SYM(version_str,      "fluid_version_str");
    SYM(new_settings,     "new_fluid_settings");
    SYM(delete_settings,  "delete_fluid_settings");
    SYM(set_num,          "fluid_settings_setnum");
    SYM(set_int,          "fluid_settings_setint");
    SYM(set_str,          "fluid_settings_setstr");
    SYM(new_synth,        "new_fluid_synth");
    SYM(delete_synth,     "delete_fluid_synth");
    SYM(sfload,           "fluid_synth_sfload");
    SYM(noteon,           "fluid_synth_noteon");
    SYM(noteoff,          "fluid_synth_noteoff");
    SYM(cc,               "fluid_synth_cc");
    SYM(program_change,   "fluid_synth_program_change");
    SYM(channel_pressure, "fluid_synth_channel_pressure");
    SYM(key_pressure,     "fluid_synth_key_pressure");
    SYM(pitch_bend,       "fluid_synth_pitch_bend");
    SYM(sysex,            "fluid_synth_sysex");
    SYM(system_reset,     "fluid_synth_system_reset");
    SYM(write_s16,        "fluid_synth_write_s16");
    SYM(active_voices,    "fluid_synth_get_active_voice_count");
#undef SYM
    return TRUE;
}

/* Runs on the worker.  Owns the synth until it publishes `ready`. */
static void *midi_fluid_loader(void *arg)
{
    (void)arg;

    if (fs.sfload(synth, sf_path, 1) == -1) {
        /* Leave `ready` at 0: the module stays on the wire but silent, which
         * is the same state as "no SoundFont on this machine".  Tearing the
         * synth down here instead would race the render callback. */
        serial_printf("[MIDI] SoundFont load failed: %a — port stays silent\n",
                      sf_path);
        return NULL;
    }

    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    host_boot_stamp("  midi: soundfont ready");
    serial_printf("[MIDI] SoundFont ready: %a\n", sf_path);
    return NULL;
}

void midi_fluid_init(BOOLEAN enabled)
{
    char pathbuf[512];

    if (!enabled) {
        serial_print("[MIDI] synth disabled (midi_out = none, or no MIDI port on the card)\n");
        return;
    }
    if (!load_lib())
        return;

    const char *sf = find_soundfont(pathbuf, sizeof(pathbuf));
    if (!sf) {
        /* Not an error: the same graceful-degradation contract as a missing
         * Mesa.  Say WHERE we looked, so "no music" is diagnosable without
         * reading this file. */
        serial_print("[MIDI] no SoundFont found (SOUNDFONT, "
                     "$OSA_ASSETS|$META_MOUNT/MIDI/GM.sf3, /usr/share/sounds/sf{2,3}/) "
                     "— MIDI port stays silent\n");
        dlclose(fs.lib); fs.lib = NULL;
        return;
    }

    settings = fs.new_settings();
    if (!settings) { dlclose(fs.lib); fs.lib = NULL; return; }

    fs.set_num(settings, "synth.sample-rate", (double)AUDIO_RATE);
    /* FluidSynth defaults to 0.2, which lands a full-velocity GM patch
     * around -29 dBFS in our mixer — audible but far below the SB16 and
     * OPL3 sources it sits next to.  0.8 (86Box, now 1.0: §vol-staging) puts a busy track in the same
     * range as those without clipping (headroom measured on the midisyn
     * capture: peak was 0.035 at gain 0.2). */
    fs.set_num(settings, "synth.gain", 1.0);   /* §vol-staging: fluidsynth.cpp volume 100 %, by reading (was 0.8, 86Box) */
    /* 256 voices: a busy GM track with sustain pedal down runs well past
     * the 64 that FluidSynth defaults to, and voice stealing is audible. */
    fs.set_int(settings, "synth.polyphony", 256);
    /* GM bank selection — a DOS game addresses banks the GM way, and the
     * default ("gs") makes CC0/CC32 mean something else. */
    fs.set_str(settings, "synth.midi-bank-select", "gm");
    /* Chorus and reverb = the oracle's (86Box midi_fluidsynth.c config defaults:
     * chorus 3 voices · level 20/100 · speed 30/100 · depth 80/10 · sine; reverb
     * room 20/100 · damping 0 · width 5/10 · level 90/100), all spelled out so a
     * FluidSynth whose defaults move cannot move us.  The one that differed was
     * the chorus LEVEL: FluidSynth's default is 2.0, ten times 86Box's 0.2.  A
     * preset that sends to chorus by itself (MuseScore «Square Lead») then came
     * out up to 4 dB louder on one side, which side depending on where the
     * chorus LFO was at the note-on (cdlvl.c, 2026-10-30). */
    fs.set_int(settings, "synth.chorus.nr", 3);
    fs.set_num(settings, "synth.chorus.level", 0.2);
    fs.set_num(settings, "synth.chorus.speed", 0.3);
    fs.set_num(settings, "synth.chorus.depth", 8.0);
    fs.set_num(settings, "synth.reverb.room-size", 0.2);
    fs.set_num(settings, "synth.reverb.damp", 0.0);
    fs.set_num(settings, "synth.reverb.width", 0.5);
    fs.set_num(settings, "synth.reverb.level", 0.9);
    /* No audio driver: we are the driver.  Rendering happens in our mixer
     * callback, so FluidSynth must not open ALSA behind our back. */
    fs.set_int(settings, "synth.threadsafe-api", 1);

    synth = fs.new_synth(settings);
    if (!synth) {
        serial_print("[MIDI] new_fluid_synth failed — MIDI port stays silent\n");
        fs.delete_settings(settings); settings = NULL;
        dlclose(fs.lib); fs.lib = NULL;
        return;
    }

    /* Hand the expensive part to the worker and return.  Everything after
     * this point in boot — and the guest itself — proceeds while the bank
     * decodes.  The stamps bracket it so the cost stays visible on the POST
     * timeline instead of becoming invisible by moving off it. */
    {
        UINTN i = 0;
        while (sf[i] && i < sizeof(sf_path) - 1) { sf_path[i] = sf[i]; i++; }
        sf_path[i] = 0;
    }
    parser_reset();

    host_boot_stamp("  midi: sfload dispatched to worker");
    if (pthread_create(&loader_thread, NULL, midi_fluid_loader, NULL) != 0) {
        /* No thread: load inline rather than lose the feature.  Slower boot
         * beats a silent port, and this path is not expected to be taken. */
        serial_print("[MIDI] loader thread failed — loading inline\n");
        (void)midi_fluid_loader(NULL);
    } else {
        /* Detach: nothing joins it.  The thread ends when sfload returns and
         * there is no teardown path for this module — holding a joinable
         * handle nobody joins is just a leak with a name. */
        pthread_detach(loader_thread);
    }

    parser_reset();

    if (!midi_attach(&midi_fluid_ops, NULL)) {
        serial_print("[MIDI] a module is already on the wire — not attaching\n");
        return;
    }
    audio_handle = audio_register_source(midi_fluid_render, NULL, 256);

    serial_printf("[MIDI] FluidSynth %a + %a — GM module on the MPU-401 wire\n",
                  fs.version_str(), sf);
}

void midi_fluid_debug_snap(UINT32 out[4])
{
    out[0] = (fs.lib != NULL);
    out[1] = (synth != NULL) && __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
    out[2] = (mq_tail - mq_head) % MQ_SIZE;
    out[3] = mq_dropped;
}
