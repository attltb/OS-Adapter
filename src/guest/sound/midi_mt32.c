/*
 * midi_mt32.c — Munt behind the MIDI wire.  See midi_mt32.h.
 *
 * Same split as midi_fluid.c: the guest thread only queues bytes stamped with G; the audio
 * worker owns the synth and feeds each byte at its instant of a cursor 20 ms behind G (§midi-gtime).
 * The stream parsing is Munt's own (mt32emu_parse_stream), which runs in the worker too.
 *
 * ★A snapshot has to carry the SysEx.  midi_state.c shadows programs and controllers, but what
 * makes an MT-32 game sound like itself is what it uploads by SysEx: custom timbres, patch and
 * rhythm setup.  Munt has no state dump, so the guest's SysEx messages are logged on the guest
 * thread and replayed into a freshly opened synth on load (§mt32-sysex-log).  midi_state's own
 * replay is already queued at that point and lands after them.
 */

#include "guest/sound/midi_mt32.h"
#include "guest/sound/audio.h"
#include "guest/sound/mpu401.h"
#include "fs/meta.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/tsc.h"
#include "../../../third_party/munt/c_interface/c_interface.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static mt32emu_context g_ctx;
static volatile int    g_ready;
static UINT8           g_model;
static char            g_ctrl_path[512], g_pcm_path[512];

/* ================================================================== */
/* ROM discovery                                                       */
/* ================================================================== */

typedef struct {
    const char *dir;          /* 86Box's folder name */
    const char *name;
    const char *ctrl[6];      /* acceptable control ROMs, best first */
    const char *pcm;
} mt32_model_t;

static const mt32_model_t k_models[] = {
    { NULL, NULL, { NULL }, NULL },
    { "mt32", "MT-32 (old)",
      { "ctrl_mt32_1_07", "ctrl_mt32_1_06", "ctrl_mt32_1_05", "ctrl_mt32_1_04", "ctrl_mt32_bluer", NULL },
      "pcm_mt32" },
    { "mt32_new", "MT-32 (new)",
      { "ctrl_mt32_2_07", "ctrl_mt32_2_06", "ctrl_mt32_2_04", "ctrl_mt32_2_03", NULL },
      "pcm_mt32" },
    { "cm32l", "CM-32L", { "ctrl_cm32l_1_02", "ctrl_cm32l_1_00", NULL }, "pcm_cm32l" },
    { "cm32ln", "CM-32LN", { "ctrl_cm32ln_1_00", NULL }, "pcm_cm32l" },
};

static BOOLEAN scan_dir(const char *dir, const mt32_model_t *m)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int best = 99;
    BOOLEAN pcm = FALSE;

    if (!d)
        return FALSE;
    g_ctrl_path[0] = g_pcm_path[0] = 0;
    while ((e = readdir(d)) != NULL) {
        char path[512];
        mt32emu_rom_info info;
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (mt32emu_identify_rom_file(&info, path, NULL) != MT32EMU_RC_OK)
            continue;
        if (info.control_rom_id)
            for (int i = 0; m->ctrl[i] && i < best; i++)
                if (!strcmp(info.control_rom_id, m->ctrl[i])) {
                    best = i;
                    snprintf(g_ctrl_path, sizeof g_ctrl_path, "%s", path);
                }
        if (info.pcm_rom_id && !strcmp(info.pcm_rom_id, m->pcm)) {
            pcm = TRUE;
            snprintf(g_pcm_path, sizeof g_pcm_path, "%s", path);
        }
    }
    closedir(d);
    return best != 99 && pcm;
}

/* Devices ▶ Audio ▶ MIDI Out ▶ ROM File (machine.c): the folder of the file the
 * user picked — the set (control + PCM) lives together. */
static char g_rom_dir[512];
void midi_mt32_set_rom_file(const char *path)
{
    g_rom_dir[0] = 0;
    if (!path || !path[0]) return;
    snprintf(g_rom_dir, sizeof g_rom_dir, "%s", path);
    char *sl = strrchr(g_rom_dir, '/');
    if (sl && sl != g_rom_dir) *sl = 0;
}

static BOOLEAN find_roms(const mt32_model_t *m)
{
    char buf[512];
    if (g_rom_dir[0] && scan_dir(g_rom_dir, m))
        return TRUE;
    const char *env = getenv("MT32_ROM_DIR");
    const char *meta = meta_asset_root();   /* $OSA_ASSETS | $META_MOUNT */

    if (env && *env && scan_dir(env, m))
        return TRUE;
    if (meta && *meta) {
        snprintf(buf, sizeof buf, "%s/MIDI/ROMS", meta);
        if (scan_dir(buf, m))
            return TRUE;
    }
    snprintf(buf, sizeof buf, "tools/86box/roms/sound/%s", m->dir);
    return scan_dir(buf, m);
}

