/*
 * pref_cfg.c — the user layer (pref_cfg.h · DESIGN-SETUP-LAYOUT.md §4.2).
 */

#include "config/pref_cfg.h"
#include "config/ini.h"
#include "host/runreg.h"          /* runreg_prefs — «saved», told to the running machines */
#include "tools/serial.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pref_cfg_t     g_pref[2];                         /* a reader on another thread keeps a whole one */
static int            g_at;
static char           g_path[1024];
static BOOLEAN        g_home;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static const char *const dim_names[] = { "off", "light", "medium", "strong" };

void pref_cfg_set_defaults(pref_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++)
        c->hotkeys[i] = hotkey_default_binding((hotkey_action_t)i);
    vcap_cfg_defaults(&c->vcap);
    c->pause_dim = CRT_STRENGTH_OFF;
    c->net_time = TRUE;
}

static EFI_STATUS load_cb(const char *sec, const char *key, const char *val, void *ctx)
{
    pref_cfg_t *c = ctx;
    if (ini_streq_ci(sec, "hotkeys")) {
        BOOLEAN legacy;
        int i = hotkey_action_from_ini(key, &legacy);
        if (i >= 0) {
            hotkey_binding_t b;
            if (!hotkey_parse(val, &b) || hotkey_is_auto(&b))
                serial_printf("[pref-cfg] hotkeys.%s: bad value '%s'\n", key, val);
            else if (!(legacy && !b.key)                      /* an old name's «none»: not a choice — the default stands */
                     && !(hotkey_never_none(i) && !b.key))                /* §11.14 — the menu and the switcher always have one */
                c->hotkeys[i] = b;
            return EFI_SUCCESS;
        }
        serial_printf("[pref-cfg] [hotkeys]: unknown key '%s'\n", key);
    } else if (ini_streq_ci(sec, "video_capture")) {
        if (!vcap_cfg_parse(key, val, &c->vcap, FALSE))
            serial_printf("[pref-cfg] video_capture.%s: bad key or value '%s'\n", key, val);
    } else if (ini_streq_ci(sec, "display")) {
        if (ini_streq_ci(key, "pause_dim"))
            for (int i = 0; i < 4; i++) if (ini_streq_ci(val, dim_names[i])) c->pause_dim = (crt_strength_t)i;
    }
    else if (ini_streq_ci(sec, "clock")) {
        if (ini_streq_ci(key, "timezone"))           snprintf(c->timezone, sizeof c->timezone, "%s", val);
        else if (ini_streq_ci(key, "internet_time")) c->net_time = !(ini_streq_ci(val, "off") || ini_streq_ci(val, "no") || ini_streq_ci(val, "0"));
    }
    return EFI_SUCCESS;     /* an unknown line is skipped, not fatal — the file is ours */
}

static void load(pref_cfg_t *c);
static void load_once(void) { load(&g_pref[0]); }
static void load(pref_cfg_t *c)
{
    pref_cfg_set_defaults(c);
    const char *inst = getenv("OSA_INSTALL");
    if (!inst || !*inst) {
        serial_printf("[pref-cfg] no install folder: factory values\n");
        return;
    }
    g_home = TRUE;
    snprintf(g_path, sizeof g_path, "%s/manager/settings.ini", inst);
    FILE *f = fopen(g_path, "rb");
    if (!f) {
        serial_printf("[pref-cfg] no %s yet: factory values\n", g_path);
        return;
    }
    static char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    (void)ini_parse(buf, n, load_cb, c);
    serial_printf("[pref-cfg] %s\n", g_path);
}

const pref_cfg_t *pref_cfg_get(void)      { pthread_once(&g_once, load_once); return &g_pref[__atomic_load_n(&g_at, __ATOMIC_ACQUIRE)]; }
BOOLEAN           pref_cfg_has_home(void) { pthread_once(&g_once, load_once); return g_home; }

BOOLEAN pref_cfg_poll(void)
{
    static UINT32 seen;
    static BOOLEAN first = TRUE;
    const UINT32 n = runreg_prefs(0);
    if (first) { first = FALSE; seen = n; (void)pref_cfg_get(); return FALSE; }
    if (n == seen) return FALSE;
    seen = n;
    if (!pref_cfg_has_home()) return FALSE;
    const int at = !g_at;
    load(&g_pref[at]);
    __atomic_store_n(&g_at, at, __ATOMIC_RELEASE);
    return TRUE;
}

EFI_STATUS pref_cfg_save(const pref_cfg_t *c)
{
    pthread_once(&g_once, load_once);
    if (!g_home) return EFI_NOT_FOUND;
    char dir[1024], tmp[1100];
    snprintf(dir, sizeof dir, "%s/manager", getenv("OSA_INSTALL"));
    mkdir(dir, 0775);
    snprintf(tmp, sizeof tmp, "%s.new", g_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { serial_printf("[pref-cfg] ★cannot write %s: %s\n", tmp, strerror(errno)); return EFI_ACCESS_DENIED; }
    fprintf(f, "; The user's own settings for OS Adapter — written by OS Adapter Manager (Settings).\n"
               "; A machine's (auto) hotkey / video-capture value means the one here.\n\n[hotkeys]\n");
    for (UINT32 i = 0; i < HOTKEY_ACTION_COUNT; i++) {
        const char *k = hotkey_action_ini_key((hotkey_action_t)i);
        if (!k) continue;
        char v[HOTKEY_STR_MAX];
        hotkey_format_ini(&c->hotkeys[i], v, sizeof v);
        fprintf(f, "%s = %s\n", k, v);
    }
    char vb[512];
    vcap_cfg_ini(&c->vcap, FALSE, vb, sizeof vb);
    fprintf(f, "\n[video_capture]\n%s\n[display]\npause_dim = %s\n\n[clock]\ntimezone = %s\ninternet_time = %s\n", vb,
            dim_names[c->pause_dim <= CRT_STRENGTH_STRONG ? c->pause_dim : 0], c->timezone, c->net_time ? "on" : "off");
    BOOLEAN ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = (fclose(f) == 0) && ok && rename(tmp, g_path) == 0;
    if (!ok) { unlink(tmp); serial_printf("[pref-cfg] ★could not save %s\n", g_path); return EFI_ACCESS_DENIED; }
    const int at = !g_at;
    g_pref[at] = *c;
    __atomic_store_n(&g_at, at, __ATOMIC_RELEASE);
    (void)runreg_prefs(1);
    serial_printf("[pref-cfg] saved %s\n", g_path);
    return EFI_SUCCESS;
}
