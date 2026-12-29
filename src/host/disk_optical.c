/*
 * host/disk_optical.c — this computer's own CD/DVD drives as a guest medium — §cd-live · §cd-pass
 * (docs/device/DESIGN-DEVICE-OPTIONS.md §1.4).
 *
 * Asking a real drive anything can take seconds (spin-up, a scratched disc), so nothing here may run on the vCPU but
 * apply, which only takes over what the thread has ready.  The thread looks once a second: the drives that are here (a USB
 * one may come and go), the disc in one of them, its table of contents.  The guest side (disk.c optical_poll) picks a
 * change up on a BSP timer and goes through the same media-change path as the Setup picker.
 *
 * The drive is spoken to in MMC commands (optical_dev.h): the OS's block path knows only one stretch of data sectors — no
 * audio, no sessions.  Of itself this file sends only read commands and the tray's (§cd-tray); what a guest's own command
 * does — burning a disc, a copy protection's questions — goes through host_optical_packet (§cd-pass).
 *
 * Which drives: the appliance and the box take them all (the box says KVM_HOST_OPTICAL=auto); a dev harness sets
 * KVM_HOST_DISKS, so it never touches the developer's drive.  KVM_HOST_OPTICAL=<path> names one (a plain file stands in
 * for a loaded drive).  With several, the first that has a disc; it is kept while the disc is in.
 */
#define _GNU_SOURCE
#include "tools/host_disk.h"
#include "tools/serial.h"
#include "host/disk_optical.h"
#include "guest/disk/mmc.h"            /* DVD_MIN_SECTORS */
#include "host/optical_dev.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SECTOR   2048u
#define FRAME    2352u
#define DATA_MAX 32u                    /* sectors a command: 64 KB */
#define RAW_MAX  24u                    /* frames a command: 55 KB — under a USB bridge's 120 KB with room to spare */
#define DRIVES   4
#define PKT_PIECE 0x10000u              /* 64 KB */

typedef struct { char path[280]; int fd; BOOLEAN file; BOOLEAN had; } drive_t;
static drive_t  g_drv[DRIVES];          /* the thread's */
static int      g_sel = -1;             /* whose disc is published */
static BOOLEAN  g_scan;

static pthread_mutex_t     g_mtx = PTHREAD_MUTEX_INITIALIZER;   /* g_pub · g_pub_fd · g_looked */
static pthread_cond_t      g_cv  = PTHREAD_COND_INITIALIZER;
static host_optical_disc_t g_pub;
static int                 g_pub_fd = -1;                       /* for the reader; apply takes it */
static BOOLEAN             g_pub_file, g_looked, g_pub_quiet;
static char                g_pub_path[280];
static UINT32              g_pub_gen, g_taken_gen;
static int                 g_tray;                              /* g_mtx: 1 = open it · 2 = close it */
static pthread_cond_t      g_tray_cv = PTHREAD_COND_INITIALIZER;
static char                g_refusal[112];                      /* g_mtx: why the tray stayed shut · */
static BOOLEAN             g_refused;                           /*   not said yet */
static host_tray_t         g_tray_state;                        /* what became of the last request */

static pthread_mutex_t     g_io = PTHREAD_MUTEX_INITIALIZER;    /* the adopted disc: one command at a time */
static int                 g_fd = -1;
static BOOLEAN             g_file;
static char                g_path[280];                         /* the adopted disc's drive */
static int                 g_wfd = -1;                          /* g_io — the same drive for the guest's own commands · */
static BOOLEAN             g_wexcl;                             /*   the desktop is kept off it (a disc is being written) */
static BOOLEAN             g_writer;                            /* the guest's drive is a writer: a blank disc is a disc */
static volatile time_t     g_hot;                               /* a guest's writing command was under way then, */
static volatile int        g_rest = 3;                          /*   this many seconds, at least, left alone after it */
static BOOLEAN             g_dirty;                             /*   and the disc has not been looked at since */
static host_optical_disc_t g_cur;
/* A read that met a bad sector: the good ones before it and where it stopped.  The caller then asks one sector at a time
 * (§cd-edc) and gets them from here — the drive tried for seconds already. */
static struct { UINT64 lba; UINT32 good; time_t at; BOOLEAN on; UINT8 d[DATA_MAX * SECTOR]; } g_bad;

/* ---- commands ---------------------------------------------------------- */

static UINT32 cmd_once(int fd, const UINT8 *cdb, UINT8 ncdb, void *buf, UINT32 len, int ms)
{
    return odev_cmd(fd, cdb, ncdb, len ? ODEV_IN : ODEV_NONE, buf, len, ms, NULL);
}

static UINT32 cmd(int fd, const UINT8 *cdb, UINT8 ncdb, void *buf, UINT32 len, int ms)
{
    UINT32 e = 0;
    for (int ua = 0, wait = 0; ; ) {
        e = cmd_once(fd, cdb, ncdb, buf, len, ms);
        if (e >> 8 == 6 && ++ua < 4) continue;                  /* unit attention: said once */
        if (e == 0x0204 && ++wait < 40) { usleep(200000); continue; }      /* becoming ready: it spins up */
        return e;
    }
}

