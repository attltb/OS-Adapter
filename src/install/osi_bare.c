/*
 * install/osi_bare.c — installing onto this computer from the boot USB, with no OS under us (§bm-install ·
 * DESIGN-INSTALL-LAYOUT.md).  The Manager started from the USB runs `osa-install bm-volumes` and `bm-install`.
 *
 * Nothing is mounted here but what we mount: every volume is looked at read-only (ext4 without its journal: a look
 * changes nothing), the chosen one is mounted read-write only after the same checks.  The rest — the folder, our GRUB
 * on the ESP, the firmware entry — is the Linux installer's own code.
 */
#define _GNU_SOURCE
#include "osi.h"
#include "osi_linux_int.h"
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define P (OSI_PATH_CAP + 64)
#define HIBERNATED "Windows is hibernated (Fast Startup): start Windows, hold Shift and click Shut down, then start this USB"

static int mount_vol(const char *dev, const char *fs, int rw, char *at, size_t cap)
{
    const char *type = !strcmp(fs, "ntfs") ? "ntfs3" : fs;
    const char *opt = !strcmp(fs, "btrfs") ? "subvolid=5" : !strcmp(fs, "ext4") && !rw ? "noload" : !strcmp(fs, "vfat") ? "utf8" : NULL;
    snprintf(at, cap, "/run/osa-vol.XXXXXX");
    if (!mkdtemp(at)) return -1;
    if (mount(dev, at, type, rw ? 0 : MS_RDONLY, opt) == 0) return 0;
    int e = errno;
    rmdir(at);
    errno = e;
    return -1;
}
static void drop_vol(const char *at) { if (umount(at) != 0) umount2(at, MNT_DETACH); rmdir(at); }

static int ntfs_hibernated(const char *at)
{
    char p[P], b[4] = "";
    snprintf(p, sizeof p, "%s/hiberfil.sys", at);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    size_t n = fread(b, 1, 4, f);
    fclose(f);
    return n == 4 && (!strncasecmp(b, "hibr", 4) || !strncasecmp(b, "rstr", 4));
}

/* §machine-pkg — a folder to write a file into, on a volume that is only looked at (the Manager's file list mounts read-only):
 * made writable, after the same checks as an install.  0 = as it is · 1 = made writable (osi_bare_rw_end takes it back) · -1 = no */
static int linux_asleep(void);
static int mount_top(const char *dir, char *at, size_t cap)
{
    struct stat st, up; char real[4096], c[4100];
    if (!realpath(dir, real) || stat(real, &st) != 0) return -1;
    while (real[1]) {
        const char *s = strrchr(real, '/');
        snprintf(c, sizeof c, "%.*s", s == real ? 1 : (int)(s - real), real);
        if (stat(c, &up) != 0 || up.st_dev != st.st_dev) break;
        snprintf(real, sizeof real, "%s", c);
    }
    return snprintf(at, cap, "%s", real) < (int)cap ? 0 : -1;
}
int osi_bare_rw_begin(const char *dir, char *top, size_t tcap, char *err, size_t cap)
{
    struct statvfs v; struct statfs f;
    if (geteuid() != 0 || statvfs(dir, &v) != 0 || !(v.f_flag & ST_RDONLY)) return 0;
    if (mount_top(dir, top, tcap) != 0 || !top[1] || statfs(top, &f) != 0) { snprintf(err, cap, "that drive cannot be written"); return -1; }
    if (ntfs_hibernated(top)) { snprintf(err, cap, "Windows there is hibernated (Fast Startup): start Windows, hold Shift and click Shut down, then try again"); return -1; }
    if (((unsigned long)f.f_type == 0xEF53UL || (unsigned long)f.f_type == 0x9123683EUL) && linux_asleep()) {
        snprintf(err, cap, "a Linux on this computer is hibernated: start it and shut it down first"); return -1; }
    if (mount(NULL, top, NULL, MS_REMOUNT | MS_NOSUID | MS_NODEV, NULL) != 0) { snprintf(err, cap, "that drive cannot be written (%s)", strerror(errno)); return -1; }
    if (statvfs(dir, &v) == 0 && (v.f_flag & ST_RDONLY)) { snprintf(err, cap, "that drive can only be read"); return -1; }
    return 1;
}
void osi_bare_rw_end(const char *top)
{
    sync();
    if (mount(NULL, top, NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) != 0) fprintf(stderr, "osa-install: %s stays writable (%s)\n", top, strerror(errno));
}

