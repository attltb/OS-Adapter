/*
 * guest/disk/disk_pool.c — `<image>.osaw`: the write history of a pool hard disk image
 * (§pool-gen · DESIGN-INSTALL-LAYOUT.md §스냅샷 가드).  See disk_pool.h.
 */
#include "guest/disk/disk_pool.h"
#include "guest/disk/topology.h"
#include "tools/serial.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define OSAW_HIST   16
#define OSAW_WHO    40          /* machine id (uuid) or "external" */
#define OSAW_NAME   48

typedef struct {
    UINT32 from, to;            /* generations this writer made (consecutive runs merge) */
    char   who[OSAW_WHO];
    char   name[OSAW_NAME];
    UINT64 when;                /* unix time of the latest of them */
} osaw_w_t;

typedef struct {
    BOOLEAN  used;
    BOOLEAN  fresh;             /* sidecar made this run — no history to judge by */
    char     img[600], side[608];
    UINT32   disk_id, gen;
    UINT64   size;
    INT64    mt_s, mt_ns;
    char     open_by[OSAW_WHO + OSAW_NAME + 2];
    osaw_w_t w[OSAW_HIST];
    int      nw;
} osaw_t;

static osaw_t           g_slot[DISK_POOL_SLOTS];
static pthread_mutex_t  g_mtx = PTHREAD_MUTEX_INITIALIZER;
static char             g_id[OSAW_WHO] = "", g_name[OSAW_NAME] = "";
static BOOLEAN          g_atexit;

void disk_pool_set_identity(const char *id, const char *name)
{
    snprintf(g_id, sizeof g_id, "%s", id && id[0] ? id : "");
    snprintf(g_name, sizeof g_name, "%s", name && name[0] ? name : "");
}
const char *disk_pool_machine_id(void) { return g_id; }

/* ---- sidecar file -------------------------------------------------------------- */

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

/* FALSE = no sidecar (or unreadable). */
static BOOLEAN osaw_read(osaw_t *o)
{
    FILE *f = fopen(o->side, "rb");
    if (!f) return FALSE;
    char line[256];
    o->nw = 0;
    o->open_by[0] = 0;
    while (fgets(line, sizeof line, f)) {
        trim(line);
        char *v = strchr(line, '=');
        if (line[0] == ';' || !v) continue;
        *v = 0;
        char *k = line;
        trim(k);
        for (v++; *v == ' '; v++) ;
        if      (!strcmp(k, "disk_id")) o->disk_id = (UINT32)strtoul(v, NULL, 16);
        else if (!strcmp(k, "gen"))     o->gen = (UINT32)strtoul(v, NULL, 10);
        else if (!strcmp(k, "size"))    o->size = strtoull(v, NULL, 10);
        else if (!strcmp(k, "mtime"))   { char *d; o->mt_s = strtoll(v, &d, 10); o->mt_ns = *d == '.' ? strtoll(d + 1, NULL, 10) : 0; }
        else if (!strcmp(k, "open_by")) snprintf(o->open_by, sizeof o->open_by, "%s", v);
        else if (!strcmp(k, "w") && o->nw < OSAW_HIST) {
            osaw_w_t *w = &o->w[o->nw];
            char who[OSAW_WHO] = "";
            unsigned long long when = 0;
            int pos = 0;
            if (sscanf(v, "%u %u %39s %llu %n", &w->from, &w->to, who, &when, &pos) >= 4) {
                snprintf(w->who, sizeof w->who, "%s", who);
                snprintf(w->name, sizeof w->name, "%s", pos ? v + pos : "");
                w->when = when;
                o->nw++;
            }
        }
    }
    fclose(f);
    return o->disk_id != 0;
}

static void osaw_write(const osaw_t *o)
{
    char tmp[sizeof o->side + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", o->side);
    FILE *f = fopen(tmp, "wb");
    if (!f) { serial_printf("[pool-gen] ★cannot write %a (%a)\n", o->side, strerror(errno)); return; }
    const char *b = strrchr(o->img, '/');
    fprintf(f, "; %s.osaw - OS Adapter: who wrote this disk image, generation by generation.\n"
               "; A snapshot is not restored over generations another machine (or another program)\n"
               "; wrote after it was saved.  Do not edit.\n\n", b ? b + 1 : o->img);
    fprintf(f, "disk_id = %08x\ngen = %u\nsize = %llu\nmtime = %lld.%09lld\nopen_by = %s\n",
            (unsigned)o->disk_id, (unsigned)o->gen, (unsigned long long)o->size,
            (long long)o->mt_s, (long long)o->mt_ns, o->open_by);
    for (int i = 0; i < o->nw; i++)
        fprintf(f, "w = %u %u %s %llu %s\n", (unsigned)o->w[i].from, (unsigned)o->w[i].to,
                o->w[i].who, (unsigned long long)o->w[i].when, o->w[i].name);
    BOOLEAN ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, o->side)) {
        serial_printf("[pool-gen] ★cannot write %a\n", o->side);
        unlink(tmp);
    }
}

