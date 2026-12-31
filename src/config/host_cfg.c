/*
 * host_cfg.c — the computer layer (host_cfg.h · DESIGN-SETUP-LAYOUT.md §4.1).
 */

#include "config/host_cfg.h"
#include "host/runreg.h"
#include "host/seat.h"
#include "config/setup_cfg.h"
#include "config/devcfg.h"
#include "config/ini.h"
#include "tools/crc32.h"
#include "tools/serial.h"
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static host_cfg_t g_host;
static char       g_id[64], g_name[128], g_path[1024];
static BOOLEAN    g_home;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

void host_cfg_set_defaults(host_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    c->log_spare_monitors = TRUE;    /* the old fbcon behaviour, drawn by us (host/drm_spare.c) */
    c->gpu_postfx         = TRUE;
}

/* ---- volume (host_cfg.h §host-vol) ----------------------------------------------
 * Not in host_cfg_t: the Manager edits a copy of that struct, and the keys change this meanwhile. */
static void reread(host_cfg_t *c);
static UINT8   g_vol = HOST_VOL_DEFAULT;
static BOOLEAN g_vol_mute;
static BOOLEAN g_vol_set;                    /* the user chose one — else the file does not name it */
static int     g_vol_dirty;                  /* changes not written yet */
static int     g_vol_saver;                  /* the writer thread is up */
static pthread_mutex_t g_save_mx = PTHREAD_MUTEX_INITIALIZER;

/* §multi — the machines that run together have one volume: the table's (host/runreg.h) */
static void vol_shared(void)
{
    const int v = seat_on() ? runreg_volume(-1) : -1;
    if (v < 0) return;
    __atomic_store_n(&g_vol, (UINT8)(v & 0xFF), __ATOMIC_RELAXED);
    __atomic_store_n(&g_vol_mute, (v & 0x100) != 0, __ATOMIC_RELAXED);
    g_vol_set = TRUE;
}

UINT8 host_vol_get(BOOLEAN *muted)
{
    (void)host_cfg_get();
    vol_shared();
    if (muted) *muted = __atomic_load_n(&g_vol_mute, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_vol, __ATOMIC_RELAXED);
}

UINT32 host_vol_gain_q15(void)
{
    if (!host_vol_ours()) return 32768u;
    BOOLEAN m;
    const UINT32 v = host_vol_get(&m);
    return m ? 0u : v * v * 32768u / 10000u;
}

void host_vol_flush(void)
{
    if (__atomic_exchange_n(&g_vol_dirty, 0, __ATOMIC_ACQ_REL)) {
        host_cfg_t c = *host_cfg_get();
        if (seat_others()) reread(&c);                       /* another one may have changed the settings meanwhile */
        (void)host_cfg_save(&c);
    }
}

/* A held key sends a step every 30 ms: one write, when it has been still for a second — off the input thread. */
static void *vol_saver(void *arg)
{
    (void)arg;
    for (;;) {
        int seen = __atomic_load_n(&g_vol_dirty, __ATOMIC_ACQUIRE);
        sleep(1);
        if (__atomic_load_n(&g_vol_dirty, __ATOMIC_ACQUIRE) != seen) continue;
        host_vol_flush();
        __atomic_store_n(&g_vol_saver, 0, __ATOMIC_RELEASE);
        /* a change between the two lines above saw a saver still up: take it */
        if (!__atomic_load_n(&g_vol_dirty, __ATOMIC_ACQUIRE) || __atomic_exchange_n(&g_vol_saver, 1, __ATOMIC_ACQ_REL)) return NULL;
    }
}