static int is_dir(const char *at, const char *rel) { char p[P * 2]; snprintf(p, sizeof p, "%s%s", at, rel); return osi_plat_is_dir(p); }

/* what the user knows this volume by */
static void whose(const char *at, char *out, size_t cap)
{
    static const char *const rel[] = { "/etc/os-release", "/usr/lib/os-release", "/@/etc/os-release", "/@/usr/lib/os-release", "/root/usr/lib/os-release" };
    char p[P], t[4096]; size_t n;
    out[0] = 0;
    if (is_dir(at, "/Windows/System32")) { snprintf(out, cap, "Windows"); return; }
    for (unsigned i = 0; i < sizeof rel / sizeof *rel; i++) {
        n = 0;
        snprintf(p, sizeof p, "%s%s", at, rel[i]);
        if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) continue;
        t[n] = 0;
        char *q = strstr(t, "PRETTY_NAME=");
        snprintf(out, cap, "Linux");
        if (q && (q == t || q[-1] == '\n')) { q += 12; q += *q == '"'; q[strcspn(q, "\"\r\n")] = 0; snprintf(out, cap, "%s", q); }
        return;
    }
}

/* the folder on the volume: the install already there · else where the installers of an OS on it would put one */
static int folder_on(const char *at, const char *fs, char *rel, size_t cap)
{
    static const char *const known[] = { "/OS Adapter", "/var/lib/os-adapter", "/@/var/lib/os-adapter", "/root/var/lib/os-adapter" };
    static char names[256][256];
    char p[P * 2];
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s%s", at, known[i]);
        if (osi_marker_read(p, NULL, 0, NULL, 0) == 0) { snprintf(rel, cap, "%s", known[i]); return 1; }
    }
    int n = osi_plat_list_dirs(at, names, 256);
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof p, "%s/%.255s", at, names[i]);
        if (osi_marker_read(p, NULL, 0, NULL, 0) == 0) { snprintf(rel, cap, "/%.255s", names[i]); return 1; }
    }
    if (is_dir(at, "/@/var/lib") || is_dir(at, "/root/var/lib") || is_dir(at, "/var/lib"))
        snprintf(rel, cap, "%s", is_dir(at, "/@/var/lib") ? known[2] : is_dir(at, "/root/var/lib") ? known[3] : known[1]);
    else snprintf(rel, cap, "/%s", osi_linux_folder_name(fs));
    return 0;
}