/* ================================================================== */
/* The synth                                                           */
/* ================================================================== */

static mt32emu_report_handler_version report_version(mt32emu_report_handler_i i)
{
    (void)i;
    return MT32EMU_REPORT_HANDLER_VERSION_0;
}

static const mt32emu_report_handler_i_v0 k_report_v0 = { report_version };

static BOOLEAN synth_open(void)
{
    mt32emu_set_stereo_output_samplerate(g_ctx, AUDIO_RATE);
    return mt32emu_open_synth(g_ctx) == MT32EMU_RC_OK;
}

static void *loader(void *arg)
{
    (void)arg;
    if (!synth_open()) {
        serial_printf("[MT32] the synth did not open (%a · %a)\n", g_ctrl_path, g_pcm_path);
        return NULL;
    }
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
    serial_printf("[MT32] %a ready: %a · Munt %a\n", k_models[g_model].name, g_ctrl_path,
                  mt32emu_get_library_version_string());
    return NULL;
}

/* ================================================================== */
/* Guest → worker bytes                                                */
/* ================================================================== */

#define MQ_SIZE 65536u                /* a timbre upload is a few KB at once */
static struct { UINT64 t; UINT8 v; } mq[MQ_SIZE];
static volatile UINT32 mq_head, mq_tail;
static UINT32 mq_dropped;

/* §mt32-sysex-log — every whole SysEx since the guest last reset the module, oldest first. */
#define LOG_CAP 262144u
static UINT8  g_log[LOG_CAP];
static UINT32 g_log_len;
static UINT8  g_sx[LOG_CAP / 4];
static UINT32 g_sx_len;
static BOOLEAN g_in_sx;

static void log_sysex(void)
{
    /* DT1 to Roland MT-32, address 7F xx xx = reset the module: nothing before it counts. */
    if (g_sx_len >= 8 && g_sx[1] == 0x41 && g_sx[3] == 0x16 && g_sx[4] == 0x12 && g_sx[5] == 0x7F)
        g_log_len = 0;
    while (g_log_len && g_log_len + g_sx_len > LOG_CAP) {   /* drop the oldest whole message */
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

static void mt32_write(void *priv, UINT8 b)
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
            g_in_sx = FALSE;              /* longer than any real upload */
        if (b == 0xF7) {
            g_in_sx = FALSE;
            log_sysex();
        } else if (b >= 0x80 && b != 0xF0)
            g_in_sx = FALSE;              /* abandoned */
    }

    {
        UINT32 tail = mq_tail, next = (tail + 1) % MQ_SIZE;
        if (next == mq_head) {
            if (mq_dropped++ == 0)
                serial_print("[MT32] byte queue full — dropping\n");
            return;
        }
        mq[tail].t = guest_now();
        mq[tail].v = b;
        __atomic_store_n(&mq_tail, next, __ATOMIC_RELEASE);
    }
}

/* An MPU-401 reset is between the card and the host; the module on the far end of the cable
 * never hears of it, and notes keep ringing as they would on the desk. */
static void mt32_wire_reset(void *priv)
{
    (void)priv;
}

static const midi_dev_ops_t k_ops = { .write = mt32_write, .reset = mt32_wire_reset };

/* ================================================================== */
/* Render                                                              */
/* ================================================================== */

#define IDLE_FRAMES (3u * AUDIO_RATE)
#define LAG_US   20000u
#define SLIP_US  60000u
static volatile UINT8 g_frozen, g_busy;

