/* ui/media_place.c — where the list of CD and floppy images opens (media_place.h). */
#include "ui/media_place.h"
#include "fs/volume.h"
#include "tools/serial.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define PATH_NCMP strncasecmp                              /* drive letters and names come in either case */
#else
#define PATH_NCMP strncmp
#endif

static char g_last[600];
static BOOLEAN g_read;

static size_t slashes(char *p)                             /* «D:\a\» → «D:/a» · its length */
{
    for (char *c = p; *c; c++) if (*c == '\\') *c = '/';
    size_t n = strlen(p);
    while (n && p[n - 1] == '/') p[--n] = 0;
    return n;
}

static BOOLEAN file_of(char *p, size_t cap)
{
    const char *i = getenv("OSA_INSTALL");
    if (!i || !*i) return FALSE;
    snprintf(p, cap, "%s/manager/last-media.txt", i);
    return TRUE;
}

static const char *last(void)
{
    char p[1100];
    if (g_read) return g_last;
    g_read = TRUE;
    FILE *f = file_of(p, sizeof p) ? fopen(p, "r") : NULL;
    if (!f) return g_last;
    if (!fgets(g_last, sizeof g_last, f)) g_last[0] = 0;
    g_last[strcspn(g_last, "\r\n")] = 0;
    fclose(f);
    return g_last;
}

/* The folder a reference names, if it is there now. */
static BOOLEAN host_of(const char *ref, char *out, UINTN cap)
{
    char t[600]; const char *path = NULL; fs_volume_t *v = NULL; struct stat st;
    snprintf(t, sizeof t, "%s", ref);                      /* (parsing cuts it up) */
    if (!t[0] || EFI_ERROR(fs_volume_open_by_ref(t, &v, &path, FALSE))) return FALSE;
    const char *r = fs_volume_host_root(v);
    BOOLEAN ok = r && r[0] && path;
    if (ok) {
        snprintf(out, cap, "%s", r);
        const size_t n = slashes(out);
        snprintf(out + n, cap - n, "%s%s", path[0] == '/' ? "" : "/", path);
        ok = stat(out, &st) == 0 && S_ISDIR(st.st_mode);
    }
    fs_volume_close(v);
    return ok;
}

BOOLEAN media_place_ref_of(const char *real, char *out, UINTN cap, BOOLEAN *held)
{
    char root[4096]; struct stat st, rs;
    if (held) *held = FALSE;
    if (stat(real, &st) != 0) return FALSE;
    for (UINTN i = 0, n = fs_volume_visible_count(); i < n; i++) {
        UINTN idx; fs_volume_info_t in; fs_volume_t *v;
        if (EFI_ERROR(fs_volume_get_visible(i, &idx, &in)) || in.type == FS_TYPE_META || in.disabled) continue;
        if (EFI_ERROR(fs_volume_open(idx, &v))) continue;
        const char *r = fs_volume_host_root(v);
        const BOOLEAN hit = r && r[0] && realpath(r, root) && stat(root, &rs) == 0 && rs.st_dev == st.st_dev;
        fs_volume_close(v);
        if (!hit) continue;
        const size_t rl = slashes(root);                   /* «/» · «D:/» → "" · «D:» */
        if (PATH_NCMP(real, root, rl) || (real[rl] && real[rl] != '/')) continue;
        if (!EFI_ERROR(fs_volume_format_ref(idx, real[rl] ? real + rl : "/", out, cap))) return TRUE;
        serial_printf("[media] %a: on volume %u (%a), which has no GPT / MBR identity to name it by\n", real, (unsigned)idx, in.label);
        if (held) *held = TRUE;
        return FALSE;
    }
    return FALSE;
}

void media_place_picked(const char *ref)
{
    const char *cut = ref ? strrchr(ref, '/') : NULL;
    char dir[sizeof g_last], p[1100];
    if (!cut || (size_t)(cut - ref) + 2 > sizeof dir) return;
    snprintf(dir, sizeof dir, "%.*s", (int)(cut - ref + 1), ref);
    if (!strcmp(dir, last())) return;
    snprintf(g_last, sizeof g_last, "%s", dir);
    if (!file_of(p, sizeof p)) return;                     /* no install folder: for this run only */
    FILE *f = fopen(p, "w");
    if (!f) { serial_printf("[media] cannot write %a - remembered for this run only\n", p); return; }
    fprintf(f, "%s\n", dir);
    fclose(f);
}

BOOLEAN media_place_host(char *out, UINTN cap) { return host_of(last(), out, cap); }

BOOLEAN media_place_ref(char *out, UINTN cap, BOOLEAN or_own)
{
    char h[4096], real[4096];
    if (host_of(last(), h, sizeof h)) { snprintf(out, cap, "%s", last()); return TRUE; }
    const char *inst = getenv("OSA_INSTALL");
    if (!or_own || !inst || !*inst || !realpath(inst, real)) return FALSE;
    slashes(real);
    if (!media_place_ref_of(real[0] ? real : "/", out, cap, NULL)) return FALSE;
    const size_t n = strlen(out);
    if (n && out[n - 1] != '/' && n + 1 < cap) { out[n] = '/'; out[n + 1] = 0; }
    return TRUE;
}
