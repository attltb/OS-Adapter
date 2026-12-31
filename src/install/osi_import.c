/*
 * install/osi_import.c — machines copied from one install folder into another, disks and all
 * (§bm-install · DESIGN-INSTALL-LAYOUT.md «클론 설치»): the boot USB's machines onto the computer.
 *
 * Unlike the Manager's Clone (same install, shared disks) everything a machine uses comes along: its folder with its
 * snapshots, its pool images with their write history (`.osaw` — the snapshot guard judges by it), and the image files
 * elsewhere on the source volume (a CD image on the USB).  A disk several machines share is copied once.  What is on
 * another disk cannot come: a drive is left empty and told; a hard disk keeps the machine out.
 *
 * Media (2026-12-18 user): the CDs and floppies that are NOT in a drive now matter as much — an installed game asks for its
 * disc.  The folders and images the user keeps on the source volume can come too, in their folders, under the new pool
 * («GAMES/X.ISO» → disks/GAMES/X.ISO): the Picker's first place, and `pool:/GAMES/X.ISO` holds wherever the folder is.
 *
 * §ins-move (2026-12-18 user): a whole install folder to another disk of the SAME computer (osi_move_run).  Everything in it
 * goes, under the names it has, and every copy is read back and compared.  References: into the folder → the new folder · to a
 * file elsewhere on the old disk (a CD in a drive) → the file comes along, into the pool · to another disk → as it is, it holds.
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
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

#define P (OSI_PATH_CAP + 600)
static void say(char *err, size_t cap, const char *fmt, const char *a) { if (err && cap) snprintf(err, cap, fmt, a); }
static int tick(imp_t *I) { return I->cb ? I->cb(I->ctx, I->done, I->total, I->what) : 0; }       /* ≠ 0 = stop */

/* ---- where a reference points -------------------------------------------------- */

/* how a reference names the source volume: guid = a GPT partition's · «SSSSSSSS-NN» (MBR) */
static void refs_of(imp_t *I, const char *guid)
{
    if (strlen(guid) == 36) snprintf(I->ref_gpt, sizeof I->ref_gpt, "gpt:%s:", guid);
    else if (strlen(guid) == 11) snprintf(I->ref_mbr, sizeof I->ref_mbr, "mbr:%.8s/%ld:", guid, strtol(guid + 9, NULL, 16));
}

#ifdef _WIN32
static void volume_of(imp_t *I)                            /* a drive letter: «D:» */
{
    char guid[64] = "";
    const char *test = getenv("OSA_IMPORT_PARTUUID");
    I->ref_gpt[0] = I->ref_mbr[0] = 0;
    snprintf(I->root, sizeof I->root, "%.2s", I->src);
    if (test) { snprintf(guid, sizeof guid, "%s", test); if (getenv("OSA_IMPORT_ROOT")) snprintf(I->root, sizeof I->root, "%s", getenv("OSA_IMPORT_ROOT")); }
    else osi_win_partuuid(I->src, guid, sizeof guid);
    refs_of(I, guid);
}
#else
static void volume_of(imp_t *I)
{
    struct stat st, up;
    char real[4096], t[64], disk[128], guid[64] = "";
    int part;
    I->root[0] = I->ref_gpt[0] = I->ref_mbr[0] = 0;
    if (!realpath(I->src, real) || stat(real, &st) != 0) return;
    for (;;) {                                             /* up to the mount point */
        char *s = strrchr(real, '/'), c[4096];
        if (!s || !real[1]) break;
        snprintf(c, sizeof c, "%.*s", s == real ? 1 : (int)(s - real), real);
        if (stat(c, &up) != 0 || up.st_dev != st.st_dev) break;
        snprintf(real, sizeof real, "%s", c);
    }
    snprintf(I->root, sizeof I->root, "%.*s", (int)sizeof I->root - 1, strcmp(real, "/") ? real : "");
    const char *test = getenv("OSA_IMPORT_PARTUUID");      /* the selftest: a folder stands in for the volume */
    if (test) { snprintf(guid, sizeof guid, "%s", test); if (getenv("OSA_IMPORT_ROOT")) snprintf(I->root, sizeof I->root, "%s", getenv("OSA_IMPORT_ROOT")); }
    else {
        char link[96], to[4096];
        snprintf(link, sizeof link, "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
        if (!realpath(link, to)) return;
        snprintf(t, sizeof t, "/dev/%.50s", strrchr(to, '/') + 1);
        if (osi_part_of(t, disk, sizeof disk, &part, guid, sizeof guid) != 0) return;
    }
    refs_of(I, guid);
}
#endif

static int drive_path(const char *v)                       /* «D:\\x»: written by the Manager on Windows */
{
#ifdef _WIN32
    return ((*v | 32) >= 'a' && (*v | 32) <= 'z') && v[1] == ':' && (v[2] == '\\' || v[2] == '/');
#else
    (void)v; return 0;
#endif
}

/* A setting's value → the file it names here.  0 = not a file reference, or one inside the machine folder (stays as it is) ·
 * 1 = `path` · -1 = on another volume · -2 = on this one, but gone. */
static int ref_file(const imp_t *I, int hdd, const char *v, char *path, size_t cap)
{
    const char *rest = NULL;
    struct stat st;
    if (I->take && strstr(v, "..")) {                      /* someone else's settings: no way out of the folder */
        for (const char *p = v; (p = strstr(p, "..")); p += 2) if ((p == v || strchr("/\\:", p[-1])) && (!p[2] || strchr("/\\", p[2]))) return -1;
    }
    if (!*v || !strncasecmp(v, "meta:", 5)) return 0;
    if (!strncasecmp(v, "pool:", 5)) { for (v += 5; *v == '/'; v++) ; snprintf(path, cap, "%s/disks/%s", I->src, v); }
    else if (!strncasecmp(v, "gpt:", 4) || !strncasecmp(v, "mbr:", 4)) {
        if (I->ref_gpt[0] && !strncasecmp(v, I->ref_gpt, strlen(I->ref_gpt))) rest = v + strlen(I->ref_gpt);
        if (I->ref_mbr[0] && !strncasecmp(v, I->ref_mbr, strlen(I->ref_mbr))) rest = v + strlen(I->ref_mbr);
        if (!rest) return -1;
        snprintf(path, cap, "%s%s%s", I->root, *rest == '/' ? "" : "/", rest);
    } else if (v[0] == '/' || (I->take && drive_path(v))) return hdd || I->take ? -1 : 0;           /* (an absolute path: a hand-made ini's) */
    else if (hdd) snprintf(path, cap, "%s/disks/%s", I->src, v);
    else return 0;
    for (int i = 0; I->take && i < I->nf; i++) if (!strcasecmp(I->f[i].src, path)) return 1;      /* (it may be in its new place already) */
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) ? 1 : -2;
}

static int exists_ci(const char *dir, const char *name)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    int hit = 0;
    while (d && !hit && (e = readdir(d))) hit = !strcasecmp(e->d_name, name);
    if (d) closedir(d);
    return hit;
}

/* «WIN95-C.IMG» free in `dir` · «WIN95-C-2.IMG» otherwise (sep «-»: before the extension · « »: a machine's name) */
static void free_name(const imp_t *I, const char *dir, const char *want, const char *sep, char *out, size_t cap)
{
    const char *dot = *sep == '-' ? strrchr(want, '.') : NULL;
    int stem = dot && dot > want ? (int)(dot - want) : (int)strlen(want);
    for (int k = 1; k < 1000; k++) {
        int used = 0;
        if (k == 1) snprintf(out, cap, "%s", want);
        else        snprintf(out, cap, "%.*s%s%d%s", stem > 200 ? 200 : stem, want, sep, k, want + stem);
        const size_t l = strlen(out);
        if (*sep == '-') for (int i = 0; i < I->nf; i++)     /* a file or a folder given out already */
            used |= I->f[i].name && !strncasecmp(I->f[i].name, out, l) && (!I->f[i].name[l] || I->f[i].name[l] == '/');
        if (!used && !exists_ci(dir, out)) return;
    }
}