static UINT32 be32(const UINT8 *p) { return (UINT32)p[0] << 24 | (UINT32)p[1] << 16 | (UINT32)p[2] << 8 | p[3]; }

static UINT32 read_data(int fd, UINT32 lba, UINT32 n, void *buf)
{
    const UINT8 c[10] = { 0x28, 0, (UINT8)(lba >> 24), (UINT8)(lba >> 16), (UINT8)(lba >> 8), (UINT8)lba, 0, (UINT8)(n >> 8), (UINT8)n, 0 };
    return cmd(fd, c, 10, buf, n * SECTOR, 20000);
}

/* ---- what disc is it (the thread) --------------------------------------- */

static UINT32 msf(const UINT8 *p) { const UINT32 f = (p[0] * 60u + p[1]) * 75u + p[2]; return f > 150u ? f - 150u : 0; }

/* The full TOC (format 2): the tracks, and where every session ends — what follows a session's lead-out until the next
 * one's first track cannot be read. */
static BOOLEAN toc_full(int fd, host_optical_disc_t *d)
{
    UINT8 b[4 + 11 * 128] = { 0 };
    const UINT8 c[10] = { 0x43, 0, 2, 0, 0, 0, 1, (UINT8)(sizeof b >> 8), (UINT8)sizeof b, 0 };
    if (cmd(fd, c, 10, b, sizeof b, 15000)) return FALSE;
    UINT32 len = ((UINT32)b[0] << 8 | b[1]) + 2, out[100] = { 0 };
    UINT8 ses[100] = { 0 };
    if (len > sizeof b) len = sizeof b;
    for (UINT32 o = 4; o + 11 <= len; o += 11) {
        const UINT8 *e = b + o;
        if (e[1] >> 4 != 1 || !e[0] || e[0] > 99) continue;
        if (e[3] >= 1 && e[3] <= 99 && d->ntracks < 99) {
            const UINT8 i = d->ntracks++;
            d->track[i].number = e[3]; d->track[i].adr_ctrl = e[1]; d->track[i].start = msf(e + 8);
            ses[i] = e[0];
        } else if (e[3] == 0xA2) {
            out[e[0]] = msf(e + 8);
            if (e[0] > d->sessions) d->sessions = e[0];
        }
    }
    if (!d->ntracks || !d->sessions || !out[d->sessions]) return FALSE;
    for (UINT8 i = 0; i < d->ntracks; i++) {
        const BOOLEAN last = i + 1 == d->ntracks || ses[i + 1] != ses[i];
        const UINT32 end = last ? out[ses[i]] : d->track[i + 1].start;
        if ((i && (d->track[i].start <= d->track[i - 1].start || ses[i] < ses[i - 1])) || end <= d->track[i].start) return FALSE;
        d->track[i].length = end - d->track[i].start;
        if (ses[i] == d->sessions && !d->last_session_track) d->last_session_track = d->track[i].number;
    }
    d->sectors = out[d->sessions];
    return d->last_session_track != 0;
}

/* The plain TOC (format 0): some old drives and bridges have only this. */
static BOOLEAN toc_plain(int fd, host_optical_disc_t *d)
{
    UINT8 b[4 + 8 * 100] = { 0 };
    const UINT8 c[10] = { 0x43, 0, 0, 0, 0, 0, 0, (UINT8)(sizeof b >> 8), (UINT8)sizeof b, 0 };
    if (cmd(fd, c, 10, b, sizeof b, 15000)) return FALSE;
    UINT32 len = ((UINT32)b[0] << 8 | b[1]) + 2;
    if (len > sizeof b) len = sizeof b;
    for (UINT32 o = 4; o + 8 <= len; o += 8) {
        const UINT32 at = be32(b + o + 4);
        if (d->ntracks) {
            if (at <= d->track[d->ntracks - 1].start) return FALSE;
            d->track[d->ntracks - 1].length = at - d->track[d->ntracks - 1].start;
        }
        if (b[o + 2] == 0xAA) { d->sectors = at; break; }
        if (d->ntracks == 99) return FALSE;
        d->track[d->ntracks].number = b[o + 2];
        d->track[d->ntracks].adr_ctrl = b[o + 1];
        d->track[d->ntracks++].start = at;
    }
    if (!d->ntracks || !d->sectors) return FALSE;
    UINT8 s[12] = { 0 };                                        /* format 1: the last session's first track */
    const UINT8 c1[10] = { 0x43, 0, 1, 0, 0, 0, 0, 0, sizeof s, 0 };
    d->sessions = 1;
    d->last_session_track = d->track[0].number;
    if (!cmd(fd, c1, 10, s, sizeof s, 15000) && s[3] > 1 && s[6]) { d->sessions = s[3]; d->last_session_track = s[6]; }
    return TRUE;
}

static void toc_none(host_optical_disc_t *d) { memset(d, 0, sizeof *d); d->sessions = 1; d->last_session_track = 1; }

