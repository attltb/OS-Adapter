/* ui/mgr_files.c — see mgr_files.h. */
#define _GNU_SOURCE
#include "ui/mgr_files.h"
#include "fs/volume.h"
#include "fs/posix_host.h"
#include "tools/serial.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <errno.h>
#include <limits.h>
#include <sys/mount.h>
#endif

#define PATHS 1200
#define MF_PLACES 48
typedef struct {
    char  name[256], info[48], path[PATHS];        /* path: a folder of the desktop's user (drives: "") */
    char  dev[64], fs[16];                         /* bare metal: the partition */
    UINTN vol;                                     /* desktop: fs_volume's index */
} place_t;

static struct {
    char     ext[64];                              /* «.osapkg» · several: «.iso;.cue;.img» */
    char     install[PATHS];                       /* §media-place — «OS Adapter Folder» first ("" = not offered) */
    UINT64   max_bytes;                            /* §os-preset — bigger files are not shown (0 = any) */
    place_t  pl[MF_PLACES]; int npl;
    int      at;                                   /* the open place, -1 = the places */
    char     root[PATHS], sub[PATHS];              /* its folder · below it («/a/b», "" = its top) */
    fs_volume_t *v;  BOOLEAN ours;                 /* open: desktop · bare metal: we mounted it */
    char     last_place[256], last_sub[PATHS];
    mf_row_t row[MF_MAX]; int n; BOOLEAN more;
    char     dir[2 * PATHS], where[PATHS + 300];
} mf = { .at = -1 };

static BOOLEAN desktop(void) { const char *r = getenv("OSA_REMOTE"); return r && atoi(r) > 0; }

static void size_info(UINT64 b, const char *more, char *out, size_t cap)
{
    if (b >= (1ull << 30))      snprintf(out, cap, "%.1f GB%s", (double)b / (double)(1ull << 30), more);
    else if (b >= (1ull << 20)) snprintf(out, cap, "%llu MB%s", (unsigned long long)(b >> 20), more);
    else                        snprintf(out, cap, "%llu KB%s", (unsigned long long)((b + 1023) >> 10), more);
}

/* ---- the places ------------------------------------------------------------------ */

