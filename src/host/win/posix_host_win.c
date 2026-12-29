/*
 * host/win/posix_host_win.c — fs/posix_host.h on Windows (§win-picker): the box Picker's host-FS primitives.
 *
 * A volume here is one Windows has mounted already (fs/volume.c lists those with a drive letter — devpath = «D:\»):
 * nothing to probe or mount, so the partition-by-LBA calls (the appliance's on-demand mounts of a host disk it opened
 * raw — fs/posix_host.c) have no work and say no; the directory and file calls are the CRT's (UTF-8 paths: the ANSI
 * code page is UTF-8 — host/win/osa-vmm.manifest).
 */
#include "fs/posix_host.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int pxh_probe_id(const char *disk_path, unsigned long long lba, char *label, size_t label_cap, char *type, size_t type_cap)
{
    (void)disk_path; (void)lba;
    if (label && label_cap) label[0] = 0;
    if (type && type_cap) type[0] = 0;
    return -1;
}
int pxh_partition_mount(const char *disk_path, unsigned long long lba, char *mp, size_t mp_cap, char *fstype, size_t ft_cap)
{ (void)disk_path; (void)lba; (void)mp; (void)mp_cap; (void)fstype; (void)ft_cap; return -1; }
int pxh_partition_acquire(const char *disk_path, unsigned long long lba, char *mp, size_t mp_cap, int writable)
{ (void)disk_path; (void)lba; (void)mp; (void)mp_cap; (void)writable; return -1; }
void pxh_partition_release(const char *disk_path, unsigned long long lba) { (void)disk_path; (void)lba; }
void pxh_disk_unmount_all(const char *disk_path) { (void)disk_path; }

/* a volume root «D:\» is its own mount — «D:/» (a bare «D:» would be that drive's current folder) */
int pxh_mount_of(const char *dev, char *mp, size_t cap)
{
    if (!dev || !dev[0] || dev[1] != ':') return -1;
    snprintf(mp, cap, "%c:/", dev[0]);
    struct stat st;
    return stat(mp, &st) == 0 ? 0 : -1;
}

void *pxh_opendir(const char *path) { return opendir(path); }

int pxh_readdir(void *h, const char *parent, char *name, size_t name_cap, int *is_dir, unsigned long long *size)
{
    DIR *d = (DIR *)h;
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(name, name_cap, "%s", e->d_name);
        struct stat st;
        char full[1024];
        size_t pl = strlen(parent);
        snprintf(full, sizeof full, "%s%s%s", parent, pl && (parent[pl - 1] == '/' || parent[pl - 1] == '\\') ? "" : "/", e->d_name);
        int dir = 0; unsigned long long sz = 0;
        if (stat(full, &st) == 0) { dir = S_ISDIR(st.st_mode); sz = dir ? 0 : (unsigned long long)st.st_size; }
        if (is_dir) *is_dir = dir;
        if (size)   *size   = sz;
        return 1;
    }
    return 0;
}

void pxh_closedir(void *h) { if (h) closedir((DIR *)h); }

int       pxh_open (const char *path, int writable) { return open(path, (writable ? O_RDWR : O_RDONLY) | O_BINARY); }
long long pxh_size (int fd) { struct stat st; return fstat(fd, &st) == 0 ? (long long)st.st_size : -1; }
long      pxh_pread(int fd, void *buf, unsigned long len, unsigned long long off) { return (long)pread(fd, buf, len, (long long)off); }
long      pxh_pwrite(int fd, const void *buf, unsigned long len, unsigned long long off) { return (long)pwrite(fd, buf, len, (long long)off); }
void      pxh_close(int fd) { if (fd >= 0) close(fd); }
