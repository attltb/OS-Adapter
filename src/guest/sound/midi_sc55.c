/*
 * midi_sc55.c — Nuked SC-55 behind the MIDI wire.  See midi_sc55.h.
 *
 * Three parties, no locks:
 *   guest thread : queues MIDI bytes stamped with G (§midi-gtime); logs SysEx for snapshots.
 *   module thread: owns the emulated module.  It keeps the module's output SC_AHEAD_US behind
 *                  G, feeding each byte when the output reaches that byte's G, and leaves 48 kHz
 *                  frames in a ring where slot n is one fixed instant of G.
 *   audio worker : reads the ring LAG_US behind G (gus.c does the same).
 *
 * The LLE costs a large share of a core all the time it runs, so once the module has been silent
 * for IDLE_S with nothing to do, the thread stops stepping it.  Its clock just pauses; the next
 * byte resumes it as if it had waited.
 *
 * ★Snapshots: the module's state is scattered through the emulator's globals, so it is not
 * dumped.  A load sends the running module a GS Reset and replays the guest's SysEx
 * (§mt32-sysex-log in midi_mt32.c); midi_state's programs and controllers follow through the
 * normal queue.
 */

#include "guest/sound/midi_sc55.h"
#include "guest/sound/audio.h"
#include "guest/sound/mpu401.h"
#include "fs/meta.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/tsc.h"
#include "../../../third_party/nuked-sc55/osa_sc55.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const struct { const char *dir, *name; BOOLEAN mk2; } k_models[] = {
    { "SC-55-v1.00",    "SC-55 v1.00",    FALSE },
    { "SC-55-v1.10",    "SC-55 v1.10",    FALSE },
    { "SC-55-v1.20",    "SC-55 v1.20",    FALSE },
    { "SC-55-v1.21",    "SC-55 v1.21",    FALSE },
    { "SC-55-v2.00",    "SC-55 v2.00",    FALSE },
    { "SC-55mk2-v1.01", "SC-55mk2 v1.01", TRUE  },
};

static UINT8   g_model;
static char    g_dir[512];
static BOOLEAN g_on;
static volatile int g_ready;

/* ================================================================== */
/* Guest → module thread                                               */
/* ================================================================== */

#define MQ_SIZE 65536u
static struct { UINT64 t; UINT8 v; } mq[MQ_SIZE];
static volatile UINT32 mq_head, mq_tail;
static UINT32 mq_dropped;

#define LOG_CAP 262144u
static UINT8   g_log[LOG_CAP];
static UINT32  g_log_len;
static UINT8   g_sx[LOG_CAP / 4];
static UINT32  g_sx_len;
static BOOLEAN g_in_sx;

static void log_sysex(void)
{
    /* GM System On, or GS Reset: nothing before it counts. */
    static const UINT8 gm[] = { 0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7 };
    static const UINT8 gs[] = { 0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7 };
    if ((g_sx_len == sizeof gm && !memcmp(g_sx, gm, sizeof gm)) ||
        (g_sx_len == sizeof gs && !memcmp(g_sx, gs, sizeof gs)))
        g_log_len = 0;
    while (g_log_len && g_log_len + g_sx_len > LOG_CAP) {
        UINT32 n = 0;
        while (n < g_log_len && g_log[n] != 0xF7) n++;
        n = n < g_log_len ? n + 1 : g_log_len;
        memmove(g_log, g_log + n, g_log_len - n);
        g_log_len -= n;
    }
    if (g_log_len + g_sx_len <= LOG_CAP) {
        memcpy(g_log + g_log_len, g_sx, g_sx_len);
        g_log_len += g_sx_len;
    }
}

static void sc_write(void *priv, UINT8 b)
{
    (void)priv;
    if (b == 0xF0) {
        g_in_sx = TRUE;
        g_sx_len = 0;
    }
    if (g_in_sx && b < 0xF8) {
        if (g_sx_len < sizeof g_sx)
            g_sx[g_sx_len++] = b;
        else
            g_in_sx = FALSE;
        if (b == 0xF7) {
            g_in_sx = FALSE;
            log_sysex();
        } else if (b >= 0x80 && b != 0xF0)
            g_in_sx = FALSE;
    }
    {
        UINT32 tail = mq_tail, next = (tail + 1) % MQ_SIZE;
        if (next == mq_head) {
            if (mq_dropped++ == 0)
                serial_print("[SC55] byte queue full — dropping\n");
            return;
        }
        mq[tail].t = guest_now();
        mq[tail].v = b;
        __atomic_store_n(&mq_tail, next, __ATOMIC_RELEASE);
    }
}

/* Between the card and the host: the module on the far end of the cable never hears of it. */
static void sc_wire_reset(void *priv) { (void)priv; }

