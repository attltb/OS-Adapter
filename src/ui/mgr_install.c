/* ui/mgr_install.c — see mgr_install.h. */
#define _GNU_SOURCE
#include "ui/mgr_install.h"
#include "tools/serial.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

mi_t mi;

static struct { pid_t pid; int fd; void *win; char line[2048]; size_t n; BOOLEAN done; } ch = { .fd = -1 };

static UINT64 now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (UINT64)t.tv_sec * 1000 + (UINT64)t.tv_nsec / 1000000; }

BOOLEAN mi_offered(void)
{
    const char *u = getenv("OSA_FROM_USB"), *ro = getenv("OSA_HOST_RO");
    return u && *u == '1' && !(ro && *ro);
}

static BOOLEAN spawn(mi_job_t job, char *const argv[])
{
#ifdef _WIN32
    if (mi.job != MI_IDLE || !argv[0] || !(ch.win = osa_win_job_start(argv))) return FALSE;
#else
    int p[2];
    if (mi.job != MI_IDLE || !argv[0] || pipe2(p, O_CLOEXEC)) return FALSE;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return FALSE; }
    if (pid == 0) { dup2(p[1], 1); execv(argv[0], argv); _exit(127); }
    close(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    ch.pid = pid; ch.fd = p[0];
#endif
    ch.n = 0; ch.done = FALSE;
    mi.job = job; mi.failed = mi.stopping = FALSE; mi.error[0] = mi.what[0] = 0;
    mi.done = mi.total = mi.ms = 0; mi.t0_ms = now_ms();
    return TRUE;
}

BOOLEAN mi_scan(const char *tool, const char *install)
{
    char *a[] = { (char *)tool, "bm-volumes", "--from", (char *)install, NULL };
    mi.nvol = 0; mi.cur = -1;
    return spawn(MI_VOLUMES, a);
}
BOOLEAN mi_list(const char *tool, const char *install)
{
    /* (the folder on the target is not mounted: only the kind of file system would matter, and FAT32 is refused below) */
    char *a[] = { (char *)tool, "import-list", "--from", (char *)install, "--dir", "/", NULL };
    mi.nmach = mi.nmedia = 0;
    return spawn(MI_MACHINES, a);
}
BOOLEAN mi_install(const char *tool, const char *install)
{
    char *a[8 + 2 * MI_MAX_MACH + 2 * MI_MAX_MEDIA]; int n = 0;
    if (mi.cur < 0 || mi.cur >= mi.nvol) return FALSE;
    a[n++] = (char *)tool; a[n++] = "bm-install"; a[n++] = "--from"; a[n++] = (char *)install; a[n++] = "--dev"; a[n++] = mi.vol[mi.cur].dev;
    for (int i = 0; i < mi.nmach; i++) if (mi.mach[i].pick) { a[n++] = "--machine"; a[n++] = mi.mach[i].name; }
    for (int i = 0; i < mi.nmedia; i++) if (mi.media[i].pick) { a[n++] = "--media"; a[n++] = mi.media[i].key; }
    a[n] = NULL;
    serial_printf("[mgr-install] onto %s (%s), %d machine(s) / media\n", mi.vol[mi.cur].dev, mi.vol[mi.cur].dest, (n - 6) / 2);
    return spawn(MI_INSTALLING, a);
}
BOOLEAN mi_move(const char *tool, const char *install)
{
    char *a[] = { (char *)tool, "bm-move", "--from", (char *)install, "--old", mi.vol[mi.old].dev, "--dev", mi.vol[mi.cur].dev, NULL };
    mi.old_dir[0] = mi.new_dir[0] = mi.note[0] = 0; mi.forgot = FALSE;
    return spawn(MI_INSTALLING, a);
}
BOOLEAN mi_forget(const char *tool, const char *install)
{
    char *a[] = { (char *)tool, "bm-forget", "--from", (char *)install, "--old", mi.vol[mi.old].dev, "--folder", mi.old_dir, NULL };
    return mi.old_dir[0] ? spawn(MI_FORGETTING, a) : FALSE;
}
BOOLEAN mi_pkg_list(const char *tool, const char *install, const char *file)
{
    char *a[] = { (char *)tool, "pkg-list", "--file", (char *)file, "--dir", (char *)install, NULL };
    mi.nmach = mi.nmedia = 0; mi.cur = -1;
    return spawn(MI_PKG_LIST, a);
}
static BOOLEAN pkg_run(const char *tool, const char *cmd, const char *dir_opt, const char *install, const char *file, mi_job_t job)
{
    char *a[8 + 2 * MI_MAX_MACH + 2 * MI_MAX_MEDIA]; int n = 0;
    a[n++] = (char *)tool; a[n++] = (char *)cmd; a[n++] = (char *)dir_opt; a[n++] = (char *)install; a[n++] = "--file"; a[n++] = (char *)file;
    for (int i = 0; i < mi.nmach; i++) if (mi.mach[i].pick) { a[n++] = "--machine"; a[n++] = mi.mach[i].name; }
    for (int i = 0; i < mi.nmedia; i++) if (mi.media[i].pick) { a[n++] = "--media"; a[n++] = mi.media[i].key; }
    a[n] = NULL;
    serial_printf("[mgr-install] %s %s, %d machine(s) / media\n", cmd, file, (n - 6) / 2);
    return n > 6 && spawn(job, a);
}
BOOLEAN mi_export(const char *tool, const char *install, const char *file) { return pkg_run(tool, "pkg-export", "--from", install, file, MI_EXPORTING); }
BOOLEAN mi_import(const char *tool, const char *install, const char *file) { return pkg_run(tool, "pkg-import", "--dir", install, file, MI_IMPORTING); }
BOOLEAN mi_pkg_clean(const char *tool, const char *install)
{
    char *a[] = { (char *)tool, "pkg-clean", "--dir", (char *)install, NULL };
    return spawn(MI_PKG_CLEAN, a);
}
void mi_cancel(void)
{
    if (mi.job == MI_IDLE || mi.stopping) return;
    mi.stopping = TRUE;
#ifdef _WIN32
    osa_win_job_stop(ch.win);
#else
    kill(ch.pid, SIGTERM);
#endif
}

