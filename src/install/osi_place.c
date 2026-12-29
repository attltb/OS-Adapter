/* osi_place.c — §own-grub: OUR GRUB on an EFI system partition, for one install folder
 * (docs/platform/DESIGN-INSTALL-LAYOUT.md §own-grub).  Linux only: the installer · the package scripts · the appliance.
 *
 *   ESP  EFI/OSAdapter/grubx64.efi (+ shimx64.efi · mmx64.efi)  our GRUB, the folder's boot/GRUBX64.EFI or the package's
 *                      grub.cfg                  finds the folder (a disk the firmware left off too), then its menu
 *                      menu.cfg (menu.prev)      the machines' names, for the GRUB of the Linux OS Adapter is added to
 *                      next.env                  the machine that GRUB hands over, for one start
 *   install folder     manager/BOOTESP.INI       that partition's UUID
 *
 * The kernel and the machine list GRUB boots from are always the folder's.  An install of 2026-12-17 (§boot-place) has its
 * kernel on the ESP (manager/BOOTPLACE.INI · boot/KERNEL): it goes back into the folder first.
 * ★The ESP is shared: nothing outside EFI/OSAdapter/ is written.  A file that is the same is not written again.
 * OSA_BOOTPLACE_TEST=DIR stands in for the mounted ESP (tools/boot-place-selftest.sh). */
#define _GNU_SOURCE
#include "install/osi.h"
#include "install/osi_linux_int.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define P (OSI_PATH_CAP + 400)

typedef struct { char mnt[OSI_PATH_CAP], dir[P], uuid[64]; int ours, lock; } place_t;
typedef struct { char f[2][64]; } pair_t;   /* the kernel's and the initramfs' names on the ESP */

static const char *const SRC[2] = { "bzImage", "initramfs.gz" };
static const char *const PRE[2] = { "bzImage-", "initramfs-" };

/* ---- the record and the pair files in the folder ------------------------------------- */

/* a file made as root in the folder belongs to the folder's owner (§owner) */
static int put(const char *install, const char *path, const char *txt)
{
    struct stat st;
    if (osi_plat_write_atomic(path, txt, strlen(txt)) != 0) return -1;
    if (geteuid() == 0 && stat(install, &st) == 0 && lchown(path, st.st_uid, st.st_gid) != 0) { /* no Unix owners there */ }
    return 0;
}

static int record(const char *install, const char *uuid)
{
    char p[P], t[512];
    snprintf(p, sizeof p, "%s/manager", install);
    osi_plat_mkdirs(p);
    snprintf(p, sizeof p, "%s/manager/BOOTPLACE.INI", install);      /* the 2026-12-17 one */
    unlink(p);
    snprintf(p, sizeof p, "%s/manager/BOOTESP.INI", install);
    if (!uuid) return unlink(p) == 0 || errno == ENOENT ? 0 : -1;
    osi_bootesp_text(uuid, t, sizeof t);
    size_t n = 0; char have[512];
    if (osi_plat_read(p, have, sizeof have - 1, &n) == 0) { have[n] = 0; if (!strcmp(have, t)) return 0; }
    return put(install, p, t);
}

/* the partition a 2026-12-17 install has its kernel on */
static int old_uuid(const char *install, char *out)
{
    char p[P], t[1024]; size_t n = 0;
    snprintf(p, sizeof p, "%s/manager/BOOTPLACE.INI", install);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return -1;
    t[n] = 0;
    const char *v = strstr(t, "\nvolume = ");
    return v && sscanf(v, "\nvolume = %63[0-9A-Fa-f-]", out) == 1 ? 0 : -1;
}

static int pair_read(const char *install, const char *bd, pair_t *k)
{
    char p[P], t[256]; size_t n = 0;
    memset(k, 0, sizeof *k);
    snprintf(p, sizeof p, "%s/%s/KERNEL", install, bd);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return -1;
    t[n] = 0;
    if (sscanf(t, "%63s %63s", k->f[0], k->f[1]) == 2 && !strchr(t, '/') &&
        !strncmp(k->f[0], PRE[0], strlen(PRE[0])) && !strncmp(k->f[1], PRE[1], strlen(PRE[1]))) return 0;
    memset(k, 0, sizeof *k);
    return -1;
}

/* ---- the ESP --------------------------------------------------------------------------- */