static place_t *place(const char *name)
{
    if (mf.npl >= MF_PLACES) return NULL;
    place_t *p = &mf.pl[mf.npl++];
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%.255s", name);
    return p;
}
static void user_folder(const char *name, const char *path)
{
    struct stat st;
    if (!path[0] || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    place_t *p = place(name);
    if (p) snprintf(p->path, sizeof p->path, "%s", path);
}

static void places_desktop(void)
{
    char d[PATHS] = "", h[PATHS] = "";
#ifdef _WIN32
    snprintf(h, sizeof h, "%s", getenv("USERPROFILE") ? getenv("USERPROFILE") : "");
    for (char *c = h; *c; c++) if (*c == '\\') *c = '/';
    if (h[0]) snprintf(d, sizeof d, "%.1100s/Downloads", h);
#else
    snprintf(h, sizeof h, "%s", getenv("HOME") ? getenv("HOME") : "");
    if (h[0]) {                                    /* the desktop's own name for it («다운로드») */
        char p[PATHS + 40], l[1024];
        const char *cfg = getenv("XDG_CONFIG_HOME");
        if (cfg && *cfg) snprintf(p, sizeof p, "%.1000s/user-dirs.dirs", cfg);
        else             snprintf(p, sizeof p, "%.1000s/.config/user-dirs.dirs", h);
        FILE *f = fopen(p, "r");
        while (f && fgets(l, sizeof l, f)) {
            char *q = strstr(l, "XDG_DOWNLOAD_DIR=\"");
            if (q != l) continue;
            q += 18; q[strcspn(q, "\"\n")] = 0;
            if (!strncmp(q, "$HOME", 5)) snprintf(d, sizeof d, "%.600s%.500s", h, q + 5);
            else                         snprintf(d, sizeof d, "%s", q);
        }
        if (f) fclose(f);
        if (!d[0]) snprintf(d, sizeof d, "%.1100s/Downloads", h);
        for (size_t n = strlen(d); n > 1 && d[n - 1] == '/'; ) d[--n] = 0;
    }
#endif
    if (strcmp(d, h)) user_folder("Downloads", d);
    user_folder("Home Folder", h);
    fs_volume_init();
    for (UINTN i = 0, n = fs_volume_visible_count(); i < n; i++) {
        UINTN real; fs_volume_info_t in;
        if (EFI_ERROR(fs_volume_get_visible(i, &real, &in)) || in.type == FS_TYPE_META || in.disabled) continue;
        place_t *p = place(in.label[0] ? in.label : in.disk_model);
        if (!p) break;
        p->vol = real;
        size_info(in.size_bytes, !strncmp(in.bus, "USB", 3) ? "  USB" : "", p->info, sizeof p->info);
    }
}

#ifndef _WIN32
static BOOLEAN sys_line(const char *dir, const char *leaf, char *out, size_t cap)
{
    char p[PATH_MAX + 64];
    out[0] = 0;
    snprintf(p, sizeof p, "%s/%s", dir, leaf);
    FILE *f = fopen(p, "r");
    if (!f) return FALSE;
    if (!fgets(out, (int)cap, f)) out[0] = 0;
    fclose(f);
    for (size_t n = strlen(out); n && strchr(" \t\r\n", out[n - 1]); ) out[--n] = 0;
    return out[0] != 0;
}
static int place_cmp(const void *a, const void *b)         /* USB first (that is what one plugs in for this), then by node */
{
    const place_t *x = a, *y = b;
    const int ux = strstr(x->info, "USB") != NULL, uy = strstr(y->info, "USB") != NULL;
    return ux != uy ? uy - ux : strcmp(x->dev, y->dev);
}
static void places_bare(void)
{
    DIR *d = opendir("/sys/class/block"); struct dirent *e;
    while (d && (e = readdir(d))) {
        static const char *const no[] = { "loop", "ram", "zram", "sr", "dm-", "md", "fd" };
        char lk[300], real[PATH_MAX], disk[PATH_MAX], t[64], model[64], label[FS_LABEL_MAX], fs[32], dev[64];
        BOOLEAN skip = e->d_name[0] == '.' || strlen(e->d_name) > 50;
        for (unsigned i = 0; i < sizeof no / sizeof *no; i++) skip |= !strncmp(e->d_name, no[i], strlen(no[i]));
        if (skip) continue;
        snprintf(lk, sizeof lk, "/sys/class/block/%.60s", e->d_name);
        if (!realpath(lk, real)) continue;
        snprintf(disk, sizeof disk, "%s", real);
        if (sys_line(real, "partition", t, sizeof t)) *strrchr(disk, '/') = 0;
        snprintf(dev, sizeof dev, "/dev/%.50s", e->d_name);
        if (pxh_probe_id(dev, 0, label, sizeof label, fs, sizeof fs) != 0) continue;
        if (strcmp(fs, "vfat") && strcmp(fs, "exfat") && strncmp(fs, "ntfs", 4) && strncmp(fs, "ext", 3) && strcmp(fs, "btrfs") && strcmp(fs, "xfs")) continue;
        sys_line(disk, "removable", t, sizeof t);
        const BOOLEAN usb = t[0] == '1' || strstr(real, "/usb") != NULL;
        if (!usb && !strcmp(fs, "vfat")) continue;         /* a built-in disk's FAT volume = the EFI system partition */
        if (!strcmp(label, "OSA-EFI")) continue;             /* our boot USB's own */
        sys_line(disk, "device/model", model, sizeof model);
        place_t *p = place(label[0] ? label : model[0] ? model : e->d_name);
        if (!p) break;
        snprintf(p->dev, sizeof p->dev, "%s", dev);
        snprintf(p->fs, sizeof p->fs, "%.15s", !strncmp(fs, "ntfs", 4) ? "ntfs3" : fs);
        sys_line(real, "size", t, sizeof t);
        size_info(strtoull(t, NULL, 10) * 512, usb ? "  USB" : "", p->info, sizeof p->info);
    }
    if (d) closedir(d);
    qsort(mf.pl, (size_t)mf.npl, sizeof mf.pl[0], place_cmp);
}
#endif

static void leave_place(void)
{
    if (mf.v) fs_volume_close(mf.v);
#ifndef _WIN32
    if (mf.ours) { umount2(mf.root, MNT_DETACH); rmdir(mf.root); }
#endif
    mf.v = NULL; mf.ours = FALSE; mf.at = -1; mf.root[0] = mf.sub[0] = 0;
}

static BOOLEAN enter_place(int i)
{
    const place_t *p = &mf.pl[i];
    leave_place();
    if (p->path[0]) snprintf(mf.root, sizeof mf.root, "%s", p->path);
    else if (!p->dev[0]) {
        if (EFI_ERROR(fs_volume_open(p->vol, &mf.v))) { mf.v = NULL; return FALSE; }
        const char *r = fs_volume_host_root(mf.v);
        if (!r || !r[0]) { leave_place(); return FALSE; }
        snprintf(mf.root, sizeof mf.root, "%s", r);
    }
#ifndef _WIN32
    else if (pxh_mount_of(p->dev, mf.root, sizeof mf.root) != 0) {
        snprintf(mf.root, sizeof mf.root, "/tmp/osa-files");
        mkdir("/tmp", 0755); mkdir(mf.root, 0700);
        if (mount(p->dev, mf.root, p->fs, MS_RDONLY | MS_NOSUID | MS_NODEV, !strcmp(p->fs, "vfat") ? "utf8" : NULL) != 0) {
            serial_printf("[files] %s (%s) cannot be mounted: %s\n", p->dev, p->fs, strerror(errno));
            rmdir(mf.root); mf.root[0] = 0;
            return FALSE;
        }
        mf.ours = TRUE;
    }
#endif
    for (char *c = mf.root; *c; c++) if (*c == '\\') *c = '/';
    for (size_t n = strlen(mf.root); n && mf.root[n - 1] == '/'; ) mf.root[--n] = 0;    /* («/» → "": what follows begins with one) */
    mf.at = i;
    return TRUE;
}

/* ---- the rows -------------------------------------------------------------------- */

static int row_cmp(const void *a, const void *b)
{
    const mf_row_t *x = a, *y = b;
    if (x->kind != y->kind) return (int)x->kind - (int)y->kind;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}
static BOOLEAN has_ext(const char *n, const char *e, size_t el)
{
    const size_t l = strlen(n);
    return l > el && !strncasecmp(n + l - el, e, el);
}
static BOOLEAN ours_file(const char *n)
{
    for (const char *e = mf.ext; *e; ) {
        const size_t el = strcspn(e, ";");
        if (el && has_ext(n, e, el)) return TRUE;
        e += el + (e[el] == ';');
    }
    return FALSE;
}

/* §cd-set (as the Picker's — ui_picker.c hide_cd_set_members): a CD in several files shows as its description alone
 * (.cue · .ccd · .mds) — the .img / .bin / .sub beside it with its name, and the files a cue sheet names, are left out. */
static BOOLEAN is_cd_sheet(const char *n) { return has_ext(n, ".cue", 4) || has_ext(n, ".ccd", 4) || has_ext(n, ".mds", 4); }
static BOOLEAN same_base(const char *a, const char *b)
{
    const char *da = strrchr(a, '.'), *db = strrchr(b, '.');
    const size_t la = da ? (size_t)(da - a) : strlen(a), lb = db ? (size_t)(db - b) : strlen(b);
    return la == lb && !strncasecmp(a, b, la);
}
static void hide_cd_set_members(void)
{
    static BOOLEAN gone[MF_MAX];
    BOOLEAN any = FALSE;
    memset(gone, 0, sizeof gone);
    for (int i = 0; i < mf.n; i++) {
        if (mf.row[i].kind != MF_FILE || !is_cd_sheet(mf.row[i].name)) continue;
        any = TRUE;
        for (int j = 0; j < mf.n; j++)
            if (j != i && mf.row[j].kind == MF_FILE && !is_cd_sheet(mf.row[j].name) && same_base(mf.row[i].name, mf.row[j].name)) gone[j] = TRUE;
        if (!has_ext(mf.row[i].name, ".cue", 4)) continue;
        char p[2 * PATHS + 300], l[600];
        snprintf(p, sizeof p, "%s%s%s", mf.dir, mf.dir[strlen(mf.dir) - 1] == '/' ? "" : "/", mf.row[i].name);
        FILE *f = fopen(p, "r");
        for (int k = 0; f && k < 400 && fgets(l, sizeof l, f); k++) {        /* FILE "x.bin" BINARY */
            char *q = l + strspn(l, " \t");
            if (strncasecmp(q, "FILE", 4)) continue;
            q += 4; q += strspn(q, " \t");
            char nm[300];
            if (*q == '"') { q++; snprintf(nm, sizeof nm, "%.*s", (int)strcspn(q, "\""), q); }
            else snprintf(nm, sizeof nm, "%.*s", (int)strcspn(q, " \t\r\n"), q);
            const char *b = strrchr(nm, '/') ? strrchr(nm, '/') + 1 : strrchr(nm, '\\') ? strrchr(nm, '\\') + 1 : nm;
            for (int j = 0; j < mf.n; j++) if (j != i && mf.row[j].kind == MF_FILE && !strcasecmp(mf.row[j].name, b)) gone[j] = TRUE;
        }
        if (f) fclose(f);
    }
    if (!any) return;
    int o = 0;
    for (int i = 0; i < mf.n; i++) if (!gone[i]) mf.row[o++] = mf.row[i];
    mf.n = o;
}
static void add_row(mf_kind_t k, const char *name, UINT64 bytes, const char *info)
{
    if (mf.n >= MF_MAX) { mf.more = TRUE; return; }
    mf_row_t *r = &mf.row[mf.n++];
    r->kind = k; r->bytes = bytes;
    snprintf(r->name, sizeof r->name, "%.255s", name);
    snprintf(r->info, sizeof r->info, "%s", info);
}
static BOOLEAN fill(void)
{
    mf.n = 0; mf.more = FALSE;
    if (mf.at < 0) {
        mf.dir[0] = 0; snprintf(mf.where, sizeof mf.where, "%s", desktop() ? "This computer" : "The drives of this computer");
        for (int i = 0; i < mf.npl; i++) add_row(mf.pl[i].path[0] ? MF_FOLDER : MF_DRIVE, mf.pl[i].name, 0, mf.pl[i].info);
        return TRUE;
    }
    snprintf(mf.dir, sizeof mf.dir, "%s%s", mf.root, mf.sub);
    if (!mf.dir[0] || mf.dir[strlen(mf.dir) - 1] == ':') strcat(mf.dir, "/");            /* the top of «/» · «D:» */
    if (mf.pl[mf.at].path[0]) snprintf(mf.where, sizeof mf.where, "%.1400s", mf.dir);
    else                      snprintf(mf.where, sizeof mf.where, "%.255s: %.1100s", mf.pl[mf.at].name, mf.sub[0] ? mf.sub : "/");
    void *d = pxh_opendir(mf.dir);
    if (!d) return FALSE;
    add_row(MF_UP, "..", 0, "");
    char name[256]; int is_dir; unsigned long long sz;
    while (pxh_readdir(d, mf.dir, name, sizeof name, &is_dir, &sz)) {
        if (name[0] == '.' || name[0] == '$' || !strcmp(name, "System Volume Information") || !strcmp(name, "lost+found")) continue;
        if (is_dir) {                                      /* our own parts stay out, as in Setup's Picker */
            if (mf.install[0] && !strcmp(mf.dir, mf.install) &&
                (!strncmp(name, "boot", 4) || !strcmp(name, "manager") || !strcmp(name, "machines"))) continue;
            add_row(MF_FOLDER, name, 0, ""); continue;
        }
        if (!ours_file(name)) continue;
        if (mf.max_bytes && sz > mf.max_bytes) continue;   /* a floppy list: not the hard disk images (.img) */
        char s[32];
        size_info(sz, "", s, sizeof s);
        if (mf.n >= MF_MAX) mf.n = MF_MAX - 1;               /* (the files asked for come before one more folder) */
        add_row(MF_FILE, name, sz, s);
    }
    pxh_closedir(d);
    qsort(mf.row + 1, (size_t)(mf.n - 1), sizeof mf.row[0], row_cmp);
    hide_cd_set_members();
    return TRUE;
}
static int row_of(const char *name, mf_kind_t k) { for (int i = 0; i < mf.n; i++) if (mf.row[i].kind == k && !strcmp(mf.row[i].name, name)) return i; return 0; }

static void open_places(const char *ext, const char *install, UINT64 max_bytes)
{
    mf.max_bytes = max_bytes;
    leave_place();
    snprintf(mf.ext, sizeof mf.ext, "%s", ext);
    snprintf(mf.install, sizeof mf.install, "%s", install);
    mf.npl = 0;
    if (mf.install[0]) user_folder("OS Adapter Folder", mf.install);
#ifndef _WIN32
    if (!desktop()) places_bare(); else
#endif
    places_desktop();
}

/* §media-place — the place `dir` lies in, opened there. */
static BOOLEAN open_at(const char *dir)
{
    for (int i = 0; dir[0] && i < mf.npl; i++) {
        if (!enter_place(i)) continue;
        const size_t rl = strlen(mf.root);
        if (!strncmp(dir, mf.root, rl) && (dir[rl] == '/' || !dir[rl])) {
            snprintf(mf.sub, sizeof mf.sub, "%s", dir + rl);
            for (size_t n = strlen(mf.sub); n && mf.sub[n - 1] == '/'; ) mf.sub[--n] = 0;
            if (fill()) return TRUE;
        }
        leave_place();
    }
    return FALSE;
}

void mf_open_media(const char *ext, const char *install, const char *start, UINT64 max_bytes)
{
    open_places(ext, install, max_bytes);
    if (!open_at(start) && !open_at(install)) fill();
}

void mf_open(const char *ext)
{
    open_places(ext, "", 0);
    for (int i = 0; mf.last_place[0] && i < mf.npl; i++) {
        if (strcmp(mf.pl[i].name, mf.last_place)) continue;
        if (!enter_place(i)) break;
        snprintf(mf.sub, sizeof mf.sub, "%s", mf.last_sub);
        if (fill()) return;
        mf.sub[0] = 0;
        if (fill()) return;
        leave_place();
        break;
    }
    fill();
}

void mf_close(void)
{
    if (mf.at < 0) return;
    leave_place();
    mf.n = 0; mf.dir[0] = 0;
}

int  mf_count(void) { return mf.n; }
const mf_row_t *mf_row(int i) { return i >= 0 && i < mf.n ? &mf.row[i] : NULL; }
BOOLEAN mf_more(void) { return mf.more; }
const char *mf_dir(void) { return mf.at < 0 ? "" : mf.dir; }
const char *mf_where(void) { return mf.where; }

static void remember(void)
{
    snprintf(mf.last_place, sizeof mf.last_place, "%s", mf.at < 0 ? "" : mf.pl[mf.at].name);
    snprintf(mf.last_sub, sizeof mf.last_sub, "%s", mf.sub);
}

int mf_enter(int i)
{
    const mf_row_t *r = mf_row(i);
    if (!r || r->kind == MF_FILE) return -1;
    if (r->kind == MF_UP) return mf_up();
    if (mf.at < 0) {
        if (!enter_place(i) || !fill()) { leave_place(); fill(); return -1; }
    } else {
        const size_t n = strlen(mf.sub);
        if (strlen(mf.root) + n + strlen(r->name) + 2 >= PATHS) return -1;
        snprintf(mf.sub + n, sizeof mf.sub - n, "/%s", r->name);
        if (!fill()) { mf.sub[n] = 0; fill(); return -1; }
    }
    remember();
    return mf.n > 1 ? 1 : 0;                       /* the first thing in it, not «..» */
}

int mf_up(void)
{
    char was[256];
    if (mf.at < 0) return -1;
    char *s = strrchr(mf.sub, '/');
    int at;
    if (s) {
        snprintf(was, sizeof was, "%.255s", s + 1);
        *s = 0;
        if (!fill()) { leave_place(); fill(); }
        at = row_of(was, MF_FOLDER);
    } else {
        at = mf.at;
        leave_place();
        fill();
    }
    remember();
    return at < mf.n ? at : 0;
}