static void look_at_disc(int fd, host_optical_disc_t *d)
{
    UINT8 b[SECTOR] = { 0 };
    toc_none(d);
    const UINT8 gc[10] = { 0x46, 2, 0, 0, 0, 0, 0, 0, 8, 0 };   /* the current profile; ≥ 10h = a DVD and later */
    const UINT32 e = cmd(fd, gc, 10, b, 8, 15000);
    const UINT32 profile = e ? 0 : (UINT32)b[6] << 8 | b[7];
    d->needs = profile >= 0x10 && profile != 0xFFFF ? CD_TYPE_DVD : CD_TYPE_CD;
    if (profile == 0x0A || (profile >= 0x12 && profile <= 0x14) || profile == 0x1A) d->needs = CD_TYPE_WRITER;      /* rewritable: CD-RW · DVD-RAM · DVD-RW · DVD+RW */
    else if (profile == 0x09 || profile == 0x11 || profile == 0x1B) {                                               /* CD-R · DVD-R · DVD+R: until it is closed */
        const UINT8 di[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
        if (!cmd(fd, di, 10, b, 34, 15000) && (b[2] & 3) < 2) d->needs = CD_TYPE_WRITER;
    }
    if (profile < 0x10 || profile == 0xFFFF) {
        d->sessions = d->last_session_track = 0;
        if (!toc_full(fd, d)) {
            toc_none(d);
            d->sessions = d->last_session_track = 0;
            if (!toc_plain(fd, d)) toc_none(d);
        }
        d->raw = d->sectors != 0;
    }
    if (!d->sectors) {
        const UINT8 rc[10] = { 0x25 };
        if (cmd(fd, rc, 10, b, 8, 15000) || be32(b + 4) != SECTOR || !be32(b) || be32(b) == 0xFFFFFFFFu) {
            /* nothing to read on it: can it be written? (READ DISC INFORMATION: empty · incomplete) */
            const UINT8 di[10] = { 0x51, 0, 0, 0, 0, 0, 0, 0, 34, 0 };
            memset(b, 0, 34);
            d->blank = !cmd(fd, di, 10, b, 34, 15000) && ((b[2] & 3) < 2 || (b[2] & 0x10));
            if (d->blank) d->needs = CD_TYPE_WRITER;
            snprintf(d->label, sizeof d->label, "Blank Disc");
            return;
        }
        d->sectors = be32(b) + 1;
    }
    UINT32 at = 0;
    BOOLEAN data = !d->ntracks;
    for (UINT8 i = 0; i < d->ntracks; i++)
        if ((d->track[i].adr_ctrl & 4) && (!data || d->track[i].number == d->last_session_track)) { data = TRUE; at = d->track[i].start; }
    snprintf(d->label, sizeof d->label, "%s", data ? "Disc" : "Audio CD");
    if (data && !read_data(fd, at + 16, 1, b) && !memcmp(b + 1, "CD001", 5)) {
        char l[33] = "";
        memcpy(l, b + 40, 32);
        for (int i = 31; i >= 0 && (l[i] == ' ' || !l[i]); i--) l[i] = 0;
        BOOLEAN ok = l[0] != 0;
        int us = 0;                                             /* a Korean name is all underscores here */
        for (const char *p = l; *p; p++) { ok &= *p >= ' ' && *p <= '~'; us += *p == '_'; }
        ok &= us * 2 <= (int)strlen(l);
        if (ok) snprintf(d->label, sizeof d->label, "%s", l);
    }
}

/* ---- the thread --------------------------------------------------------- */

static void drives_find(void)
{
    for (int i = 0; i < DRIVES; i++) {                          /* gone: pulled out, or a guest's USB port took it whole */
        if (g_drv[i].fd < 0 || g_drv[i].file || odev_here(g_drv[i].fd)) continue;
        serial_printf("[optical] %a is gone\n", g_drv[i].path);
        odev_close(g_drv[i].fd);
        g_drv[i].fd = -1;
    }
    static char dev[8][280];
    const int n = g_scan ? odev_scan(dev, 8) : 0;
    for (int k = 0; k < n; k++) {
        int to = -1;
        for (int i = 0; i < DRIVES; i++) {
            if (g_drv[i].fd < 0) { if (to == -1) to = i; }
            else if (!strcmp(g_drv[i].path, dev[k])) to = -2;
        }
        if (to < 0) continue;
        const int fd = odev_open(dev[k], ODEV_READ);
        if (fd < 0) continue;
        memset(&g_drv[to], 0, sizeof g_drv[to]);
        g_drv[to].fd = fd;
        snprintf(g_drv[to].path, sizeof g_drv[to].path, "%s", dev[k]);
        (void)odev_changed(fd);
        serial_printf("[optical] drive %a\n", dev[k]);
    }
}

static BOOLEAN has_disc(const drive_t *v)
{
    return v->fd >= 0 && (v->file || odev_has_disc(v->fd));
}

static void hclose(int fd, BOOLEAN file) { if (fd >= 0) { if (file) close(fd); else odev_close(fd); } }
static int hopen(const char *path, BOOLEAN file)
{
    return file ? open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC) : odev_open(path, ODEV_READ);
}

