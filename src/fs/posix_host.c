/*
 * fs/posix_host.c — POSIX host-FS primitives + partition→kernel-mount lookup for
 * the fs_posix picker backend (DESIGN-LINUX-KVM-PIVOT §5.1).  Isolates <dirent.h>
 * etc. from fs/posix.c (FatFs `DIR` collision).  Linux-hosted; EFI-filtered.
 */
#define _GNU_SOURCE
#include "posix_host.h"

#include <stdio.h>
#include <stdlib.h>          /* realpath */
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <errno.h>
#include <blkid/blkid.h>

/* Identify a partition's FS type + label via libblkid, probing the raw region
 * within the whole-disk node (no mount, no per-partition /dev node needed). */
int pxh_probe_id(const char *disk_path, unsigned long long lba,
                 char *label, size_t label_cap, char *type, size_t type_cap)
{
    if (label && label_cap) label[0] = 0;
    if (type && type_cap)   type[0]  = 0;
    if (!disk_path) return -1;

    int fd = open(disk_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;

    int rc = -1;
    blkid_probe pr = blkid_new_probe();
    if (pr) {
        /* size 0 = from the partition offset to the end of the device; the FS
         * superblock libblkid keys on sits at the region start. */
        if (blkid_probe_set_device(pr, fd, (blkid_loff_t)(lba * 512ULL), 0) == 0 &&
            blkid_do_safeprobe(pr) == 0) {
            const char *v = NULL;
            if (type && type_cap &&
                blkid_probe_lookup_value(pr, "TYPE", &v, NULL) == 0 && v) {
                snprintf(type, type_cap, "%s", v);
                rc = 0;
            }
            v = NULL;
            if (label && label_cap &&
                blkid_probe_lookup_value(pr, "LABEL", &v, NULL) == 0 && v)
                snprintf(label, label_cap, "%s", v);
        }
        blkid_free_probe(pr);
    }
    close(fd);
    return rc;
}

/* Unescape the kernel's octal escapes (\NNN) in a /proc/mounts field into `out`. */
static void pxh_unescape_octal(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < cap; i++) {
        if (in[i] == '\\' && in[i+1] >= '0' && in[i+1] <= '7' &&
            in[i+2] >= '0' && in[i+2] <= '7' && in[i+3] >= '0' && in[i+3] <= '7') {
            out[o++] = (char)(((in[i+1]-'0')<<6) | ((in[i+2]-'0')<<3) | (in[i+3]-'0'));
            i += 3;
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = 0;
}

/* Resolve the /dev node of the partition on `disk_path` whose sysfs start
 * sector == lba (e.g. /dev/vdb + lba -> /dev/vdb1).  Returns 0 + partdev, or -1
 * (no sysfs — a file-backed dev-box disk has no kernel partition nodes). */
static int find_part_dev(const char *disk_path, unsigned long long lba,
                         char *partdev, size_t cap)
{
    if (!disk_path) return -1;
    const char *dn = strrchr(disk_path, '/');
    dn = dn ? dn + 1 : disk_path;                 /* "loop0", "sda", "nvme0n1" */

    char sysdir[300];
    snprintf(sysdir, sizeof sysdir, "/sys/block/%s", dn);
    DIR *d = opendir(sysdir);
    if (!d) {
        /* A file-backed disk (the dev-box hands image FILES to the VMM) has no node of its
         * own — but if a loop device already backs that file (udisksctl loop-setup, the
         * desktop's automount of a library image), its partition nodes ARE this disk's
         * partitions.  Use that loop: the mount it carries is adopted below (step 2). */
        char real[PATH_MAX];
        if (!realpath(disk_path, real)) return -1;
        DIR *sb = opendir("/sys/block");
        if (!sb) return -1;
        struct dirent *le;
        char loopname[256] = {0};
        while ((le = readdir(sb))) {
            if (strncmp(le->d_name, "loop", 4) != 0) continue;
            char bf[600], back[PATH_MAX];
            snprintf(bf, sizeof bf, "/sys/block/%s/loop/backing_file", le->d_name);
            FILE *f = fopen(bf, "r");
            if (!f) continue;
            int got = fgets(back, sizeof back, f) != NULL;
            fclose(f);
            if (!got) continue;
            back[strcspn(back, "\n")] = 0;
            if (strcmp(back, real) == 0) { snprintf(loopname, sizeof loopname, "%s", le->d_name); break; }
        }
        closedir(sb);
        if (!loopname[0]) return -1;
        char loopdev[272];
        snprintf(loopdev, sizeof loopdev, "/dev/%s", loopname);
        return find_part_dev(loopdev, lba, partdev, cap);
    }
    if (lba == 0) {                                  /* §whole-vol — no partition table: the volume is the disk itself */
        closedir(d);
        snprintf(partdev, cap, "/dev/%s", dn);
        return 0;
    }
    char partname[256] = {0};
    size_t dnl = strlen(dn);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, dn, dnl) != 0) continue;   /* partition of THIS disk */
        char sp[600];
        snprintf(sp, sizeof sp, "%s/%s/start", sysdir, e->d_name);
        FILE *f = fopen(sp, "r");
        if (!f) continue;
        unsigned long long start = 0;
        int got = (fscanf(f, "%llu", &start) == 1);
        fclose(f);
        if (got && start == lba) {
            snprintf(partname, sizeof partname, "%s", e->d_name);
            break;
        }
    }
    closedir(d);
    if (!partname[0]) return -1;
    snprintf(partdev, cap, "/dev/%s", partname);
    return 0;
}