static int fields(char *l, char **f, int cap)
{
    int n = 0;
    while (n < cap) { f[n++] = l; l = strchr(l, '\t'); if (!l) break; *l++ = 0; }
    return n;
}

#define SET(d, s) snprintf(d, sizeof d, "%.*s", (int)sizeof d - 1, s)
static void take(char *l)
{
    char *f[14];
    if (strncmp(l, "progress", 8)) serial_printf("[mgr-install] %s\n", l);
    int n = fields(l, f, 14);
    if (!strcmp(f[0], "volume") && n == 13 && mi.nvol < MI_MAX_VOLS) {
        mi_vol_t *v = &mi.vol[mi.nvol++];
        SET(v->dev, f[1]); SET(v->fs, f[2]); SET(v->label, f[3]); SET(v->disk, f[6]); SET(v->os, f[7]); SET(v->dest, f[8]); SET(v->why, f[10]);
        v->size = strtoull(f[4], NULL, 10); v->avail = strtoull(f[5], NULL, 10); v->installed = f[9][0] == '1';
        v->taken = f[11][0] == '1'; v->used = strtoull(f[12], NULL, 10);
    } else if (!strcmp(f[0], "machine") && n == 6 && mi.nmach < MI_MAX_MACH && strlen(f[1]) < sizeof mi.mach[0].name) {
        mi_mach_t *m = &mi.mach[mi.nmach++];
        memset(m, 0, sizeof *m);
        SET(m->name, f[1]); SET(m->why, f[3]); SET(m->note, f[4]);
        m->own = strtoull(f[2], NULL, 10);
        for (char *d = f[5]; *d && m->ndisks < MI_MAX_DISKS; ) {
            m->disk[m->ndisks] = (int)strtol(d, &d, 10);
            if (*d == ':') d++;
            m->disk_bytes[m->ndisks++] = strtoull(d, &d, 10);
            if (*d != ',') break;
            d++;
        }
        m->pick = !m->why[0] && !(mi.cur >= 0 && mi.vol[mi.cur].installed);      /* §ins-change: added by choice - a copy of one that is there gets another name */
    } else if (!strcmp(f[0], "media") && n == 6 && mi.nmedia < MI_MAX_MEDIA) {
        mi_media_t *m = &mi.media[mi.nmedia++];
        SET(m->key, f[1]);
        const BOOLEAN pool = !strncmp(m->key, "disks/", 6);
        const char *k = pool ? m->key + 6 : m->key;
        if (!strcmp(k, ".")) snprintf(m->name, sizeof m->name, "%s", pool ? "Images in the disk pool" : "Images outside folders");
        else {                                                       /* where the images lie; a long path by its end */
            const char *at = f[5];
            const size_t l = strlen(at);
            if (l > 38) for (at += l - 35; (*at & 0xC0) == 0x80; ) at++;
            snprintf(m->name, sizeof m->name, "%s%.40s%s", at != f[5] ? "..." : "", at, pool ? " (disk pool)" : "");
        }
        m->images = atoi(f[4]);
        m->bytes = strtoull(f[3], NULL, 10);
        m->pick = !(mi.cur >= 0 && mi.vol[mi.cur].installed);
    } else if (!strcmp(f[0], "progress") && n == 4) {
        mi.done = strtoull(f[1], NULL, 10); mi.total = strtoull(f[2], NULL, 10); SET(mi.what, f[3]);
    } else if (!strcmp(f[0], "moved") && n == 3) { SET(mi.old_dir, f[1]); SET(mi.new_dir, f[2]);
    } else if (!strcmp(f[0], "note") && n > 1) { SET(mi.note, f[1]);
    } else if (!strcmp(f[0], "error") && n > 1) SET(mi.error, f[1]);
    else if (!strcmp(f[0], "done")) ch.done = TRUE;
}