/* `path` joins the files to copy (once) → its number, -1 = no */
static int file_add(imp_t *I, const char *path, int hdd)
{
    struct stat st;
    char pool[OSI_PATH_CAP + 16];
    const uint64_t set = I->set ? 1ull << (I->set - 1) : 0;
    for (int i = 0; i < I->nf; i++) if (!strcasecmp(I->f[i].src, path)) { I->f[i].hdd |= hdd; I->f[i].sets |= set; return i; }
    if (stat(path, &st) != 0) return -1;
    if (I->nf == I->cf) {
        file_t *n = realloc(I->f, (size_t)(I->cf + 256) * sizeof *n);
        if (!n) return -1;
        I->f = n; I->cf += 256;
    }
    file_t *f = &I->f[I->nf];
    memset(f, 0, sizeof *f);
    const size_t pl = (size_t)snprintf(pool, sizeof pool, "%s/disks/", I->src), rl = strlen(I->root);
    f->pooled = !strncasecmp(path, pool, pl);
    const char *rel = f->pooled ? path + pl : !strncmp(path, I->root, rl) ? path + rl : strrchr(path, '/');
    while (*rel == '/') rel++;
    if (strstr(rel, "../") || (I->take && (strstr(rel, "..\\") || strchr(rel, ':') || !f->pooled))) return -1;
    f->src = strdup(path); f->rel = strdup(rel);
    if (!f->src || !f->rel) return -1;
    f->hdd = hdd; f->sets = set; f->mtime = st.st_mtim.tv_sec;
    f->size = (uint64_t)st.st_size;
    uint64_t blk = (uint64_t)st.st_blocks * 512;
    f->need = !I->dense && blk < f->size ? blk : f->size;
    return I->nf++;
}

static void mach_use(mach_t *m, int f)
{
    if (!m || f < 0) return;
    for (int i = 0; i < m->nuse; i++) if (m->use[i] == f) return;
    if (m->nuse < (int)(sizeof m->use / sizeof *m->use)) m->use[m->nuse++] = f;
}

/* A CD image in several files: those beside it with its name (.mdf · .img · .sub · .bin …) and the ones its cue sheet names.
 * `m` = the machine whose drive it is in: every one of them is its file (12-30: a package's import brought the .ccd alone). */
static int medium_add(imp_t *I, const char *path, mach_t *m)
{
    const int at = file_add(I, path, 0);
    mach_use(m, at);
    char dir[P], p[P * 2], base[256], l[1024];
    const char *b = strrchr(path, '/') + 1, *dot = strrchr(b, '.');
    if (at < 0 || !dot || (strcasecmp(dot, ".cue") && strcasecmp(dot, ".mds") && strcasecmp(dot, ".ccd"))) return at;
    snprintf(dir, sizeof dir, "%.*s", (int)(b - path), path);
    snprintf(base, sizeof base, "%.*s", (int)(dot - b) + 1, b);
    DIR *d = opendir(dir); struct dirent *e; struct stat st;
    while (d && (e = readdir(d))) {
        if (strncasecmp(e->d_name, base, strlen(base))) continue;
        snprintf(p, sizeof p, "%s%s", dir, e->d_name);
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) mach_use(m, file_add(I, p, 0));
    }
    if (d) closedir(d);
    FILE *f = strcasecmp(dot, ".cue") ? NULL : fopen(path, "rb");
    while (f && fgets(l, sizeof l, f)) {
        char *q = l + strspn(l, " \t"), *z;
        if (strncasecmp(q, "FILE", 4) || !(q = strchr(q, '"')) || !(z = strchr(q + 1, '"'))) continue;
        *z = 0;
        snprintf(p, sizeof p, "%s%s", dir, q + 1);
        if (!strchr(q + 1, '/') && stat(p, &st) == 0 && S_ISREG(st.st_mode)) mach_use(m, file_add(I, p, 0));
    }
    if (f) fclose(f);
    return at;
}

/* ---- the user's media on the source volume ---------------------------------------- */

static int is_image(const char *n)
{
    static const char *const x[] = { ".iso", ".cue", ".mds", ".ccd", ".img", ".ima", ".vfd", ".flp", ".dsk", ".bin", ".mdf" };
    const char *d = strrchr(n, '.');
    for (unsigned i = 0; d && i < sizeof x / sizeof *x; i++) if (!strcasecmp(d, x[i])) return 1;
    return 0;
}
static int not_media(const imp_t *I, const char *n, int top)        /* ours, the OS's own, a disk image's record */
{
    static const char *const no[] = { "System Volume Information", "$RECYCLE.BIN", "lost+found", "FOUND.000", OSI_MARKER };
    static const char *const ours[] = { "boot", "boot.old", "boot.new", "machines", "manager", "disks", "drivers", "EFI" };
    const char *d = strrchr(n, '.');
    if (n[0] == '.' || (d && (!strcasecmp(d, ".osaw") || !strcasecmp(d, ".osapkg")))) return 1;
    for (unsigned i = 0; i < sizeof no / sizeof *no; i++) if (!strcasecmp(n, no[i])) return 1;
    for (unsigned i = 0; top && !strcmp(I->src, I->root) && i < sizeof ours / sizeof *ours; i++) if (!strcasecmp(n, ours[i])) return 1;
    return 0;
}

/* The folders below `dir` that have an image lying in them, each with the files beside it (a cue sheet's tracks) — a folder
 * without one is only passed through: photographs next to the CDs' folder stay.  deep 0: only the images lying in `dir`.
 * x: what is found is counted, and where it lies (`at` = the folder that has it all) · add: taken.  -1 = failed */
int imp_media_walk(imp_t *I, const char *dir, int deep, int add, osi_import_media_t *x)
{
    for (int pass = 0; pass < 2; pass++) {                           /* 0: is there an image?  1: the files */
        DIR *d = opendir(dir); struct dirent *e;
        int img = 0, rc = 0;
        while (d && rc == 0 && (e = readdir(d))) {
            char p[P * 2]; struct stat st;
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || not_media(I, e->d_name, 0)) continue;
            if ((size_t)snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= OSI_PATH_CAP || lstat(p, &st) != 0) continue;
            if (S_ISDIR(st.st_mode) && deep && pass == 0) {
                if (!strcmp(p, I->src)) continue;                    /* the install folder itself, deeper in the volume */
                rc = imp_media_walk(I, p, deep + 1, add, x);
            } else if (S_ISREG(st.st_mode) && (is_image(e->d_name) || (deep && pass))) {
                int hdd = 0;                                         /* a machine's hard disk is that machine's */
                for (int i = 0; i < I->nhd; i++) hdd |= !strcasecmp(I->hd[i], p);
                if (hdd) continue;
                img += is_image(e->d_name);
                if (!pass) continue;
                x->bytes += (uint64_t)st.st_size; x->files++;
                if (add && file_add(I, p, 0) < 0) rc = -1;
            }
        }
        if (d) closedir(d);
        if (rc != 0) return -1;
        if (!img) return 0;
        if (pass) continue;
        x->images += img;
        if (!x->at[0]) { snprintf(x->at, sizeof x->at, "%s", dir); continue; }
        size_t n = 0, cut = 0;                                       /* what the two paths have in common, whole names */
        for (; x->at[n] && x->at[n] == dir[n]; n++) if (x->at[n] == '/') cut = n;
        if ((!x->at[n] || x->at[n] == '/') && (!dir[n] || dir[n] == '/')) cut = n;
        x->at[cut] = 0;
    }
    return 0;
}