void host_vol_set(UINT8 percent, BOOLEAN muted)
{
    if (!host_vol_ours()) return;
    (void)host_cfg_get();
    __atomic_store_n(&g_vol, percent > 100 ? 100 : percent, __ATOMIC_RELAXED);
    __atomic_store_n(&g_vol_mute, muted, __ATOMIC_RELAXED);
    g_vol_set = TRUE;
    if (seat_on()) (void)runreg_volume((percent > 100 ? 100 : percent) | (muted ? 0x100 : 0));
    __atomic_add_fetch(&g_vol_dirty, 1, __ATOMIC_ACQ_REL);
    if (!__atomic_exchange_n(&g_vol_saver, 1, __ATOMIC_ACQ_REL)) {
        pthread_t th;
        if (pthread_create(&th, NULL, vol_saver, NULL) == 0) pthread_detach(th);
        else { __atomic_store_n(&g_vol_saver, 0, __ATOMIC_RELEASE); host_vol_flush(); }
    }
}

void host_vol_step(int d)
{
    int v = (int)host_vol_get(NULL) + d;
    host_vol_set((UINT8)(v < 0 ? 0 : v > 100 ? 100 : v), FALSE);
}

void host_vol_mute_toggle(void)
{
    BOOLEAN m;
    UINT8 v = host_vol_get(&m);
    host_vol_set(v, !m);
}

void host_vol_text(char *out, UINTN cap)
{
    BOOLEAN m;
    UINT8 v = host_vol_get(&m);
    if (m) snprintf(out, cap, "Muted");
    else   snprintf(out, cap, "%u %%", (unsigned)v);
}

/* ---- identity ---------------------------------------------------------------- */

static void read_line(const char *path, char *out, size_t cap)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) out[strcspn(out, "\r\n")] = 0;
    fclose(f);
    size_t n = strlen(out);
    while (n && out[n - 1] == ' ') out[--n] = 0;
}

/* A real UUID: 32 hex digits, not all the same digit (0000… / ffff… are what a
 * board without one reports). */
static BOOLEAN uuid_ok(const char *u)
{
    int hex = 0;
    char first = 0;
    BOOLEAN same = TRUE;
    for (const char *p = u; *p; p++) {
        if (*p == '-') continue;
        if (!isxdigit((unsigned char)*p)) return FALSE;
        char c = (char)tolower((unsigned char)*p);
        if (!first) first = c; else if (c != first) same = FALSE;
        hex++;
    }
    return hex == 32 && !same;
}

static void identify(void)
{
    const char *D = "/sys/class/dmi/id/";
    char p[96], vendor[64], product[64], bvendor[64], board[64];
    snprintf(p, sizeof p, "%ssys_vendor", D);   read_line(p, vendor, sizeof vendor);
    snprintf(p, sizeof p, "%sproduct_name", D); read_line(p, product, sizeof product);
    snprintf(p, sizeof p, "%sboard_vendor", D); read_line(p, bvendor, sizeof bvendor);
    snprintf(p, sizeof p, "%sboard_name", D);   read_line(p, board, sizeof board);
    snprintf(g_name, sizeof g_name, "%s%s%s", vendor, vendor[0] && product[0] ? " " : "", product);

    const char *env = getenv("OSA_HOST_ID");
    if (env && *env) { snprintf(g_id, sizeof g_id, "%s", env); return; }
    char uuid[64];
    snprintf(p, sizeof p, "%sproduct_uuid", D);
    read_line(p, uuid, sizeof uuid);
    if (uuid_ok(uuid)) {
        for (char *q = uuid; *q; q++) *q = (char)tolower((unsigned char)*q);
        snprintf(g_id, sizeof g_id, "%s", uuid);
        return;
    }
    char all[300];
    int n = snprintf(all, sizeof all, "%s|%s|%s|%s", vendor, product, bvendor, board);
    snprintf(g_id, sizeof g_id, "x-%08x", (unsigned)crc32_compute(all, (UINTN)n));
}

/* ---- the file -------------------------------------------------------------- */

static BOOLEAN parse_bool(const char *v, BOOLEAN *out)
{
    if (ini_streq_ci(v, "on") || ini_streq_ci(v, "yes") || ini_streq_ci(v, "true") || ini_streq_ci(v, "1")) { *out = TRUE; return TRUE; }
    if (ini_streq_ci(v, "off") || ini_streq_ci(v, "no") || ini_streq_ci(v, "false") || ini_streq_ci(v, "0")) { *out = FALSE; return TRUE; }
    return FALSE;
}

