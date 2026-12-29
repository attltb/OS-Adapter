/*
 * host/optical_dev_linux.c — a CD/DVD drive on Linux (sr devices · SG_IO) — optical_dev.h.
 *
 * O_NONBLOCK: opening it the ordinary way locks the tray, and fails without a disc.  An ordinary user's program may send
 * the write commands only on a handle opened for writing (the kernel's SG_IO filter).
 */
#define _GNU_SOURCE
#include "tools/serial.h"
#include "host/optical_dev.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/cdrom.h>
#include <scsi/sg.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

int odev_open(const char *path, int how)
{
    if (osim_path(path)) return osim_open(path);
    return open(path, (how == ODEV_READ ? O_RDONLY : O_RDWR) | O_NONBLOCK | O_CLOEXEC | (how == ODEV_WRITE_EXCL ? O_EXCL : 0));
}

void odev_close(int h) { if (h >= 0 && !osim_handle(h)) close(h); }

UINT32 odev_cmd(int h, const UINT8 *cdb, UINT8 ncdb, int dir, void *buf, UINT32 len, int ms, odev_res_t *res)
{
    UINT8 sense[32] = { 0 };
    struct sg_io_hdr io;
    if (res) memset(res, 0, sizeof *res);
    if (osim_handle(h)) return osim_cmd(cdb, dir, buf, len, res);
    memset(&io, 0, sizeof io);
    io.interface_id = 'S';
    io.cmdp = (UINT8 *)cdb; io.cmd_len = ncdb;
    io.dxferp = buf; io.dxfer_len = len;
    io.dxfer_direction = !len || dir == ODEV_NONE ? SG_DXFER_NONE : dir == ODEV_OUT ? SG_DXFER_TO_DEV : SG_DXFER_FROM_DEV;
    io.sbp = sense; io.mx_sb_len = sizeof sense;
    io.timeout = (unsigned)ms;
    if (ioctl(h, SG_IO, &io) != 0) {
        /* EPERM: the kernel does not let this command through — the drive never saw it */
        if (errno == EPERM || errno == EINVAL) { if (res) { res->sense[0] = 0x70; res->sense[2] = 5; res->sense[12] = 0x20; res->nsense = 18; } return 0x0520; }
        return 0xFF00;
    }
    if (res) {
        res->got = len > (UINT32)(io.resid > 0 ? io.resid : 0) ? len - (UINT32)(io.resid > 0 ? io.resid : 0) : 0;
        res->nsense = io.sb_len_wr; memcpy(res->sense, sense, sizeof sense);
    }
    if (!(io.info & SG_INFO_CHECK)) return 0;
    if (io.sb_len_wr >= 14 && (sense[0] & 0x7E) == 0x70) {
        const UINT32 key = sense[2] & 15u;
        return key <= 1 ? 0 : key << 8 | sense[12];             /* 1 = it managed after all */
    }
    return io.host_status ? 0xFF00 : 0x0400;
}

BOOLEAN odev_here(int h)
{
    struct stat st;
    char p[64];
    if (osim_handle(h) || fstat(h, &st)) return TRUE;
    snprintf(p, sizeof p, "/sys/dev/block/%u:%u", major(st.st_rdev), minor(st.st_rdev));
    return access(p, F_OK) == 0;
}

BOOLEAN odev_has_disc(int h) { return osim_handle(h) ? osim_has_disc() : ioctl(h, CDROM_DRIVE_STATUS, CDSL_CURRENT) == CDS_DISC_OK; }
BOOLEAN odev_changed(int h)  { return osim_handle(h) ? osim_changed()  : ioctl(h, CDROM_MEDIA_CHANGED, CDSL_CURRENT) > 0; }

int odev_scan(char (*path)[280], int max)
{
    int n = 0;
    DIR *d = opendir("/sys/block");
    if (!d) return 0;
    for (struct dirent *e; n < max && (e = readdir(d)); )
        if (!strncmp(e->d_name, "sr", 2)) snprintf(path[n++], sizeof path[0], "/dev/%s", e->d_name);
    closedir(d);
    return n;
}