static void disk_of_path(const char *path, char *disk, size_t cap)
{
    struct stat st; char l[96], to[4096], g[64]; int part;
    disk[0] = 0;
    if (stat(path, &st) != 0) return;
    snprintf(l, sizeof l, "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
    if (!realpath(l, to)) return;
    snprintf(l, sizeof l, "/dev/%.60s", strrchr(to, '/') + 1);
    if (osi_part_of(l, disk, cap, &part, g, sizeof g) != 0 && !disk[0]) snprintf(disk, cap, "%s", l);
}

/* a Linux that sleeps in its swap goes on with what it knew of its volumes */
static int linux_asleep(void)
{
    char l[256]; int hit = 0;
    FILE *f = popen("lsblk -rno FSTYPE 2>/dev/null", "r");
    while (f && fgets(l, sizeof l, f)) hit |= !strncmp(l, "swsuspend", 9) || !strncmp(l, "swsusp", 6);
    if (f) pclose(f);
    return hit;
}

static void efivars(void)                                   /* nothing has mounted it in the appliance */
{
    if (access("/sys/firmware/efi", F_OK) == 0 && access("/sys/firmware/efi/efivars/BootOrder-8be4df61-93ca-11d2-aa0d-00e098032b8c", F_OK) != 0)
        (void)!mount("efivarfs", "/sys/firmware/efi/efivars", "efivarfs", 0, NULL);
}
static int has_esp(void) { char d[64], w[300]; return access("/sys/firmware/efi", F_OK) == 0 && osi_boot_esp(NULL, d, sizeof d, w, sizeof w) == 0; }

static void model_of(const char *disk, char *out, size_t cap)
{
    char p[160]; size_t n = 0;
    snprintf(p, sizeof p, "/sys/class/block/%.60s/device/model", strrchr(disk, '/') ? strrchr(disk, '/') + 1 : disk);
    if (osi_plat_read(p, out, cap - 1, &n) != 0) n = 0;
    while (n && strchr(" \t\r\n", out[n - 1])) n--;
    out[n] = 0;
}

int osi_bare_volumes(const char *from, osi_bare_vol_t *out, int cap, char *err, size_t errcap)
{
    static osi_volume_t v[128];
    char src[128];
    int k = 0, n = osi_volumes(v, 128, err, errcap);
    if (n < 0) return -1;
    efivars();
    disk_of_path(from, src, sizeof src);
    const int asleep = linux_asleep(), esp = has_esp();
    for (int i = 0; i < n && k < cap; i++) {
        osi_bare_vol_t *x = &out[k];
        char at[64];
        if (!strcmp(v[i].disk, src) || v[i].state == OSI_VOL_REMOVABLE) continue;         /* the USB itself · another stick */
        memset(x, 0, sizeof *x);
        snprintf(x->dev, sizeof x->dev, "%s", v[i].dev); snprintf(x->fstype, sizeof x->fstype, "%s", v[i].fstype);
        snprintf(x->label, sizeof x->label, "%s", v[i].label); snprintf(x->uuid, sizeof x->uuid, "%s", v[i].uuid);
        x->size = v[i].size;
        model_of(v[i].disk[0] ? v[i].disk : v[i].dev, x->disk, sizeof x->disk);   /* a file system on the whole disk has no disk of its own */
        k++;
        if (v[i].state == OSI_VOL_ENCRYPTED) { snprintf(x->why, sizeof x->why, "encrypted (BitLocker or LUKS)"); continue; }
        if (v[i].state == OSI_VOL_FS_UNSUPPORTED) { snprintf(x->why, sizeof x->why, "not a file system OS Adapter can start from"); continue; }
        if (mount_vol(x->dev, x->fstype, 0, at, sizeof at) != 0) { snprintf(x->why, sizeof x->why, "it cannot be read (%s)", strerror(errno)); continue; }
        struct statvfs s;
        if (statvfs(at, &s) == 0) x->avail = (uint64_t)s.f_bavail * s.f_frsize;
        whose(at, x->os, sizeof x->os);
        x->installed = folder_on(at, x->fstype, x->dest, sizeof x->dest);
        if (x->installed) { char in[P * 2]; snprintf(in, sizeof in, "%s%s", at, x->dest); x->used = osi_used_by(in, 1); }
        if (!strcmp(x->fstype, "ntfs") && ntfs_hibernated(at)) snprintf(x->why, sizeof x->why, "%s", HIBERNATED);
        else if (asleep && (!strcmp(x->fstype, "ext4") || !strcmp(x->fstype, "btrfs")))
            snprintf(x->why, sizeof x->why, "a Linux on this computer is hibernated: start it and shut it down first");
        else if (!esp) snprintf(x->why, sizeof x->why, "this computer has no EFI system partition to start OS Adapter from");
        else {                                              /* one install in a computer: the others say where it is */
            char to[P * 2], m[500];
            snprintf(to, sizeof to, "%s%s", at, x->dest);
            if (osi_place_check(to, m, sizeof m) != 0) {
                snprintf(x->why, sizeof x->why, "%.*s", (int)sizeof x->why - 1, m);
                x->taken = strstr(m, "installed on this computer already, on") != NULL;
            }
        }
        drop_vol(at);
    }
    return k;
}

/* on a Linux's volume the folder belongs to its user, as when that Linux's installer makes it (§owner): the one who owns a home */
static void owner_of(const char *at, uid_t *u, gid_t *g)
{
    static const char *const home[] = { "/home", "/@home", "/@/home", "" };       /* "" = a home or data volume of its own */
    int n = 0;
    *u = 0; *g = 0;
    for (int i = 0; i < 4 && !(i == 3 && n); i++) {
        char p[P * 2];
        snprintf(p, sizeof p, "%s%s", at, home[i]);
        DIR *d = opendir(p); struct dirent *e; struct stat st;
        while (d && (e = readdir(d))) {
            if (e->d_name[0] == '.' || fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode) || st.st_uid < 1000) continue;
            if (!n || st.st_uid < *u) { *u = st.st_uid; *g = st.st_gid; }
            n++;
        }
        if (d) closedir(d);
    }
}

/* §host-drivers: <x>.ko.loading (this driver stopped the computer) counts while it is not older than its .ko, and the copy
 * was made in any order: the marks are made the newest again */