/* One more generation, written by `who` (merged into the last entry when it is the same
 * writer's run of generations). */
static void osaw_bump(osaw_t *o, const char *who, const char *name)
{
    o->gen++;
    osaw_w_t *l = o->nw ? &o->w[o->nw - 1] : NULL;
    if (l && !strcmp(l->who, who) && l->to + 1 == o->gen) {
        l->to = o->gen;
        l->when = (UINT64)time(NULL);
        snprintf(l->name, sizeof l->name, "%s", name);
        return;
    }
    if (o->nw == OSAW_HIST) { memmove(&o->w[0], &o->w[1], sizeof o->w[0] * (OSAW_HIST - 1)); o->nw--; }
    osaw_w_t *w = &o->w[o->nw++];
    w->from = w->to = o->gen;
    w->when = (UINT64)time(NULL);
    snprintf(w->who, sizeof w->who, "%s", who);
    snprintf(w->name, sizeof w->name, "%s", name);
}

static BOOLEAN stat_img(const char *img, UINT64 *size, INT64 *s, INT64 *ns)
{
    struct stat st;
    if (stat(img, &st)) return FALSE;
    *size = (UINT64)st.st_size;
#ifdef _WIN32
    *s  = (INT64)st.st_mtime;                      /* (the ucrt's stat has whole seconds) */
    *ns = 0;
#else
    *s  = (INT64)st.st_mtim.tv_sec;
    *ns = (INT64)st.st_mtim.tv_nsec;
#endif
    return TRUE;
}

static UINT32 random_id(void)
{
    UINT32 v = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { if (read(fd, &v, sizeof v) != (ssize_t)sizeof v) v = 0; close(fd); }
    if (!v) v = (UINT32)time(NULL) ^ ((UINT32)getpid() << 16) ^ 0x9E3779B9u;
    return v ? v : 1;
}

/* ---- attach / write / close ------------------------------------------------------- */

static void on_first_write(void *ctx)
{
    osaw_t *o = ctx;
    pthread_mutex_lock(&g_mtx);
    if (o->used) {
        osaw_bump(o, g_id[0] ? g_id : "unknown", g_name);
        osaw_write(o);
        serial_printf("[pool-gen] %a: first write this run -> gen %u\n", o->img, (UINT64)o->gen);
    }
    pthread_mutex_unlock(&g_mtx);
}

static void close_all_atexit(void) { disk_pool_close_all(); }

void disk_pool_attach(UINTN topo_idx, const char *path, host_disk_t *hd)
{
    if (topo_idx >= DISK_POOL_SLOTS || !path || access(path, W_OK)) return;   /* read-only: nothing to track */
    pthread_mutex_lock(&g_mtx);
    osaw_t *o = &g_slot[topo_idx];
    if (o->used && !strcmp(o->img, path)) { pthread_mutex_unlock(&g_mtx); return; }   /* disk_reload */
    memset(o, 0, sizeof *o);
    snprintf(o->img, sizeof o->img, "%s", path);
    snprintf(o->side, sizeof o->side, "%s.osaw", path);
    UINT64 sz = 0; INT64 s = 0, ns = 0;
    BOOLEAN have = stat_img(path, &sz, &s, &ns);
    if (!osaw_read(o)) {
        memset(o->w, 0, sizeof o->w);
        o->nw = 0; o->gen = 0;
        o->disk_id = random_id();
        o->fresh = TRUE;
        serial_printf("[pool-gen] %a: new history (disk id %08x)\n", path, (UINT64)o->disk_id);
    } else if (!o->open_by[0] && have && (sz != o->size || s != o->mt_s || ns != o->mt_ns)) {
        /* Closed cleanly last time, and changed since: another program wrote it. */
        osaw_bump(o, "external", "outside OS Adapter");
        serial_printf("[pool-gen] ★%a: changed outside the app since its last close -> gen %u (external)\n",
                      path, (UINT64)o->gen);
    } else if (o->open_by[0]) {
        /* Not closed cleanly (crash · kill) — its writes already took their generation. */
        serial_printf("[pool-gen] %a: last run did not close it (%a) — its writes are already counted\n",
                      path, o->open_by);
    }
    if (have) { o->size = sz; o->mt_s = s; o->mt_ns = ns; }
    snprintf(o->open_by, sizeof o->open_by, "%s %s", g_id[0] ? g_id : "unknown", g_name);
    o->used = TRUE;
    osaw_write(o);
    serial_printf("[pool-gen] hdd.%d %a: disk id %08x gen %u\n", (INT64)topo_idx, path,
                  (UINT64)o->disk_id, (UINT64)o->gen);
    host_blockdev_on_first_write(hd, on_first_write, o);
    if (!g_atexit) { g_atexit = TRUE; atexit(close_all_atexit); }
    pthread_mutex_unlock(&g_mtx);
}