static const midi_dev_ops_t k_ops = { .write = sc_write, .reset = sc_wire_reset };

/* ================================================================== */
/* Module thread                                                       */
/* ================================================================== */

#define RING_FRAMES 16384u
#define RING_MASK   (RING_FRAMES - 1u)
static INT16  g_ring[RING_FRAMES][2];
static volatile UINT64 g_head;        /* absolute slot */
static UINT64 g_t0;                   /* G of slot 0 */

#define SC_AHEAD_US 4000u             /* how far behind G the module runs */
#define LAG_US      25000u
#define SLIP_US     60000u
#define BOOT_S      2u                /* chip seconds from reset before it takes MIDI */
#define IDLE_S      3u
#define QUIET_LEVEL 2                 /* around the DC: below this it is the DAC's noise */

static UINT32 g_rate;
static UINT32 g_phase;
static INT32  g_prev[2];
static BOOLEAN g_slot_done;           /* a 48 kHz slot came out of the last step */
static UINT64 g_quiet;                /* frames in a row below QUIET_LEVEL */
/* The emulated DAC idles at a constant +512 (measured, v1.21); the module's analog output is
 * AC-coupled.  One pole, about 0.7 s, in 16.16.  Without it the mix carries the offset and a
 * sleeping module would step down from it. */
static INT64  g_dc[2];

static void sc_post(int l, int r)
{
    /* Linear between the module's samples, on the 48 kHz grid. */
    g_phase += AUDIO_RATE;
    while (g_phase >= g_rate) {
        const UINT32 over = g_phase - g_rate;     /* how far past the slot, in 1/g_rate·48k units */
        const INT64 w = (INT64)over * 4096 / AUDIO_RATE;
        const INT32 il = (INT32)(((INT64)l * (4096 - w) + (INT64)g_prev[0] * w) >> 12);
        const INT32 ir = (INT32)(((INT64)r * (4096 - w) + (INT64)g_prev[1] * w) >> 12);
        const UINT64 h = g_head;
        INT32 ol, or_;
        g_dc[0] += (((INT64)il << 16) - g_dc[0]) >> 15;
        g_dc[1] += (((INT64)ir << 16) - g_dc[1]) >> 15;
        ol = il - (INT32)(g_dc[0] >> 16);
        or_ = ir - (INT32)(g_dc[1] >> 16);
        ol = ol > 32767 ? 32767 : ol < -32768 ? -32768 : ol;
        or_ = or_ > 32767 ? 32767 : or_ < -32768 ? -32768 : or_;
        g_phase = over;
        g_ring[h & RING_MASK][0] = (INT16)ol;
        g_ring[h & RING_MASK][1] = (INT16)or_;
        __atomic_store_n(&g_head, h + 1, __ATOMIC_RELEASE);
        g_slot_done = TRUE;
        if (ol > QUIET_LEVEL || ol < -QUIET_LEVEL || or_ > QUIET_LEVEL || or_ < -QUIET_LEVEL)
            g_quiet = 0;
        else
            g_quiet++;
    }
    g_prev[0] = l;
    g_prev[1] = r;
}

static inline UINT64 slot_of(UINT64 t)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    return t > g_t0 ? (UINT64)(((unsigned __int128)(t - g_t0) * AUDIO_RATE) / num) : 0;
}

static inline UINT64 time_of(UINT64 slot)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    return g_t0 + (UINT64)(((unsigned __int128)slot * num) / AUDIO_RATE);
}

/* The module's start-up, as fast as the host goes: nothing is listening yet. */
static void sc_boot(void)
{
    /* By the MCU's cycles, not by samples: until the firmware sets the PCM chip's voice count the
     * samples come many times too fast (mk1: 480 kHz by this count, measured). */
    const uint64_t until = SC55_Cycles() + 24000000ull * BOOT_S;
    while (SC55_Cycles() < until)
        SC55_Step();
    g_dc[0] = (INT64)g_prev[0] << 16;    /* settled: no thump when the output opens */
    g_dc[1] = (INT64)g_prev[1] << 16;
}

static volatile UINT8 g_reload;       /* snapshot load: replay */
static UINT8  g_replay[LOG_CAP + 16u];
static UINT32 g_replay_len, g_replay_pos;