int odev_eject(int h, BOOLEAN open_it, char *why, UINT32 cap)
{
    if (osim_handle(h)) return -1;
    errno = 0;
    const int r = ioctl(h, open_it ? CDROMEJECT : CDROMCLOSETRAY, 0);
    if (r) snprintf(why, cap, "ioctl %d %s", r, r < 0 ? strerror(errno) : "");
    return r;
}

static BOOLEAN dev_mounted(const char *dev)
{
    struct stat st;
    FILE *f = stat(dev, &st) == 0 ? fopen("/proc/self/mountinfo", "re") : NULL;
    if (!f) return FALSE;
    static char line[2048];                                     /* the thread's */
    unsigned ma, mi;
    BOOLEAN is = FALSE;
    while (!is && fgets(line, sizeof line, f))
        is = sscanf(line, "%*d %*d %u:%u", &ma, &mi) == 2 && ma == major(st.st_rdev) && mi == minor(st.st_rdev);
    fclose(f);
    return is;
}

/* Which program of the user's has the mounted disc open (a file or folder of it, or it stands in it): "" = not seen. */
static void dev_user(const char *dev, char *out, size_t cap)
{
    struct stat st, s;
    DIR *pd = stat(dev, &st) == 0 ? opendir("/proc") : NULL;
    out[0] = 0;
    if (!pd) return;
    for (struct dirent *e; !out[0] && (e = readdir(pd)); ) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char p[600];
        snprintf(p, sizeof p, "/proc/%s/cwd", e->d_name);
        BOOLEAN is = stat(p, &s) == 0 && s.st_dev == st.st_rdev;
        snprintf(p, sizeof p, "/proc/%s/fd", e->d_name);
        const int dfd = is ? -1 : open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        DIR *fd = dfd >= 0 ? fdopendir(dfd) : NULL;
        for (struct dirent *f; fd && !is && (f = readdir(fd)); )
            is = f->d_name[0] != '.' && fstatat(dfd, f->d_name, &s, 0) == 0 && s.st_dev == st.st_rdev;
        if (fd) closedir(fd);
        else if (dfd >= 0) close(dfd);
        if (!is) continue;
        snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
        FILE *c = fopen(p, "re");
        if (c && fgets(out, (int)cap, c)) out[strcspn(out, "\n")] = 0;
        if (c) fclose(c);
        if (!strcmp(out, "nautilus")) snprintf(out, cap, "Files");       /* as its window says */
    }
    closedir(pd);
}

/* The desktop's own unmount, as its file manager does it: never by force.  FALSE = it said no (its words are in the log). */
static BOOLEAN dev_unmount(const char *dev)
{
    char *const av[] = { "udisksctl", "unmount", "--no-user-interaction", "-b", (char *)dev, NULL };
    char out[400] = "";
    size_t n = 0;
    ssize_t r;
    int p[2], st = -1;
    pid_t pid;
    if (pipe2(p, O_CLOEXEC)) return FALSE;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_adddup2(&fa, p[1], 2);
    const int e = posix_spawnp(&pid, av[0], &fa, NULL, av, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    while (!e && n + 1 < sizeof out && (r = read(p[0], out + n, sizeof out - 1 - n)) > 0) n += (size_t)r;
    close(p[0]);
    out[strcspn(out, "\n")] = 0;
    if (!e) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    serial_printf("[optical] %a: unmount on this computer: %a\n", dev, e ? strerror(e) : out);
    return !e && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

BOOLEAN odev_release(const char *path, char *who, UINT32 cap)
{
    who[0] = 0;
    if (osim_path(path)) return TRUE;
    for (int k = 0; k < 4 && dev_mounted(path); k++)
        if (!dev_unmount(path)) { dev_user(path, who, cap); return FALSE; }
    return TRUE;
}