/* A medium's key: «GAMES» a folder at the top of the volume · «.» the images lying there · «disks/X» · «disks/.» the same in the pool. */
int imp_key_dir(const imp_t *I, const char *key, char *dir, size_t cap)
{
    const int pool = !strncmp(key, "disks/", 6);
    const char *k = pool ? key + 6 : key;
    if ((!pool && strcmp(I->src, I->root)) || !*k || strchr(k, '/') || !strcmp(k, "..") || (strcmp(k, ".") && not_media(I, k, !pool))) return -1;
    if (strcmp(k, ".")) snprintf(dir, cap, "%s%s/%s", pool ? I->src : I->root, pool ? "/disks" : "", k);
    else                snprintf(dir, cap, "%s%s", pool ? I->src : I->root, pool ? "/disks" : "");
    return strcmp(k, ".") != 0;                                      /* 1 = a whole folder */
}

int osi_import_media(const char *src, osi_import_media_t *out, int cap)
{
    static imp_t I; static char names[256][256];
    int k = 0;
    if (imp_open(&I, src, "/") != 0 || imp_all_hdds(&I) != 0) return -1;
    for (int pool = 0; pool < 2; pool++) {
        char at[P];
        snprintf(at, sizeof at, "%s%s", pool ? I.src : I.root, pool ? "/disks" : "");
        if (!pool && strcmp(I.src, I.root)) continue;                /* a folder on an OS's volume (not a boot USB): only its pool */
        int n = osi_plat_list_dirs(at, names, 255);
        snprintf(names[n++], 256, ".");
        for (int i = 0; i < n && k < cap; i++) {
            char dir[P]; osi_import_media_t *x = &out[k];
            memset(x, 0, sizeof *x);
            snprintf(x->key, sizeof x->key, "%s%.255s", pool ? "disks/" : "", names[i]);
            const int deep = imp_key_dir(&I, x->key, dir, sizeof dir);
            if (deep < 0 || imp_media_walk(&I, dir, deep, 0, x) != 0 || !x->images) continue;
            const size_t top = strlen(at) + 1;                       /* from the volume's (the pool's) top */
            if (deep && strlen(x->at) > top) memmove(x->at, x->at + top, strlen(x->at + top) + 1);
            else snprintf(x->at, sizeof x->at, "%s", deep ? names[i] : ".");
            k++;
        }
    }
    return k;
}

/* Where each file lands.  A hard disk and a loose file: a free name.  A folder keeps its inside as it is (a cue sheet names
 * its neighbours): it gets another name as a whole when a file of it would meet a different one.  A medium that is there
 * already — same place, size and time — is not copied again. */
static int same_there(const imp_t *I, const file_t *f, const char *rel)
{
    char p[P * 2]; struct stat st;
    snprintf(p, sizeof p, "%s/disks/%s", I->dst, rel);
    if (lstat(p, &st) != 0) return 0;
    const int64_t d = (int64_t)st.st_mtim.tv_sec - f->mtime;
    return S_ISREG(st.st_mode) && (uint64_t)st.st_size == f->size && d >= -2 && d <= 2 ? 1 : -1;
}
void imp_settle(imp_t *I)
{
    char dir[OSI_PATH_CAP + 16], nm[P], top[256], as[300];
    snprintf(dir, sizeof dir, "%s/disks", I->dst);
    for (int i = 0; i < I->nf; i++) {
        file_t *f = &I->f[i];
        if (f->name) continue;
        const char *sl = strchr(f->rel, '/');
        if (f->hdd || !sl) {
            const char *b = strrchr(f->rel, '/');
            snprintf(nm, sizeof nm, "%.250s", b ? b + 1 : f->rel);
            int given = 0;
            for (int k = 0; k < i; k++) given |= I->f[k].name && !strcasecmp(I->f[k].name, nm);
            if (!f->hdd && !given && same_there(I, f, nm) == 1) f->there = 1;
            else { snprintf(top, sizeof top, "%s", nm); free_name(I, dir, top, "-", nm, sizeof nm); }
            f->name = strdup(nm);
            continue;
        }
        const size_t tl = (size_t)(sl - f->rel) + 1;               /* «GAMES/» */
        int clash = 0;
        #define MATE(g) (!(g)->name && !(g)->hdd && (g)->pooled == f->pooled && !strncasecmp((g)->rel, f->rel, tl))
        for (int k = 0; k < I->nf; k++) {
            if (I->f[k].name && !strncasecmp(I->f[k].name, f->rel, tl)) clash = 1;
            if (MATE(&I->f[k]) && same_there(I, &I->f[k], I->f[k].rel) < 0) clash = 1;
        }
        snprintf(top, sizeof top, "%.*s", (int)(tl - 1 > 250 ? 250 : tl - 1), f->rel);
        snprintf(as, sizeof as, "%s", top);
        if (clash) free_name(I, dir, top, "-", as, sizeof as);
        for (int k = I->nf - 1; k >= i; k--) if (MATE(&I->f[k])) {  /* (f itself last: MATE reads it) */
            snprintf(nm, sizeof nm, "%s/%s", as, I->f[k].rel + tl);
            I->f[k].there = !clash && same_there(I, &I->f[k], nm) == 1;
            I->f[k].name = strdup(nm);
        }
    }
    for (int i = 0; i < I->nf; i++) if (I->f[i].there) I->f[i].need = I->f[i].size = 0;
}

/* ---- the settings ---------------------------------------------------------------- */

static char *trimmed(char *s) { while (*s == ' ' || *s == '\t') s++; for (size_t n = strlen(s); n && strchr(" \t\r\n", s[n - 1]); ) s[--n] = 0; return s; }

/* §ins-move: a path of the computer's Linux («/mnt/data/OS Adapter/disks/x») that lies in the install folder → what follows the folder */
static const char *abs_inside(const imp_t *I, const char *v)
{
    const size_t o = strlen(I->old_abs), rl = strlen(I->root);
    if (drive_path(v)) {
        static char t[P];
        snprintf(t, sizeof t, "%s", v);
        for (char *c = t; *c; c++) if (*c == '\\') *c = '/';
        return !strncasecmp(t, I->src, strlen(I->src)) && (t[strlen(I->src)] == '/' || !t[strlen(I->src)]) ? t + strlen(I->src) : NULL;
    }
    if (*v != '/') return NULL;
    if (o && *I->old_abs == '/' && !strncmp(v, I->old_abs, o) && (v[o] == '/' || !v[o])) return v + o;
    const char *rel = !strncmp(I->src, I->root, rl) ? I->src + rl : "", *q = rel[0] && rel[1] ? strstr(v, rel) : NULL;
    if (q && (q[strlen(rel)] == '/')) {                    /* mounted somewhere we do not know: believed when it is there */
        char p[P]; struct stat st;
        snprintf(p, sizeof p, "%s%s", I->src, q + strlen(rel));
        if (stat(p, &st) == 0) return q + strlen(rel);
    }
    return NULL;
}