/* quiet: the same disc, only written to — nothing for the user, no «disc changed» for the guest (it did that itself) */
static void publish(const drive_t *v, const host_optical_disc_t *d, BOOLEAN quiet)
{
    const int fd = v ? hopen(v->path, v->file) : -1;
    pthread_mutex_lock(&g_mtx);
    hclose(g_pub_fd, g_pub_file);                               /* nobody came for it */
    g_pub = *d;
    g_pub_fd = fd;
    g_pub_file = v && v->file;
    g_pub_quiet = quiet;
    snprintf(g_pub_path, sizeof g_pub_path, "%s", v ? v->path : "");
    if (fd < 0) { g_pub.sectors = 0; g_pub.blank = FALSE; }
    __atomic_add_fetch(&g_pub_gen, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mtx);
    if (g_pub.sectors || g_pub.blank)
        serial_printf("[optical] %a: «%a» · %u sectors · %u tracks · %u sessions (last from track %u)\n", v->path, d->label,
                      (UINT64)d->sectors, (UINT64)d->ntracks, (UINT64)d->sessions, (UINT64)d->last_session_track);
    else serial_print("[optical] no disc\n");
}

void host_optical_tray(BOOLEAN open)
{
    pthread_mutex_lock(&g_mtx);
    g_tray = open ? 1 : 2;
    __atomic_store_n(&g_tray_state, HOST_TRAY_BUSY, __ATOMIC_RELEASE);
    pthread_cond_signal(&g_tray_cv);
    pthread_mutex_unlock(&g_mtx);
}

host_tray_t host_optical_tray_state(void) { return __atomic_load_n(&g_tray_state, __ATOMIC_ACQUIRE); }

/* A second passes, or the guest wants the tray moved: 0 · 1 · 2 as g_tray. */
static int pause_or_tray(void)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 1;
    pthread_mutex_lock(&g_mtx);
    while (!g_tray && pthread_cond_timedwait(&g_tray_cv, &g_mtx, &until) == 0) { }
    const int t = g_tray;
    g_tray = 0;
    pthread_mutex_unlock(&g_mtx);
    return t;
}

/* One line for the user: why the tray stayed shut (the guest was told «done» long ago). */
static void tray_refused(const char *why)
{
    pthread_mutex_lock(&g_mtx);
    snprintf(g_refusal, sizeof g_refusal, "%s", why);
    g_refused = TRUE;
    pthread_mutex_unlock(&g_mtx);
}

/* g_io held: the guest's own handles on the drive are closed. */
static void wfd_drop(void) { odev_close(g_wfd); g_wfd = -1; g_wexcl = FALSE; }

/* The drive whose disc the guest has; with none in, the one it had last.
 * On a desktop the drive is not ours alone: udev locks the door when a disc goes in (cdrom_id --lock-media: 05/53 to an eject)
 * and the desktop mounts it.  So as its file manager does: unmount, unlock, open.  Refused = nothing changes for the guest —
 * no disc «taken in anew», which opened Explorer in XP (2026-12-28 user) — its command fails, and the user is told why. */
static BOOLEAN tray_move(BOOLEAN open_it)
{
    static int last;
    const char *no = getenv("HOST_TRAY");                       /* 0 = never move it, «done» all the same: nobody is there to push it back in */
    if (no && no[0] == '0') {
        serial_printf("[optical] tray %a: left as it is (HOST_TRAY=0)\n", open_it ? "open" : "close");
        return TRUE;
    }
    int i = g_sel >= 0 ? g_sel : last;
    for (int k = 0; k < DRIVES && g_drv[i].fd < 0; k++) i = k;
    drive_t *v = &g_drv[i];
    if (v->fd < 0) return TRUE;
    last = i;
    if (v->file) {                                              /* a plain file stands in for a disc: it is out for good */
        if (open_it) { close(v->fd); v->fd = -1; }
        return TRUE;
    }
    static const char busy[] = "The disc is in use on this computer: the drive stays closed";
    int rw = -1;
    if (open_it) {
        char who[24], msg[sizeof g_refusal];
        pthread_mutex_lock(&g_io);
        wfd_drop();
        pthread_mutex_unlock(&g_io);
        if (!odev_release(v->path, who, sizeof who)) {
            snprintf(msg, sizeof msg, "%s has the disc open on this computer: close it there, then eject", who);
            tray_refused(who[0] ? msg : busy);
            return FALSE;
        }
        /* unlocking wants the drive open for writing, from an ordinary user; O_EXCL: nobody burns or mounts it meanwhile */
        rw = odev_open(v->path, ODEV_WRITE_EXCL);
        if (rw < 0 && errno == EBUSY) {
            serial_printf("[optical] %a: another program has the drive\n", v->path);
            tray_refused(busy);
            return FALSE;
        }
        const UINT8 allow[6] = { 0x1E, 0, 0, 0, 0, 0 };
        (void)cmd_once(rw >= 0 ? rw : v->fd, allow, 6, NULL, 0, 5000);
    }
    const UINT8 c[6] = { 0x1B, 0, 0, 0, open_it ? 2 : 3, 0 };
    UINT32 e = cmd(rw >= 0 ? rw : v->fd, c, 6, NULL, 0, 20000);
    odev_close(rw);
    if (e) {
        /* The kernel keeps that command from an ordinary user, or refuses it itself.  Its own eject wants the drive open once
         * only: the reader waits with its file closed, and has it back if the disc stays. */
        pthread_mutex_lock(&g_io);
        const BOOLEAN held = g_fd >= 0 && !g_file;
        char why[80] = "";
        if (held) { odev_close(g_fd); g_fd = -1; }
        const int r = odev_eject(v->fd, open_it, why, sizeof why);
        if (r && held) g_fd = odev_open(v->path, ODEV_READ);
        pthread_mutex_unlock(&g_io);
        if (r == 0) e = 0;
        else {
            serial_printf("[optical] %a: the tray does not %a: sense %x · %a\n", v->path, open_it ? "open" : "close",
                          (UINT64)e, why);
            if (open_it) tray_refused("The drive did not open: press the button on it");
        }
    }
    if (!e) serial_printf("[optical] %a: tray %a (the guest)\n", v->path, open_it ? "opened" : "closed");
    return e == 0;
}