static const char *const chip_names[] = { "auto", "utc", "local" };

static EFI_STATUS load_cb(const char *sec, const char *key, const char *val, void *ctx)
{
    host_cfg_t *c = ctx;
    if (ini_streq_ci(sec, "monitor1") || ini_streq_ci(sec, "monitor2")) {
        if (ini_streq_ci(key, "host"))
            snprintf(c->mon_host[ini_streq_ci(sec, "monitor2") ? 1 : 0], sizeof c->mon_host[0], "%s", val);
    } else if (ini_streq_ci(sec, "audio")) {
        if (ini_streq_ci(key, "output")) snprintf(c->audio_out, sizeof c->audio_out, "%s", val);
        if (ini_streq_ci(key, "input"))  snprintf(c->audio_in,  sizeof c->audio_in,  "%s", val);
        unsigned pv; BOOLEAN mb;
        if (ini_streq_ci(key, "volume") && sscanf(val, "%u", &pv) == 1 && pv <= 100) { g_vol = (UINT8)pv; g_vol_set = TRUE; }
        if (ini_streq_ci(key, "muted")  && parse_bool(val, &mb)) { g_vol_mute = mb; g_vol_set = TRUE; }
    } else if (ini_streq_ci(sec, "display")) {
        BOOLEAN b;
        if (parse_bool(val, &b)) {     /* pause_dim of an older file: the user layer's now (pref_cfg · §4.2) */
            if      (ini_streq_ci(key, "log_spare_monitors")) c->log_spare_monitors = b;
            else if (ini_streq_ci(key, "gpu_postfx"))         c->gpu_postfx = b;
        }
        unsigned w, h;
        char tail;
        if (ini_streq_ci(key, "window")) {       /* §remote-win: auto | <W>x<H> («follow» of an older file = auto) */
            if (sscanf(val, "%ux%u%c", &w, &h, &tail) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384) {
                c->win_w = (UINT16)w; c->win_h = (UINT16)h;
            } else c->win_w = c->win_h = 0;
        }
    }
    else if (ini_streq_ci(sec, "clock")) {
        for (int i = 0; i < 3; i++)
            if (ini_streq_ci(val, chip_names[i])) {
                if (ini_streq_ci(key, "chip")) c->chip = (host_chip_t)i;
                else if (ini_streq_ci(key, "chip_seen")) c->chip_seen = (host_chip_t)i;
            }
    }
    return EFI_SUCCESS;     /* an unknown line is skipped, not fatal — the file is ours */
}

static void load_once(void)
{
    host_cfg_set_defaults(&g_host);
    identify();
    const char *inst = getenv("OSA_INSTALL");
    if (!inst || !*inst) {
        serial_printf("[host-cfg] computer %s (%s) — no install folder: defaults\n", g_id, g_name[0] ? g_name : "?");
        return;
    }
    g_home = TRUE;
    snprintf(g_path, sizeof g_path, "%s/manager/hosts/%s.ini", inst, g_id);
    FILE *f = fopen(g_path, "rb");
    if (!f) {
        serial_printf("[host-cfg] computer %s (%s) — no %s yet: defaults\n", g_id, g_name[0] ? g_name : "?", g_path);
        return;
    }
    static char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    (void)ini_parse(buf, n, load_cb, &g_host);
    serial_printf("[host-cfg] computer %s (%s) — %s\n", g_id, g_name[0] ? g_name : "?", g_path);
}

static void reread(host_cfg_t *c)
{
    static char b[8192];
    FILE *f = g_home ? fopen(g_path, "rb") : NULL;
    if (!f) return;
    size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[n] = 0;
    host_cfg_set_defaults(c);
    (void)ini_parse(b, n, load_cb, c);
    vol_shared();                                            /* (the parse set the file's) */
}