/* Where is `partdev` currently mounted?  Scans /proc/mounts (which includes the
 * kernel's own auto-mounts AND our on-demand mounts) for the FIRST line whose
 * device == partdev.  Fills `mp` (mountpoint, octal-unescaped), and optionally
 * `fstype` and `*ro` (1 if mounted read-only).  Returns 0 if mounted, -1 if not.
 * Keying on the device node (not disk_path) means every reference to the same
 * physical partition resolves to the one mount, however it was named. */
static int mount_lookup(const char *partdev, char *mp, size_t mp_cap,
                        char *fstype, size_t ft_cap, int *ro)
{
    /* /proc/mounts line: "<dev> <mountpoint> <fstype> <opts> 0 0".  The kernel
     * octal-escapes space/tab/newline/backslash in the mountpoint (\040 \011
     * \012 \134) — unescape so the path is usable for open()/opendir() (e.g. the
     * META volume mounts at "/media/<user>/OS Adapter"). */
    FILE *m = fopen("/proc/mounts", "r");
    if (!m) return -1;
    char dev[260], mount[260], fst[80], opts[256];
    int found = 0;
    while (fscanf(m, "%259s %259s %79s %255s %*[^\n]", dev, mount, fst, opts) == 4) {
        int c = fgetc(m); (void)c;                /* consume the newline */
        if (strcmp(dev, partdev) == 0) {
            pxh_unescape_octal(mount, mp, mp_cap);
            if (fstype) snprintf(fstype, ft_cap, "%s", fst);
            if (ro) *ro = (!strncmp(opts, "ro", 2) &&
                           (opts[2] == ',' || opts[2] == 0)) ? 1 : 0;
            found = 1;
            break;
        }
    }
    fclose(m);
    return found ? 0 : -1;
}

int pxh_partition_mount(const char *disk_path, unsigned long long lba,
                        char *mp, size_t mp_cap, char *fstype, size_t ft_cap)
{
    char partdev[128];
    if (find_part_dev(disk_path, lba, partdev, sizeof partdev) != 0) return -1;
    return mount_lookup(partdev, mp, mp_cap, fstype, ft_cap, NULL);
}

/* ------------------------------------------------------------------ */
/* On-demand mount manager — ref-counted                               */
/*                                                                      */
/* External disks the desktop / appliance didn't auto-mount are mounted */
/* here when a consumer (picker browse, or a guest image medium) first  */
/* needs one, and unmounted when the last reference is released.  Needs */
/* a real kernel partition node (find_part_dev) + privilege to mount —  */
/* satisfied on the appliance (PID 1 root, /dev/vdbN) and bare metal;   */
/* a file-backed dev-box disk (no partition nodes) simply isn't         */
/* on-demand mountable (browse it via new-qemu instead).                */
/*                                                                      */
/* Entries are keyed by the partition DEVICE (partdev), so two refs to  */
/* the same physical partition via different disk_path spellings share  */
/* one mount instead of the second racing into an EBUSY re-mount.  If   */
/* the partition is ALREADY mounted (the kernel/desktop did it, or an   */
/* earlier ref we lost track of), we adopt that mount (`owned`=0) rather */
/* than mounting again, and leave it alone on release.                  */
/* ------------------------------------------------------------------ */