static void *follow_thread(void *arg)
{
    (void)arg;
    for (int tray = 0; ; tray = pause_or_tray()) {
        const BOOLEAN was_in = g_sel >= 0;
        if (tray) __atomic_store_n(&g_tray_state, tray_move(tray == 1) ? HOST_TRAY_DONE : HOST_TRAY_REFUSED, __ATOMIC_RELEASE);
        static host_optical_disc_t d;
        drives_find();
        /* §cd-pass — while the guest writes, the drive is not asked anything; afterwards, once: what is on the disc now? */
        if (g_sel >= 0 && !tray && (host_optical_packet_busy() || time(NULL) - g_hot < g_rest)) continue;
        if (g_sel >= 0 && !tray && (g_dirty || g_wexcl)) {      /* being erased, or closing a session, on its own: 02/04 */
            const UINT8 tur[6] = { 0 };
            if (cmd_once(g_drv[g_sel].fd, tur, 6, NULL, 0, 10000) == 0x0204) { g_hot = time(NULL); continue; }
        }
        if (g_dirty && g_sel >= 0 && has_disc(&g_drv[g_sel])) {
            g_dirty = FALSE;
            (void)odev_changed(g_drv[g_sel].fd);
            look_at_disc(g_drv[g_sel].fd, &d);
            publish(&g_drv[g_sel], &d, TRUE);
        }
        if (g_wexcl && time(NULL) - g_hot > 30) {               /* done, it seems: the desktop may have its drive back */
            pthread_mutex_lock(&g_io);
            wfd_drop();
            pthread_mutex_unlock(&g_io);
        }
        BOOLEAN same = g_sel >= 0 && has_disc(&g_drv[g_sel]);
        if (same && !g_drv[g_sel].file && odev_changed(g_drv[g_sel].fd)) same = FALSE;
        if (!same) {
            const BOOLEAN had = was_in;
            g_sel = -1;
            for (int i = 0; i < DRIVES && g_sel < 0; i++) {
                drive_t *v = &g_drv[i];
                if (!has_disc(v)) { v->had = FALSE; continue; }
                if (v->file) {
                    struct stat st;
                    toc_none(&d);
                    d.sectors = fstat(v->fd, &st) == 0 ? (UINT32)(st.st_size / SECTOR) : 0;
                    d.needs = d.sectors >= DVD_MIN_SECTORS ? CD_TYPE_DVD : CD_TYPE_CD;
                    snprintf(d.label, sizeof d.label, "Disc");
                } else {
                    if (v->had) {                               /* a blank disc, looked at already — unless it was changed */
                        if (!odev_changed(v->fd)) continue;
                    } else (void)odev_changed(v->fd);
                    look_at_disc(v->fd, &d);
                    if (d.blank && !g_writer) {
                        d.blank = FALSE;
                        tray_refused("A blank disc: to write it, make a CD drive a CD/DVD Writer in Setup");
                    }
                }
                v->had = d.sectors == 0 && !d.blank;
                if (!v->had) g_sel = i;
            }
            if (g_sel >= 0) { g_dirty = FALSE; publish(&g_drv[g_sel], &d, FALSE); }
            else if (had) { toc_none(&d); publish(NULL, &d, FALSE); }
        }
        if (!g_looked) {
            pthread_mutex_lock(&g_mtx);
            g_looked = TRUE;
            pthread_cond_broadcast(&g_cv);
            pthread_mutex_unlock(&g_mtx);
        }
    }
    return NULL;
}

void host_optical_start(BOOLEAN writer)
{
    static BOOLEAN started;
    const char *env = getenv("KVM_HOST_OPTICAL");
    if (started) return;
    g_writer = writer;
    g_scan = env && *env ? !strcmp(env, "auto") : getenv("KVM_HOST_DISKS") == NULL;
    for (int i = 0; i < DRIVES; i++) g_drv[i].fd = -1;
    if (!g_scan) {
        if (!env || !*env) return;
        struct stat st;
        snprintf(g_drv[0].path, sizeof g_drv[0].path, "%s", env);
        g_drv[0].file = stat(env, &st) == 0 && S_ISREG(st.st_mode);
        g_drv[0].fd = hopen(env, g_drv[0].file);
        if (g_drv[0].fd < 0) { serial_printf("[optical] %a: %a\n", env, strerror(errno)); return; }
    }
    pthread_t t;
    if (pthread_create(&t, NULL, follow_thread, NULL) != 0) return;
    pthread_detach(t);
    started = TRUE;
    /* A disc that is in when the machine starts may be what it boots from.  No drive: the answer is there at once.  One that
     * must spin up first comes in later, like one put in then. */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    pthread_mutex_lock(&g_mtx);
    while (!g_looked && pthread_cond_timedwait(&g_cv, &g_mtx, &until) == 0) { }
    pthread_mutex_unlock(&g_mtx);
}