/* One settings file read line by line: what it names goes into `m`; with `out`, the file as the new install needs it. */
int imp_ini(imp_t *I, const char *path, mach_t *m, FILE *out)
{
    FILE *in = fopen(path, "rb");
    char line[4096], sec[64] = "", t[4096];
    const char *b = strrchr(path, '/') + 1;
    const int topo = !strncasecmp(b, "TOPOLOGY", 8), live = !strcasecmp(b, "TOPOLOGY.INI");
    if (!in) return errno == ENOENT ? 0 : -1;
    while (fgets(line, sizeof line, in)) {
        snprintf(t, sizeof t, "%s", line);
        char *k = trimmed(t), *eq = strchr(k, '='), file[P];
        if (*k == '[') snprintf(sec, sizeof sec, "%s", k);
        if (!eq || *k == ';' || *k == '#' || *k == '[') { if (out) fputs(line, out); continue; }
        *eq = 0;
        char *v = trimmed(eq + 1);
        k = trimmed(k);
        const int hdd = topo && !strncasecmp(sec, "[hdd.", 5);
        if (topo) { char *c = strstr(v, " ;"); if (c) { *c = 0; v = trimmed(v); } }
        if (hdd && live && !strncasecmp(k, "identity_", 9)) m->phys = 1;
        if (I->move && (*v == '/' || drive_path(v))) {
            const char *in_it = abs_inside(I, v); struct stat st;
            if (!in_it) { if (out) fputs(line, out); continue; }
            snprintf(file, sizeof file, "%s%s", I->src, in_it);
            if (!(topo && !strncmp(in_it, "/disks/", 7) && stat(file, &st) == 0 && S_ISREG(st.st_mode))) {
                if (out && I->new_abs[0] && (*v == '/') == (I->new_abs[0] == '/')) fprintf(out, "%s = %s%s\n", k, I->new_abs, in_it);
                else if (out) fprintf(out, "; %s = %s\n", k, v);          /* the new place has no path there: the setting's default */
                continue;
            }
            snprintf(t, sizeof t, "%s", line);             /* an image of the pool by its path → by its name */
            k = trimmed(t); *strchr(k, '=') = 0; k = trimmed(k);
            static char by[P]; snprintf(by, sizeof by, "pool:%s", in_it + 6); v = by;
        }
        if (!I->move && !topo && (!strcasecmp(k, "snapshot_dir") || !strcasecmp(k, "capture_dir"))) continue;     /* a folder outside the machine's */
        if (hdd && strcasecmp(k, "image")) { if (out) fputs(line, out); continue; }
        int r = ref_file(I, hdd, v, file, sizeof file);
        if (r == 0) { if (out) fputs(line, out); continue; }
        if (I->move && r < 0) { if (out) fputs(line, out); continue; }      /* another disk of this computer · gone before */
        if (I->move && r == 1 && !hdd && I->mach) {        /* a file of the machine's own folder, by its place on the disk */
            char own[P]; const size_t l = (size_t)snprintf(own, sizeof own, "%s/machines/%s/", I->src, I->mach);
            if (!strncmp(file, own, l)) { if (out) fprintf(out, "%s = meta:/%s\n", k, file + l); continue; }
        }
        if (r == 1) {
            const int f = hdd ? file_add(I, file, 1) : medium_add(I, file, m);
            if (f < 0) { fclose(in); return -1; }
            mach_use(m, f);
            if (I->fat && hdd && I->f[f].size >= 0xFFFFFFFFull) m->big = 1;
            if (out) fprintf(out, "%s = %s%s\n", k, hdd ? "" : "pool:/", I->f[f].name ? I->f[f].name : "");
        } else {
            if (hdd) { if (live) { if (r == -1) m->off_hdd = 1; else m->gone = 1; snprintf(m->miss, sizeof m->miss, "%.200s", v); } if (out) fputs(line, out); }
            else {                                          /* an empty drive / the built-in picture */
                if (live || !topo) { m->off_media++; snprintf(m->miss, sizeof m->miss, "%.200s", v); }
                if (out) { if (topo) fprintf(out, "%s =\n", k); else fprintf(out, "; %s = %s\n", k, v); }
            }
        }
    }
    int bad = ferror(in);
    fclose(in);
    return bad ? -1 : 0;
}

static const char *const INIS[] = { "TOPOLOGY.INI", "TOPOLOGY.DEFAULTS.INI", "SETUP.INI", "SETUP.DEFAULTS.INI" };
int imp_is_ini(const char *n) { for (int i = 0; i < 4; i++) if (!strcasecmp(n, INIS[i])) return 1; return 0; }
int imp_skip(const char *n) { return n[0] == '.' || !strncasecmp(n, "HLOG", 4) || !strncasecmp(n, "HOSTLOG", 7); }

uint64_t imp_tree_size(const char *dir, int top)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    uint64_t n = 0;
    while (d && (e = readdir(d))) {
        char p[P]; struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || (top && imp_skip(e->d_name))) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) n += imp_tree_size(p, 0);
        else if (S_ISREG(st.st_mode)) n += ((uint64_t)st.st_size + 4095) & ~4095ull;
    }
    if (d) closedir(d);
    return n;
}

int imp_machine(imp_t *I, const char *name, mach_t *m)
{
    memset(m, 0, sizeof *m);
    I->mach = name;
    for (int i = 0; i < 4; i++) {
        char p[P];
        snprintf(p, sizeof p, "%s/machines/%s/%s", I->src, name, INIS[i]);
        if (imp_ini(I, p, m, NULL) != 0) return -1;
    }
    return 0;
}

/* the hard disks of every machine on the source (copied or not): they are not media */
int imp_all_hdds(imp_t *I)
{
    static char names[256][256];
    static mach_t m; static imp_t all;
    if (imp_open(&all, I->src, "/") != 0) return -1;
    const int n = osi_list_machines(I->src, names, 256);
    for (int i = 0; i < n; i++) if (names[i][0] != '.') imp_machine(&all, names[i], &m);
    if (!(I->hd = calloc((size_t)all.nf + 1, sizeof *I->hd))) return -1;
    for (int i = 0; i < all.nf; i++) if (all.f[i].hdd && (I->hd[I->nhd] = strdup(all.f[i].src))) I->nhd++;
    return 0;
}

int imp_open(imp_t *I, const char *src, const char *dst)
{
    struct statfs f;
    char at[OSI_PATH_CAP];
    for (int i = 0; i < I->nf; i++) { free(I->f[i].src); free(I->f[i].rel); free(I->f[i].name); }
    for (int i = 0; i < I->nhd; i++) free(I->hd[i]);
    free(I->f); free(I->hd);
    memset(I, 0, sizeof *I);
    if (snprintf(I->src, sizeof I->src, "%s", src) >= (int)sizeof I->src || snprintf(I->dst, sizeof I->dst, "%s", dst) >= (int)sizeof I->dst) return -1;
#ifdef _WIN32                                                /* one spelling: «D:/OS Adapter» */
    for (char *c = I->src; *c; c++) if (*c == '\\') *c = '/';
    for (char *c = I->dst; *c; c++) if (*c == '\\') *c = '/';
    for (size_t l = strlen(I->src); l > 2 && I->src[l - 1] == '/'; ) I->src[--l] = 0;
#endif
    snprintf(at, sizeof at, "%s", dst);                     /* not made yet: the volume it will be on */
    while (statfs(at, &f) != 0) { char *s = strrchr(at, '/'); if (!s || s == at) { snprintf(at, sizeof at, "/"); if (statfs(at, &f) != 0) return -1; break; } *s = 0; }
    unsigned long t = (unsigned long)f.f_type;
    I->fat = t == 0x4d44UL;
    I->dense = I->fat || t == 0x2011BAB0UL || t == 0x7366746eUL || t == 0x5346544eUL || t == 0x65735546UL;
#ifdef _WIN32
    if (I->dense && osi_win_holes(at)) I->dense = 0;        /* §win-sparse: as the Manager's own new images on Windows */
#endif
    volume_of(I);
    return 0;
}