static void *sc_thread(void *arg)
{
    (void)arg;
    if (!SC55_Load(g_dir, k_models[g_model].mk2, sc_post)) {
        serial_printf("[SC55] ROM set in %a is incomplete or the wrong size — nothing on the MIDI cable\n", g_dir);
        return NULL;
    }
    g_rate = (UINT32)SC55_Rate();
    sc_boot();
    if (k_models[g_model].mk2) {
        /* §mk2-tune — out of start-up the mk2 firmware plays a semitone flat (A4 = 414 Hz, the
         * unmodified upstream build too) until something resets its parameters.  A real unit
         * has its memory initialised; a GS Reset does the same here. */
        static const UINT8 gs[] = { 0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7 };
        for (UINT32 i = 0; i < sizeof gs; i++)
            MCU_PostUART(gs[i]);
        sc_boot();                       /* one round was short: the first note came 0.7 s late */
        sc_boot();
    }
    __atomic_store_n(&g_head, slot_of(guest_now()), __ATOMIC_RELEASE);
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
    serial_printf("[SC55] %a ready: %a (%d Hz)\n", k_models[g_model].name, g_dir, (INT64)g_rate);

    for (;;) {
        if (__atomic_load_n(&g_reload, __ATOMIC_ACQUIRE)) {
            g_replay_pos = 0;
            g_quiet = 0;
            __atomic_store_n(&g_reload, 0, __ATOMIC_RELEASE);
        }

        {
            const UINT64 now = guest_now(), ahead = (UINT64)SC_AHEAD_US * tsc_per_us;
            const UINT64 target = slot_of(now > ahead ? now - ahead : 0);
            const UINT64 slip = (UINT64)SLIP_US * AUDIO_RATE / 1000000u;
            UINT32 head_q = mq_head;
            const UINT32 tail_q = __atomic_load_n(&mq_tail, __ATOMIC_ACQUIRE);
            const BOOLEAN work = head_q != tail_q || g_replay_pos < g_replay_len;

            /* Asleep, or further behind than anyone will wait for: land on «now». */
            if ((!work && g_quiet >= (UINT64)IDLE_S * AUDIO_RATE) || g_head + slip * 4u < target
                || g_head > target + slip) {     /* a load can move G backwards */
                memset(g_ring[g_head & RING_MASK], 0, sizeof g_ring[0]);
                __atomic_store_n(&g_head, target, __ATOMIC_RELEASE);
            }
            if (!work && g_quiet >= (UINT64)IDLE_S * AUDIO_RATE) {
                usleep(1000);
                continue;
            }

            while (g_head < target && !__atomic_load_n(&g_reload, __ATOMIC_ACQUIRE)) {
                const UINT64 t = time_of(g_head);
                /* The SysEx of a load goes first, at the pace the module's UART takes it. */
                while (g_replay_pos < g_replay_len && SC55_UartPending() < 256u)
                    MCU_PostUART(g_replay[g_replay_pos++]);
                if (g_replay_pos >= g_replay_len) {
                    /* A stamp far ahead of the output is from before a load moved G. */
                    while (head_q != tail_q && (mq[head_q].t <= t || mq[head_q].t > now + (UINT64)SLIP_US * tsc_per_us)) {
                        MCU_PostUART(mq[head_q].v);
                        head_q = (head_q + 1) % MQ_SIZE;
                        g_quiet = 0;
                    }
                    __atomic_store_n(&mq_head, head_q, __ATOMIC_RELEASE);
                }
                g_slot_done = FALSE;
                while (!g_slot_done)
                    SC55_Step();
            }
        }
        usleep(500);
    }
    return NULL;
}

/* ================================================================== */
/* Audio worker                                                        */
/* ================================================================== */

static void sc_render(void *ctx, INT16 *buf, UINT32 frames)
{
    static UINT64 rd;
    static INT16 hold[2];
    (void)ctx;

    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE)) {
        memset(buf, 0, frames * 4u);
        return;
    }
    {
        const UINT64 now = guest_now(), lag = gtime_lag_tsc(LAG_US);
        const UINT64 target = slot_of(now > lag ? now - lag : 0);
        const UINT64 slip = (UINT64)SLIP_US * AUDIO_RATE / 1000000u;
        const UINT64 head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);

        if (rd + slip < target || rd > target + slip)
            rd = target;
        for (UINT32 i = 0; i < frames; i++) {
            if (rd < head) {
                if (head - rd > RING_FRAMES)
                    rd = head - RING_FRAMES;
                hold[0] = g_ring[rd & RING_MASK][0];
                hold[1] = g_ring[rd & RING_MASK][1];
                rd++;
            } else {                     /* asleep: ease off the last value */
                hold[0] = (INT16)(hold[0] - hold[0] / 64);
                hold[1] = (INT16)(hold[1] - hold[1] / 64);
            }
            buf[i * 2u]     = hold[0];
            buf[i * 2u + 1] = hold[1];
        }
    }
}

/* ================================================================== */
/* Snapshot                                                            */
/* ================================================================== */

static UINT32 snap_size(void) { return 4u + g_log_len; }