/* ---- the guest side ------------------------------------------------------ */

BOOLEAN host_optical_can_packet(void) { return g_fd >= 0 && !g_file; }

BOOLEAN host_optical_take_change(void)
{
    const UINT32 gen = __atomic_load_n(&g_pub_gen, __ATOMIC_ACQUIRE);
    if (gen == g_taken_gen) return FALSE;
    g_taken_gen = gen;
    return TRUE;
}

BOOLEAN host_optical_take_refusal(char *out, UINT32 cap)
{
    if (!__atomic_load_n(&g_refused, __ATOMIC_ACQUIRE)) return FALSE;
    pthread_mutex_lock(&g_mtx);
    snprintf(out, cap, "%s", g_refusal);
    g_refused = FALSE;
    pthread_mutex_unlock(&g_mtx);
    return TRUE;
}

BOOLEAN host_optical_present(void) { return __atomic_load_n(&g_pub.sectors, __ATOMIC_RELAXED) || __atomic_load_n(&g_pub.blank, __ATOMIC_RELAXED); }

cd_type_t host_optical_needs(void) { return (cd_type_t)__atomic_load_n(&g_pub.needs, __ATOMIC_RELAXED); }
BOOLEAN   host_optical_blank(void) { return __atomic_load_n(&g_pub.blank, __ATOMIC_RELAXED); }

BOOLEAN host_optical_same_disc(void) { return __atomic_load_n(&g_pub_quiet, __ATOMIC_ACQUIRE); }

void host_optical_apply(host_optical_disc_t *out)
{
    pthread_mutex_lock(&g_io);
    pthread_mutex_lock(&g_mtx);
    const BOOLEAN quiet = g_pub_quiet;
    *out = g_cur = g_pub;
    if (g_pub_fd >= 0 || !(g_pub.sectors || g_pub.blank)) {     /* else: the same disc once more (an image was in between) */
        hclose(g_fd, g_file);
        if (!quiet) wfd_drop();
        g_fd = g_pub_fd;
        g_file = g_pub_file;
        snprintf(g_path, sizeof g_path, "%s", g_pub_path);
        g_pub_fd = -1;
    }
    g_pub_quiet = FALSE;
    pthread_mutex_unlock(&g_mtx);
    g_bad.on = FALSE;
    pthread_mutex_unlock(&g_io);
}

/* ---- §cd-pass: the guest's own commands ---------------------------------- */

static host_optical_pkt_t *g_pkt;                               /* g_pmtx: the one under way */
static pthread_mutex_t     g_pmtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t      g_pcv  = PTHREAD_COND_INITIALIZER;

BOOLEAN host_optical_packet_busy(void) { return __atomic_load_n(&g_pkt, __ATOMIC_ACQUIRE) != NULL; }

static BOOLEAN op_writes(UINT8 op)
{
    switch (op) {
    case 0x04: case 0x2A: case 0x2E: case 0x35: case 0x53: case 0x54: case 0x58: case 0x5B: case 0x5D: case 0xA1: case 0xAA: case 0xBF: return TRUE;
    }
    return FALSE;
}

/* Of the commands that carry sectors: where the address and the count are, so a long one goes in pieces a USB bridge takes. */
static BOOLEAN op_blocks(const UINT8 *c, UINT32 *lba, UINT32 *n)
{
    *lba = be32(c + 2);
    switch (c[0]) {
    case 0x28: case 0x2A: case 0x2E: *n = (UINT32)c[7] << 8 | c[8]; return TRUE;
    case 0xA8: case 0xAA:            *n = be32(c + 6); return TRUE;
    case 0xBE:                       *n = (UINT32)c[6] << 16 | (UINT32)c[7] << 8 | c[8]; return TRUE;
    }
    return FALSE;
}
static void set_blocks(UINT8 *c, UINT32 lba, UINT32 n)
{
    c[2] = (UINT8)(lba >> 24); c[3] = (UINT8)(lba >> 16); c[4] = (UINT8)(lba >> 8); c[5] = (UINT8)lba;
    if (c[0] == 0xA8 || c[0] == 0xAA) { c[6] = c[7] = 0; c[8] = (UINT8)(n >> 8); c[9] = (UINT8)n; }
    else { if (c[0] == 0xBE) c[6] = 0; c[7] = (UINT8)(n >> 8); c[8] = (UINT8)n; }
}

static UINT32 made_up(odev_res_t *r, UINT8 key, UINT8 asc)
{
    memset(r, 0, sizeof *r);
    r->sense[0] = 0x70; r->sense[2] = key; r->sense[7] = 10; r->sense[12] = asc; r->nsense = 18;
    return (UINT32)key << 8 | asc;
}