int osi_import_list(const char *src, const char *dst, osi_import_t *out, int cap)
{
    static imp_t I; static char names[256][256];
    if (imp_open(&I, src, dst) != 0) return -1;
    int n = osi_list_machines(src, names, 256), k = 0;
    for (int i = 0; i < n && k < cap; i++) {
        char p[P]; mach_t m;
        osi_import_t *x = &out[k];
        if (names[i][0] == '.') continue;
        memset(x, 0, sizeof *x);
        snprintf(x->name, sizeof x->name, "%.255s", names[i]);
        if (imp_machine(&I, names[i], &m) != 0) { snprintf(x->why, sizeof x->why, "its settings cannot be read"); k++; continue; }
        snprintf(p, sizeof p, "%s/machines/%.255s", src, names[i]);
        x->own = imp_tree_size(p, 1);
        for (int u = 0; u < m.nuse && x->ndisks < OSI_IMPORT_DISKS; u++) {
            if (!I.f[m.use[u]].hdd) { x->media += I.f[m.use[u]].need; continue; }
            x->disk[x->ndisks] = m.use[u];
            x->disk_bytes[x->ndisks++] = I.f[m.use[u]].need;
        }
        if (m.phys)         snprintf(x->why, sizeof x->why, "uses a physical disk of one computer");
        else if (m.off_hdd) snprintf(x->why, sizeof x->why, "its hard disk image is on another disk");
        else if (m.gone)    snprintf(x->why, sizeof x->why, "its hard disk image is missing");
        else if (m.big)     snprintf(x->why, sizeof x->why, "FAT32 takes no file of 4 GB or more");
        else if (m.off_media) snprintf(x->note, sizeof x->note, "an image on another disk is left out");
        k++;
    }
    return k;
}

/* ---- the copy ---------------------------------------------------------------------- */

/* §ins-move: the copy read back from its disk, against the original.  0 = the same */
static int same_data(imp_t *I, const char *a, const char *b, char *err, size_t cap)
{
    static unsigned char x[1 << 20], y[1 << 20] __attribute__((aligned(4096)));
    struct stat sa, sb;
    char what[256];
    #ifdef _WIN32
    int p = open(a, O_RDONLY | O_CLOEXEC), q = osi_open_uncached(b), rc = -1;
    #define WHOLE(n) (((n) + 4095) & ~(size_t)4095)        /* (whole pages are asked for; the file's end cuts the answer) */
#else
    int p = open(a, O_RDONLY | O_CLOEXEC), q = open(b, O_RDONLY | O_CLOEXEC), rc = -1;
    #define WHOLE(n) (n)
#endif
    off_t at = 0;
    snprintf(what, sizeof what, "%s", I->what);
    if (strncmp(what, "check: ", 7)) snprintf(I->what, sizeof I->what, "check: %.240s", what);
    if (p < 0 || q < 0 || fstat(p, &sa) != 0 || fstat(q, &sb) != 0) { say(err, cap, "cannot read back %s", strrchr(b, '/') + 1); goto end; }
    if (sa.st_size != sb.st_size) goto differs;
    posix_fadvise(q, 0, 0, POSIX_FADV_DONTNEED);           /* (it is on the disk: fsync) — not from memory */
    posix_fadvise(q, 0, 0, POSIX_FADV_SEQUENTIAL);
    while (at < sa.st_size) {
        if (tick(I)) { say(err, cap, "cancelled%s", ""); goto end; }
        off_t da = lseek(p, at, SEEK_DATA), db;             /* where either has something: a hole reads as zeros */
        if (da < 0) da = errno == ENXIO ? sa.st_size : at;
        db = lseek(q, at, SEEK_DATA);
        if (db < 0) db = errno == ENXIO ? sa.st_size : at;
        if (db < da) da = db;
        if (da > at) { at = da & ~(off_t)4095; if (da >= sa.st_size) break; }
        const size_t want = sa.st_size - at < (off_t)sizeof x ? (size_t)(sa.st_size - at) : sizeof x;
        for (size_t o = 0; o < want; ) { ssize_t n = pread(p, x + o, want - o, at + (off_t)o); if (n < 0 && errno == EINTR) continue; if (n <= 0) { say(err, cap, "cannot read %s", a); goto end; } o += (size_t)n; }
        for (size_t o = 0; o < want; ) { ssize_t n = pread(q, y + o, WHOLE(want - o), at + (off_t)o); if (n < 0 && errno == EINTR) continue; if (n <= 0) { say(err, cap, "cannot read back %s", strrchr(b, '/') + 1); goto end; } o += (size_t)n; }
        if (memcmp(x, y, want)) goto differs;
        at += (off_t)want;
        I->done += want;
    }
    rc = 0; goto end;
differs:
    say(err, cap, "the copy of %s is not the same - the new disk may be failing", strrchr(b, '/') + 1);
end:
    if (p >= 0) close(p);
    if (q >= 0) close(q);
    snprintf(I->what, sizeof I->what, "%s", what);
    return rc;
}

static int copy_data(imp_t *I, const char *a, const char *b, int holes, char *err, size_t cap)
{
    static unsigned char buf[1 << 20];
    static const unsigned char zero[4096];
    struct stat st;
    int in = open(a, O_RDONLY | O_CLOEXEC), out = -1, rc = -1;
    off_t at = 0;
    if (in < 0 || fstat(in, &st) != 0) { say(err, cap, "cannot read %s", a); goto end; }
    out = open(b, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) goto wr;
#ifdef _WIN32
    if (holes) osi_win_sparse(out);
#endif
    posix_fadvise(in, 0, 0, POSIX_FADV_SEQUENTIAL);
    while (at < st.st_size) {
        if (tick(I)) { say(err, cap, "cancelled%s", ""); goto end; }
        off_t data = lseek(in, at, SEEK_DATA);
        if (data < 0 && errno == ENXIO) data = st.st_size;       /* only a hole is left */
        if (data > at && holes) { at = data & ~(off_t)4095; if (at >= st.st_size) break; }
        ssize_t n = pread(in, buf, sizeof buf, at);
        if (n < 0) { if (errno == EINTR) continue; say(err, cap, "cannot read %s", a); goto end; }
        if (!n) { say(err, cap, "%s ended early", a); goto end; }
        for (ssize_t o = 0; o < n; ) {                           /* runs of zero pages stay holes where the volume has them */
            ssize_t e = o;
            if (holes) {
                while (o < n && n - o >= 4096 && !memcmp(buf + o, zero, 4096)) o += 4096;
                for (e = o; e < n && !(n - e >= 4096 && !memcmp(buf + e, zero, 4096)); ) e += n - e < 4096 ? n - e : 4096;
            } else e = n;
            while (o < e) {
                ssize_t w = pwrite(out, buf + o, (size_t)(e - o), at + o);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) goto wr;
                o += w;
            }
        }
        at += n;
        I->done += (uint64_t)n;
        sync_file_range(out, at - n, n, SYNC_FILE_RANGE_WRITE);  /* keep the disk busy: no minute-long fsync at the end */
    }
    if (ftruncate(out, st.st_size) != 0 || fsync(out) != 0) goto wr;
    if (close(out) != 0) { out = -1; goto wr; }
    out = -1; rc = 0; goto end;
wr: {
        char m[160]; snprintf(m, sizeof m, "cannot write %.80s (%s)", strrchr(b, '/') + 1, strerror(errno)); say(err, cap, "%s", m);
    }
end:
    if (rc == 0 && I->move) rc = same_data(I, a, b, err, cap);
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    if (rc) unlink(b);
    return rc;
}