BOOLEAN mi_poll(void)
{
    if (mi.job == MI_IDLE) return FALSE;
    BOOLEAN any = FALSE;
    char b[1024];
    ssize_t r;
#ifdef _WIN32
    while ((r = osa_win_job_read(ch.win, b, sizeof b)) > 0)
#else
    while ((r = read(ch.fd, b, sizeof b)) > 0)
#endif
        for (ssize_t i = 0; i < r; i++) {
            if (b[i] == '\r') continue;
            if (b[i] == '\n') { ch.line[ch.n] = 0; if (ch.n) { take(ch.line); any = TRUE; } ch.n = 0; }
            else if (ch.n + 1 < sizeof ch.line) ch.line[ch.n++] = b[i];
        }
    const UINT64 t = now_ms() - mi.t0_ms;
    if (t / 1000 != mi.ms / 1000) any = TRUE;              /* the seconds on screen */
    mi.ms = t;
    if (r < 0) return any;                                 /* still running */
    int st = 0;
#ifdef _WIN32
    st = osa_win_job_end(ch.win); ch.win = NULL;
    const BOOLEAN bad = st != 0;
#else
    waitpid(ch.pid, &st, 0);
    close(ch.fd); ch.fd = -1;
    const BOOLEAN bad = !WIFEXITED(st) || WEXITSTATUS(st) != 0;
#endif
    mi.failed = bad || (mi.job != MI_VOLUMES && mi.job != MI_MACHINES && !ch.done);
    if (mi.failed && !mi.error[0]) snprintf(mi.error, sizeof mi.error, "the installer stopped (status %d)", st);
    serial_printf("[mgr-install] job %d ended after %u ms%s%s\n", (int)mi.job, (UINT32)mi.ms, mi.failed ? ": " : "", mi.failed ? mi.error : "");
    mi.job = MI_IDLE;
    return TRUE;
}

UINT64 mi_need(BOOLEAN media)
{
    UINT64 n = 0;
    for (int i = 0; media && i < mi.nmedia; i++) if (mi.media[i].pick) n += mi.media[i].bytes;
    for (int i = 0; i < mi.nmach; i++) {
        const mi_mach_t *m = &mi.mach[i];
        if (!m->pick) continue;
        n += m->own;
        for (int k = 0; k < m->ndisks; k++) {
            BOOLEAN counted = FALSE;
            for (int j = 0; j < i; j++)
                for (int q = 0; mi.mach[j].pick && q < mi.mach[j].ndisks; q++) counted |= mi.mach[j].disk[q] == m->disk[k];
            if (!counted) n += m->disk_bytes[k];
        }
    }
    return n;
}

void mi_size(UINT64 b, char *out, UINTN cap)
{
    if (b >= (1ull << 30)) snprintf(out, cap, "%.1f GB", (double)b / (double)(1ull << 30));
    else                   snprintf(out, cap, "%llu MB", (unsigned long long)((b + (1 << 20) - 1) >> 20));
}