static void drivers_marks(const char *dir)
{
    DIR *d = opendir(dir); struct dirent *e; struct stat st;
    while (d && (e = readdir(d))) {
        const size_t l = strlen(e->d_name);
        char p[P * 2];
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (S_ISDIR(st.st_mode)) { snprintf(p, sizeof p, "%s/%s", dir, e->d_name); drivers_marks(p); }
        else if (l > 11 && !strcmp(e->d_name + l - 11, ".ko.loading")) utimensat(dirfd(d), e->d_name, NULL, 0);
    }
    if (d) closedir(d);
}

int osi_bare_install(const osi_bare_req_t *r, osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    static osi_bare_vol_t v[128];
    char at[64] = "", dest[P * 2], boot[P], drv[P], drv_to[P * 2 + 16], m[500], uuid[64] = "";
    int n = osi_bare_volumes(r->from, v, 128, err, cap), hit = -1, rc = -1, fresh = 0, own = 0;
    uid_t u = 0; gid_t g = 0;
    if (n < 0) return -1;
    for (int i = 0; i < n; i++) if (!strcmp(v[i].dev, r->dev)) hit = i;
    if (hit < 0) { snprintf(err, cap, "%s is not a volume of this computer any more", r->dev); return -1; }
    if (v[hit].why[0]) { snprintf(err, cap, "%s: %s", r->dev, v[hit].why); return -1; }
    const char *rel = r->rel && r->rel[0] ? r->rel : v[hit].dest;
    if (rel[0] != '/' || strstr(rel, "/../") || !rel[1]) { snprintf(err, cap, "not a folder: %s", rel); return -1; }
    snprintf(uuid, sizeof uuid, "%s", v[hit].uuid);
    if (mount_vol(r->dev, v[hit].fstype, 1, at, sizeof at) != 0) {
        snprintf(err, cap, !strcmp(v[hit].fstype, "ntfs") ? "%s was not shut down cleanly: let Windows check it and shut it down fully" : "%s cannot be written", r->dev);
        return -1;
    }
    struct statvfs s;
    if (statvfs(at, &s) == 0 && (s.f_flag & ST_RDONLY)) { snprintf(err, cap, "%s can only be read", r->dev); goto out; }
    snprintf(dest, sizeof dest, "%s%s", at, rel);
    snprintf(boot, sizeof boot, "%s/boot", r->from);
    snprintf(drv, sizeof drv, "%s/drivers", r->from); snprintf(drv_to, sizeof drv_to, "%s/drivers", dest);
    if (osi_place_check(dest, err, cap) != 0) goto out;
    if (statvfs(at, &s) == 0 && osi_plat_tree_bytes(boot) + osi_plat_tree_bytes(drv) + OSI_IMPORT_SPARE > (uint64_t)s.f_bavail * s.f_frsize) {
        snprintf(err, cap, "not enough free space on %s", r->dev); goto out; }
    struct stat st;
    fresh = stat(dest, &st) != 0;
    if (fresh) owner_of(at, &u, &g);
    else { u = st.st_uid; g = st.st_gid; }                 /* what is added belongs to the folder's owner */

    own = u != 0;
    if (cb && cb(ctx, 0, 0, "OS Adapter")) { snprintf(err, cap, "cancelled"); goto out; }
    osi_folder_req_t fr = { .payload = boot, .dest = dest, .bare_metal = 1, .vol_uuid = uuid, .vol_rel = rel };
    if (osi_folder_install(&fr, err, cap) != 0) goto out;
    /* §host-drivers: the drivers put on the USB by hand (2026-12-25 user).  Onto one of the same name in an install that was there:
     * these go with the kernel just copied */
    if (osi_plat_is_dir(drv)) {
        if (cb && cb(ctx, 0, 0, "Drivers")) { snprintf(err, cap, "cancelled"); goto out; }
        if (osi_plat_copy_tree(drv, drv_to, err, cap) != 0) goto out;
        drivers_marks(drv_to);
    }
    if (r->nmachines || r->nmedia) {
        if (osi_import_run(r->from, dest, r->machines, r->nmachines, r->media, r->nmedia, cb, ctx, err, cap) != 0) goto out;
        static char cfg[65536]; char p[P * 2], q[P * 2 + 32];
        snprintf(p, sizeof p, "%s/machines", dest); snprintf(q, sizeof q, "%s/boot/grub/machines.cfg", dest);
        if (osi_machines_cfg_text(p, 1, NULL, NULL, cfg, sizeof cfg) != 0 || osi_plat_write_atomic(q, cfg, strlen(cfg)) != 0) {
            snprintf(err, cap, "cannot write the boot menu"); goto out; }
    }
    if (cb && cb(ctx, 1, 1, "Boot menu")) { snprintf(err, cap, "cancelled"); goto out; }
    if (osi_place_make(dest, boot, m, sizeof m) != 0) { snprintf(err, cap, "%s", m); goto out; }
    printf("note\t%s\n", m);
    if (osi_linux_fw_entry(dest, m, sizeof m) != 0) {
        snprintf(err, cap, "%s", m);
        if (fresh) { osi_place_remove(dest, m, sizeof m); }
        goto out;
    }
    printf("note\t%s\n", m);
    rc = 0;
out:
    if (rc && fresh) osi_plat_rm_tree(dest);               /* nothing of a first install that did not finish stays */
    else if (own) osi_linux_give_roots_to(dest, u, g);     /* also what a stopped one leaves in an install that was there */
    sync();
    if (at[0]) drop_vol(at);
    return rc;
}

