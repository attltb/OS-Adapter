/*
 * host/optical_sim.c — a software CD/DVD writer that burns into a file: the drive burning and copy protections are tried on
 * without spending discs.  Not in Setup: KVM_HOST_OPTICAL=sim:<disc>:<file>, <disc> =
 *
 *   cdr · cdrw · dvdrw    a writable disc; the file (made when missing, blank) holds what is on it, <file>.st its state
 *   cdrom                 <file> = a 2048-byte ISO, a pressed disc.  OSIM_BAD=from-to: those sectors do not read (03/11);
 *                         OSIM_SUBQ=lba,lba…: their Q subchannel carries a wrong address (what LibCrypt-like checks look for)
 *
 * File: 2448 bytes a sector (2352 as on the disc + 96 of subchannel, from LBA 0).  It refuses what a drive refuses — a write
 * that is not at the next writable address (05/21), to a closed disc (05/30), before the parameters fit (05/64) — and says
 * «buffer full» (02/04/08) to every 40th write, «being erased» (02/04/07, with progress) for a few seconds after BLANK.
 * OSIM_NEXT=<disc>:<file>: another disc lies in the tray when it closes for the first time.
 * OSIM_LOG=1: every command in the log · OSIM_WRITE_MS=<n>: each write takes that long (a real disc takes minutes).
 */
#define _GNU_SOURCE
#include "tools/serial.h"
#include "host/optical_dev.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SIM_HANDLE 0x5100
#define STRIDE     2448u
#define CD_BLOCKS  359849u
#define DVD_BLOCKS 2297888u

enum { D_CDROM = 0, D_CDR, D_CDRW, D_DVDRW };
typedef struct { INT32 start, len; UINT8 ctrl, session, closed, raw; } strk_t;        /* raw: 2352 bytes were written */
typedef struct {
    UINT32 magic; UINT8 status, formatted, ntrk, nses;          /* status: 0 blank · 1 appendable · 2 closed */
    INT32  nwa;
    UINT8  open;                                                /* the last track is being written */
    UINT8  sao; INT32 sao_end;                                  /* a cue sheet / reservation rules the session */
    strk_t t[99];
} st_t;

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static int     g_kind, g_f = -1;
static char    g_stf[400];
static st_t    g_s;
static UINT32  g_iso;                                           /* D_CDROM: sectors */
static UINT8   g_p5[52] = { 5, 50, 0x02 | 0x40, 4, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 150 };
static double  g_busy_from, g_busy_to;
static UINT32  g_nwr;
static UINT8   g_open_tray, g_eject_ev;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec / 1e9; }
static UINT32 b32(const UINT8 *p) { return (UINT32)p[0] << 24 | (UINT32)p[1] << 16 | (UINT32)p[2] << 8 | p[3]; }
static void   p32(UINT8 *p, UINT32 v) { p[0] = (UINT8)(v >> 24); p[1] = (UINT8)(v >> 16); p[2] = (UINT8)(v >> 8); p[3] = (UINT8)v; }
static void   p16(UINT8 *p, UINT32 v) { p[0] = (UINT8)(v >> 8); p[1] = (UINT8)v; }
static UINT8  bcd(UINT32 v) { return (UINT8)(v / 10 << 4 | v % 10); }
static UINT32 cap(void) { return g_kind == D_DVDRW ? DVD_BLOCKS : CD_BLOCKS; }