static void close_slot(osaw_t *o)
{
    if (!o->used) return;
    stat_img(o->img, &o->size, &o->mt_s, &o->mt_ns);
    o->open_by[0] = 0;
    osaw_write(o);
    o->used = FALSE;
}

/* §usb-live — one image let go while we run (its writes are drained by the caller). */
void disk_pool_close_slot(UINTN idx)
{
    if (idx >= DISK_POOL_SLOTS) return;
    pthread_mutex_lock(&g_mtx);
    close_slot(&g_slot[idx]);
    pthread_mutex_unlock(&g_mtx);
}

void disk_pool_close_all(void)
{
    { extern void disk_io_drain(void), usb_msc_drain(void); disk_io_drain(); usb_msc_drain(); }   /* the queued writes first: mtime is final */
    pthread_mutex_lock(&g_mtx);
    for (int i = 0; i < DISK_POOL_SLOTS; i++) close_slot(&g_slot[i]);
    pthread_mutex_unlock(&g_mtx);
}

/* ---- snapshots --------------------------------------------------------------------- */

BOOLEAN disk_pool_slot_gen(UINTN topo_idx, UINT32 *disk_id, UINT32 *gen)
{
    *disk_id = 0; *gen = 0;
    if (topo_idx >= DISK_POOL_SLOTS) return FALSE;
    pthread_mutex_lock(&g_mtx);
    const osaw_t *o = &g_slot[topo_idx];
    BOOLEAN ok = o->used;
    if (ok) { *disk_id = o->disk_id; *gen = o->gen; }
    pthread_mutex_unlock(&g_mtx);
    return ok;
}

static void when_text(UINT64 t, char *out, UINTN cap)
{
    time_t tt = (time_t)t;
    struct tm tm;
    if (!t || !localtime_r(&tt, &tm)) { snprintf(out, cap, "?"); return; }
    strftime(out, cap, "%Y-%m-%d %H:%M", &tm);
}

BOOLEAN disk_pool_check(UINTN topo_idx, UINT32 disk_id, UINT32 gen, char *why, UINTN cap)
{
    if (why && cap) why[0] = 0;
    if (topo_idx >= DISK_POOL_SLOTS || !disk_id) return FALSE;     /* the snapshot did not record it */
    pthread_mutex_lock(&g_mtx);
    const osaw_t *o = &g_slot[topo_idx];
    BOOLEAN refuse = FALSE;
    const char *b = o->used ? strrchr(o->img, '/') : NULL;
    const char *nm = b ? b + 1 : o->img;
    if (!o->used || o->fresh) {
        /* No history for this image (not a tracked image now · a copy · a harness run
         * copy made fresh) — nothing to judge by. */
    } else if (o->disk_id != disk_id) {
        refuse = TRUE;
        snprintf(why, cap, "%s is not the disk this snapshot was saved with (it was replaced, or is "
                 "a copy).", nm);
    } else if (o->gen > gen) {
        const osaw_w_t *bad = NULL;
        BOOLEAN lost = o->nw == 0 || o->w[0].from > gen + 1;       /* history no longer reaches back */
        for (int i = 0; i < o->nw; i++)
            if (o->w[i].to > gen && strcmp(o->w[i].who, g_id)) bad = &o->w[i];
        if (bad) {
            char t[32];
            when_text(bad->when, t, sizeof t);
            refuse = TRUE;
            if (!strcmp(bad->who, "external"))
                snprintf(why, cap, "%s was changed outside OS Adapter (%s) after this snapshot was "
                         "saved.", nm, t);
            else
                snprintf(why, cap, "%s was written by the machine \"%s\" (%s) after this snapshot was "
                         "saved.", nm, bad->name[0] ? bad->name : bad->who, t);
        } else if (lost) {
            refuse = TRUE;
            snprintf(why, cap, "%s has been written many times since this snapshot was saved; who "
                     "wrote it is no longer known.", nm);
        }
    }
    pthread_mutex_unlock(&g_mtx);
    return refuse;
}

void disk_pool_holder(const char *path, char *out, UINTN cap)
{
    out[0] = 0;
    osaw_t o;
    memset(&o, 0, sizeof o);
    snprintf(o.side, sizeof o.side, "%s.osaw", path);
    if (!osaw_read(&o) || !o.open_by[0]) return;
    const char *sp = strchr(o.open_by, ' ');                     /* "<id> <name>" */
    snprintf(out, cap, "%s", sp && sp[1] ? sp + 1 : o.open_by);
}