static EFI_STATUS snap_save(struct meta_file *f)
{
    EFI_STATUS st = meta_write(f, &g_log_len, 4);
    if (EFI_ERROR(st) || !g_log_len)
        return st;
    return meta_write(f, g_log, g_log_len);
}

static EFI_STATUS snap_load(struct meta_file *f, UINT32 size)
{
    UINT32 n = 0;
    UINTN got = 0;
    EFI_STATUS st;

    if (size < 4 || size - 4u > LOG_CAP)
        return EFI_COMPROMISED_DATA;
    st = meta_read(f, &n, 4, &got);
    if (EFI_ERROR(st)) return st;
    if (got != 4 || n != size - 4u) return EFI_COMPROMISED_DATA;
    if (n) {
        got = 0;
        st = meta_read(f, g_log, n, &got);
        if (EFI_ERROR(st)) return st;
        if (got != n) return EFI_END_OF_FILE;
    }
    g_log_len = n;
    g_in_sx = FALSE;

    /* The thread may still be in its first boot; the request waits for it either way. */
    while (__atomic_load_n(&g_reload, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();
    {   /* GS Reset, then what the guest had told it.  (Upstream's reset calls only work once,
         * right after start-up: a second MCU_Reset left the firmware silent, measured.) */
        static const UINT8 gs[] = { 0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7 };
        memcpy(g_replay, gs, sizeof gs);
        memcpy(g_replay + sizeof gs, g_log, n);
        g_replay_len = n + (UINT32)sizeof gs;
    }
    g_replay_pos = g_replay_len;         /* the thread takes it from the start */
    __atomic_store_n(&g_reload, 1, __ATOMIC_RELEASE);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t k_snap = {
    .name        = "sc55",
    .magic       = 0x35354353U,    /* 'SC55' */
    .version     = 1,
    .size        = snap_size,
    .fingerprint = NULL,
    .save_stream = snap_save,
    .load_stream = snap_load,
};

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

static BOOLEAN dir_has_set(const char *base, const char *sub)
{
    char p[560];
    FILE *f;
    snprintf(g_dir, sizeof g_dir, "%s/%s", base, sub);
    snprintf(p, sizeof p, "%s/rom1.bin", g_dir);
    if ((f = fopen(p, "rb"))) { fclose(f); return TRUE; }
    snprintf(p, sizeof p, "%s/sc55_rom1.bin", g_dir);
    if ((f = fopen(p, "rb"))) { fclose(f); return TRUE; }
    return FALSE;
}

static char g_rom_pick[512];
void midi_sc55_set_rom_file(const char *path)
{
    g_rom_pick[0] = 0;
    if (!path || !path[0]) return;
    snprintf(g_rom_pick, sizeof g_rom_pick, "%s", path);
    char *sl = strrchr(g_rom_pick, '/');
    if (sl && sl != g_rom_pick) *sl = 0;
}

void midi_sc55_init(UINT8 model)
{
    static pthread_t th;
    char buf[512];
    const char *env = getenv("SC55_ROM_DIR");
    const char *meta = meta_asset_root();   /* $OSA_ASSETS | $META_MOUNT */
    BOOLEAN found = FALSE;

    if (g_on || model >= sizeof k_models / sizeof k_models[0])
        return;
    g_model = model;
    if (g_rom_pick[0])                       /* Devices ▶ Audio ▶ ROM File — the picked set's folder */
        found = dir_has_set(g_rom_pick, ".");
    if (!found && env && *env)
        found = dir_has_set(env, k_models[model].dir);
    if (!found && meta && *meta) {
        snprintf(buf, sizeof buf, "%s/MIDI/ROMS", meta);
        found = dir_has_set(buf, k_models[model].dir);
    }
    if (!found)
        found = dir_has_set("tools/sc55-roms", k_models[model].dir);
    if (!found) {
        serial_printf("[SC55] no %a ROMs found ($SC55_ROM_DIR · META /MIDI/ROMS) — nothing on the MIDI cable\n",
                      k_models[model].name);
        return;
    }
    if (!midi_attach(&k_ops, NULL)) {
        serial_print("[SC55] something is already on the MIDI cable\n");
        return;
    }
    g_on = TRUE;
    g_t0 = guest_now();
    /* §vol-staging: unity, NOT measured.  Staging plays the SC-55 through an external plugin we do
     * not have here.  Tune by ear. */
    audio_register_source(sc_render, NULL, AUDIO_GAIN_UNITY);
    snapshot_register(&k_snap);
    if (pthread_create(&th, NULL, sc_thread, NULL) == 0)
        pthread_detach(th);
    else
        serial_print("[SC55] no thread for the module\n");
}
