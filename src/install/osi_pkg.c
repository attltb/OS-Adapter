/*
 * install/osi_pkg.c — §machine-pkg (2026-12-21 user · DESIGN-INSTALL-LAYOUT.md): machines with their disks, snapshots and
 * media as ONE file («Win98.osapkg»), to carry to another computer — what the boot USB does for «Install on This Computer»,
 * with a file in its place.
 *
 * Inside the file is an install folder's content (machines/… · disks/…), its references already as a new install needs them
 * (osi_import.c reads the source, names the files, rewrites the settings).  Bringing it in = the chosen part unpacked into
 * OSI_PKG_STAGE inside the install folder and then taken into it by osi_import.c's own rules (names already there · a medium
 * already there · one identity) — on one volume, so by renaming: no second copy, no second space.
 *
 * A package comes from someone else: every name is checked, nothing in it can name a file of this computer, and a machine
 * folder's OSAENV (environment variables for the VMM — a diagnostic of ours) neither goes in nor comes out.
 *
 * The file:  "OSAPKG1\n" · blocks · the index (text) · the trailer.  Little-endian.
 *   block    u64 at · u32 stored · u32 crc32(at, stored, data) · data        (at = its place in the file; what no block covers is zero)
 *   index    lines, tab-separated:   machine NAME OWN NOTE ·  media KEY FILES BYTES IMAGES AT ·
 *            file KIND(d disk · m medium · x a disk's record · f of a machine) SETS(0/1: under a media key) MACHINES(numbers, «,» · -)
 *                 SIZE MTIME OFFSET STORED(blocks with their heads) PATH
 *   trailer  u64 index offset · u32 its length · u32 its crc32 · "OSAPKGE\n"     (24 bytes: a file cut short has none)
 */
#define _GNU_SOURCE
#include "osi.h"
#include "osi_import_int.h"
#ifdef _WIN32
#include "osi_posix_win.h"
#else
#include "osi_linux_int.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#define P (OSI_PATH_CAP + 600)
#define BLK (1u << 20)
#define HEAD "OSAPKG1\n"
#define TAIL "OSAPKGE\n"
#define TRAIL 24
#define INDEX_MAX (64u << 20)
#define NMACH 256
#define NMEDIA 64

static void say(char *err, size_t cap, const char *fmt, const char *a) { if (err && cap) snprintf(err, cap, fmt, a); }

static uint32_t crc32_of(uint32_t c, const void *b, size_t n)
{
    static uint32_t t[8][256];
    const unsigned char *p = b;
    if (!t[0][1]) {
        for (uint32_t i = 0; i < 256; i++) { uint32_t x = i; for (int k = 0; k < 8; k++) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1; t[0][i] = x; }
        for (int s = 1; s < 8; s++) for (int i = 0; i < 256; i++) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 255];
    }
    for (c = ~c; n >= 8; n -= 8, p += 8) {
        const uint32_t a = c ^ ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
        c = t[7][a & 255] ^ t[6][a >> 8 & 255] ^ t[5][a >> 16 & 255] ^ t[4][a >> 24] ^ t[3][p[4]] ^ t[2][p[5]] ^ t[1][p[6]] ^ t[0][p[7]];
    }
    while (n--) c = (c >> 8) ^ t[0][(c ^ *p++) & 255];
    return ~c;
}
static void put32(unsigned char *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> 8 * i); }
static void put64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> 8 * i); }
static uint32_t get32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t get64(const unsigned char *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }

static int write_all(int fd, const void *b, size_t n, uint64_t at)
{
    for (size_t o = 0; o < n; ) {
        ssize_t w = pwrite(fd, (const char *)b + o, n - o, (off_t)(at + o));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        o += (size_t)w;
    }
    return 0;
}
static int read_all(int fd, void *b, size_t n, uint64_t at)
{
    for (size_t o = 0; o < n; ) {
        ssize_t r = pread(fd, (char *)b + o, n - o, (off_t)(at + o));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        o += (size_t)r;
    }
    return 0;
}

/* A path in a package: machines/… or disks/…, every part a plain file name on every system. */
static int name_ok(const char *n)
{
    if (strncmp(n, "disks/", 6) && strncmp(n, "machines/", 9)) return 0;
    if (strlen(n) >= OSI_PATH_CAP) return 0;
    for (const char *p = n; ; p++) {
        const size_t l = strcspn(p, "/");
        if (!l || l > 255 || (p[0] == '.' && (l == 1 || (l == 2 && p[1] == '.')))) return 0;
        for (size_t i = 0; i < l; i++) if ((unsigned char)p[i] < 0x20 || strchr("\\:*?\"<>|", p[i])) return 0;
        p += l;
        if (!*p) return 1;
    }
}
/* a machine's name, as the Manager allows them (it goes into the boot menu) */
static int mname_ok(const char *n)
{
    const size_t l = strlen(n);
    if (!l || l > 63 || n[0] == '.' || n[0] == ' ' || n[l - 1] == '.' || n[l - 1] == ' ') return 0;
    for (size_t i = 0; i < l; i++) if ((unsigned char)n[i] < 0x20 || (unsigned char)n[i] > 0x7E || strchr("/\\:*?\"<>|$`", n[i])) return 0;
    return 1;
}
static int private_file(const char *n) { return !strcasecmp(n, "OSAENV") || !strcasecmp(n, "USBDISKS.INI"); }   /* (§usb-auto: serial numbers of this computer's disks) */