static int place_open(place_t *pl, const char *dev, const char *uuid, int make, char *why, size_t wcap)
{
    char found[64] = "", e[256], d[256];
    const char *test = getenv("OSA_BOOTPLACE_TEST");
    memset(pl, 0, sizeof *pl);
    pl->lock = open("/run/lock/os-adapter-boot", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (pl->lock < 0) pl->lock = open("/run/os-adapter-boot", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (pl->lock >= 0) flock(pl->lock, LOCK_EX);
    if (test && *test) { snprintf(pl->mnt, sizeof pl->mnt, "%s", test); snprintf(pl->uuid, sizeof pl->uuid, "%s", uuid ? uuid : "7E57-0001"); }
    else {
        char dv[64];
        if (!dev) {
            if (osi_fat_by_uuid(uuid, dv, sizeof dv) != 0) { snprintf(why, wcap, "the EFI system partition %s is not there", uuid); goto fail; }
            dev = dv;
        }
        if (osi_fat_uuid(dev, found, sizeof found) != 0) { snprintf(why, wcap, "%s is not a FAT volume", dev); goto fail; }
        snprintf(pl->uuid, sizeof pl->uuid, "%s", found);
        if (osi_esp_open(dev, 1, pl->mnt, sizeof pl->mnt, &pl->ours) != 0) { snprintf(why, wcap, "cannot mount the EFI system partition %s", dev); goto fail; }
    }
    if (osi_find_ci(pl->mnt, "EFI", e, sizeof e) != 0) { snprintf(why, wcap, "no EFI folder on the EFI system partition"); goto fail2; }
    snprintf(pl->dir, sizeof pl->dir, "%s/%s", pl->mnt, e);
    if (osi_find_ci(pl->dir, "OSAdapter", d, sizeof d) != 0) snprintf(d, sizeof d, "OSAdapter");
    snprintf(pl->dir, sizeof pl->dir, "%s/%s/%s", pl->mnt, e, d);
    if (access(pl->dir, F_OK) != 0 && (!make || mkdir(pl->dir, 0755) != 0)) { snprintf(why, wcap, "no EFI/OSAdapter on the EFI system partition"); goto fail2; }
    return 0;
fail2:
    osi_esp_close(pl->mnt, pl->ours);
fail:
    if (pl->lock >= 0) close(pl->lock);
    return -1;
}

static void place_close(place_t *pl)
{
    sync();
    osi_esp_close(pl->mnt, pl->ours);
    if (pl->lock >= 0) close(pl->lock);
}

static unsigned long long room(const place_t *pl)
{
    struct statvfs v;
    return statvfs(pl->mnt, &v) == 0 ? (unsigned long long)v.f_bavail * v.f_frsize : 0;
}

static int is_ours(const char *n)
{
    return !strncmp(n, PRE[0], strlen(PRE[0])) || !strncmp(n, PRE[1], strlen(PRE[1])) || !strcmp(n, "pair.tmp");
}

/* the kernels of a 2026-12-17 install: deleted · how many */
static int pairs_rm(const place_t *pl)
{
    DIR *d = opendir(pl->dir);
    struct dirent *e;
    int n = 0;
    while (d && (e = readdir(d))) {
        char p[P * 2];
        if (!is_ours(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", pl->dir, e->d_name);
        n += unlink(p) == 0;
    }
    if (d) closedir(d);
    return n;
}

static int hash12(const char *path, char out[13], unsigned long long *size)
{
    unsigned char h[64];
    if (osi_sha512_file(path, h, size) != 0) return -1;
    for (int i = 0; i < 6; i++) sprintf(out + i * 2, "%02x", h[i]);
    return 0;
}

static int copy(const char *from, const char *to)
{
    int in = open(from, O_RDONLY | O_CLOEXEC), out = in < 0 ? -1 : open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    static char b[1 << 18];
    ssize_t n = out < 0 ? -1 : 0;
    while (out >= 0 && (n = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)n) != n) { n = -1; break; }
    int rc = n == 0 && fsync(out) == 0 ? 0 : -1;
    if (rc == 0) posix_fadvise(out, 0, 0, POSIX_FADV_DONTNEED);     /* the check after this reads the disk */
    if (in >= 0) close(in);
    if (out >= 0 && close(out) != 0) rc = -1;
    return rc;
}

/* `from` onto the ESP as `name`, whole or not at all.  0 = it is there · -1 + why */
static int esp_file(const place_t *pl, const char *from, const char *name, char *why, size_t wcap)
{
    char d[P * 2], tmp[P * 2], a[13], b[13];
    unsigned long long sa, sb;
    snprintf(d, sizeof d, "%s/%s", pl->dir, name);
    snprintf(tmp, sizeof tmp, "%s/pair.tmp", pl->dir);
    if (hash12(from, a, &sa) != 0) { snprintf(why, wcap, "cannot read %s", from); return -1; }
    if (hash12(d, b, &sb) == 0 && sa == sb && !strcmp(a, b)) return 0;
    if (room(pl) < sa + (1u << 20)) {
        snprintf(why, wcap, "not enough room on the EFI system partition (%llu MB free, %llu MB needed)", room(pl) >> 20, (sa >> 20) + 2);
        return -1;
    }
    if (copy(from, tmp) != 0 || hash12(tmp, b, &sb) != 0 || strcmp(a, b) || rename(tmp, d) != 0) {
        unlink(tmp);
        snprintf(why, wcap, "cannot write %s", d);
        return -1;
    }
    return 0;
}

static int esp_text(const place_t *pl, const char *name, const char *txt, char *why, size_t wcap)
{
    static char have[16384];
    char d[P * 2]; size_t n = 0;
    snprintf(d, sizeof d, "%s/%s", pl->dir, name);
    if (osi_plat_read(d, have, sizeof have - 1, &n) == 0) { have[n] = 0; if (!strcmp(have, txt)) return 0; }
    if (osi_plat_write_atomic(d, txt, strlen(txt)) == 0) return 0;
    snprintf(why, wcap, "cannot write %s", d);
    return -1;
}

/* the folder gets its kernel back (the place is given up) */
static int give_back(const place_t *pl, const char *install, const char *bd)
{
    pair_t k;
    char s[P * 2], d[P], h[13];
    unsigned long long sz;
    struct stat st;
    snprintf(d, sizeof d, "%s/%s/%s", install, bd, SRC[0]);
    if (pair_read(install, bd, &k) != 0 || access(d, F_OK) == 0) return 0;
    for (int i = 1; i >= 0; i--) {                              /* the kernel last: its presence = complete */
        snprintf(s, sizeof s, "%s/%s", pl->dir, k.f[i]);
        snprintf(d, sizeof d, "%s/%s/%s", install, bd, SRC[i]);
        if (copy(s, d) != 0 || hash12(d, h, &sz) != 0 || strncmp(h, k.f[i] + strlen(PRE[i]), 12)) { unlink(d); return -1; }
        if (geteuid() == 0 && stat(install, &st) == 0 && lchown(d, st.st_uid, st.st_gid) != 0) { /* no Unix owners */ }
    }
    snprintf(d, sizeof d, "%s/%s/KERNEL", install, bd);
    unlink(d);
    return 0;
}

/* ---- menu.cfg ---------------------------------------------------------------------------- */

static int menu_write(const place_t *pl, const char *install, char *why, size_t wcap)
{
    static char in[65536], have[80000], out[80000];
    char p[P], m[P * 2], mn[P * 2], mp[P * 2], id[64] = "";
    size_t n = 0;
    osi_marker_read(install, id, sizeof id, NULL, 0);
    snprintf(p, sizeof p, "%s/boot.old/bzImage", install);
    const int ho = access(p, F_OK) == 0;
    snprintf(p, sizeof p, "%s/boot/grub/machines.cfg", install);
    if (osi_plat_read(p, in, sizeof in - 1, &n) != 0) { snprintf(why, wcap, "cannot read %s", p); return -1; }
    in[n] = 0;
    if (osi_host_menu_text(in, ho, id, out, sizeof out) != 0) { snprintf(why, wcap, "%s is not as OS Adapter writes it", p); return -1; }
    snprintf(m, sizeof m, "%s/menu.cfg", pl->dir);
    snprintf(mn, sizeof mn, "%s/menu.new", pl->dir);
    snprintf(mp, sizeof mp, "%s/menu.prev", pl->dir);
    n = 0;
    if (osi_plat_read(m, have, sizeof have - 1, &n) == 0) { have[n] = 0; if (!strcmp(have, out)) return 0; }
    /* FAT has no journal: the new one whole and on the disk, then the names; GRUB takes menu.prev when menu.cfg is missing */
    if (osi_plat_write_atomic(mn, out, strlen(out)) != 0) { snprintf(why, wcap, "cannot write %s", mn); return -1; }
    sync();
    if (access(m, F_OK) == 0) { unlink(mp); if (rename(m, mp) != 0) { snprintf(why, wcap, "cannot rename %s", m); return -1; } }
    if (rename(mn, m) != 0) { snprintf(why, wcap, "cannot rename %s", mn); return -1; }
    sync();
    return 1;
}

/* «# <key> <value>» in our grub.cfg, or (2026-12-17) the menu.cfg beside it */
static int place_says(const place_t *pl, const char *key, char *out, size_t cap)
{
    static const char *const f[] = { "grub.cfg", "menu.cfg", "menu.prev" };
    static char t[80000];
    char p[P * 2], k[32];
    out[0] = 0;
    snprintf(k, sizeof k, "\n# %s ", key);
    for (int i = 0; i < 3 && !out[0]; i++) {
        size_t n = 0;
        snprintf(p, sizeof p, "%s/%s", pl->dir, f[i]);
        if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) continue;
        t[n] = 0;
        const char *v = strstr(t, k);
        if (v) { v += strlen(k); snprintf(out, cap, "%.*s", (int)strcspn(v, "\r\n"), v); }
    }
    return out[0] ? 0 : -1;
}

/* the ESP's OS Adapter is this folder's (or nobody's) */
static int mine(const place_t *pl, const char *install)
{
    char id[64], have[64];
    if (osi_marker_read(install, id, sizeof id, NULL, 0) != 0 || place_says(pl, "install", have, sizeof have) != 0) return 1;
    return !strcmp(id, have);
}

/* ---- the operations ------------------------------------------------------------------------ */

/* Everything on the ESP as this folder wants it.  sb: 1 = with the shim · 0 = without · -1 = as it is (the appliance:
 * the firmware entry was made for one or the other).  1 = the Linux's menu changed · 0 · -1 + why */
static int bring(const place_t *pl, const char *install, const char *root, int sb, char *why, size_t wcap)
{
    static const char *const shim[][2] = { { "SHIMX64.EFI", "shimx64.efi" }, { "MMX64.EFI", "mmx64.efi" } };
    char s[P], d[P * 2], uuid[64], rel[OSI_PATH_CAP], id[64] = "", t[2048];
    static char cfg[8192];
    struct stat st;
    size_t n = 0;

    if (give_back(pl, install, "boot") != 0) { snprintf(why, wcap, "the kernel could not be put back into the install folder"); return -1; }
    give_back(pl, install, "boot.old");
    snprintf(s, sizeof s, "%s/boot/%s", install, SRC[0]);
    if (access(s, R_OK) != 0) { snprintf(why, wcap, "%s is not there - run the OS Adapter installer again", s); return -1; }

    for (int i = 0; i < 2; i++) {
        snprintf(s, sizeof s, "%s/EFI/%s", root, shim[i][0]);
        snprintf(d, sizeof d, "%s/%s", pl->dir, shim[i][1]);
        if (sb > 0 && esp_file(pl, s, shim[i][1], why, wcap) != 0) return -1;
    }
    snprintf(s, sizeof s, "%s/GRUBX64.EFI", root);
    snprintf(d, sizeof d, "%s/grubx64.efi", pl->dir);
    /* (a folder of before 2026-12-18 has none: the ESP's own stays) */
    if ((access(s, F_OK) == 0 || access(d, F_OK) != 0) && esp_file(pl, s, "grubx64.efi", why, wcap) != 0) return -1;

    snprintf(s, sizeof s, "%s/boot/grub/loader.cfg", install);
    if (osi_plat_read(s, t, sizeof t - 1, &n) != 0 || (t[n] = 0, osi_loader_parse(t, uuid, sizeof uuid, rel, sizeof rel)) != 0) {
        snprintf(why, wcap, "%s is not as OS Adapter writes it", s); return -1; }
    osi_marker_read(install, id, sizeof id, NULL, 0);
    if (osi_own_grub_cfg(pl->uuid, uuid, rel, id, cfg, sizeof cfg) != 0) { snprintf(why, wcap, "the folder's path is too long"); return -1; }
    snprintf(d, sizeof d, "%s/next.env", pl->dir);
    if (stat(d, &st) != 0 || st.st_size != 1024) {               /* a GRUB environment block: GRUB writes it in place */
        static char env[1025];
        memset(env, '#', 1024);
        memcpy(env, "# GRUB Environment Block\n", 25);
        if (osi_plat_write_atomic(d, env, 1024) != 0) { snprintf(why, wcap, "cannot write %s", d); return -1; }
    }
    int r = menu_write(pl, install, why, wcap);
    if (r < 0 || esp_text(pl, "grub.cfg", cfg, why, wcap) != 0) return -1;
    if (record(install, pl->uuid) != 0) { snprintf(why, wcap, "cannot write %s/manager/BOOTESP.INI", install); return -1; }
    pairs_rm(pl);
    snprintf(d, sizeof d, "%s/" OSI_OLD_MARK, pl->dir);
    unlink(d);
    for (int i = 0; i < 2 && sb == 0; i++) { snprintf(d, sizeof d, "%s/%s", pl->dir, shim[i][1]); unlink(d); }      /* no stale shim */
    return r;
}

int osi_place_sync(const char *install, char *msg, size_t mcap)
{
    char uuid[64], root[P];
    place_t pl;
    msg[0] = 0;
    if (osi_place_uuid(install, uuid, sizeof uuid) != 0 && old_uuid(install, uuid) != 0) return 0;
    if (place_open(&pl, NULL, uuid, 0, msg, mcap) != 0) return -1;
    int r = -1;
    snprintf(root, sizeof root, "%s/boot", install);
    if (!mine(&pl, install)) snprintf(msg, mcap, "EFI/OSAdapter on the EFI system partition is another OS Adapter install's - left alone");
    else r = bring(&pl, install, root, -1, msg, mcap);
    place_close(&pl);
    if (r > 0) snprintf(msg, mcap, "the boot menu on the EFI system partition was renewed");
    return r < 0 ? -1 : 0;
}

/* §rm-any: this Linux's install was taken out of the boot menu by another system: its ESP opens, EFI/OSAdapter is not on it */
int osi_place_gone(void)
{
    char uuid[64], dev[64], mnt[P], e[256], d[256];
    int ours = 0;
    osi_linux_conf_get("OSA_BOOT_UUID", uuid, sizeof uuid);
    if (!uuid[0] || osi_fat_by_uuid(uuid, dev, sizeof dev) != 0 || osi_esp_open(dev, 0, mnt, sizeof mnt, &ours) != 0) return 0;
    int gone = 0;
    if (osi_find_ci(mnt, "EFI", e, sizeof e) == 0) {
        snprintf(d, sizeof d, "%s", e);
        snprintf(mnt + strlen(mnt), sizeof mnt - strlen(mnt), "/%s", d);
        gone = osi_find_ci(mnt, "OSAdapter", e, sizeof e) != 0;
        mnt[strlen(mnt) - strlen(d) - 1] = 0;
    }
    osi_esp_close(mnt, ours);
    return gone;
}

int osi_place_names(char *msg, size_t mcap)
{
    char dir[OSI_PATH_CAP], uuid[64];
    place_t pl;
    msg[0] = 0;
    osi_linux_conf_get("OSA_INSTALL_DIR", dir, sizeof dir);
    osi_linux_conf_get("OSA_BOOT_UUID", uuid, sizeof uuid);
    if (!dir[0] || !uuid[0]) return 0;                          /* not set up · this GRUB reads the folder itself */
    if (osi_marker_read(dir, NULL, 0, NULL, 0) != 0) { snprintf(msg, mcap, "%s is not there", dir); return -1; }
    if (place_open(&pl, NULL, uuid, 0, msg, mcap) != 0) return -1;
    int r = -1;
    if (!mine(&pl, dir)) snprintf(msg, mcap, "EFI/OSAdapter on the EFI system partition is another OS Adapter install's - left alone");
    else r = menu_write(&pl, dir, msg, mcap);
    place_close(&pl);
    if (r > 0) snprintf(msg, mcap, "the machine names in the boot menu were renewed");
    return r < 0 ? -1 : 0;
}

/* EFI/OSAdapter has another install's files: may they be replaced?  Yes when that install is this Linux's own earlier one,
 * or its volume is not in this computer any more.  0 + why = no */
static int may_replace(const place_t *pl, char *why, size_t wcap)
{
    char id[64], vol[64], dir[OSI_PATH_CAP], cid[64], cmd[200], tag[64] = "";
    place_says(pl, "install", id, sizeof id);
    osi_linux_conf_get("OSA_INSTALL_DIR", dir, sizeof dir);
    if (dir[0] && osi_marker_read(dir, cid, sizeof cid, NULL, 0) == 0 && !strcmp(cid, id)) return 1;
    if (place_says(pl, "volume", vol, sizeof vol) == 0 && strspn(vol, "0123456789abcdefABCDEF-") == strlen(vol)) {
        snprintf(cmd, sizeof cmd, "lsblk -rno UUID 2>/dev/null | grep -qix '%s'", vol);
        if (system(cmd) != 0) return 1;
    }
    if (vol[0]) osi_vol_says(vol, tag, sizeof tag, dir, sizeof dir);
    snprintf(why, wcap, "OS Adapter is installed on this computer already, on %s - add to that one, or remove it first", tag[0] ? tag : vol[0] ? vol : "another disk");
    return 0;
}

/* before anything is copied: has another install a place on an ESP of this computer (any: Windows' own may be another one
 * than this Linux's)?  -1 + msg = refused */
int osi_place_check(const char *install, char *msg, size_t mcap)
{
    static const char old_win[] = "OS Adapter was installed from Windows on this computer already - use that install, or uninstall it in Windows first";
    char dev[16][64], why[300], id[64], have[64];
    place_t pl;
    int rc = 0;
    msg[0] = 0;
    if (access("/sys/firmware/efi", F_OK) != 0) return 0;
    const int n = osi_esps(dev, 16);
    for (int i = 0; i < n && rc == 0; i++) {
        if (place_open(&pl, dev[i], NULL, 0, why, sizeof why) != 0) continue;
        if (!osi_fw_ours(pl.dir)) { snprintf(msg, mcap, "%s", old_win); rc = -1; }
        else if (place_says(&pl, "install", have, sizeof have) == 0 &&
                 (osi_marker_read(install, id, sizeof id, NULL, 0) != 0 || strcmp(id, have)) && !may_replace(&pl, msg, mcap)) rc = -1;
        place_close(&pl);
    }
    return rc;
}

int osi_place_make(const char *install, const char *payload, char *msg, size_t mcap)
{
    char dev[64] = "", why[300] = "", uuid[64] = "", root[P], p[P], va[64], vb[64];
    place_t pl;
    const char *test = getenv("OSA_BOOTPLACE_TEST");
    const int had = osi_place_uuid(install, uuid, sizeof uuid) == 0 || old_uuid(install, uuid) == 0;
    msg[0] = 0;
    if (!(test && *test)) {
        if (access("/sys/firmware/efi", F_OK) != 0) { snprintf(msg, mcap, "this computer started without UEFI"); return 1; }
        if (!(had && osi_fat_by_uuid(uuid, dev, sizeof dev) == 0) && osi_boot_esp(install, dev, sizeof dev, why, sizeof why) != 0) {
            snprintf(msg, mcap, "%s", why); return 1; }
    }
    if (place_open(&pl, dev[0] ? dev : NULL, dev[0] ? NULL : "7E57-0001", 1, why, sizeof why) != 0) { snprintf(msg, mcap, "%s", why); return 1; }
    if (!osi_fw_ours(pl.dir)) {
        snprintf(msg, mcap, "OS Adapter was installed from Windows on this computer already - use that install, or uninstall it in Windows first");
        place_close(&pl); return -1;
    }
    if (!mine(&pl, install) && !may_replace(&pl, msg, mcap)) { place_close(&pl); return -1; }
    /* our GRUB: the package's, unless the folder (it updates itself) is newer */
    const int sb = osi_secure_boot_on() || getenv("OSA_MOK_FORCE") != NULL;
    snprintf(root, sizeof root, "%s/boot", install);
    osi_boot_version(root, va, sizeof va);
    snprintf(p, sizeof p, "%s/GRUBX64.EFI", root);
    const int have = access(p, R_OK) == 0;
    if (payload) {
        osi_boot_version(payload, vb, sizeof vb);
        snprintf(p, sizeof p, "%s/GRUBX64.EFI", payload);
        if (access(p, R_OK) == 0 && (!have || osi_version_cmp(vb, va) >= 0)) snprintf(root, sizeof root, "%s", payload);
    }
    int r = bring(&pl, install, root, sb, why, sizeof why);
    place_close(&pl);
    if (r < 0) {
        snprintf(p, sizeof p, "%s/boot/%s", install, SRC[0]);
        if (access(p, R_OK) != 0) { snprintf(msg, mcap, "%s", why); return -1; }
        record(install, NULL);
        snprintf(msg, mcap, "%s", why);
        return 1;
    }
    snprintf(msg, mcap, "OS Adapter's GRUB is on the EFI system partition (%s, EFI/OSAdapter)", dev[0] ? dev : pl.uuid);
    return 0;
}

int osi_place_remove(const char *install, char *msg, size_t mcap)
{
    static const char *const names[] = { "menu.cfg", "menu.prev", "menu.new", "next.env", OSI_OLD_MARK, "grub.cfg", "shimx64.efi", "mmx64.efi", "grubx64.efi" };
    char dev[64] = "", why[300] = "", uuid[64] = "", p[P * 2];
    place_t pl;
    const char *test = getenv("OSA_BOOTPLACE_TEST");
    const int here = install && (osi_place_uuid(install, uuid, sizeof uuid) == 0 || old_uuid(install, uuid) == 0);
    int rc = 0;
    msg[0] = 0;
    if (!here) osi_linux_conf_get("OSA_BOOT_UUID", uuid, sizeof uuid);       /* the folder's disk is not there */
    if (!uuid[0] && !(test && *test)) return 0;
    if (!(test && *test) && osi_fat_by_uuid(uuid, dev, sizeof dev) != 0) return 0;
    if (place_open(&pl, dev[0] ? dev : NULL, uuid[0] ? uuid : NULL, 0, why, sizeof why) != 0) return 0;      /* nothing there */
    if (!osi_fw_ours(pl.dir) || (here && !mine(&pl, install))) {
        place_close(&pl);
        if (here) record(install, NULL);
        snprintf(msg, mcap, "EFI/OSAdapter belongs to another OS Adapter install - left alone");
        return 0;
    }
    if (here && give_back(&pl, install, "boot") != 0) {
        snprintf(msg, mcap, "the kernel could not be put back into the install folder");
        place_close(&pl);
        return -1;
    }
    if (here) give_back(&pl, install, "boot.old");
    if (dev[0] && osi_fw_entries_drop(dev) != 0) rc = -1;
    pairs_rm(&pl);
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", pl.dir, names[i]);
        if (unlink(p) != 0 && errno != ENOENT) rc = -1;
    }
    rmdir(pl.dir);                                              /* only when empty */
    place_close(&pl);
    if (here) record(install, NULL);
    snprintf(msg, mcap, rc ? "OS Adapter was not fully removed from the boot menu" : "OS Adapter's GRUB and its firmware boot entry were removed");
    return rc;
}

/* Where the folder is on another disk than this GRUB and the files stayed in it: the firmware may not show GRUB
 * that disk (2026-12-17, a SATA disk behind an NVMe one). */
int osi_place_far(const char *install, char *msg, size_t mcap)
{
    char dev[64], menu[256], why[300], a[128], b[128], g[64], uuid[64], rel[OSI_PATH_CAP];
    osi_volume_t v;
    int n;
    msg[0] = 0;
    if (osi_place_uuid(install, uuid, sizeof uuid) == 0) return 0;
    if (osi_own_esp(dev, sizeof dev, menu, sizeof menu, why, sizeof why) != 0 || osi_volume_of(install, &v, rel, sizeof rel) != 0) return 0;
    if (osi_part_of(dev, a, sizeof a, &n, g, sizeof g) != 0 || osi_part_of(v.dev, b, sizeof b, &n, g, sizeof g) != 0 || !strcmp(a, b)) return 0;
    snprintf(msg, mcap, "OS Adapter is on another disk (%s) than the boot loader (%s), and OS Adapter's own GRUB could not "
                        "be put there: the boot menu may not show OS Adapter when the firmware does not start that disk.  Installing on "
                        "%s avoids this.", b, a, a);
    return 1;
}
