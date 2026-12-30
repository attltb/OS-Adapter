/*
 * host_edid.c — see host_edid.h.
 *
 * From sysfs (/sys/class/drm/card*-<connector>/{status,edid}) rather than the DRM device: the
 * appliance mounts /sys (appliance-init), a dev box and the box runner have it without owning a
 * DRM master, and it answers before the display is acquired.  An output without an EDID (simpledrm's
 * Unknown-1, a capture dongle that sends none) is no candidate.
 * Windows (box runner): host/win/host_edid_win.c — the registry EDID of each active monitor, in SDL's display order.
 */
#include "host/host_edid.h"
#include "host/display_pref.h"
#include "config/setup_cfg.h"
#include "config/host_cfg.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#ifdef __linux__
#include <dirent.h>
#endif

/* host/drm.c: the output this session's guest Monitor-1 is on ("" before it is chosen · no DRM) */
__attribute__((weak)) const char *host_drm_output_name(void) { return ""; }

#define MAXC 16
typedef struct {
    display_cand_t c;
    UINT8          edid[256];
    UINTN          len;
} hcand_t;

static int by_name(const void *a, const void *b)
{
    return strcmp(((const hcand_t *)a)->c.conn, ((const hcand_t *)b)->c.conn);
}

static int enum_outputs(hcand_t *o, int max)
{
    int n = 0;
#ifdef __linux__
    DIR *d = opendir("/sys/class/drm");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < max) {
        const char *dash = strchr(de->d_name, '-');
        if (strncmp(de->d_name, "card", 4) || !dash) continue;          /* cardN-<connector> */
        char p[300], st[32] = "";
        snprintf(p, sizeof p, "/sys/class/drm/%s/status", de->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(st, sizeof st, f)) st[0] = 0;
        fclose(f);
        if (strncmp(st, "connected", 9)) continue;
        snprintf(p, sizeof p, "/sys/class/drm/%s/edid", de->d_name);
        if (!(f = fopen(p, "rb"))) continue;
        size_t len = fread(o[n].edid, 1, sizeof o[n].edid, f);
        fclose(f);
        if (len < 128) continue;
        o[n].len = len;
        display_edid_identity(o[n].edid, len, o[n].c.id, sizeof o[n].c.id, o[n].c.name, sizeof o[n].c.name);
        if (!o[n].c.id[0]) continue;                                     /* not an EDID */
        snprintf(o[n].c.conn, sizeof o[n].c.conn, "%s", dash + 1);
        n++;
    }
    closedir(d);
    qsort(o, (size_t)n, sizeof *o, by_name);
#elif defined(_WIN32)
    /* host/win/host_edid_win.c — the active monitors in SDL's display order (the box runner's windows) */
    extern int host_win_monitor_edid(int i, char *conn, size_t conn_cap, unsigned char edid[256], size_t *len);
    size_t len;
    for (int i = 0; n < max && host_win_monitor_edid(i, o[n].c.conn, sizeof o[n].c.conn, o[n].edid, &len); i++) {
        o[n].len = len;
        display_edid_identity(o[n].edid, len, o[n].c.id, sizeof o[n].c.id, o[n].c.name, sizeof o[n].c.name);
        if (o[n].c.id[0]) n++;                                           /* not an EDID */
    }
#else
    (void)o; (void)max;
#endif
    return n;
}

/* which candidate guest monitor m is on · -1 = none */
static int pick(const hcand_t *o, int n, UINT32 m)
{
    const setup_cfg_t *cfg = setup_cfg_get();
    display_cand_t c[MAXC];
    for (int k = 0; k < n; k++) c[k] = o[k].c;
    int other = -1;
    if (m == 1) other = pick(o, n, 0);                                  /* (auto): one Monitor-1 is not on */
    const char *h = host_cfg_mon_spec(cfg ? cfg->mon[m].host : "", (int)m);
    if (!strcmp(h, "none")) return -1;
    if (h[0]) {
        int k = display_pref_pick(h, c, n);
        if (k >= 0 && k != other) return k;
    }
    if (m == 0) {
        const char *s = host_drm_output_name();
        for (int k = 0; s[0] && k < n; k++)
            if (!strcasecmp(o[k].c.conn, s)) return k;
        return display_pref_fallback(host_cfg_head2_spec(), c, n);
    }
    for (int k = 0; k < n; k++)
        if (k != other) return k;
    return -1;
}

BOOLEAN host_monitor_edid(UINT32 guest_mon, UINT8 out[256], UINTN *len, char *name, UINTN name_cap)
{
    static hcand_t o[MAXC];
    int n = enum_outputs(o, MAXC);
    int k = pick(o, n, guest_mon);
    if (name_cap) name[0] = 0;
    if (k < 0) return FALSE;
    memcpy(out, o[k].edid, o[k].len);
    if (len) *len = o[k].len;
    if (name_cap) snprintf(name, name_cap, "%s", o[k].c.name[0] ? o[k].c.name : o[k].c.conn);
    return TRUE;
}