static int copy_tree(imp_t *I, const char *a, const char *b, int top, char *err, size_t cap)
{
    DIR *d = opendir(a);
    struct dirent *e;
    int rc = 0;
    if (!d || (mkdir(b, 0755) != 0 && errno != EEXIST)) { if (d) closedir(d); say(err, cap, "cannot make %s", b); return -1; }
    while (rc == 0 && (e = readdir(d))) {
        char x[P * 2], y[P * 2]; struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || (top && ((!I->move && imp_skip(e->d_name)) || imp_is_ini(e->d_name)))) continue;
        snprintf(x, sizeof x, "%s/%s", a, e->d_name);
        snprintf(y, sizeof y, "%s/%s", b, e->d_name);
        if (lstat(x, &st) != 0) continue;
        if (I->move && S_ISLNK(st.st_mode)) { say(err, cap, "%s is a link: it cannot be moved along", x); rc = -1; break; }
        if (I->take) { if (rename(x, y) != 0) { say(err, cap, "cannot put %s in place", e->d_name); rc = -1; } }
        else if (S_ISDIR(st.st_mode)) rc = copy_tree(I, x, y, 0, err, cap);
        else if (S_ISREG(st.st_mode)) {
            rc = copy_data(I, x, y, 0, err, cap);
            struct timespec ts[2] = { st.st_mtim, st.st_mtim };
            if (rc == 0) utimensat(AT_FDCWD, y, ts, 0);
        }
    }
    closedir(d);
    return rc;
}

/* An image's write history, true for the copy: same id and generations, the copy's own size and time (a whole, even second:
 * every volume keeps that).  A source that changed after its last close keeps its old figures — the guard then says so. */
int imp_osaw_text(const char *a, const char *b, char *out, size_t cap, size_t *len_out)
{
    char p[P * 2 + 8], t[256];
    static char txt[16384];
    struct stat sa, sb;
    size_t n = 0, o = 0;
    unsigned long long size = 0; long long s = 0, ns = 0; int open = 0;
    if (stat(a, &sa) != 0) return -1;
    struct timespec ts[2] = { { sa.st_mtim.tv_sec & ~1L, 0 }, { sa.st_mtim.tv_sec & ~1L, 0 } };
    if (b) utimensat(AT_FDCWD, b, ts, 0);
    else { sb = sa; sb.st_mtim = ts[0]; }                  /* (no copy yet: it will get this time) */
    snprintf(p, sizeof p, "%s.osaw", a);
    if ((b && stat(b, &sb) != 0) || osi_plat_read(p, txt, sizeof txt - 1, &n) != 0) return -1;
    txt[n] = 0;
    for (char *l = txt; *l; l += strcspn(l, "\n"), l += *l == '\n') {
        sscanf(l, "size = %llu", &size); sscanf(l, "mtime = %lld.%lld", &s, &ns);
        if (!strncmp(l, "open_by = ", 10) && !strchr("\r\n", l[10])) open = 1;
    }
    const int same = !open && size == (unsigned long long)sa.st_size && s == (long long)sa.st_mtim.tv_sec &&
#ifdef _WIN32
                     (!ns || ns / 100 == (long long)sa.st_mtim.tv_nsec / 100);       /* (the VMM notes whole seconds there · a FILETIME counts 100 ns) */
#else
                     ns == (long long)sa.st_mtim.tv_nsec;
#endif
    for (char *l = txt; *l; ) {
        size_t len = strcspn(l, "\n"); len += l[len] == '\n';
        int k = -1;
        if (same && !strncmp(l, "mtime = ", 8)) k = snprintf(t, sizeof t, "mtime = %lld.%09lld\n", (long long)sb.st_mtim.tv_sec, (long long)sb.st_mtim.tv_nsec);
        const size_t w = k < 0 ? len : (size_t)k;
        if (o + w > cap) return -1;
        memcpy(out + o, k < 0 ? l : t, w); o += w;
        l += len;
    }
    *len_out = o;
    return 0;
}
static void osaw_copy(const char *a, const char *b)
{
    static char out[17000];
    char p[P * 2 + 8]; size_t n = 0;
    if (imp_osaw_text(a, b, out, sizeof out, &n) != 0) return;
    snprintf(p, sizeof p, "%s.osaw", b);
    osi_plat_write_atomic(p, out, n);
}

/* Two machines with one identity in an install would take each other's writes for their own (the snapshot guard). */
static int id_taken(const char *dst, const char *id)
{
    static char names[256][256];
    int n = osi_list_machines(dst, names, 256);
    for (int i = 0; i < n; i++) {
        char p[P], t[2048]; size_t l = 0;
        if (names[i][0] == '.') continue;
        snprintf(p, sizeof p, "%s/machines/%.255s/MACHINE.INI", dst, names[i]);
        if (osi_plat_read(p, t, sizeof t - 1, &l) == 0 && (t[l] = 0, strcasestr(t, id))) return 1;
    }
    return 0;
}
static void id_settle(const char *dst, const char *mdir)
{
    char p[P * 2 + 16], id[64] = "", nid[64]; static char t[4096], out[4300]; size_t n = 0;
    snprintf(p, sizeof p, "%s/MACHINE.INI", mdir);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return;
    t[n] = 0;
    char *q = strstr(t, "\nid"); if (!q) return;
    q += 3; while (*q == ' ' || *q == '=' || *q == '\t') q++;
    size_t l = strcspn(q, " \t\r\n");
    if (l < 8 || l >= sizeof id) return;
    memcpy(id, q, l); id[l] = 0;
    if (!id_taken(dst, id)) return;
    osi_plat_new_id(nid, sizeof nid);
    int o = snprintf(out, sizeof out, "%.*s%s%s", (int)(q - t), t, nid, q + l);
    osi_plat_write_atomic(p, out, (size_t)o);
}

/* disks/<name>'s folders */
static int make_parents(const char *dst, const char *name)
{
    char p[P * 2];
    snprintf(p, sizeof p, "%s/disks/%s", dst, name);
    char *s = strrchr(p, '/');
    *s = 0;
    return osi_plat_mkdirs(p);
}

static int bring_file(imp_t *I, file_t *f, char *err, size_t cap)
{
    char b[P * 2 + 32], c[P * 2];
    if (f->done || f->there) return 0;
    const char *base = strrchr(f->name, '/'); base = base ? base + 1 : f->name;
    snprintf(I->what, sizeof I->what, "%.250s", base);
    if (make_parents(I->dst, f->name) != 0) { say(err, cap, "cannot make the folder of %s", f->name); return -1; }
    snprintf(b, sizeof b, "%s/disks/.%.200s.making", I->dst, base);          /* (a power cut: the Manager clears it away) */
    snprintf(c, sizeof c, "%s/disks/%s", I->dst, f->name);
    if (I->take) {                                          /* it is on this volume already */
        char o[P * 2 + 8], q[P * 2 + 8];
        osaw_copy(f->src, f->src);
        if (rename(f->src, c) != 0) { say(err, cap, "cannot put %s in place", f->name); return -1; }
        f->done = 1;
        snprintf(o, sizeof o, "%s.osaw", f->src); snprintf(q, sizeof q, "%s.osaw", c);
        if (access(o, F_OK) == 0) rename(o, q);
        return 0;
    }
    const uint64_t at = I->done;
    if (copy_data(I, f->src, b, !I->dense, err, cap) != 0) return -1;
    if (rename(b, c) != 0) { unlink(b); say(err, cap, "cannot put %s in place", f->name); return -1; }
    f->done = 1;
    I->done = at + f->size * (I->move ? 2 : 1);
    osaw_copy(f->src, c);
    return 0;
}