/* g_io held */
static UINT32 pkt_run(host_optical_pkt_t *p, odev_res_t *r)
{
    const BOOLEAN writes = op_writes(p->cdb[0]);
    if (g_fd < 0 || g_file) return made_up(r, 2, 0x3A);
    if (writes && !g_wexcl) {
        char who[24], msg[sizeof g_refusal];
        const char *say = NULL;
        odev_close(g_wfd);
        g_wfd = -1;
        if (!odev_release(g_path, who, sizeof who)) {
            snprintf(msg, sizeof msg, "%s has the disc open on this computer: close it there, then write", who[0] ? who : "A program");
            say = msg;
        } else if ((g_wfd = odev_open(g_path, ODEV_WRITE_EXCL)) < 0)
            say = errno == EBUSY ? "Another program on this computer has the CD drive: the disc is not written"
                                 : "This computer does not let us write to the CD drive";
        if (say) { serial_printf("[optical] %a: %a\n", g_path, say); tray_refused(say); return made_up(r, 7, 0x27); }
        g_wexcl = TRUE;
    }
    if (g_wfd < 0) g_wfd = odev_open(g_path, ODEV_WRITE);
    const int h = g_wfd >= 0 ? g_wfd : g_fd;                    /* not ours to write: what reads still goes */
    if (writes) { g_hot = time(NULL); g_dirty = TRUE; g_bad.on = FALSE; }
    UINT32 lba, n, e;
    if (!op_blocks(p->cdb, &lba, &n) || !n || p->len <= PKT_PIECE || p->len % n)
        e = odev_cmd(h, p->cdb, p->ncdb, p->len ? p->out ? ODEV_OUT : ODEV_IN : ODEV_NONE, p->buf, p->len, p->ms, r);
    else {
        const UINT32 blk = p->len / n;
        UINT32 got = 0;
        UINT8 c[16];
        e = 0;
        while (n && !e) {
            const UINT32 k = n < PKT_PIECE / blk ? n : PKT_PIECE / blk;
            memcpy(c, p->cdb, sizeof c);
            set_blocks(c, lba, k);
            e = odev_cmd(h, c, p->ncdb, p->out ? ODEV_OUT : ODEV_IN, p->buf + got, k * blk, p->ms, r);
            /* The first pieces are on the disc: «buffer full» (02/04/08) now must not reach the guest — it would send them again. */
            for (int w = 0; e == 0x0204 && p->out && got && w < 6000; w++) {
                usleep(10000);
                e = odev_cmd(h, c, p->ncdb, ODEV_OUT, p->buf + got, k * blk, p->ms, r);
            }
            got += r->got; lba += k; n -= k;
        }
        r->got = got;
    }
    if (writes) {                                               /* between two writes a program may think a while */
        g_hot = time(NULL);
        g_rest = p->cdb[0] == 0x5B || p->cdb[0] == 0xA1 || p->cdb[0] == 0x04 ? 2 : 15;
    }
    return e;
}

/* CD_PASS_LOG=<n>: the first n commands of the guest that the real drive answered, with the answer's head (or the parameters
 * sent) — «is it full, is it blank» is asked in a few of them.  Data sectors are left out. */
static void packet_log(const host_optical_pkt_t *p)
{
    static int left = -1;
    if (left < 0) { const char *e = getenv("CD_PASS_LOG"); left = e ? atoi(e) : 0; }
    if (left <= 0 || (p->cdb[0] == 0x00 && !p->err)) return;
    left--;
    char a[3 * 16 + 1] = "", b[2 * 60 + 1] = "";
    for (int i = 0; i < p->ncdb && i < 16; i++) snprintf(a + 3 * i, 4, "%02x ", p->cdb[i]);
    const UINT8 op = p->cdb[0];
    const BOOLEAN sectors = op == 0x28 || op == 0xA8 || op == 0xBE || op == 0xB9 || op == 0x2A || op == 0xAA;
    const UINT32 n = sectors ? 0 : p->out ? p->len : p->got;
    for (UINT32 i = 0; i < n && i < 60; i++) snprintf(b + 2 * i, 3, "%02x", p->buf[i]);
    serial_printf("[cd-pass] %a%a len %u -> %x/%02x got %u  %a\n", a, p->out ? "OUT" : "", (UINT64)p->len, (UINT64)p->err,
                  (UINT64)(p->err ? p->sense[13] : 0), (UINT64)p->got, b);
}

static void *packet_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_pmtx);
        while (!g_pkt) pthread_cond_wait(&g_pcv, &g_pmtx);
        host_optical_pkt_t *p = g_pkt;
        pthread_mutex_unlock(&g_pmtx);
        odev_res_t r;
        memset(&r, 0, sizeof r);
        pthread_mutex_lock(&g_io);
        p->err = pkt_run(p, &r);
        pthread_mutex_unlock(&g_io);
        p->got = r.got;
        memcpy(p->sense, r.sense, sizeof p->sense);
        packet_log(p);
        __atomic_store_n(&g_pkt, NULL, __ATOMIC_RELEASE);       /* before «done»: whoever sees that may send the next */
        __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

BOOLEAN host_optical_packet(host_optical_pkt_t *p)
{
    static BOOLEAN on;
    pthread_t t;
    if (host_optical_packet_busy()) return FALSE;
    if (!on) {
        if (pthread_create(&t, NULL, packet_thread, NULL) != 0) return FALSE;
        pthread_detach(t);
        on = TRUE;
    }
    p->done = 0;
    pthread_mutex_lock(&g_pmtx);
    g_pkt = p;
    pthread_cond_signal(&g_pcv);
    pthread_mutex_unlock(&g_pmtx);
    return TRUE;
}