static void save(void)
{
    if (g_kind == D_CDROM) return;
    const int f = open(g_stf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (f < 0) return;
    if (write(f, &g_s, sizeof g_s) != (ssize_t)sizeof g_s) serial_print("[osim] state not saved\n");
    close(f);
}
static void blank(void) { memset(&g_s, 0, sizeof g_s); g_s.magic = 0x314D4953; if (ftruncate(g_f, 0)) serial_print("[osim] truncate\n"); save(); }

BOOLEAN osim_path(const char *p) { return !strncmp(p, "sim:", 4); }
BOOLEAN osim_handle(int h) { return h == SIM_HANDLE; }
BOOLEAN osim_has_disc(void) { return !g_open_tray; }
BOOLEAN osim_changed(void) { const UINT8 e = g_eject_ev; g_eject_ev = 0; return e; }

int osim_open(const char *path)
{
    static const char *const kn[] = { "cdrom:", "cdr:", "cdrw:", "dvdrw:" };
    struct stat st;
    if (g_f >= 0) return SIM_HANDLE;
    path += 4;
    for (g_kind = 0; g_kind < 4 && strncmp(path, kn[g_kind], strlen(kn[g_kind])); g_kind++) {}
    if (g_kind == 4) return -1;
    path += strlen(kn[g_kind]);
    g_f = open(path, g_kind == D_CDROM ? O_RDONLY | O_CLOEXEC : O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (g_f < 0 || fstat(g_f, &st)) return -1;
    if (g_kind == D_CDROM) {
        g_iso = (UINT32)(st.st_size / 2048);
        g_s = (st_t){ .status = 2, .ntrk = 1, .nses = 1, .nwa = (INT32)g_iso };
        g_s.t[0] = (strk_t){ .start = 0, .len = (INT32)g_iso, .ctrl = 4, .session = 1, .closed = 1 };
        return SIM_HANDLE;
    }
    snprintf(g_stf, sizeof g_stf, "%s.st", path);
    const int f = open(g_stf, O_RDONLY | O_CLOEXEC);
    if (f < 0 || read(f, &g_s, sizeof g_s) != (ssize_t)sizeof g_s || g_s.magic != 0x314D4953) blank();
    if (f >= 0) close(f);
    serial_printf("[osim] a software writer: %a · disc state %u · %u tracks\n", path, (UINT64)g_s.status, (UINT64)g_s.ntrk);
    return SIM_HANDLE;
}

static const strk_t *trk_at(INT32 lba)
{
    for (int i = 0; i < g_s.ntrk; i++) if (lba >= g_s.t[i].start && lba < g_s.t[i].start + g_s.t[i].len) return &g_s.t[i];
    return NULL;
}
static BOOLEAN bad_sector(INT32 lba)
{
    const char *e = getenv("OSIM_BAD");
    int a, b;
    return g_kind == D_CDROM && e && sscanf(e, "%d-%d", &a, &b) == 2 && lba >= a && lba <= b;
}
static BOOLEAN odd_q(INT32 lba)
{
    for (const char *e = getenv("OSIM_SUBQ"); g_kind == D_CDROM && e; e = strchr(e, ',') ? strchr(e, ',') + 1 : NULL)
        if (atoi(e) == lba) return TRUE;
    return FALSE;
}
static void msf(UINT8 *p, INT32 lba) { const UINT32 v = (UINT32)(lba + 150); p[0] = bcd(v / 4500); p[1] = bcd(v / 75 % 60); p[2] = bcd(v % 75); }

/* One sector as on the disc: 2352 + the 12 Q bytes.  FALSE = it does not read. */
static BOOLEAN sector(INT32 lba, UINT8 *raw, UINT8 *q)
{
    static const UINT8 sync[12] = { 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0 };
    const strk_t *t = trk_at(lba);
    if (!t && !g_s.formatted) return FALSE;
    memset(raw, 0, 2352);
    if (g_kind == D_CDROM) {
        memcpy(raw, sync, 12); msf(raw + 12, lba); raw[15] = 1;
        if (pread(g_f, raw + 16, 2048, (off_t)lba * 2048) != 2048) return FALSE;
    } else if (pread(g_f, raw, 2352, (off_t)lba * STRIDE) < 0) return FALSE;
    if (t) {
        memset(q, 0, 12);
        q[0] = (UINT8)(t->ctrl << 4 | 1); q[1] = bcd((UINT32)(t - g_s.t) + 1); q[2] = 1;
        msf(q + 3, lba - t->start - 150); msf(q + 7, lba);
        if (odd_q(lba)) { q[5] ^= 0x01; q[9] ^= 0x01; }
        UINT32 c = 0;
        for (int i = 0; i < 10; i++) { c ^= (UINT32)q[i] << 8; for (int k = 0; k < 8; k++) c = c & 0x8000 ? c << 1 ^ 0x1021 : c << 1; }
        c = ~c; q[10] = (UINT8)(c >> 8); q[11] = (UINT8)c;
    }
    return !bad_sector(lba);
}

static UINT32 g_ascq;
#define ERR(k, a, q) (g_ascq = (q), (UINT32)(k) << 8 | (a))
static UINT32 out(UINT8 *buf, UINT32 len, odev_res_t *r, const UINT8 *d, UINT32 n)
{
    r->got = n < len ? n : len;
    memcpy(buf, d, r->got);
    return 0;
}

static UINT32 do_write(const UINT8 *c, const UINT8 *buf, UINT32 len, odev_res_t *r)
{
    const INT32 lba = (INT32)b32(c + 2);
    const UINT32 n = c[0] == 0xAA ? b32(c + 6) : (UINT32)c[7] << 8 | c[8];
    const UINT8 wt = g_p5[2] & 15, dbt = g_p5[4] & 15;
    if (g_kind == D_CDROM || g_s.status == 2) return ERR(5, 0x30, 5);
    if (!n) return 0;
    const UINT32 blk = len / n;
    if (++g_nwr % 40 == 0) return ERR(2, 4, 8);
    if (getenv("OSIM_WRITE_MS")) usleep((useconds_t)atoi(getenv("OSIM_WRITE_MS")) * 1000u);
    if (g_s.formatted) {                                        /* restricted overwrite: anywhere, whole 32 KB */
        if (blk != 2048 || lba < 0 || (UINT32)lba + n > cap()) return ERR(5, 0x21, 0);
        if (lba % 16 || n % 16) return ERR(5, 0x21, 2);
    } else {
        if (g_kind == D_DVDRW ? blk != 2048
                              : blk != (g_s.sao ? blk : dbt == 0 ? 2352u : dbt == 1 ? 2368u : dbt <= 3 ? 2448u : dbt == 8 || dbt == 10 ? 2048u : 0u))
            return ERR(5, 0x64, 0);
        if (g_kind != D_DVDRW && wt != 1 && wt != 2) return ERR(5, 0x64, 0);
        if (g_kind != D_DVDRW && wt == 2 && !g_s.sao) return ERR(5, 0x2C, 0);
        const BOOLEAN lead = g_s.sao && g_s.nwa <= 0 && g_kind != D_DVDRW && lba == -150;
        if (lba != g_s.nwa && !lead) return ERR(5, 0x21, 2);
        if (lead) g_s.nwa = -150;
        if (g_s.sao && g_s.nwa + (INT32)n > g_s.sao_end) return ERR(5, 0x21, 0);
        if ((UINT32)(lba + (INT32)n) > cap() && lba >= 0) return ERR(5, 0x21, 0);
        if (!g_s.sao && !g_s.open) {
            strk_t *t = &g_s.t[g_s.ntrk++];
            *t = (strk_t){ .start = lba, .ctrl = g_kind == D_DVDRW ? 4 : g_p5[3] & 15, .session = (UINT8)(g_s.nses + 1), .raw = blk != 2048 };
            g_s.open = 1;
            g_s.status = 1;
        }
    }
    for (UINT32 i = 0; i < n; i++) {
        UINT8 s[STRIDE] = { 0 };
        const INT32 at = lba + (INT32)i;
        if (at < 0) continue;
        if (blk == 2048) {
            memset(s + 1, 255, 10); msf(s + 12, at);
            s[15] = dbt == 10 ? 2 : 1;
            memcpy(s + (dbt == 10 ? 24 : 16), buf + i * blk, 2048);
            if (dbt == 10) s[18] = s[22] = 8;
        } else memcpy(s, buf + i * blk, blk < STRIDE ? blk : STRIDE);
        if (pwrite(g_f, s, STRIDE, (off_t)at * STRIDE) != (ssize_t)STRIDE) return ERR(3, 0x0C, 0);
    }
    r->got = len;
    if (!g_s.formatted) {
        g_s.nwa += (INT32)n;
        if (!g_s.sao) g_s.t[g_s.ntrk - 1].len = g_s.nwa - g_s.t[g_s.ntrk - 1].start;
    } else if (g_s.ntrk && g_s.nwa < lba + (INT32)n) g_s.nwa = g_s.t[0].len = lba + (INT32)n;
    return 0;
}

static void close_track(void)
{
    if (!g_s.open) return;
    strk_t *t = &g_s.t[g_s.ntrk - 1];
    t->closed = 1;
    g_s.open = 0;
    if (g_kind != D_DVDRW) { t->len += 2; g_s.nwa += 2 + 150; } /* the run-out blocks, the next track's pregap */
}
static void close_session(void)
{
    close_track();
    for (int i = 0; i < g_s.ntrk; i++) g_s.t[i].closed = 1;
    g_s.nses++;
    const BOOLEAN multi = (g_p5[3] & 0xC0) == 0xC0;
    g_s.status = multi ? 1 : 2;
    g_s.nwa = g_s.t[g_s.ntrk - 1].start + g_s.t[g_s.ntrk - 1].len + (g_kind == D_DVDRW ? 0 : g_s.nses == 1 ? 11400 : 6900);
    g_s.sao = 0;
}

static UINT32 toc(const UINT8 *c, UINT8 *buf, UINT32 len, odev_res_t *r)
{
    UINT8 o[1300] = { 0 };
    UINT32 n = 4;
    const UINT8 f = (c[2] & 15) ? c[2] & 15 : c[9] >> 6;
    const BOOLEAN m = c[1] & 2;
    int nt = 0;                                                 /* only what is in closed sessions shows */
    while (nt < g_s.ntrk && (g_s.t[nt].session <= g_s.nses || g_s.formatted)) nt++;
    if (f == 4) {
        if (g_kind != D_CDR && g_kind != D_CDRW) return ERR(5, 0x24, 0);
        o[4] = g_kind == D_CDRW ? 0x94 : 0xC4; o[5] = 0; o[6] = g_kind == D_CDRW ? 0xC9 : 0x80;
        o[8] = 97; o[9] = 24; o[10] = 1;                        /* lead-in 97:24:01 */
        o[12] = 79; o[13] = 59; o[14] = 74;
        n = 28;
    } else if (!nt) return ERR(5, 0x24, 0);
    else if (f == 0) {
        o[2] = 1; o[3] = (UINT8)nt;
        for (int i = 0; i <= nt; i++) {
            const strk_t *t = &g_s.t[i < nt ? i : nt - 1];
            const INT32 a = i < nt ? t->start : t->start + t->len;
            const UINT8 no = i < nt ? (UINT8)(i + 1) : 0xAA;
            if (no < c[6]) continue;
            o[n + 1] = (UINT8)(0x10 | t->ctrl); o[n + 2] = no;
            if (m) { const UINT32 v = (UINT32)a + 150; o[n + 5] = (UINT8)(v / 4500); o[n + 6] = (UINT8)(v / 75 % 60); o[n + 7] = (UINT8)(v % 75); }
            else p32(o + n + 4, (UINT32)a);
            n += 8;
        }
    } else if (f == 1) {
        const UINT8 s = g_s.t[nt - 1].session;
        int i = 0;
        while (g_s.t[i].session != s) i++;
        o[2] = 1; o[3] = s; o[5] = (UINT8)(0x10 | g_s.t[i].ctrl); o[6] = (UINT8)(i + 1);
        p32(o + 8, (UINT32)g_s.t[i].start);
        n = 12;
    } else if (f == 2) {
        o[2] = 1; o[3] = g_s.t[nt - 1].session;
        for (int s = 1; s <= o[3]; s++) {
            int a = -1, b = -1;
            for (int i = 0; i < nt; i++) if (g_s.t[i].session == s) { if (a < 0) a = i; b = i; }
            for (int k = 0; k < 3 + b - a + 1; k++, n += 11) {
                const strk_t *t = &g_s.t[k < 3 ? (k ? b : a) : a + k - 3];
                o[n] = (UINT8)s; o[n + 1] = (UINT8)(0x10 | t->ctrl); o[n + 3] = k < 3 ? (UINT8)(0xA0 + k) : (UINT8)(a + k - 2);
                if (k < 2) o[n + 8] = (UINT8)((k ? b : a) + 1);
                else { const UINT32 v = (UINT32)(k == 2 ? t->start + t->len : t->start) + 150;
                       o[n + 8] = (UINT8)(v / 4500); o[n + 9] = (UINT8)(v / 75 % 60); o[n + 10] = (UINT8)(v % 75); }
            }
        }
    } else return ERR(5, 0x24, 0);
    p16(o, n - 2);
    return out(buf, len, r, o, n);
}

static UINT32 get_config(const UINT8 *c, UINT8 *buf, UINT32 len, odev_res_t *r)
{
    static const UINT8 feat[] = {                               /* code · version/current · length · data — CD, DVD parts */
        0, 1, 3, 8,      0, 0, 0, 1, 0, 0, 0, 0,
        0, 2, 3, 4,      2, 0, 0, 0,
        0, 3, 3, 4,      0x29, 0, 0, 0,
        0, 0x10, 1, 8,   0, 0, 8, 0, 0, 1, 1, 0,
        0, 0x1E, 9, 4,   3, 0, 0, 0,
        0, 0x1F, 9, 4,   1, 0, 0, 0,
        0, 0x21, 9, 8,   0x07, 0x01, 1, 1, 0x07, 0, 0, 0,
        0, 0x2D, 9, 4,   0x47, 0, 0x07, 0x0F,
        0, 0x2E, 1, 4,   0x6F, 0, 0x0F, 0xB8,
        0, 0x2F, 9, 4,   0x02, 0, 0, 0,
        1, 5, 3, 0,
        1, 7, 9, 4,      0x1B, 0, 0, 0,
    };
    static const UINT8 prof[] = { 0x00, 0x14, 0x00, 0x13, 0x00, 0x11, 0x00, 0x10, 0x00, 0x0A, 0x00, 0x09, 0x00, 0x08 };
    const UINT32 cur = g_open_tray ? 0 : g_kind == D_CDROM ? 8 : g_kind == D_CDR ? 9 : g_kind == D_CDRW ? 0x0A : g_s.formatted ? 0x13 : 0x14;
    const BOOLEAN cd = cur >= 8 && cur < 0x10, wr = g_kind != D_CDROM && !g_open_tray;
    const UINT32 from = (UINT32)c[2] << 8 | c[3];
    UINT8 o[256] = { 0 };
    UINT32 n = 8;
    p16(o + 6, cur);
    if (from == 0 ) {
        o[n + 2] = 3; o[n + 3] = 28; n += 4;
        for (UINT32 i = 0; i < sizeof prof; i += 2, n += 4) { o[n + 1] = prof[i + 1]; o[n + 2] = prof[i + 1] == cur; }
    }
    for (UINT32 i = 0; i < sizeof feat; i += 4u + feat[i + 3]) {
        const UINT32 code = (UINT32)feat[i] << 8 | feat[i + 1];
        BOOLEAN on = feat[i + 2] & 1;
        if (code == 0x1E || code == 0x2D || code == 0x2E) on = cd && (code == 0x1E || wr);
        if (code == 0x1F) on = !cd && cur;
        if (code == 0x21 || code == 0x2F) on = !cd && wr && !g_s.formatted;
        if (code < from || ((c[1] & 3) == 1 && !on) || ((c[1] & 3) == 2 && code != from)) continue;
        memcpy(o + n, feat + i, 4u + feat[i + 3]);
        o[n + 2] = (UINT8)((feat[i + 2] & 0xFE) | (on ? 1 : 0));
        n += 4u + feat[i + 3];
    }
    p32(o, n - 4);
    return out(buf, len, r, o, n);
}

static UINT32 mode_sense(const UINT8 *c, UINT8 *buf, UINT32 len, odev_res_t *r)
{
    UINT8 o[256] = { 0 };
    UINT32 n = 8;
    const UINT8 pg = c[2] & 0x3F, pc = c[2] >> 6;
    if (pg == 1 || pg == 0x3F) { const UINT8 p[12] = { 1, 10, 0, 5, 0, 0, 0, 0, 5 }; memcpy(o + n, p, 12); n += 12; }
    if (pg == 5 || pg == 0x3F) {
        memcpy(o + n, g_p5, 52);
        if (pc == 1) { memset(o + n + 2, 0, 50); o[n + 2] = 0x7F; o[n + 3] = 0xFF; o[n + 4] = 0x0F; o[n + 8] = 0x3F; p32(o + n + 10, 0xFFFFFFFF); p16(o + n + 14, 0xFFFF); }
        n += 52;
    }
    if (pg == 0x2A || pg == 0x3F) {
        UINT8 *p = o + n;
        p[0] = 0x2A; p[1] = 28; p[2] = 0x3F; p[3] = 0x37; p[4] = 0xF1; p[5] = 0x73; p[6] = 0x29; p[7] = 0x03;
        p16(p + 8, 8467); p16(p + 10, 256); p16(p + 12, 2048); p16(p + 14, 8467);
        p16(p + 18, 8467); p16(p + 20, 4234); p16(p + 22, 1); p[27] = 1; p16(p + 28, 4234);
        n += 30;
    }
    if (n == 8) return ERR(5, 0x24, 0);
    p16(o, n - 2);
    o[2] = g_open_tray ? 0x71 : 0;
    return out(buf, len, r, o, n);
}

static UINT32 run(const UINT8 *c, UINT8 *buf, UINT32 len, odev_res_t *r)
{
    UINT8 o[256] = { 0 };
    const double t = now();
    if (t < g_busy_to && c[0] != 0x12 && c[0] != 0x03 && c[0] != 0x46 && c[0] != 0x4A) return ERR(2, 4, 7);
    if (g_open_tray && c[0] != 0x12 && c[0] != 0x03 && c[0] != 0x46 && c[0] != 0x4A && c[0] != 0x1B && c[0] != 0x5A && c[0] != 0x55 && c[0] != 0x1E)
        return ERR(2, 0x3A, 2);
    switch (c[0]) {
    case 0x00: case 0x1E: case 0x2B: case 0xB6: case 0xBB: case 0xA7: case 0x54: return 0;
    case 0x03:
        o[0] = 0x70; o[7] = 10;
        if (t < g_busy_to) { o[2] = 2; o[12] = 4; o[13] = 7; o[15] = 0x80; p16(o + 16, (UINT32)((t - g_busy_from) / (g_busy_to - g_busy_from) * 65535)); }
        return out(buf, len, r, o, 18);
    case 0x12:
        o[0] = 5; o[1] = 0x80; o[3] = 0x32; o[4] = 91; memcpy(o + 8, "OSIM    SOFTWARE WRITER 1.00", 28);
        return out(buf, len, r, o, 96);
    case 0x1B:
        if (c[4] & 2) {
            static BOOLEAN used;
            const char *next = used ? NULL : getenv("OSIM_NEXT");
            char p[300];
            if (next && g_open_tray && (c[4] & 1)) {
                snprintf(p, sizeof p, "sim:%s", next);
                close(g_f); g_f = -1;
                (void)osim_open(p);
                used = TRUE;
            }
            g_open_tray = !(c[4] & 1); g_eject_ev = 1;
        }
        return 0;
    case 0x25: {
        const strk_t *l = NULL;
        for (int i = 0; i < g_s.ntrk; i++) if (g_s.t[i].session <= g_s.nses || g_s.formatted) l = &g_s.t[i];
        if (l) p32(o, (UINT32)(l->start + l->len - 1));
        p32(o + 4, 2048);
        return out(buf, len, r, o, 8);
    }
    case 0x28: case 0xA8: {
        const INT32 lba = (INT32)b32(c + 2);
        const UINT32 n = c[0] == 0xA8 ? b32(c + 6) : (UINT32)c[7] << 8 | c[8];
        for (UINT32 i = 0; i < n && (i + 1) * 2048 <= len; i++) {
            UINT8 s[2352], q[12];
            const strk_t *k = trk_at(lba + (INT32)i);
            if (!k && !g_s.formatted) return ERR(5, 0x21, 0);
            if (k && !(k->ctrl & 4)) return ERR(5, 0x64, 0);
            if (!sector(lba + (INT32)i, s, q)) return ERR(3, 0x11, 5);
            memcpy(buf + i * 2048, s + (s[15] == 2 ? 24 : 16), 2048);
            r->got += 2048;
        }
        return 0;
    }
    case 0xBE: {
        const INT32 lba = (INT32)b32(c + 2);
        const UINT32 n = (UINT32)c[6] << 16 | (UINT32)c[7] << 8 | c[8];
        const UINT8 sel = c[9] & 0xF8, sub = c[10] & 7;
        for (UINT32 i = 0; i < n; i++) {
            UINT8 s[2352], q[12] = { 0 }, o2[2448];
            UINT32 k = 0;
            if (!trk_at(lba + (INT32)i)) return ERR(5, 0x21, 0);
            const BOOLEAN good = sector(lba + (INT32)i, s, q), data = trk_at(lba + (INT32)i)->ctrl & 4;
            if (!good && sel) return ERR(3, 0x11, 5);
            if (!data) { if (sel & 0x10) { memcpy(o2, s, 2352); k = 2352; } }
            else if (s[15] == 1) {
                if (sel & 0x80) { memcpy(o2 + k, s, 12); k += 12; }
                if (sel & 0x20) { memcpy(o2 + k, s + 12, 4); k += 4; }
                if (sel & 0x10) { memcpy(o2 + k, s + 16, 2048); k += 2048; }
                if (sel & 0x08) { memcpy(o2 + k, s + 2064, 288); k += 288; }
            } else {
                if (sel & 0x80) { memcpy(o2 + k, s, 12); k += 12; }
                if (sel & 0x20) { memcpy(o2 + k, s + 12, 4); k += 4; }
                if (sel & 0x40) { memcpy(o2 + k, s + 16, 8); k += 8; }
                if (sel & 0x10) { memcpy(o2 + k, s + 24, 2048); k += 2048; }
                if (sel & 0x08) { memcpy(o2 + k, s + 2072, 280); k += 280; }
            }
            if (sub == 1) { for (int b = 0; b < 96; b++) o2[k + b] = (q[b >> 3] >> (7 - (b & 7)) & 1) << 6 | (b < 0 ? 0 : 0); k += 96; }
            if (sub == 2) { memset(o2 + k, 0, 16); memcpy(o2 + k, q, 12); k += 16; }
            if (sub == 4) { memset(o2 + k, 0, 96); k += 96; }
            if (r->got + k > len) return 0;
            memcpy(buf + r->got, o2, k);
            r->got += k;
        }
        return 0;
    }
    case 0x2A: case 0xAA: return do_write(c, buf, len, r);
    case 0x35:
        if (g_s.sao && g_s.nwa >= g_s.sao_end) { const UINT8 dvd = g_kind == D_DVDRW; if (!dvd) close_session(); }
        save();
        return 0;
    case 0x43: return toc(c, buf, len, r);
    case 0x46: return get_config(c, buf, len, r);
    case 0x4A:
        o[1] = 6; o[2] = 4; o[3] = 0x10; o[4] = 0; o[5] = g_open_tray ? 1 : 2;
        return out(buf, len, r, o, 8);
    case 0x51: {
        const BOOLEAN more = g_s.status != 2;
        p16(o, 32);
        o[2] = (UINT8)((g_kind == D_CDRW || g_kind == D_DVDRW ? 0x10 : 0) | (g_s.formatted ? 3 << 2 : g_s.status == 2 ? 3 << 2 : g_s.ntrk && g_s.t[g_s.ntrk - 1].session > g_s.nses ? 1 << 2 : 0)
                       | (g_s.formatted ? 2 : g_s.status));
        o[3] = 1;
        o[4] = (UINT8)(g_s.nses + (more && !g_s.formatted ? 1 : 0)); if (!o[4]) o[4] = 1;
        int f = 0;
        while (f < g_s.ntrk && g_s.t[f].session < o[4]) f++;
        o[5] = (UINT8)(f + 1);
        o[6] = (UINT8)(g_s.ntrk + (more && !g_s.formatted && !g_s.open && !g_s.sao ? 1 : 0)); if (!o[6]) o[6] = 1;
        o[7] = 0x20;
        if (g_kind == D_CDROM || g_kind == D_DVDRW) { p32(o + 16, 0xFFFFFFFF); p32(o + 20, 0xFFFFFFFF); }
        else { o[17] = 97; o[18] = 24; o[19] = 1; o[21] = 79; o[22] = 59; o[23] = 74; if (!more) { memset(o + 16, 0xFF, 8); } }
        return out(buf, len, r, o, 34);
    }
    case 0x52: {
        UINT32 no = b32(c + 2);
        if ((c[1] & 3) == 0) { int i = 0; while (i < g_s.ntrk && (INT32)no >= g_s.t[i].start + g_s.t[i].len) i++; no = (UINT32)i + 1; }
        if (no == 0xFF) no = (UINT32)g_s.ntrk + (g_s.open || g_s.sao ? 0 : 1);
        const BOOLEAN inv = no == (UINT32)g_s.ntrk + 1 && g_s.status != 2 && !g_s.formatted;
        if (!no || (no > g_s.ntrk && !inv)) return ERR(5, 0x24, 0);
        const strk_t *k = inv ? NULL : &g_s.t[no - 1];
        p16(o, 46);
        o[2] = (UINT8)no; o[3] = k ? k->session : (UINT8)(g_s.nses + 1);
        o[5] = k ? k->ctrl : 4; o[6] = (UINT8)((inv ? 0x40 : 0) | (g_s.sao && k && !k->closed ? 0x80 : 0) | (k ? k->raw ? 0 : 1 : 1));
        const BOOLEAN writable = inv || (k && !k->closed);
        if (writable && !g_s.formatted) o[7] = 1;
        if (g_s.formatted) { o[6] = 0x31; }                     /* fixed packets (of 16, below) */
        const INT32 start = k ? k->start : g_s.nwa;
        p32(o + 8, (UINT32)start);
        p32(o + 12, writable ? (UINT32)g_s.nwa : 0);
        const UINT32 left = writable ? (g_s.sao ? (UINT32)(g_s.sao_end - g_s.nwa) : cap() - (UINT32)g_s.nwa) : 0;
        p32(o + 16, left);
        if (g_kind == D_DVDRW) p32(o + 20, 16);
        p32(o + 24, k ? (writable && !g_s.sao ? cap() - (UINT32)start : (UINT32)k->len) : left);
        if (g_s.formatted) p32(o + 24, cap());
        return out(buf, len, r, o, 48);
    }
    case 0x53:
        if (g_kind == D_CDROM || g_s.status || g_s.formatted) return ERR(5, 0x30, 5);
        g_s.sao = 1; g_s.sao_end = (INT32)((b32(c + 5) + 15) & ~15u); g_s.nwa = 0; g_s.ntrk = 1; g_s.status = 1;
        g_s.t[0] = (strk_t){ .start = 0, .len = g_s.sao_end, .ctrl = 4, .session = 1 };
        save();
        return 0;
    case 0x55: {
        const UINT32 at = 8 + ((UINT32)buf[6] << 8 | buf[7]);
        if (len >= at + 16 && (buf[at] & 0x3F) == 5) {
            const UINT8 wt = buf[at + 2] & 15;
            if (wt > 3 || (wt == 3 && g_kind != D_CDR && g_kind != D_CDRW)) return ERR(5, 0x26, 0);
            const UINT32 n = len - at < 52 ? len - at : 52;
            memcpy(g_p5 + 2, buf + at + 2, n - 2);
        }
        r->got = len;
        return 0;
    }
    case 0x5A: return mode_sense(c, buf, len, r);
    case 0x5B:
        if (g_kind == D_CDROM) return ERR(5, 0x30, 5);
        if ((c[2] & 7) == 1) { if (g_s.sao) g_s.t[0].closed = 1; else close_track(); }
        else if (((c[2] & 7) == 2 || (c[2] & 7) >= 5) && !g_s.formatted) { if (g_s.ntrk && g_s.t[g_s.ntrk - 1].session > g_s.nses) close_session(); }
        save();
        return 0;
    case 0x5C: p16(o, 10); p32(o + 4, 2048 * 1024); p32(o + 8, 1536 * 1024); return out(buf, len, r, o, 12);
    case 0x5D: {
        if ((g_kind != D_CDR && g_kind != D_CDRW) || g_s.status == 2) return ERR(5, 0x30, 5);
        const int had = g_s.ntrk;
        for (UINT32 i = 0; i + 8 <= len; i += 8) {
            const UINT8 *e = buf + i;
            const INT32 a = (INT32)((UINT32)e[5] * 4500 + (UINT32)e[6] * 75 + e[7]) - 150;
            if (e[1] == 0xAA) { g_s.sao_end = a; continue; }
            if (!e[1] || e[2] != 1) continue;
            g_s.t[g_s.ntrk++] = (strk_t){ .start = a, .ctrl = e[0] >> 4, .session = (UINT8)(g_s.nses + 1), .raw = !(e[3] & 0x30) };
        }
        if (g_s.ntrk == had) return ERR(5, 0x26, 0);
        for (int i = had; i < g_s.ntrk; i++) g_s.t[i].len = (i + 1 < g_s.ntrk ? g_s.t[i + 1].start : g_s.sao_end) - g_s.t[i].start;
        g_s.sao = 1; g_s.status = 1;
        r->got = len;
        return 0;
    }
    case 0xA1:
        if (g_kind != D_CDRW && g_kind != D_DVDRW) return ERR(5, 0x30, 5);
        blank();
        g_busy_from = t; g_busy_to = t + 6;
        serial_print("[osim] blanked\n");
        return 0;
    case 0x04:
        if (g_kind != D_DVDRW) return ERR(5, 0x30, 0);
        blank();
        g_s.formatted = 1; g_s.status = 2; g_s.ntrk = g_s.nses = 1; g_s.status = 0;
        g_s.t[0] = (strk_t){ .start = 0, .ctrl = 4, .session = 1 };
        save();
        r->got = len;
        g_busy_from = t; g_busy_to = t + 4;
        return 0;
    case 0x23: {                                                /* what there is · formats: full (00) · DVD-RW full (10) · quick (15) */
        static const UINT8 type[] = { 0x00, 0x10, 0x15 };
        const int nf = g_kind == D_DVDRW ? 3 : g_kind == D_CDRW ? 1 : 0;
        o[3] = (UINT8)(8 + 8 * nf);
        p32(o + 4, cap()); o[8] = g_s.formatted || g_s.status ? 2 : 1; o[10] = 8;
        for (int i = 0; i < nf; i++) { p32(o + 12 + 8 * i, cap()); o[16 + 8 * i] = (UINT8)(type[i] << 2); o[19 + 8 * i] = 16; }
        return out(buf, len, r, o, 12 + 8u * (UINT32)nf);
    }
    case 0xAD:
        if (g_kind != D_DVDRW || (c[7] != 0 && c[7] != 0x10 && c[7] != 0x0E)) return ERR(5, 0x24, 0);
        p16(o, 2050 > 254 ? 250 : 0);
        o[4] = 0x32; o[5] = 0x0F; o[6] = 0; p32(o + 8, 0x030000); p32(o + 12, 0x030000 + DVD_BLOCKS - 1);
        return out(buf, len, r, o, 252);
    case 0xBD: o[1] = g_open_tray ? 0x10 : 0; return out(buf, len, r, o, 8);
    }
    return ERR(5, 0x20, 0);
}

UINT32 osim_cmd(const UINT8 *cdb, int dir, UINT8 *buf, UINT32 len, odev_res_t *res)
{
    odev_res_t none = { .nsense = 0 };
    (void)dir;
    if (!res) res = &none;
    pthread_mutex_lock(&g_m);
    if (!g_s.magic && g_kind != D_CDROM) g_s.magic = 0x314D4953;
    const UINT32 e = run(cdb, buf, len, res);
    if (getenv("OSIM_LOG"))
        serial_printf("[osim] %02x %02x%02x %02x%02x%02x%02x %02x%02x%02x%02x len %u -> %x/%02x got %u\n", (UINT64)cdb[0], (UINT64)cdb[1], (UINT64)cdb[2],
                      (UINT64)cdb[3], (UINT64)cdb[4], (UINT64)cdb[5], (UINT64)cdb[6], (UINT64)cdb[7], (UINT64)cdb[8], (UINT64)cdb[9],
                      (UINT64)cdb[10], (UINT64)len, (UINT64)e, (UINT64)(e ? g_ascq : 0), (UINT64)res->got);
    if (e) {
        res->sense[0] = 0x70; res->sense[2] = (UINT8)(e >> 8); res->sense[7] = 10; res->sense[12] = (UINT8)e; res->sense[13] = (UINT8)g_ascq;
        if (e == 0x0204 && g_ascq == 7) { const double t = now(); res->sense[15] = 0x80; p16(res->sense + 16, (UINT32)((t - g_busy_from) / (g_busy_to - g_busy_from) * 65535)); }
        res->nsense = 18;
    }
    pthread_mutex_unlock(&g_m);
    return e;
}