/* a machine's settings, their references as the new install needs them */
static int settings_bring(imp_t *I, const char *name, const char *a, const char *b, const char *as, char *err, size_t cap)
{
    I->mach = name;
    for (int k = 0; k < 4; k++) {
        char x[P * 2 + 32], y[P * 2 + 32]; mach_t tmp; memset(&tmp, 0, sizeof tmp);
        snprintf(x, sizeof x, "%s/%s", a, INIS[k]); snprintf(y, sizeof y, "%s/%s", b, INIS[k]);
        if (access(x, F_OK) != 0) continue;
        FILE *o = fopen(y, "wb");
        int bad = !o || imp_ini(I, x, &tmp, o) != 0;
        if (o) { bad |= fflush(o) != 0 || fsync(fileno(o)) != 0; bad |= fclose(o) != 0; }
        if (bad) { say(err, cap, "cannot write the settings of %s", as); return -1; }
    }
    return 0;
}

static int import_run(const char *src, const char *dst, const char *const *names, int n, const char *const *media, int nmedia, int take, osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    static imp_t I; static mach_t m[256];
    char a[P * 2], b[P * 2], c[P * 2], as[300];
    struct statvfs v;
    int rc = 0;
    uint64_t need = 0;
    if (n > 256 || imp_open(&I, src, dst) != 0) { say(err, cap, "cannot use %s", dst); return -1; }
    src = I.src; dst = I.dst;
    I.cb = cb; I.ctx = ctx;
    if ((I.take = take)) I.root[0] = I.ref_gpt[0] = I.ref_mbr[0] = 0;      /* a package names no file of this computer */
    for (int i = 0; i < n; i++) {
        snprintf(a, sizeof a, "%s/machines/%s", src, names[i]);
        if (strchr(names[i], '/') || names[i][0] == '.' || !osi_plat_is_dir(a)) { say(err, cap, "no machine \"%s\"", names[i]); return -1; }
        if (imp_machine(&I, names[i], &m[i]) != 0) { say(err, cap, "the settings of \"%s\" cannot be read", names[i]); return -1; }
        if (m[i].phys || m[i].off_hdd || m[i].gone || m[i].big) { say(err, cap, "\"%s\" cannot be copied (a hard disk of it is not on this drive, or too large for the target)", names[i]); return -1; }
        uint64_t own = imp_tree_size(a, 1);
        if (!take) { need += own; I.total += own; }
    }
    if (nmedia && imp_all_hdds(&I) != 0) { say(err, cap, "%s cannot be read", src); return -1; }
    for (int i = 0; i < nmedia; i++) {
        osi_import_media_t x = {0};
        const int deep = imp_key_dir(&I, media[i], a, sizeof a);
        if (deep < 0 || imp_media_walk(&I, a, deep, 1, &x) < 0) { say(err, cap, "\"%s\" cannot be read", media[i]); return -1; }
    }
    imp_settle(&I);
    for (int i = 0; i < I.nf; i++) {
        if (I.fat && I.f[i].size >= 0xFFFFFFFFull) { say(err, cap, "FAT32 takes no file of 4 GB or more: %s", I.f[i].rel); return -1; }
        if (!take) { need += I.f[i].need; I.total += I.f[i].size; }
    }
    snprintf(a, sizeof a, "%s/disks", dst); snprintf(b, sizeof b, "%s/machines", dst);
    if (osi_plat_mkdirs(a) != 0 || osi_plat_mkdirs(b) != 0 || statvfs(dst, &v) != 0) { say(err, cap, "cannot write to %s", dst); return -1; }
    if (need + OSI_IMPORT_SPARE > (uint64_t)v.f_bavail * v.f_frsize) { say(err, cap, "not enough free space for the machines%s", ""); return -1; }

    for (int i = 0; i < n && rc == 0; i++) {
        for (int u = 0; u < m[i].nuse && rc == 0; u++) {
            rc = bring_file(&I, &I.f[m[i].use[u]], err, cap);
        }
        if (rc) break;
        snprintf(I.what, sizeof I.what, "%.250s", names[i]);
        snprintf(b, sizeof b, "%s/machines", dst);
        free_name(&I, b, names[i], " ", as, sizeof as);
        snprintf(a, sizeof a, "%s/machines/%s", src, names[i]);
        snprintf(b, sizeof b, "%s/machines/.%s.making", dst, as);
        snprintf(c, sizeof c, "%s/machines/%s", dst, as);
        osi_plat_rm_tree(b);
        rc = copy_tree(&I, a, b, 1, err, cap);
        if (rc == 0) rc = settings_bring(&I, names[i], a, b, as, err, cap);
        if (rc == 0) { id_settle(dst, b); if (rename(b, c) != 0) { say(err, cap, "cannot put %s in place", as); rc = -1; } }
        if (rc) { osi_plat_rm_tree(b); break; }
        for (int u = 0; u < m[i].nuse; u++) I.f[m[i].use[u]].kept = 1;
    }
    for (int i = 0; i < I.nf && rc == 0; i++) { rc = bring_file(&I, &I.f[i], err, cap); if (!rc) I.f[i].kept = 1; }      /* the media */
    /* stopped half way: the machines that are whole stay, a disk none of them uses goes */
    for (int i = 0; rc && i < I.nf; i++) if (I.f[i].done && !I.f[i].kept) {
        snprintf(c, sizeof c, "%s/disks/%s", dst, I.f[i].name); unlink(c);
        snprintf(c, sizeof c, "%s/disks/%s.osaw", dst, I.f[i].name); unlink(c);
    }
    if (!rc) { I.done = I.total; tick(&I); }
    return rc;
}

int osi_import_run(const char *src, const char *dst, const char *const *names, int n, const char *const *media, int nmedia, osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    return import_run(src, dst, names, n, media, nmedia, 0, cb, ctx, err, cap);
}
/* §machine-pkg: `src` is a package's content, unpacked on the volume of `dst`: the same rules, but what is taken is moved out of it */
int imp_take(const char *src, const char *dst, const char *const *names, int n, const char *const *media, int nmedia, char *err, size_t cap)
{
    return import_run(src, dst, names, n, media, nmedia, 1, NULL, NULL, err, cap);
}

/* ---- §ins-move: the whole folder ------------------------------------------------------- */

/* every image and file of the pool, by the name it has */
static int pool_all(imp_t *I, const char *dir, char *err, size_t cap)
{
    DIR *d = opendir(dir); struct dirent *e;
    int rc = 0;
    if (!d) return errno == ENOENT ? 0 : -1;
    while (rc == 0 && (e = readdir(d))) {
        char p[P * 2], q[P * 2]; struct stat st;
        const size_t l = strlen(e->d_name);
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (e->d_name[0] == '.' && l > 8 && !strcmp(e->d_name + l - 7, ".making")) continue;       /* a copy that was cut off */
        if ((size_t)snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= OSI_PATH_CAP || lstat(p, &st) != 0) { say(err, cap, "%s cannot be read", p); rc = -1; break; }
        if (l > 5 && !strcasecmp(e->d_name + l - 5, ".osaw")) {     /* goes with its image (osaw_copy) */
            snprintf(q, sizeof q, "%.*s", (int)(strlen(p) - 5), p);
            if (access(q, F_OK) == 0) continue;
        }
        if (S_ISDIR(st.st_mode)) rc = pool_all(I, p, err, cap);
        else if (!S_ISREG(st.st_mode)) { say(err, cap, "%s is a link: it cannot be moved along", p); rc = -1; }
        else {
            const int f = file_add(I, p, 0);
            if (f < 0 || (!I->f[f].name && !(I->f[f].name = strdup(I->f[f].rel)))) { say(err, cap, "%s cannot be read", p); rc = -1; }
        }
    }
    closedir(d);
    return rc;
}