#define OD_MAX 16
static struct {
    int                used;
    char               partdev[128]; /* /dev node — the reuse key */
    char               disk[256];
    unsigned long long lba;
    char               mp[PATH_MAX];
    int                refs;
    int                writable;   /* mounted read/write (vs MS_RDONLY) */
    int                owned;      /* 1 = we mounted it (unmount on last release);
                                    * 0 = adopted an existing mount (leave it) */
} od_tab[OD_MAX];

/* Best-effort remount of an existing mountpoint to read/write (for a writable
 * consumer arriving at a mount that came up RO).  Returns 1 on success. */
static int remount_rw(const char *mp)
{
    unsigned long rf = MS_REMOUNT | MS_NOSUID | MS_NODEV;
    if (mount(NULL, mp, NULL, rf, NULL) == 0) return 1;
    fprintf(stderr, "[od-mount] remount-rw %s failed: %s\n", mp, strerror(errno));
    return 0;
}

/* blkid TYPE string -> kernel mount fstype.  Most match; only NTFS differs
 * (the rw in-kernel driver is "ntfs3"; acquire retries "ntfs" as a fallback). */
static const char *map_fstype(const char *blk)
{
    if (!strncmp(blk, "ntfs", 4)) return "ntfs3";
    return blk;   /* vfat / ext4 / ext3 / ext2 / exfat used as-is */
}

/* §box-picker — where /dev node `dev` is mounted now.  0 = found. */
int pxh_mount_of(const char *dev, char *mp, size_t cap)
{
    int ro = 0;
    return mount_lookup(dev, mp, cap, NULL, 0, &ro) == 0 ? 0 : -1;
}