/* ---- making one ------------------------------------------------------------------------- */

typedef struct {
    int fd; uint64_t at;
    char *ix; size_t n, cap;
    osi_import_progress_fn cb; void *ctx; uint64_t done, total; const char *what;
    char *err; size_t ecap;
} out_t;

static int line(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static int line(out_t *o, const char *fmt, ...)
{
    va_list a;
    if (o->n + 4096 > o->cap) {
        char *n = realloc(o->ix, o->cap + (1u << 20));
        if (!n) { say(o->err, o->ecap, "out of memory%s", ""); return -1; }
        o->ix = n; o->cap += 1u << 20;
    }
    va_start(a, fmt);
    const int k = vsnprintf(o->ix + o->n, o->cap - o->n, fmt, a);
    va_end(a);
    if (k < 0 || (size_t)k >= o->cap - o->n || o->n + (size_t)k > INDEX_MAX) { say(o->err, o->ecap, "too many files for one package%s", ""); return -1; }
    o->n += (size_t)k;
    return 0;
}
static int wr_failed(out_t *o)
{
    if (errno == ENOSPC) say(o->err, o->ecap, "the drive is full%s", "");
    else if (errno == EFBIG) say(o->err, o->ecap, "the package passes 4 GB, more than FAT32 takes in one file: choose another drive%s", "");
    else say(o->err, o->ecap, "cannot write the package (%s)", strerror(errno));
    return -1;
}

static int block(out_t *o, unsigned char *b, size_t n, uint64_t at)      /* b has 16 bytes of room in front */
{
    unsigned char *h = b - 16;
    put64(h, at); put32(h + 8, (uint32_t)n);
    put32(h + 12, crc32_of(crc32_of(0, h, 12), b, n));
    if (write_all(o->fd, h, n + 16, o->at) != 0) return wr_failed(o);
    o->at += n + 16;
    return 0;
}

/* the index line's tail; `who` = the machines' numbers */
static int entry(out_t *o, char kind, int sets, const char *who, uint64_t size, int64_t mtime, uint64_t from, const char *name)
{
    if (!name_ok(name)) { say(o->err, o->ecap, "\"%s\" cannot go into a package: its name has a character some systems do not take", strchr(name, '/') + 1); return -1; }
    return line(o, "file\t%c\t%d\t%s\t%llu\t%lld\t%llu\t%llu\t%s\n", kind, sets, who, (unsigned long long)size, (long long)mtime,
                (unsigned long long)from, (unsigned long long)(o->at - from), name);
}

static int add_mem(out_t *o, char kind, int sets, const char *who, const char *data, size_t n, int64_t mtime, const char *name)
{
    static unsigned char b[BLK + 16];
    const uint64_t from = o->at;
    for (size_t at = 0; at < n; ) {
        const size_t k = n - at < BLK ? n - at : BLK;
        memcpy(b + 16, data + at, k);
        if (block(o, b + 16, k, at) != 0) return -1;
        at += k;
    }
    return entry(o, kind, sets, who, n, mtime, from, name);
}

/* image: a machine has it open, or a program writes it while we read = refused */
static int add_file(out_t *o, char kind, int sets, const char *who, const char *path, int image, int64_t mtime, const char *name)
{
    static unsigned char raw[BLK + 16]; unsigned char *b = raw + 16;
    static const unsigned char zero[4096];
    struct stat a, z;
    const uint64_t from = o->at;
    int fd = open(path, O_RDONLY | O_CLOEXEC), rc = -1;
    const char *base = strrchr(path, '/') + 1;
    if (fd < 0 || fstat(fd, &a) != 0) { say(o->err, o->ecap, image ? "%s cannot be read (is a machine using it?)" : "%s cannot be read", base); goto end; }
#ifndef _WIN32
    /* the machines' own lock (guest/disk/disk.c §pool-lock) — held while we read: none starts with it meanwhile */
    if (image && flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK) { say(o->err, o->ecap, "%s is in use by a machine: turn it off first", base); goto end; }
#else
    (void)image;
#endif
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    o->what = base;
    const uint64_t d0 = o->done;
    for (off_t at = 0; at < a.st_size; ) {
        if (o->cb && o->cb(o->ctx, o->done, o->total, o->what)) { say(o->err, o->ecap, "cancelled%s", ""); goto end; }
        off_t data = lseek(fd, at, SEEK_DATA);
        if (data < 0 && errno == ENXIO) break;                      /* only a hole is left */
        if (data > at) at = data & ~(off_t)4095;
        const size_t n = a.st_size - at < (off_t)BLK ? (size_t)(a.st_size - at) : BLK;
        if (read_all(fd, b, n, (uint64_t)at) != 0) { say(o->err, o->ecap, "%s cannot be read", base); goto end; }
        for (size_t p = 0; p < n; ) {                               /* runs of zero pages stay out, a short one between data does not */
            size_t s = p, e, gap = 0;
            while (s < n && n - s >= 4096 && !memcmp(b + s, zero, 4096)) s += 4096;
            for (e = s, p = s; p < n && gap < 65536; ) {
                const size_t k = n - p < 4096 ? n - p : 4096;
                if (memcmp(b + p, zero, k)) { e = p + k; gap = 0; } else gap += k;
                p += k;
            }
            if (e > s) {                                            /* (the head is written over the 16 bytes before it: they are out already, or zeros) */
                unsigned char keep[16];
                memcpy(keep, b + s - 16, 16);
                if (block(o, b + s, e - s, (uint64_t)at + s) != 0) goto end;
                memcpy(b + s - 16, keep, 16);
            }
        }
        at += (off_t)n;
        o->done += n;
    }
    o->done = d0 + (uint64_t)a.st_size;
    if (stat(path, &z) != 0 || z.st_size != a.st_size || z.st_mtim.tv_sec != a.st_mtim.tv_sec || z.st_mtim.tv_nsec != a.st_mtim.tv_nsec) {
        say(o->err, o->ecap, "%s changed while it was read: a machine or another program is using it", base); goto end; }
    rc = entry(o, kind, sets, who, (uint64_t)a.st_size, mtime < 0 ? (int64_t)a.st_mtim.tv_sec : mtime, from, name);
end:
    if (fd >= 0) close(fd);
    return rc;
}

static int add_tree(out_t *o, const char *who, const char *dir, const char *name, int top)
{
    DIR *d = opendir(dir); struct dirent *e; int rc = 0;
    if (!d) { say(o->err, o->ecap, "%s cannot be read", dir); return -1; }
    while (rc == 0 && (e = readdir(d))) {
        char x[P * 2], y[P * 2]; struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || (top && (imp_skip(e->d_name) || imp_is_ini(e->d_name) || private_file(e->d_name)))) continue;
        snprintf(x, sizeof x, "%s/%s", dir, e->d_name); snprintf(y, sizeof y, "%s/%s", name, e->d_name);
        if (lstat(x, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) rc = add_tree(o, who, x, y, 0);
        else if (S_ISREG(st.st_mode)) rc = add_file(o, 'f', 0, who, x, 0, -1, y);
    }
    closedir(d);
    return rc;
}

/* a settings file with its references as the new install needs them */
static int add_ini(out_t *o, imp_t *I, const char *who, const char *machine, const char *ini, const char *tmp)
{
    static char t[1 << 20];
    char p[P * 2], n[P * 2]; size_t l = 0; mach_t m; struct stat st;
    snprintf(p, sizeof p, "%s/machines/%s/%s", I->src, machine, ini);
    if (stat(p, &st) != 0) return 0;
    memset(&m, 0, sizeof m);
    FILE *f = fopen(tmp, "wb");
    int bad = !f || imp_ini(I, p, &m, f) != 0;
    if (f) bad |= fclose(f) != 0;
    if (bad || osi_plat_read(tmp, t, sizeof t, &l) != 0 || l == sizeof t) { unlink(tmp); say(o->err, o->ecap, "the settings of \"%s\" cannot be read", machine); return -1; }
    unlink(tmp);
    snprintf(n, sizeof n, "machines/%s/%s", machine, ini);
    return add_mem(o, 'f', 0, who, t, l, (int64_t)st.st_mtim.tv_sec, n);
}

static void parent_of(const char *path, char *dir, size_t cap)
{
    const char *s = strrchr(path, '/');
#ifdef _WIN32
    const char *b = strrchr(path, '\\');
    if (!s || (b && b > s)) s = b;
#endif
    if (!s) snprintf(dir, cap, ".");
    else snprintf(dir, cap, "%.*s", (int)(s == path ? 1 : s - path + (s[-1] == ':')), path);
}

/* the media key a file has in the package: its folder at the top of the pool, or «.» */
static void key_of(const char *name, char *key, size_t cap)
{
    const char *s = strchr(name, '/');
    if (s) snprintf(key, cap, "disks/%.*s", (int)(s - name > 250 ? 250 : s - name), name);
    else snprintf(key, cap, "disks/.");
}

int osi_pkg_export(const char *src, const char *file, const char *const *names, int n, const char *const *media, int nmedia,
                   osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    static imp_t I; static mach_t m[NMACH]; static osi_import_media_t x[NMEDIA];
    char a[P * 2], tmp[P + 32], tmp2[P + 32], dir[P], who[NMACH * 5];
    struct statvfs v; struct statfs fs;
    uint64_t need = 0, own[NMACH];
    int rc = -1;
    out_t o = { .fd = -1, .cb = cb, .ctx = ctx, .err = err, .ecap = cap };
    if (n > NMACH || nmedia > NMEDIA || !(n + nmedia) || imp_open(&I, src, "/") != 0) { say(err, cap, "cannot use %s", src); return -1; }
    snprintf(I.dst, sizeof I.dst, "%.*s/.nowhere", (int)sizeof I.dst - 16, I.src);   /* a new, empty install */
    I.fat = I.dense = 0;
    src = I.src;
    for (int i = 0; i < n; i++) {
        snprintf(a, sizeof a, "%s/machines/%s", src, names[i]);
        if (!mname_ok(names[i])) { say(err, cap, "\"%s\" is no machine name", names[i]); return -1; }
        if (!osi_plat_is_dir(a)) { say(err, cap, "no machine \"%s\"", names[i]); return -1; }
        if (imp_machine(&I, names[i], &m[i]) != 0) { say(err, cap, "the settings of \"%s\" cannot be read", names[i]); return -1; }
        if (m[i].phys || m[i].off_hdd || m[i].gone) { say(err, cap, "\"%s\" cannot be exported: a hard disk of it is a physical disk, on another drive or missing", names[i]); return -1; }
        own[i] = imp_tree_size(a, 1);
        need += own[i]; o.total += own[i];
    }
    if (nmedia && imp_all_hdds(&I) != 0) { say(err, cap, "%s cannot be read", src); return -1; }
    for (int i = 0; i < nmedia; i++) {
        memset(&x[i], 0, sizeof x[i]);
        const int deep = imp_key_dir(&I, media[i], a, sizeof a);
        I.set = i + 1;
        if (deep < 0 || imp_media_walk(&I, a, deep, 1, &x[i]) < 0) { say(err, cap, "\"%s\" cannot be read", media[i]); return -1; }
        const size_t top = strlen(!strncmp(media[i], "disks/", 6) ? I.src : I.root) + (strncmp(media[i], "disks/", 6) ? 1 : 7);
        if (deep && strlen(x[i].at) > top) memmove(x[i].at, x[i].at + top, strlen(x[i].at + top) + 1);
        else snprintf(x[i].at, sizeof x[i].at, ".");
    }
    I.set = 0;
    imp_settle(&I);
    for (int i = 0; i < I.nf; i++) { need += I.f[i].need; o.total += I.f[i].size; }
    parent_of(file, dir, sizeof dir);
    if (!osi_plat_is_dir(dir) || statvfs(dir, &v) != 0 || statfs(dir, &fs) != 0) { say(err, cap, "cannot write to %s", dir); return -1; }
    need += need / 4096 + (16u << 20);
    /* A source volume that writes a file's empty parts out (exFAT · FAT · NTFS, whose images are filled) says nothing of how much
     * goes into the package, where they take no space: there it is found out by writing (what is written goes again). */
    struct statfs sf;
    const unsigned long st = statfs(src, &sf) == 0 ? (unsigned long)sf.f_type : 0;
    const int known = !(st == 0x2011BAB0UL || st == 0x4d44UL || st == 0x7366746eUL || st == 0x5346544eUL || st == 0x65735546UL);
    if (known && need > (uint64_t)v.f_bavail * v.f_frsize) { say(err, cap, "not enough free space in %s", dir); return -1; }
    if (known && (unsigned long)fs.f_type == 0x4d44UL && need >= 0xFFFFFFFFull) { say(err, cap, "the package could pass 4 GB, more than FAT32 takes in one file: choose another drive%s", ""); return -1; }

    snprintf(tmp, sizeof tmp, "%s.making", file); snprintf(tmp2, sizeof tmp2, "%s.set", file);
    o.fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (o.fd < 0) { wr_failed(&o); return -1; }
    if (write_all(o.fd, HEAD, 8, 0) != 0) { wr_failed(&o); goto end; }
    o.at = 8;
    for (int i = 0; i < n; i++)
        if (line(&o, "machine\t%s\t%llu\t%s\n", names[i], (unsigned long long)own[i], m[i].off_media ? "an image on another disk is left out" : "") != 0) goto end;
    for (int i = 0; i < nmedia; i++) {                     /* by the names in the package: two keys may meet in «disks/.» */
        char k[300], q[300]; osi_import_media_t s = {0}; int first = -1;
        for (int j = 0; j < I.nf && first < 0; j++) if (I.f[j].sets >> i & 1) { key_of(I.f[j].name, k, sizeof k); first = j; }
        if (first < 0) continue;
        int dup = 0;
        for (int j = 0; j < I.nf; j++) {
            if (!I.f[j].sets) continue;
            key_of(I.f[j].name, q, sizeof q);
            if (strcmp(q, k)) continue;
            for (int b = 0; b < i; b++) dup |= I.f[j].sets >> b & 1;
            s.files++; s.bytes += I.f[j].size;
        }
        if (dup) continue;
        for (int b = i; b < nmedia; b++) {
            q[0] = 0;
            for (int j = 0; j < I.nf; j++) if (I.f[j].sets >> b & 1) { key_of(I.f[j].name, q, sizeof q); break; }
            if (!strcmp(q, k)) s.images += x[b].images;
        }
        if (line(&o, "media\t%s\t%d\t%llu\t%d\t%s\n", k, s.files, (unsigned long long)s.bytes, s.images, x[i].at) != 0) goto end;
    }
    for (int i = 0; i < I.nf; i++) {
        file_t *f = &I.f[i];
        char nm[P * 2]; size_t l = 0; int64_t mt = f->mtime;
        static char rec[17000];
        who[0] = 0;
        for (int k = 0; k < n; k++) for (int u = 0; u < m[k].nuse; u++) if (m[k].use[u] == i) snprintf(who + strlen(who), sizeof who - strlen(who), "%s%d", who[0] ? "," : "", k);
        if (!who[0]) snprintf(who, sizeof who, "-");
        const int has = imp_osaw_text(f->src, NULL, rec, sizeof rec, &l) == 0;     /* the snapshot guard's record: true for the copy, whose time is even */
        if (has) mt &= ~(int64_t)1;
        snprintf(nm, sizeof nm, "disks/%s", f->name);
        if (add_file(&o, f->hdd ? 'd' : 'm', f->sets != 0, who, f->src, f->hdd, mt, nm) != 0) goto end;
        snprintf(nm, sizeof nm, "disks/%s.osaw", f->name);
        if (has && add_mem(&o, 'x', f->sets != 0, who, rec, l, mt, nm) != 0) goto end;
    }
    static const char *const ini[] = { "TOPOLOGY.INI", "TOPOLOGY.DEFAULTS.INI", "SETUP.INI", "SETUP.DEFAULTS.INI" };
    for (int i = 0; i < n; i++) {
        char nm[P];
        const uint64_t d0 = o.done;
        snprintf(who, sizeof who, "%d", i);
        I.mach = names[i];
        for (int k = 0; k < 4; k++) if (add_ini(&o, &I, who, names[i], ini[k], tmp2) != 0) goto end;
        snprintf(a, sizeof a, "%s/machines/%s", src, names[i]); snprintf(nm, sizeof nm, "machines/%s", names[i]);
        if (add_tree(&o, who, a, nm, 1) != 0) goto end;
        o.done = d0 + own[i];
    }
    {
        unsigned char t[TRAIL];
        put64(t, o.at); put32(t + 8, (uint32_t)o.n); put32(t + 12, crc32_of(0, o.ix, o.n)); memcpy(t + 16, TAIL, 8);
        if (write_all(o.fd, o.ix, o.n, o.at) != 0 || write_all(o.fd, t, TRAIL, o.at + o.n) != 0 || fsync(o.fd) != 0) { wr_failed(&o); goto end; }
        const int c = close(o.fd);
        o.fd = -1;
        if (c != 0 || rename(tmp, file) != 0) { wr_failed(&o); goto end; }
    }
#ifndef _WIN32
    { struct stat st; if (geteuid() == 0 && stat(dir, &st) == 0 && st.st_uid) (void)!chown(file, st.st_uid, st.st_gid); }
#endif
    if (cb) cb(ctx, o.total, o.total, "");
    rc = 0;
end:
    if (o.fd >= 0) close(o.fd);
    if (rc) unlink(tmp);
    free(o.ix);
    return rc;
}

/* ---- reading one ------------------------------------------------------------------------ */

typedef struct { char *name, *who; char kind; int sets, want; uint64_t size, off, stored; int64_t mtime; } ent_t;
typedef struct {
    int fd; char *ix; ent_t *e; int ne;
    osi_import_t *m; int nm;
    osi_import_media_t *d; int nd;
} in_t;

static void in_close(in_t *r) { if (r->fd >= 0) close(r->fd); free(r->ix); free(r->e); free(r->m); free(r->d); memset(r, 0, sizeof *r); r->fd = -1; }
static int has_num(const char *who, int k)
{
    for (const char *p = who; *p && *p != '-'; ) { char *e; if (strtol(p, &e, 10) == k && e != p) return 1; if (*e != ',') break; p = e + 1; }
    return 0;
}

static int in_open(in_t *r, const char *file, char *err, size_t cap)
{
    unsigned char h[8], t[TRAIL];
    struct stat st;
    memset(r, 0, sizeof *r);
    r->fd = open(file, O_RDONLY | O_CLOEXEC);
    if (r->fd < 0 || fstat(r->fd, &st) != 0 || !S_ISREG(st.st_mode)) { say(err, cap, "%s cannot be read", file); goto bad; }
    if (st.st_size < 8 + TRAIL || read_all(r->fd, h, 8, 0) != 0 || memcmp(h, HEAD, 7)) { say(err, cap, "this is not an OS Adapter package%s", ""); goto bad; }
    if (memcmp(h, HEAD, 8)) { say(err, cap, "this package was made by a newer OS Adapter%s", ""); goto bad; }
    if (read_all(r->fd, t, TRAIL, (uint64_t)st.st_size - TRAIL) != 0 || memcmp(t + 16, TAIL, 8)) { say(err, cap, "the package is not whole: copy or download it again%s", ""); goto bad; }
    const uint64_t at = get64(t); const uint32_t n = get32(t + 8);
    if (n > INDEX_MAX || at < 8 || at != (uint64_t)st.st_size - TRAIL - n || !(r->ix = malloc((size_t)n + 1)) ||
        read_all(r->fd, r->ix, n, at) != 0 || crc32_of(0, r->ix, n) != get32(t + 12)) goto damaged;
    r->ix[n] = 0;
    int lines = 0;
    for (char *p = r->ix; (p = strchr(p, '\n')); p++) lines++;
    r->e = calloc((size_t)lines + 1, sizeof *r->e); r->m = calloc((size_t)lines + 1 < NMACH ? (size_t)lines + 1 : NMACH, sizeof *r->m); r->d = calloc(NMEDIA, sizeof *r->d);
    if (!r->e || !r->m || !r->d) goto damaged;
    for (char *l = r->ix, *z; *l; l = z) {
        char *f[10]; int k = 0;
        z = strchr(l, '\n');
        if (!z) goto damaged;
        *z++ = 0;
        for (char *p = l; k < 10; ) { f[k++] = p; p = strchr(p, '\t'); if (!p) break; *p++ = 0; }
        if (!strcmp(f[0], "machine") && k == 4 && r->nm < NMACH) {
            osi_import_t *m = &r->m[r->nm++];
            if (!mname_ok(f[1])) goto damaged;
            for (int i = 0; i < r->nm - 1; i++) if (!strcasecmp(r->m[i].name, f[1])) goto damaged;
            snprintf(m->name, sizeof m->name, "%s", f[1]); snprintf(m->note, sizeof m->note, "%s", f[3]);
        } else if (!strcmp(f[0], "media") && k == 6 && r->nd < NMEDIA) {
            osi_import_media_t *d = &r->d[r->nd++];
            if (!name_ok(f[1]) && strcmp(f[1], "disks/.")) goto damaged;
            snprintf(d->key, sizeof d->key, "%.263s", f[1]); snprintf(d->at, sizeof d->at, "%.1000s", f[5]);
            d->files = atoi(f[2]); d->bytes = strtoull(f[3], NULL, 10); d->images = atoi(f[4]);
        } else if (!strcmp(f[0], "file") && k == 9) {
            ent_t *e = &r->e[r->ne++];
            e->kind = f[1][0]; e->sets = f[2][0] == '1'; e->who = f[3]; e->size = strtoull(f[4], NULL, 10); e->mtime = strtoll(f[5], NULL, 10);
            e->off = strtoull(f[6], NULL, 10); e->stored = strtoull(f[7], NULL, 10); e->name = f[8];
            if (!name_ok(e->name) || e->size >> 62 || e->off < 8 || e->off > at || e->stored > at - e->off) goto damaged;
            if (e->kind == 'f') {                          /* a machine's file lies in that machine's folder */
                const long k2 = strtol(e->who, NULL, 10);
                if (k2 < 0 || k2 >= r->nm) goto damaged;
                const size_t ml = strlen(r->m[k2].name);
                if (strncmp(e->name, "machines/", 9) || strncmp(e->name + 9, r->m[k2].name, ml) || e->name[9 + ml] != '/') goto damaged;
                if (private_file(e->name + 10 + ml)) r->ne--;
                else r->m[k2].own += e->stored;
            } else if (strncmp(e->name, "disks/", 6)) goto damaged;
        } else if (!strcmp(f[0], "machine") || !strcmp(f[0], "media") || !strcmp(f[0], "file")) goto damaged;
    }
    return 0;
damaged:
    say(err, cap, "the package is damaged: copy or download it again%s", "");
bad:
    in_close(r);
    return -1;
}

/* the install folder `dst`'s volume knows no holes · takes no file of 4 GB */
static void target_kind(const char *dst, int *dense, int *fat)
{
    static imp_t I;
    *dense = *fat = 0;
    if (imp_open(&I, dst, dst) == 0) { *dense = I.dense; *fat = I.fat; }
}

int osi_pkg_list(const char *file, const char *dst, osi_import_t *out, int cap, osi_import_media_t *media, int mcap, int *nmedia, char *err, size_t errcap)
{
    in_t r; int dense, fat;
    if (in_open(&r, file, err, errcap) != 0) return -1;
    target_kind(dst, &dense, &fat);
    for (int i = 0; i < r.ne; i++) {
        const ent_t *e = &r.e[i];
        if (e->kind == 'f' || e->kind == 'x') continue;
        const uint64_t b = dense ? e->size : e->stored;
        for (int k = 0; k < r.nm; k++) {
            osi_import_t *m = &r.m[k];
            if (!has_num(e->who, k)) continue;
            if (e->kind == 'm') m->media += b;
            else if (m->ndisks < OSI_IMPORT_DISKS) { m->disk[m->ndisks] = i; m->disk_bytes[m->ndisks++] = b; }
            if (fat && e->size >= 0xFFFFFFFFull) snprintf(m->why, sizeof m->why, "FAT32 takes no file of 4 GB or more");
        }
    }
    int n = 0;
    for (; n < r.nm && n < cap; n++) out[n] = r.m[n];
    for (*nmedia = 0; *nmedia < r.nd && *nmedia < mcap; ++*nmedia) media[*nmedia] = r.d[*nmedia];
    in_close(&r);
    return n;
}

typedef struct { osi_import_progress_fn cb; void *ctx; uint64_t done, total; } prog_t;

static int unpack(in_t *r, const ent_t *e, const char *to, prog_t *g, char *err, size_t cap)
{
    static unsigned char b[BLK];
    unsigned char h[16];
    const char *base = strrchr(e->name, '/') + 1;
    int fd = open(to, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) goto wr;
#ifdef _WIN32
    if (e->size > e->stored) osi_win_sparse(fd);            /* §win-sparse: what no block covers takes no room */
#endif
    uint64_t last = 0;
    for (uint64_t at = e->off, end = e->off + e->stored; at < end; ) {
        if (g->cb && g->cb(g->ctx, g->done, g->total, base)) { say(err, cap, "cancelled%s", ""); goto bad; }
        if (end - at < 16 || read_all(r->fd, h, 16, at) != 0) goto damaged;
        const uint64_t w = get64(h); const uint32_t n = get32(h + 8);
        if (!n || n > BLK || n > end - at - 16 || w < last || w > e->size || n > e->size - w || read_all(r->fd, b, n, at + 16) != 0) goto damaged;
        if (crc32_of(crc32_of(0, h, 12), b, n) != get32(h + 12)) goto damaged;
        if (write_all(fd, b, n, w) != 0) goto wr;
        last = w + n;
        at += 16 + (uint64_t)n;
        g->done += 16 + (uint64_t)n;
        sync_file_range(fd, (off_t)w, n, SYNC_FILE_RANGE_WRITE);
    }
    if (ftruncate(fd, (off_t)e->size) != 0 || fsync(fd) != 0) goto wr;
    if (close(fd) != 0) { fd = -1; goto wr; }
    struct timespec ts[2] = { { e->mtime, 0 }, { e->mtime, 0 } };
    utimensat(AT_FDCWD, to, ts, 0);
    return 0;
damaged:
    say(err, cap, "the package is damaged at %s: copy or download it again", base); goto bad;
wr:
    { char m[200]; snprintf(m, sizeof m, "%.120s (%s)", base, strerror(errno)); say(err, cap, "cannot write %s", m); }
bad:
    if (fd >= 0) close(fd);
    return -1;
}

/* The folder a package is unpacked in: one import at a time (its lock file is held), cleared before and after. */
static int stage_take(const char *dst, char *stage, size_t cap, int make)
{
    char l[P + 64]; struct stat st; int fd;
    snprintf(stage, cap, "%s/" OSI_PKG_STAGE, dst);
    if (lstat(stage, &st) != 0 && !make) return -1;
    if (make && osi_plat_mkdirs(stage) != 0) return -1;
    if (lstat(stage, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    snprintf(l, sizeof l, "%s/lock", stage);
    fd = open(l, O_RDWR | O_CREAT | O_CLOEXEC, 0644);      /* (Windows: a second writer cannot open it) */
#ifndef _WIN32
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) { close(fd); return -2; }
#endif
    return fd < 0 ? -2 : fd;
}
static void stage_empty(const char *stage)
{
    char p[P + 64];
    snprintf(p, sizeof p, "%s/machines", stage); osi_plat_rm_tree(p);
    snprintf(p, sizeof p, "%s/disks", stage);    osi_plat_rm_tree(p);
}
static void stage_drop(const char *stage, int fd)
{
    char p[P + 64];
    stage_empty(stage);
    snprintf(p, sizeof p, "%s/lock", stage);
#ifdef _WIN32
    close(fd); unlink(p);
#else
    unlink(p); close(fd);
#endif
    rmdir(stage);
}
void osi_pkg_clean(const char *dst)
{
    char stage[P];
    const int fd = stage_take(dst, stage, sizeof stage, 0);
    if (fd >= 0) stage_drop(stage, fd);
}

int osi_pkg_import(const char *file, const char *dst, const char *const *names, int n, const char *const *media, int nmedia,
                   osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    in_t r; int dense, fat, rc = -1, lock = -1;
    char stage[P], p[P * 2];
    struct statvfs v;
    prog_t g = { cb, ctx, 0, 0 };
    uint64_t need = 0;
    if (!(n + nmedia)) { say(err, cap, "nothing chosen%s", ""); return -1; }
    if (in_open(&r, file, err, cap) != 0) return -1;
    target_kind(dst, &dense, &fat);
    for (int i = 0; i < n; i++) {
        int at = -1;
        for (int k = 0; k < r.nm; k++) if (!strcmp(r.m[k].name, names[i])) at = k;
        if (at < 0) { say(err, cap, "no machine \"%s\" in the package", names[i]); goto end; }
        for (int k = 0; k < r.ne; k++) r.e[k].want |= has_num(r.e[k].who, at);
    }
    for (int i = 0; i < nmedia; i++) {
        int hit = 0;
        for (int k = 0; k < r.nd; k++) hit |= !strcmp(r.d[k].key, media[i]);
        if (!hit) { say(err, cap, "no \"%s\" in the package", media[i]); goto end; }
        for (int k = 0; k < r.ne; k++) {
            char q[300];
            if (!r.e[k].sets) continue;
            key_of(r.e[k].name + 6, q, sizeof q);
            r.e[k].want |= !strcmp(q, media[i]);
        }
    }
    for (int k = 0; k < r.ne; k++) {
        const ent_t *e = &r.e[k];
        if (!e->want) continue;
        if (fat && e->size >= 0xFFFFFFFFull) { say(err, cap, "FAT32 takes no file of 4 GB or more: %s", e->name); goto end; }
        need += (dense ? e->size : e->stored) + 4096;
        g.total += e->stored;
    }
    lock = stage_take(dst, stage, sizeof stage, 1);
    if (lock == -2) { say(err, cap, "another package is being imported%s", ""); goto end; }
    if (lock < 0 || statvfs(dst, &v) != 0) { say(err, cap, "cannot write to %s", dst); goto end; }
    stage_empty(stage);
    if (need + OSI_IMPORT_SPARE > (uint64_t)v.f_bavail * v.f_frsize) { say(err, cap, "not enough free space for it%s", ""); goto end; }
    snprintf(p, sizeof p, "%s/machines", stage);
    if (osi_plat_mkdirs(p) != 0) { say(err, cap, "cannot write to %s", dst); goto end; }
    for (int i = 0; i < n; i++) {                          /* (a machine with no file of its own is still one) */
        snprintf(p, sizeof p, "%s/machines/%s", stage, names[i]);
        if (osi_plat_mkdirs(p) != 0) { say(err, cap, "cannot write to %s", dst); goto end; }
    }
    for (int k = 0; k < r.ne; k++) {
        if (!r.e[k].want) continue;
        snprintf(p, sizeof p, "%s/%s", stage, r.e[k].name);
        char *s = strrchr(p, '/');
        *s = 0;
        if (osi_plat_mkdirs(p) != 0) { say(err, cap, "cannot write %s", r.e[k].name); goto end; }
        *s = '/';
        if (unpack(&r, &r.e[k], p, &g, err, cap) != 0) goto end;
    }
    rc = imp_take(stage, dst, names, n, media, nmedia, err, cap);
#ifndef _WIN32
    { struct stat st; if (geteuid() == 0 && stat(dst, &st) == 0 && st.st_uid) osi_linux_give_roots_to(dst, st.st_uid, st.st_gid); }
#endif
    if (rc == 0 && cb) cb(ctx, g.total, g.total, "");
end:
    if (lock >= 0) stage_drop(stage, lock);
    in_close(&r);
    return rc;
}