/* ---- §ins-move (2026-12-18 user) ------------------------------------------------------- */

/* The Linux on this computer that has the install `uuid`:`rel` in /etc/default/os-adapter */
typedef struct { char dev[64], fs[16], conf[64], old_abs[OSI_PATH_CAP], new_abs[OSI_PATH_CAP]; } linux_conf_t;

static int conf_val(const char *t, const char *key, char *out, size_t cap)
{
    char k[64];
    snprintf(k, sizeof k, "\n%s='", key);
    const char *v = strstr(t, k);
    out[0] = 0;
    if (!v) return -1;
    v += strlen(k);
    snprintf(out, cap, "%.*s", (int)strcspn(v, "'\n"), v);
    return 0;
}

/* where the Linux whose root is `root` mounts the volume `uuid`/`label` at start (its fstab) — the whole of it */
static int fstab_place(const char *root, const osi_bare_vol_t *v, char *out, size_t cap)
{
    char p[P * 2], l[2048];
    snprintf(p, sizeof p, "%s/etc/fstab", root);
    FILE *f = fopen(p, "r");
    int hit = 0;
    while (f && !hit && fgets(l, sizeof l, f)) {
        char spec[256], mp[1024], type[64], opt[512] = "", *s = spec;
        if (l[strspn(l, " \t")] == '#' || sscanf(l, "%255s %1023s %63s %511s", spec, mp, type, opt) < 3 || mp[0] != '/' || strstr(opt, "subvol") || strstr(opt, "bind")) continue;
        if (!strncmp(s, "UUID=", 5)) hit = !strcasecmp(s + 5 + (s[5] == '"'), v->uuid) || (s[5] == '"' && !strncasecmp(s + 6, v->uuid, strlen(v->uuid)));
        else if (!strncmp(s, "/dev/disk/by-uuid/", 18)) hit = !strcasecmp(s + 18, v->uuid);
        else if (!strncmp(s, "LABEL=", 6)) hit = v->label[0] && !strcmp(s + 6, v->label);
        if (!hit) continue;
        size_t o = 0;
        for (const char *c = mp; *c && o + 1 < cap; c++)
            if (*c == '\\' && c[1] && c[2] && c[3]) { out[o++] = (char)((c[1] - '0') << 6 | (c[2] - '0') << 3 | (c[3] - '0')); c += 3; }
            else out[o++] = *c;
        while (o > 1 && out[o - 1] == '/') o--;
        out[o] = 0;
    }
    if (f) fclose(f);
    return hit;
}