int pxh_partition_acquire(const char *disk_path, unsigned long long lba,
                          char *mp, size_t mp_cap, int writable)
{
    if (!disk_path) return -1;

    char partdev[128];
    if (find_part_dev(disk_path, lba, partdev, sizeof partdev) != 0) {
        fprintf(stderr, "[od-mount] %s lba %llu: no kernel partition node "
                "(file-backed disk?) — not mountable\n", disk_path, lba);
        return -1;
    }

    /* 1) Already tracked for this partition device — share it (a second
     *    reference via a different disk_path spelling lands here too).  A
     *    writable request over an RO mount remounts it read/write. */
    int free_slot = -1;
    for (int i = 0; i < OD_MAX; i++) {
        if (od_tab[i].used) {
            if (strcmp(od_tab[i].partdev, partdev) == 0) {
                if (writable && !od_tab[i].writable && remount_rw(od_tab[i].mp))
                    od_tab[i].writable = 1;
                od_tab[i].refs++;
                snprintf(mp, mp_cap, "%s", od_tab[i].mp);
                return 0;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) return -1;

    /* 2) Not tracked but already mounted (kernel/desktop auto-mount, or a ref we
     *    lost) — adopt that mount rather than re-mounting the busy device. */
    char emp[PATH_MAX]; int ero = 0;
    if (mount_lookup(partdev, emp, sizeof emp, NULL, 0, &ero) == 0) {
        if (writable && ero && remount_rw(emp)) ero = 0;
        od_tab[free_slot].used     = 1;
        snprintf(od_tab[free_slot].partdev, sizeof od_tab[free_slot].partdev, "%s", partdev);
        snprintf(od_tab[free_slot].disk,    sizeof od_tab[free_slot].disk,    "%s", disk_path);
        od_tab[free_slot].lba      = lba;
        snprintf(od_tab[free_slot].mp, sizeof od_tab[free_slot].mp, "%s", emp);
        od_tab[free_slot].refs     = 1;
        od_tab[free_slot].writable = ero ? 0 : 1;
        od_tab[free_slot].owned    = 0;   /* adopted — never unmount it */
        fprintf(stderr, "[od-mount] adopted existing mount %s at %s (%s)\n",
                partdev, emp, ero ? "ro" : "rw");
        snprintf(mp, mp_cap, "%s", emp);
        return 0;
    }

    /* 3) Mount it ourselves. */
    char type[32] = {0};
    if (pxh_probe_id(disk_path, lba, NULL, 0, type, sizeof type) != 0 || !type[0]) {
        fprintf(stderr, "[od-mount] %s: could not identify filesystem\n", partdev);
        return -1;
    }

    char m[PATH_MAX];
    snprintf(m, sizeof m, "/tmp/osa-mnt/%d", free_slot);
    mkdir("/tmp", 0755);            /* parents may not exist on the appliance */
    mkdir("/tmp/osa-mnt", 0700);
    mkdir(m, 0700);

    unsigned long flags = MS_NOSUID | MS_NODEV | (writable ? 0UL : MS_RDONLY);
    const char *fs = map_fstype(type);
    if (mount(partdev, m, fs, flags, NULL) != 0 &&
        !(strcmp(fs, "ntfs3") == 0 && mount(partdev, m, "ntfs", flags, NULL) == 0)) {
        fprintf(stderr, "[od-mount] mount %s (%s%s) at %s failed: %s\n",
                partdev, fs, writable ? ",rw" : ",ro", m, strerror(errno));
        rmdir(m);
        return -1;
    }
    fprintf(stderr, "[od-mount] mounted %s (%s%s) at %s\n",
            partdev, fs, writable ? ",rw" : ",ro", m);

    od_tab[free_slot].used     = 1;
    snprintf(od_tab[free_slot].partdev, sizeof od_tab[free_slot].partdev, "%s", partdev);
    snprintf(od_tab[free_slot].disk,    sizeof od_tab[free_slot].disk,    "%s", disk_path);
    od_tab[free_slot].lba      = lba;
    snprintf(od_tab[free_slot].mp, sizeof od_tab[free_slot].mp, "%s", m);
    od_tab[free_slot].refs     = 1;
    od_tab[free_slot].writable = writable ? 1 : 0;
    od_tab[free_slot].owned    = 1;
    snprintf(mp, mp_cap, "%s", m);
    return 0;
}

/* Drop one reference.  Match by partition device so a release via any disk_path
 * spelling hits the shared entry.  Only OUR mounts are torn down; adopted ones
 * are left for whoever really owns them. */
void pxh_partition_release(const char *disk_path, unsigned long long lba)
{
    if (!disk_path) return;
    char partdev[128];
    if (find_part_dev(disk_path, lba, partdev, sizeof partdev) != 0) return;
    for (int i = 0; i < OD_MAX; i++) {
        if (od_tab[i].used && strcmp(od_tab[i].partdev, partdev) == 0) {
            if (--od_tab[i].refs <= 0) {
                if (od_tab[i].owned) {
                    umount2(od_tab[i].mp, MNT_DETACH);
                    rmdir(od_tab[i].mp);
                }
                od_tab[i].used = 0;
            }
            return;
        }
    }
}

/* Force-drop every on-demand mount on a disk, regardless of refcount — called
 * when the disk is handed to the guest raw, so a host FS view can't coexist
 * with the guest writing its sectors.  Adopted mounts (not ours) are released
 * from the table but left mounted — ripping a kernel/desktop mount here would
 * be more disruptive than the stale view, and a raw-passthrough disk we didn't
 * mount ourselves isn't one we auto-mounted for a browse anyway. */
void pxh_disk_unmount_all(const char *disk_path)
{
    if (!disk_path) return;
    for (int i = 0; i < OD_MAX; i++) {
        if (od_tab[i].used && strcmp(od_tab[i].disk, disk_path) == 0) {
            if (od_tab[i].owned) {
                umount2(od_tab[i].mp, MNT_DETACH);
                rmdir(od_tab[i].mp);
                fprintf(stderr, "[od-mount] dropped %s (disk now raw to guest)\n",
                        od_tab[i].mp);
            }
            od_tab[i].used = 0;
        }
    }
}

void *pxh_opendir(const char *path) { return opendir(path); }

int pxh_readdir(void *h, const char *parent, char *name, size_t name_cap,
                int *is_dir, unsigned long long *size)
{
    DIR *d = (DIR *)h;
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(name, name_cap, "%s", e->d_name);
        struct stat st;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s", parent, e->d_name);
        int dir = 0; unsigned long long sz = 0;
        if (stat(full, &st) == 0) { dir = S_ISDIR(st.st_mode); sz = dir ? 0 : (unsigned long long)st.st_size; }
        if (is_dir) *is_dir = dir;
        if (size)   *size   = sz;
        return 1;
    }
    return 0;
}

void pxh_closedir(void *h) { if (h) closedir((DIR *)h); }

int       pxh_open (const char *path, int writable)
{ return open(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC); }
long long pxh_size (int fd) { struct stat st; return (fstat(fd, &st) == 0) ? (long long)st.st_size : -1; }
long      pxh_pread(int fd, void *buf, unsigned long len, unsigned long long off)
{ ssize_t r = pread(fd, buf, len, (off_t)off); return (long)r; }
long      pxh_pwrite(int fd, const void *buf, unsigned long len, unsigned long long off)
{ ssize_t r = pwrite(fd, buf, len, (off_t)off); return (long)r; }
void      pxh_close(int fd) { if (fd >= 0) close(fd); }