static void mt32_render(void *ctx, INT16 *buf, UINT32 frames)
{
    static UINT64 cur, frac;
    static UINT32 quiet;
    (void)ctx;

    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || __atomic_load_n(&g_frozen, __ATOMIC_ACQUIRE)) {
        memset(buf, 0, frames * 4u);
        return;
    }
    __atomic_store_n(&g_busy, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_frozen, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
        memset(buf, 0, frames * 4u);
        return;
    }

    {
        const UINT64 g = guest_now(), lag = gtime_lag_tsc(LAG_US), slip = (UINT64)SLIP_US * tsc_per_us;
        const UINT64 target = g > lag ? g - lag : 0;
        const UINT64 num = tsc_per_us * 1000000ull, q = num / AUDIO_RATE, r = num % AUDIO_RATE;
        const UINT32 tail = __atomic_load_n(&mq_tail, __ATOMIC_ACQUIRE);
        UINT32 head = mq_head, done = 0;

        if (head == tail && quiet >= IDLE_FRAMES) { cur = target; frac = 0; }
        else if (cur + slip < target || cur > target + slip) { cur = target; frac = 0; }

        while (done < frames) {
            BOOLEAN fed = FALSE;
            UINT32 run = frames - done;
            while (head != tail && mq[head].t <= cur) {
                mt32emu_parse_stream(g_ctx, &mq[head].v, 1);
                head = (head + 1) % MQ_SIZE;
                fed = TRUE;
            }
            __atomic_store_n(&mq_head, head, __ATOMIC_RELEASE);
            if (head != tail) {
                const UINT64 k = q ? (mq[head].t - cur + q - 1u) / q : run;
                if (k < run) run = k ? (UINT32)k : 1u;
            }
            if (fed || mt32emu_is_active(g_ctx))
                quiet = 0;
            if (quiet >= IDLE_FRAMES)
                memset(buf + done * 2u, 0, run * 4u);
            else {
                quiet += run;
                mt32emu_render_bit16s(g_ctx, buf + done * 2u, run);
            }
            done += run;
            {
                const UINT64 fr = (UINT64)run * r + frac;
                cur += (UINT64)run * q + fr / AUDIO_RATE;
                frac = fr % AUDIO_RATE;
            }
        }
    }
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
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
    got = 0;
    if (n) {
        st = meta_read(f, g_log, n, &got);
        if (EFI_ERROR(st)) return st;
        if (got != n) return EFI_END_OF_FILE;
    }
    g_log_len = n;
    g_in_sx = FALSE;

    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE))
        return EFI_SUCCESS;       /* no ROM on this run, or still loading: nothing to replay into */

    /* A power-cycled module, then what the guest had told it. */
    __atomic_store_n(&g_frozen, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&g_busy, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();
    mt32emu_close_synth(g_ctx);
    if (synth_open()) {
        UINT32 a = 0;
        while (a < n) {
            UINT32 b = a;
            while (b < n && g_log[b] != 0xF7) b++;
            if (b >= n) break;
            mt32emu_play_sysex_now(g_ctx, g_log + a, b + 1u - a);
            a = b + 1u;
        }
    } else
        serial_print("[MT32] reopening the synth after a load failed\n");
    __atomic_store_n(&g_frozen, 0, __ATOMIC_RELEASE);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t k_snap = {
    .name        = "mt32",
    .magic       = 0x4D455432U,    /* '2TEM' */
    .version     = 1,
    .size        = snap_size,
    .fingerprint = NULL,
    .save_stream = snap_save,
    .load_stream = snap_load,
};

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

void midi_mt32_init(UINT8 model)
{
    static pthread_t th;
    mt32emu_report_handler_i rh;

    if (g_ctx || model == 0 || model >= sizeof k_models / sizeof k_models[0])
        return;
    g_model = model;
    if (!find_roms(&k_models[model])) {
        serial_printf("[MT32] no %a ROMs found ($MT32_ROM_DIR · META /MIDI/ROMS) — nothing on the MIDI cable\n",
                      k_models[model].name);
        return;
    }
    rh.v0 = &k_report_v0;
    g_ctx = mt32emu_create_context(rh, NULL);
    if (!g_ctx
        || mt32emu_add_rom_file(g_ctx, g_ctrl_path) != MT32EMU_RC_ADDED_CONTROL_ROM
        || mt32emu_add_rom_file(g_ctx, g_pcm_path) != MT32EMU_RC_ADDED_PCM_ROM) {
        serial_printf("[MT32] ROMs rejected: %a · %a\n", g_ctrl_path, g_pcm_path);
        return;
    }
    if (!midi_attach(&k_ops, NULL)) {
        serial_print("[MT32] something is already on the MIDI cable\n");
        return;
    }
    /* §vol-staging: mt32t, same Munt: ours −40 / −44.7 / −41.3 dBFS, Staging −49.5 / −53 / −49.2
     * (a4 · quiet · drums, mean of L/R): about −8 dB. */
    audio_register_source(mt32_render, NULL, 102);
    snapshot_register(&k_snap);
    if (pthread_create(&th, NULL, loader, NULL) != 0)
        loader(NULL);
    else
        pthread_detach(th);
}