/* What the folder holds besides ours: the user's own (a folder of CD images kept there) — it goes too, as it is */
static int not_moved(const char *n)
{
    static const char *const no[] = { "boot", "boot.old", "boot.new", ".boot-install.new", ".boot-install.old", ".update", "machines", "disks", "manager", OSI_PKG_STAGE, OSI_MARKER, OSI_MARKER_OLD };
    if (!strcmp(n, ".") || !strcmp(n, "..")) return 1;
    for (unsigned i = 0; i < sizeof no / sizeof *no; i++) if (!strcasecmp(n, no[i])) return 1;
    return 0;
}

/* Everything of the install `src` but its program into the new folder `dst` (which the caller made and, when this fails,
 * clears away).  `src` is only read. */
static int move_run(const char *src, const char *dst, const char *old_abs, const char *new_abs, int look, osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    static imp_t I; static char names[256][256]; static mach_t m;
    char a[P * 2], b[P * 2];
    struct statvfs v; struct dirent *e; struct stat st;
    uint64_t need = 0;
    int rc = 0;
    if (imp_open(&I, src, dst) != 0) { say(err, cap, "cannot use %s", dst); return -1; }
    src = I.src; dst = I.dst;
    I.cb = cb; I.ctx = ctx; I.move = 1;
    snprintf(I.old_abs, sizeof I.old_abs, "%s", old_abs ? old_abs : ""); snprintf(I.new_abs, sizeof I.new_abs, "%s", new_abs ? new_abs : "");
    snprintf(a, sizeof a, "%s/disks", src);
    if (pool_all(&I, a, err, cap) != 0) { if (!err[0]) say(err, cap, "%s cannot be read", a); return -1; }
    const int n = osi_list_machines(src, names, 256);
    for (int i = 0; i < n; i++) {
        if (names[i][0] == '.') continue;
        if (imp_machine(&I, names[i], &m) != 0) { say(err, cap, "the settings of \"%s\" cannot be read", names[i]); return -1; }
    }
    imp_settle(&I);                                            /* names for those from elsewhere on the disk */
    for (int i = 0; i < I.nf; i++) {
        if (I.fat && I.f[i].size >= 0xFFFFFFFFull) { say(err, cap, "FAT32 takes no file of 4 GB or more: %s", I.f[i].rel); return -1; }
        need += I.f[i].need; I.total += 2 * I.f[i].size;
    }
    DIR *d = opendir(src);
    if (!d) { say(err, cap, "%s cannot be read", src); return -1; }
    while ((e = readdir(d))) {
        snprintf(a, sizeof a, "%s/%s", src, e->d_name);
        if (strcmp(e->d_name, "machines") && strcmp(e->d_name, "manager") && not_moved(e->d_name)) continue;
        if (lstat(a, &st) != 0) continue;
        const uint64_t t = S_ISDIR(st.st_mode) ? imp_tree_size(a, 0) : (uint64_t)st.st_size;
        need += t; I.total += 2 * t;
    }
    if (look) { snprintf(b, sizeof b, "%s", dst); for (char *c; statvfs(b, &v) != 0 && (c = strrchr(b, '/')); ) c[c == b] = 0; }
    else if (osi_plat_mkdirs(dst) != 0 || statvfs(dst, &v) != 0) { closedir(d); say(err, cap, "cannot write to %s", dst); return -1; }
    if (need + OSI_IMPORT_SPARE > (uint64_t)v.f_bavail * v.f_frsize) { closedir(d); say(err, cap, "there is not enough free space%s", ""); return -1; }
    if (look) { closedir(d); return 0; }

    for (int i = 0; i < I.nf && rc == 0; i++) rc = bring_file(&I, &I.f[i], err, cap);
    snprintf(a, sizeof a, "%s/machines", dst);
    if (rc == 0 && osi_plat_mkdirs(a) != 0) { say(err, cap, "cannot make %s", a); rc = -1; }
    for (int i = 0; i < n && rc == 0; i++) {
        if (names[i][0] == '.') continue;
        snprintf(I.what, sizeof I.what, "%.240s", names[i]);
        snprintf(a, sizeof a, "%s/machines/%s", src, names[i]); snprintf(b, sizeof b, "%s/machines/%s", dst, names[i]);
        rc = copy_tree(&I, a, b, 1, err, cap);
        if (rc == 0) rc = settings_bring(&I, names[i], a, b, names[i], err, cap);
    }
    rewinddir(d);
    while (rc == 0 && (e = readdir(d))) {
        if (strcmp(e->d_name, "manager") && not_moved(e->d_name)) continue;
        snprintf(I.what, sizeof I.what, "%.240s", e->d_name);
        snprintf(a, sizeof a, "%s/%s", src, e->d_name); snprintf(b, sizeof b, "%s/%s", dst, e->d_name);
        if (lstat(a, &st) != 0) { say(err, cap, "%s cannot be read", a); rc = -1; }
        else if (S_ISDIR(st.st_mode)) rc = copy_tree(&I, a, b, 0, err, cap);
        else if (S_ISREG(st.st_mode)) rc = copy_data(&I, a, b, 0, err, cap);
        else { say(err, cap, "%s is a link: it cannot be moved along", a); rc = -1; }
    }
    closedir(d);
    /* the order and choices of the boot menu (osi_folder_install carries them into the new program) */
    snprintf(a, sizeof a, "%s/boot/grub/machines.cfg", src); snprintf(b, sizeof b, "%s/boot/grub", dst);
    if (rc == 0 && access(a, F_OK) == 0) {
        if (osi_plat_mkdirs(b) != 0) { say(err, cap, "cannot make %s", b); return -1; }
        strncat(b, "/machines.cfg", sizeof b - strlen(b) - 1);
        rc = copy_data(&I, a, b, 0, err, cap);
    }
    if (!rc) { I.done = I.total; if (tick(&I)) { say(err, cap, "cancelled%s", ""); rc = -1; } }
    return rc;
}

int osi_move_run(const char *src, const char *dst, const char *old_abs, const char *new_abs, osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    return move_run(src, dst, old_abs, new_abs, 0, cb, ctx, err, cap);
}
/* could it be done: everything is readable, and there is room.  Nothing is written */
int osi_move_look(const char *src, const char *dst, char *err, size_t cap) { return move_run(src, dst, "", "", 1, NULL, NULL, err, cap); }

/* a machine of install `src` has the disk that begins with b (8192 bytes) as its own hard disk: `who` */
int osi_head_in_use(const char *src, const unsigned char *b, char *who, size_t cap)
{
    static char names[256][256];
    char gpt[40] = "", mbr[16] = "";
    if (b[510] == 0x55 && b[511] == 0xAA) snprintf(mbr, sizeof mbr, "%02X%02X%02X%02X", b[443], b[442], b[441], b[440]);
    for (int o = 512; o <= 4096; o += 3584) if (!memcmp(b + o, "EFI PART", 8)) {
        const unsigned char *g = b + o + 56;
        snprintf(gpt, sizeof gpt, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    }
    const int n = osi_list_machines(src, names, 256);
    for (int i = 0; i < n; i++) {
        char p[P * 2], l[512];
        snprintf(p, sizeof p, "%s/machines/%.255s/TOPOLOGY.INI", src, names[i]);
        FILE *f = fopen(p, "r");
        int hit = 0;
        while (f && !hit && fgets(l, sizeof l, f)) {
            const char *q = l + strspn(l, " \t");
            hit = (gpt[0] && !strncasecmp(q, "identity_gpt_disk", 17) && strcasestr(q, gpt)) ||
                  (mbr[0] && strcmp(mbr, "00000000") && !gpt[0] && !strncasecmp(q, "identity_mbr", 12) && strcasestr(q, mbr));
        }
        if (f) fclose(f);
        if (hit) { snprintf(who, cap, "%.120s", names[i]); return 1; }
    }
    return 0;
}