static int conf_find(const osi_bare_vol_t *v, int n, const osi_bare_vol_t *old, const osi_bare_vol_t *to, const char *rel, linux_conf_t *c)
{
    static const char *const sub[] = { "", "/@", "/root" };
    memset(c, 0, sizeof *c);
    for (int i = 0; i < n; i++) {
        char at[64];
        if (strcmp(v[i].fstype, "ext4") && strcmp(v[i].fstype, "btrfs") && strcmp(v[i].fstype, "xfs") && strcmp(v[i].fstype, "f2fs")) continue;
        const int open = !strcmp(v[i].dev, old->dev) || !strcmp(v[i].dev, to->dev);     /* mounted read-write by us already: a read-only mount beside it is refused */
        if (mount_vol(v[i].dev, v[i].fstype, open, at, sizeof at) != 0) continue;
        for (int k = 0; k < 3 && !c->dev[0]; k++) {
            char p[P * 2], t[8192], u[64], r[OSI_PATH_CAP], root[P]; size_t l = 0;
            snprintf(root, sizeof root, "%s%s", at, sub[k]);
            snprintf(p, sizeof p, "%s" OSI_LINUX_CONF, root);
            if (osi_plat_read(p, t, sizeof t - 1, &l) != 0) continue;
            t[l] = 0;
            conf_val(t, "OSA_VOL_UUID", u, sizeof u); conf_val(t, "OSA_VOL_REL", r, sizeof r);
            if (strcasecmp(u, old->uuid) || strcmp(r, old->dest)) continue;
            snprintf(c->dev, sizeof c->dev, "%s", v[i].dev); snprintf(c->fs, sizeof c->fs, "%s", v[i].fstype);
            snprintf(c->conf, sizeof c->conf, "%s" OSI_LINUX_CONF, sub[k]);
            conf_val(t, "OSA_INSTALL_DIR", c->old_abs, sizeof c->old_abs);
            char mp[1024];
            const size_t sl = strlen(sub[k]);
            if (!strcmp(v[i].dev, to->dev) && !strncmp(rel, sub[k], sl) && rel[sl] == '/') snprintf(c->new_abs, sizeof c->new_abs, "%s", rel + sl);
            else if (strcmp(v[i].dev, to->dev) && fstab_place(root, to, mp, sizeof mp)) snprintf(c->new_abs, sizeof c->new_abs, "%s%s", strcmp(mp, "/") ? mp : "", rel);
        }
        drop_vol(at);
        if (c->dev[0]) return 1;
    }
    return 0;
}

/* the three lines that say where the folder is; the rest as it was */
static int conf_moved(const linux_conf_t *c, const char *uuid, const char *rel)
{
    char at[64], p[P], t[8192], o[12000]; size_t l = 0, n = 0; int rc = -1;
    if (strchr(rel, '\'') || strchr(c->new_abs, '\'') || mount_vol(c->dev, c->fs, 1, at, sizeof at) != 0) return -1;
    snprintf(p, sizeof p, "%s%s", at, c->conf);
    if (osi_plat_read(p, t, sizeof t - 1, &l) == 0) {
        t[l] = 0;
        for (char *s = t; *s; ) {
            size_t k = strcspn(s, "\n"); k += s[k] == '\n';
            if (n + k + OSI_PATH_CAP + 64 > sizeof o) break;
            if (!strncmp(s, "OSA_INSTALL_DIR=", 16))   n += (size_t)snprintf(o + n, sizeof o - n, "OSA_INSTALL_DIR='%s'\n", c->new_abs);
            else if (!strncmp(s, "OSA_VOL_UUID=", 13)) n += (size_t)snprintf(o + n, sizeof o - n, "OSA_VOL_UUID='%s'\n", uuid);
            else if (!strncmp(s, "OSA_VOL_REL=", 12))  n += (size_t)snprintf(o + n, sizeof o - n, "OSA_VOL_REL='%s'\n", rel);
            else { memcpy(o + n, s, k); n += k; }
            s += k;
            if (!*s) rc = osi_plat_write_atomic(p, o, n);
        }
        if (rc == 0) (void)!chmod(p, 0644);
    }
    drop_vol(at);
    return rc;
}

/* A machine that has the target's whole disk as its own hard disk: the disk OS Adapter starts from is hidden from guests */
int osi_disk_in_use(const char *src, const char *dev, char *who, size_t cap)
{
    unsigned char b[8192] = { 0 };
    char disk[128], guid[64]; int part;
    if (osi_part_of(dev, disk, sizeof disk, &part, guid, sizeof guid) != 0) snprintf(disk, sizeof disk, "%s", dev);
    FILE *f = fopen(disk, "rb");
    size_t got = f ? fread(b, 1, sizeof b, f) : 0;
    if (f) fclose(f);
    return got == sizeof b && osi_head_in_use(src, b, who, cap);
}