const host_cfg_t *host_cfg_get(void) { pthread_once(&g_once, load_once); return &g_host; }
const char *host_cfg_id(void)        { pthread_once(&g_once, load_once); return g_id; }
const char *host_cfg_name(void)      { pthread_once(&g_once, load_once); return g_name; }
BOOLEAN     host_cfg_has_home(void)  { pthread_once(&g_once, load_once); return g_home; }

static EFI_STATUS save_locked(const host_cfg_t *c);
EFI_STATUS host_cfg_save(const host_cfg_t *c)
{
    pthread_once(&g_once, load_once);
    if (!g_home) return EFI_NOT_FOUND;
    pthread_mutex_lock(&g_save_mx);
    EFI_STATUS st = save_locked(c);
    pthread_mutex_unlock(&g_save_mx);
    return st;
}

static EFI_STATUS save_locked(const host_cfg_t *c)
{
    vol_shared();
    char dir[1024], tmp[1100];
    const char *inst = getenv("OSA_INSTALL");
    snprintf(dir, sizeof dir, "%s/manager", inst);
    mkdir(dir, 0775);
    snprintf(dir, sizeof dir, "%s/manager/hosts", inst);
    mkdir(dir, 0775);
    snprintf(tmp, sizeof tmp, "%s.new", g_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { serial_printf("[host-cfg] ★cannot write %s: %s\n", tmp, strerror(errno)); return EFI_ACCESS_DENIED; }
    fprintf(f, "; This computer's settings for OS Adapter — written by OS Adapter Manager (Settings > This Computer Only).\n"
               "; computer: %s\n; A machine's (auto) monitor / audio device means the one named here.\n\n",
            g_name[0] ? g_name : "?");
    for (int m = 0; m < GUEST_MONITORS; m++)
        fprintf(f, "[monitor%d]\nhost = %s\n\n", m + 1, c->mon_host[m]);
    fprintf(f, "[audio]\noutput = %s\ninput  = %s\n", c->audio_out, c->audio_in);
    if (g_vol_set) fprintf(f, "; bare metal only\nvolume = %u\nmuted  = %s\n", (unsigned)g_vol, g_vol_mute ? "on" : "off");
    fprintf(f, "\n");
    fprintf(f, "[display]\nlog_spare_monitors = %s\ngpu_postfx         = %s\n",
            c->log_spare_monitors ? "on" : "off", c->gpu_postfx ? "on" : "off");
    if (c->win_w && c->win_h) fprintf(f, "window             = %ux%u\n", (unsigned)c->win_w, (unsigned)c->win_h);
    else                      fprintf(f, "window             = auto\n");
    fprintf(f, "\n[clock]\nchip      = %s\nchip_seen = %s\n", chip_names[c->chip], chip_names[c->chip_seen]);
    BOOLEAN ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = (fclose(f) == 0) && ok && rename(tmp, g_path) == 0;
    if (!ok) { unlink(tmp); serial_printf("[host-cfg] ★could not save %s\n", g_path); return EFI_ACCESS_DENIED; }
    g_host = *c;
    serial_printf("[host-cfg] saved %s\n", g_path);
    return EFI_SUCCESS;
}

const char *host_cfg_mon_spec(const char *machine_spec, int m)
{
    if (machine_spec && machine_spec[0]) return machine_spec;
    if (m < 0 || m >= GUEST_MONITORS) return "";
    return host_cfg_get()->mon_host[m];
}

const char *host_cfg_head2_spec(void)
{
    /* The machine's config, not vga_card_dual(): the display is acquired before machine init has brought up either card. */
    const setup_cfg_t *cfg = setup_cfg_get();
    if (!cfg || !devcfg_video2_present(&cfg->devs)) return "none";
    const UINT32 m = CARD_MON_IDX(*cfg, 1);
    return host_cfg_mon_spec(cfg->mon[m].host, (int)m);
}

const char *host_cfg_audio_dev(const char *machine_id, BOOLEAN capture)
{
    if (machine_id && machine_id[0]) return machine_id;
    const host_cfg_t *h = host_cfg_get();
    return capture ? h->audio_in : h->audio_out;
}