static EFI_STATUS status_of(UINT32 e)
{
    if (!e) return EFI_SUCCESS;
    return e == 0xFF00 || e >> 8 == 2 || e >> 8 == 6 ? EFI_NO_MEDIA : EFI_CRC_ERROR;      /* gone · else «cannot read it» */
}

static void bad_note(UINT32 e, UINT32 lba)
{
    static UINT32 n;
    if (n < 20) { n++; serial_printf("[optical] sector %u: sense %x/%02x\n", (UINT64)lba, (UINT64)(e >> 8), (UINT64)(e & 255)); }
}

EFI_STATUS host_optical_read(UINT64 lba, UINTN count, void *buf)
{
    UINT8 *p = buf;
    EFI_STATUS st = EFI_SUCCESS;
    pthread_mutex_lock(&g_io);
    if (g_fd < 0) st = EFI_NO_MEDIA;
    while (count && !st) {
        UINT32 n = count > DATA_MAX ? DATA_MAX : (UINT32)count;
        if (g_file) {
            const ssize_t r = pread(g_fd, p, n * SECTOR, (off_t)(lba * SECTOR));
            if (r != (ssize_t)(n * SECTOR)) st = r < 0 ? EFI_DEVICE_ERROR : EFI_END_OF_FILE;
        } else if (g_bad.on && time(NULL) - g_bad.at < 5 && lba >= g_bad.lba && lba <= g_bad.lba + g_bad.good) {
            const UINT32 k = (UINT32)(lba - g_bad.lba);
            if (k == g_bad.good) st = EFI_CRC_ERROR;
            else {
                if (n > g_bad.good - k) n = g_bad.good - k;
                memcpy(p, g_bad.d + k * SECTOR, n * SECTOR);
            }
        } else {
            UINT32 e = read_data(g_fd, (UINT32)lba, n, p);
            if ((st = status_of(e)) == EFI_CRC_ERROR) {         /* which one is it?  The rest is good. */
                UINT32 k = 0;
                while (n > 1 && k < n && !(e = read_data(g_fd, (UINT32)lba + k, 1, p + k * SECTOR))) k++;
                if (n > 1 && k == n) st = EFI_SUCCESS;          /* it was, that time */
                else if ((st = status_of(e)) == EFI_CRC_ERROR) {
                    bad_note(e, (UINT32)lba + k);
                    memcpy(g_bad.d, p, k * SECTOR);
                    g_bad.lba = lba; g_bad.good = k; g_bad.at = time(NULL); g_bad.on = TRUE;
                }
            }
        }
        lba += n; p += n * SECTOR; count -= n;
    }
    pthread_mutex_unlock(&g_io);
    return st;
}

static UINT32 read_frames(UINT32 lba, UINT32 n, void *buf)
{
    static BOOLEAN cdda_only;                                   /* some drives want «this is audio», and give only that */
    UINT8 c[12] = { 0xBE, 0, (UINT8)(lba >> 24), (UINT8)(lba >> 16), (UINT8)(lba >> 8), (UINT8)lba, 0, (UINT8)(n >> 8), (UINT8)n, 0xF8, 0, 0 };
    UINT32 e = 0x0524;
    if (!cdda_only) e = cmd(g_fd, c, 12, buf, n * FRAME, 20000);
    if (e == 0x0524 || e == 0x0520) {                           /* INVALID FIELD */
        c[1] = 0x04; c[9] = 0x10;
        e = cmd(g_fd, c, 12, buf, n * FRAME, 20000);
        if (!e) cdda_only = TRUE;
    }
    return e;
}

static BOOLEAN is_audio(UINT32 lba)
{
    for (UINT8 i = 0; i < g_cur.ntracks; i++)
        if (lba >= g_cur.track[i].start && lba - g_cur.track[i].start < g_cur.track[i].length) return !(g_cur.track[i].adr_ctrl & 4);
    return FALSE;
}

EFI_STATUS host_optical_read_raw(UINT64 lba, UINTN count, void *buf)
{
    UINT8 *p = buf;
    EFI_STATUS st = EFI_SUCCESS;
    pthread_mutex_lock(&g_io);
    if (g_fd < 0) st = EFI_NO_MEDIA;
    else if (g_file) st = EFI_UNSUPPORTED;
    while (count && !st) {
        const UINT32 n = count > RAW_MAX ? RAW_MAX : (UINT32)count;
        st = status_of(read_frames((UINT32)lba, n, p));
        if (st == EFI_CRC_ERROR) {                              /* one by one: only what cannot be read is lost */
            st = EFI_SUCCESS;
            for (UINT32 k = 0; k < n && !st; k++) {
                const UINT32 at = (UINT32)lba + k, e = read_frames(at, 1, p + k * FRAME);
                if (!e) continue;
                bad_note(e, at);
                if (e >> 8 == 3 && is_audio(at)) memset(p + k * FRAME, 0, FRAME);      /* a scratch is a gap, not the end of the song */
                else st = status_of(e);
            }
        }
        lba += n; p += n * FRAME; count -= n;
    }
    pthread_mutex_unlock(&g_io);
    return st;
}