int osi_bare_move(const char *from, const char *old, const char *dev, osi_import_progress_fn cb, void *ctx, char *err, size_t cap)
{
    static osi_bare_vol_t v[128]; static linux_conf_t lc;
    char a[64] = "", b[64] = "", src[P * 2], dst[P * 2] = "", aside[P * 2 + 16] = "", rel[OSI_PATH_CAP], p[P * 3], q[P * 3], m[500], have[64], give[64], who[128];
    int n = osi_bare_volumes(from, v, 128, err, cap), io = -1, in = -1, rc = -1, made = 0, switched = 0;
    struct stat st;
    err[0] = 0;
    for (int i = 0; i < n; i++) { if (!strcmp(v[i].dev, old)) io = i; if (!strcmp(v[i].dev, dev)) in = i; }
    if (n < 0 || io < 0 || in < 0 || io == in) { snprintf(err, cap, "the disks are not there any more"); return -1; }
    if (!v[io].installed || v[io].why[0]) { snprintf(err, cap, "%s: %s", old, v[io].why[0] ? v[io].why : "OS Adapter is not there"); return -1; }
    if (v[in].installed || (v[in].why[0] && !v[in].taken)) { snprintf(err, cap, "%s: %s", dev, v[in].why[0] ? v[in].why : "OS Adapter is there already"); return -1; }
    if (mount_vol(v[io].dev, v[io].fstype, 1, a, sizeof a) != 0) { a[0] = 0; snprintf(err, cap, "%s cannot be written", old); goto out; }
    if (mount_vol(v[in].dev, v[in].fstype, 1, b, sizeof b) != 0) {
        b[0] = 0;
        snprintf(err, cap, !strcmp(v[in].fstype, "ntfs") ? "%s was not shut down cleanly: let Windows check it and shut it down fully" : "%s cannot be written", dev);
        goto out;
    }
    snprintf(src, sizeof src, "%s%s", a, v[io].dest);
    if (osi_disk_in_use(src, dev, who, sizeof who)) { snprintf(err, cap, "the machine \"%s\" uses that disk as its own hard disk", who); goto out; }
    for (int k = 1; k < 100; k++) {                        /* a folder that is there (one moved away before) is left alone */
        if (k == 1) snprintf(rel, sizeof rel, "%s", v[in].dest); else snprintf(rel, sizeof rel, "%.*s-%d", (int)sizeof rel - 8, v[in].dest, k);
        snprintf(dst, sizeof dst, "%s%s", b, rel);
        snprintf(p, sizeof p, "%s/" OSI_MOVING, dst);
        if (access(p, F_OK) == 0) { snprintf(q, sizeof q, "%s/" OSI_MARKER, dst); if (access(q, F_OK) != 0) osi_plat_rm_tree(dst); }
        if (stat(dst, &st) != 0) break;
        snprintf(p, sizeof p, "%s/" OSI_MARKER_OLD, dst); snprintf(q, sizeof q, "%s/" OSI_MARKER, dst);
        if (access(p, F_OK) == 0 && access(q, F_OK) != 0) {        /* the install was here before and its folder was kept: aside, under another name */
            for (int j = 1; j < 100; j++) {
                snprintf(aside, sizeof aside, j == 1 ? "%s.old" : "%s.old%d", dst, j);
                if (lstat(aside, &st) != 0) break;
            }
            if (lstat(aside, &st) == 0 || rename(dst, aside) != 0) { aside[0] = 0; continue; }
            break;
        }
        if (strchr(v[in].dest + 1, '/')) break;            /* /var/lib/os-adapter: found by that name only */
    }
    if (stat(dst, &st) == 0) { snprintf(err, cap, "there is a folder %s already", v[in].dest); goto out; }
    uid_t u = 0; gid_t g = 0;
    if (stat(src, &st) == 0) { u = st.st_uid; g = st.st_gid; }
    if (!u) owner_of(b, &u, &g);
    const int linux_has = conf_find(v, n, &v[io], &v[in], rel, &lc);
    if (osi_plat_mkdirs(dst) != 0) { snprintf(err, cap, "cannot make the folder on %s", dev); goto out; }
    made = 1;
    snprintf(p, sizeof p, "%s/" OSI_MOVING, dst);
    if (osi_plat_write_atomic(p, "\n", 1) != 0) { snprintf(err, cap, "cannot write to %s", dev); goto out; }
    if (osi_move_run(src, dst, lc.old_abs, lc.new_abs, cb, ctx, err, cap) != 0) goto out;

    /* the program: this USB's, or the install's own when that is newer (it updates itself) */
    char boot[P * 2], mine[P * 2];
    snprintf(boot, sizeof boot, "%s/boot", from); snprintf(mine, sizeof mine, "%s/boot", src);
    osi_boot_version(mine, have, sizeof have); osi_boot_version(boot, give, sizeof give);
    if (osi_version_cmp(have, give) > 0) snprintf(boot, sizeof boot, "%s", mine);
    if (cb && cb(ctx, 0, 1, "OS Adapter")) { snprintf(err, cap, "cancelled"); goto out; }
    /* the same install: its marker, its id (from here the new folder counts as one) */
    size_t l = 0; char t[4096];
    snprintf(p, sizeof p, "%s/" OSI_MARKER, src); snprintf(q, sizeof q, "%s/" OSI_MARKER, dst);
    if (osi_plat_read(p, t, sizeof t, &l) != 0 || osi_plat_write_atomic(q, t, l) != 0) { snprintf(err, cap, "cannot write to %s", dev); goto out; }
    osi_folder_req_t fr = { .payload = boot, .dest = dst, .bare_metal = 1, .vol_uuid = v[in].uuid, .vol_rel = rel, .allow_older = 1 };
    if (osi_folder_install(&fr, err, cap) != 0) goto out;
    if (u) osi_linux_give_roots_to(dst, u, g);
    sync();
    if (cb && cb(ctx, 1, 1, "Boot menu")) { snprintf(err, cap, "cancelled"); goto out; }

    /* the switch: the same place on the ESP, the same firmware entry, the new folder */
    switched = 1;
    if (osi_place_make(dst, boot, m, sizeof m) != 0 || osi_linux_fw_entry(dst, m, sizeof m) != 0) { snprintf(err, cap, "%s", m); goto out; }
    snprintf(p, sizeof p, "%s/" OSI_MARKER, src); snprintf(q, sizeof q, "%s/" OSI_MARKER_OLD, src);
    if (rename(p, q) != 0) { snprintf(err, cap, "the old folder could not be marked as moved"); goto out; }
    snprintf(p, sizeof p, "%s/" OSI_MOVING, dst); unlink(p);
    rc = 0;
    printf("moved\t%s\t%s\n", v[io].dest, rel);
    if (linux_has && conf_moved(&lc, v[in].uuid, rel) != 0) printf("note\tthe Linux on %s still has the old place in " OSI_LINUX_CONF "\n", lc.dev);
    else if (linux_has && !lc.new_abs[0]) printf("note\tthe Linux on %s does not mount the new disk by itself\n", lc.dev);
out:
    if (rc && made) {
        snprintf(p, sizeof p, "%s/" OSI_MARKER, dst); unlink(p);           /* first: one install again */
        if (switched && osi_place_make(src, NULL, m, sizeof m) != 0) printf("note\t%s\n", m);      /* the boot menu back to it */
        osi_plat_rm_tree(dst);
        if (aside[0]) (void)!rename(aside, dst);
    } else if (rc == 0 && u) osi_linux_give_roots_to(dst, u, g);
    sync();
    if (b[0]) drop_vol(b);
    if (a[0]) drop_vol(a);
    return rc;
}

int osi_bare_forget(const char *old, const char *rel, char *err, size_t cap)
{
    static osi_volume_t v[128];
    const int n = osi_volumes(v, 128, err, cap);
    char at[64], d[P * 2], p[P * 3];
    for (int i = 0; i < n; i++) {
        if (strcmp(v[i].dev, old)) continue;
        if (rel[0] != '/' || !rel[1] || strstr(rel, "/..") || mount_vol(old, v[i].fstype, 1, at, sizeof at) != 0) break;
        snprintf(d, sizeof d, "%s%s", at, rel);
        snprintf(p, sizeof p, "%s/" OSI_MARKER_OLD, d);    /* only a folder whose install was moved away */
        int rc = access(p, F_OK);
        snprintf(p, sizeof p, "%s/" OSI_MARKER, d);
        if (rc == 0 && access(p, F_OK) != 0) osi_plat_rm_tree(d); else rc = -1;
        if (rc == 0 && access(d, F_OK) == 0) rc = -1;
        sync();
        drop_vol(at);
        if (rc) snprintf(err, cap, "the old folder could not be deleted");
        return rc;
    }
    snprintf(err, cap, "%s cannot be written", old);
    return -1;
}
