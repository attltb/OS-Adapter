/*
 * install/osi_linux.c — the installer core's Linux side (osi.h): volumes from
 * lsblk (util-linux, on every distro), files through POSIX, GRUB through the
 * distro's own config generator (DESIGN-INSTALL-LAYOUT.md §리눅스 배포).
 */
#define _GNU_SOURCE
#include "install/osi.h"
#include "install/osi_linux_int.h"

#include <sys/time.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <netdb.h>
#include <linux/rtc.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <ftw.h>
#include <pwd.h>
#include <unistd.h>

/* ---- files ------------------------------------------------------------------- */

int osi_plat_mkdirs(const char *path)
{
    char p[OSI_PATH_CAP];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(p, 0755) != 0 && errno != EEXIST) return -1;
        *s = '/';
    }
    if (mkdir(p, 0755) != 0 && errno != EEXIST) return -1;
    return osi_plat_is_dir(p) ? 0 : -1;
}

int osi_plat_is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int osi_plat_is_abs(const char *path) { return path && path[0] == '/'; }

int osi_plat_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

int osi_plat_rename(const char *from, const char *to) { return rename(from, to); }

int osi_plat_rm_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char q[OSI_PATH_CAP + 256];
        snprintf(q, sizeof q, "%s/%s", path, e->d_name);
        if (osi_plat_rm_tree(q) != 0) rc = -1;
    }
    closedir(d);
    return rmdir(path) == 0 ? rc : -1;
}

static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode & 0777);
    if (out < 0) { close(in); return -1; }
    static char buf[1 << 20];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof buf)) > 0)
        for (ssize_t o = 0; o < n; ) {
            ssize_t w = write(out, buf + o, (size_t)(n - o));
            if (w <= 0) { rc = -1; goto done; }
            o += w;
        }
    if (n < 0) rc = -1;
done:
    if (fsync(out) != 0) rc = -1;
    if (close(out) != 0) rc = -1;
    close(in);
    return rc;
}

int osi_plat_copy_tree(const char *src, const char *dst, char *err, size_t errcap)
{
    struct stat st;
    if (stat(src, &st) != 0) { if (err) snprintf(err, errcap, "cannot read %s", src); return -1; }
    if (!S_ISDIR(st.st_mode)) {
        if (copy_file(src, dst, st.st_mode) != 0) { if (err) snprintf(err, errcap, "cannot copy %s", src); return -1; }
        return 0;
    }
    if (osi_plat_mkdirs(dst) != 0) { if (err) snprintf(err, errcap, "cannot create %s", dst); return -1; }
    DIR *d = opendir(src);
    if (!d) { if (err) snprintf(err, errcap, "cannot read %s", src); return -1; }
    struct dirent *e;
    int rc = 0;
    while (rc == 0 && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s2[OSI_PATH_CAP + 256], d2[OSI_PATH_CAP + 256];
        snprintf(s2, sizeof s2, "%s/%s", src, e->d_name);
        snprintf(d2, sizeof d2, "%s/%s", dst, e->d_name);
        rc = osi_plat_copy_tree(s2, d2, err, errcap);
    }
    closedir(d);
    return rc;
}

int osi_plat_write_atomic(const char *path, const char *data, size_t n)
{
    char tmp[OSI_PATH_CAP + 16];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    int rc = 0;
    for (size_t o = 0; o < n; ) {
        ssize_t w = write(fd, data + o, n - o);
        if (w <= 0) { rc = -1; break; }
        o += (size_t)w;
    }
    if (fsync(fd) != 0) rc = -1;
    if (close(fd) != 0) rc = -1;
    if (rc == 0 && rename(tmp, path) != 0) rc = -1;
    if (rc != 0) unlink(tmp);
    return rc;
}

int osi_plat_read(const char *path, char *buf, size_t cap, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t r = fread(buf, 1, cap - 1, f);
    int big = !feof(f);
    fclose(f);
    if (big) return -1;                       /* never act on half a file */
    buf[r] = 0;
    if (n) *n = r;
    return 0;
}

uint64_t osi_plat_tree_bytes(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return (uint64_t)st.st_size;
    DIR *d = opendir(path);
    if (!d) return 0;
    uint64_t sum = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char q[OSI_PATH_CAP + 256];
        snprintf(q, sizeof q, "%s/%s", path, e->d_name);
        sum += osi_plat_tree_bytes(q);
    }
    closedir(d);
    return sum;
}

int osi_plat_list_dirs(const char *dir, char (*names)[256], int cap)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while (n < cap && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char q[OSI_PATH_CAP + 256];
        snprintf(q, sizeof q, "%s/%s", dir, e->d_name);
        if (osi_plat_is_dir(q)) snprintf(names[n++], 256, "%s", e->d_name);
    }
    closedir(d);
    return n;
}

void osi_plat_new_id(char *out, size_t cap)
{
    unsigned char b[16] = {0};
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { if (read(fd, b, sizeof b) != (ssize_t)sizeof b) { /* stays partly zero */ } close(fd); }
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    snprintf(out, cap, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* ---- volumes ----------------------------------------------------------------- */

/* lsblk -P value: KEY="…" with \xHH escapes. */
static void kv(const char *line, const char *key, char *out, size_t cap)
{
    char pat[32];
    snprintf(pat, sizeof pat, " %s=\"", key);
    const char *p = strstr(line, pat);
    if (!p && !strncmp(line, pat + 1, strlen(pat + 1))) p = line - 1;
    out[0] = 0;
    if (!p) return;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (p[0] == '\\' && p[1] == 'x' && p[2] && p[3]) {
            char h[3] = { p[2], p[3], 0 };
            out[o++] = (char)strtol(h, NULL, 16);
            p += 4;
        } else out[o++] = *p++;
    }
    out[o] = 0;
}

#define ESP_GUID "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"

typedef struct { char name[64], tran[16]; int rm, hotplug; } disk_info_t;

/* A device sits on an open dm-crypt somewhere below it (LUKS → LVM → the volume: Ubuntu's «LVM and encryption»).
 * lsblk -P lists a device once per parent, each row with that parent's PKNAME — every row of `name` is followed. */
static int on_crypt(char (*lines)[1024], int nl, const char *name, int depth)
{
    if (!name[0] || depth > 8) return 0;
    char n[128], t[32], pk[128];
    for (int i = 0; i < nl; i++) {
        kv(lines[i], "NAME", n, sizeof n);
        if (strcmp(n, name)) continue;
        kv(lines[i], "TYPE", t, sizeof t);
        if (!strcmp(t, "crypt")) return 1;
        kv(lines[i], "PKNAME", pk, sizeof pk);
        if (on_crypt(lines, nl, pk, depth + 1)) return 1;
    }
    return 0;
}

int osi_volumes(osi_volume_t *v, int cap, char *err, size_t errcap)
{
    FILE *f = popen("lsblk -P -b -o NAME,PATH,FSTYPE,UUID,LABEL,MOUNTPOINT,RO,RM,TYPE,SIZE,PKNAME,TRAN,HOTPLUG,PARTTYPE 2>/dev/null", "r");
    if (!f) { if (err) snprintf(err, errcap, "cannot run lsblk"); return -1; }
    static char lines[512][1024];
    int nl = 0;
    while (nl < 512 && fgets(lines[nl], sizeof lines[nl], f)) nl++;
    if (pclose(f) != 0 && nl == 0) { if (err) snprintf(err, errcap, "lsblk failed"); return -1; }

    /* whole disks first: removable-ness lives on the disk */
    static disk_info_t disks[128];
    int nd = 0;
    char t[256];
    for (int i = 0; i < nl && nd < 128; i++) {
        kv(lines[i], "TYPE", t, sizeof t);
        if (strcmp(t, "disk")) continue;
        kv(lines[i], "NAME", disks[nd].name, sizeof disks[nd].name);
        kv(lines[i], "TRAN", disks[nd].tran, sizeof disks[nd].tran);
        kv(lines[i], "RM", t, sizeof t);      disks[nd].rm = atoi(t);
        kv(lines[i], "HOTPLUG", t, sizeof t); disks[nd].hotplug = atoi(t);
        nd++;
    }

    int n = 0;
    for (int i = 0; i < nl && n < cap; i++) {
        osi_volume_t *x = &v[n];
        memset(x, 0, sizeof *x);
        char type[32], parttype[64], pk[64];
        kv(lines[i], "TYPE", type, sizeof type);
        kv(lines[i], "FSTYPE", x->fstype, sizeof x->fstype);
        if (!x->fstype[0] || !strcmp(type, "loop") || !strcmp(type, "rom")) continue;
        if (!strcmp(x->fstype, "swap") || !strcmp(x->fstype, "squashfs") || !strcmp(x->fstype, "iso9660") ||
            !strcmp(x->fstype, "LVM2_member") || !strcmp(x->fstype, "linux_raid_member")) continue;
        kv(lines[i], "PARTTYPE", parttype, sizeof parttype);
        if (!strcasecmp(parttype, ESP_GUID)) continue;                 /* the ESP is GRUB's, not a volume to install into */
        kv(lines[i], "PATH", x->dev, sizeof x->dev);
        kv(lines[i], "UUID", x->uuid, sizeof x->uuid);
        kv(lines[i], "LABEL", x->label, sizeof x->label);
        kv(lines[i], "MOUNTPOINT", x->mount, sizeof x->mount);
        kv(lines[i], "SIZE", t, sizeof t); x->size = strtoull(t, NULL, 10);
        kv(lines[i], "PKNAME", pk, sizeof pk);
        snprintf(x->disk, sizeof x->disk, "/dev/%s", pk[0] ? pk : "");
        int ro = 0;
        kv(lines[i], "RO", t, sizeof t); ro = atoi(t);
        for (int k = 0; k < nd; k++)
            if (!strcmp(disks[k].name, pk))
                x->removable = disks[k].rm || disks[k].hotplug || !strcmp(disks[k].tran, "usb");

        if (x->mount[0]) {
            struct statvfs sv;
            if (statvfs(x->mount, &sv) == 0) {
                x->avail = (uint64_t)sv.f_bavail * sv.f_frsize;
                if (sv.f_flag & ST_RDONLY) ro = 1;
            }
        }

        int fs_ok = !strcmp(x->fstype, "ext4") || !strcmp(x->fstype, "ntfs") || !strcmp(x->fstype, "ntfs3") ||
                    !strcmp(x->fstype, "exfat") || !strcmp(x->fstype, "vfat") || !strcmp(x->fstype, "btrfs");
        char nm[128];
        kv(lines[i], "NAME", nm, sizeof nm);
        if (!strcmp(x->fstype, "crypto_LUKS") || !strcasecmp(x->fstype, "BitLocker") || on_crypt(lines, nl, nm, 0))
            x->state = OSI_VOL_ENCRYPTED;
        else if (!fs_ok || !strcmp(type, "lvm") || !strncmp(type, "raid", 4))
            x->state = OSI_VOL_FS_UNSUPPORTED;
        else if (x->removable)  x->state = OSI_VOL_REMOVABLE;
        else if (!x->mount[0])  x->state = OSI_VOL_NOT_MOUNTED;
        else if (ro)            x->state = OSI_VOL_READ_ONLY;
        else if (!strcmp(x->fstype, "vfat")) x->state = OSI_VOL_FAT32;
        else                    x->state = OSI_VOL_OK;
        n++;
    }
    return n;
}

int osi_volume_of(const char *path, osi_volume_t *out, char *rel, size_t relcap)
{
    char real[PATH_MAX];
    if (!realpath(path, real)) return -1;
    static osi_volume_t v[128];
    int nv = osi_volumes(v, 128, NULL, 0), best = -1;
    size_t bestlen = 0;
    for (int i = 0; i < nv; i++) {
        const char *m = v[i].mount;
        size_t ml = strlen(m);
        if (!ml) continue;
        int hit = !strcmp(m, "/") ? 1
                : (!strncmp(real, m, ml) && (real[ml] == '/' || real[ml] == 0));
        if (hit && ml >= bestlen) { best = i; bestlen = ml; }
    }
    if (best < 0) return -1;
    *out = v[best];
    const char *r = !strcmp(v[best].mount, "/") ? real : real + bestlen;
    /* btrfs: GRUB and appliance-init read the volume from its top-level subvolume, so the path
     * starts with the mounted subvolume's own (Fedora mounts subvol=root at / → «/root/var/lib/…») */
    char fsroot[OSI_PATH_CAP] = "";
    if (!strcmp(v[best].fstype, "btrfs")) {
        char cmd[OSI_PATH_CAP + 64];
        snprintf(cmd, sizeof cmd, "findmnt -no FSROOT --mountpoint '%s' 2>/dev/null", v[best].mount);
        FILE *f = strchr(v[best].mount, '\'') ? NULL : popen(cmd, "r");
        if (f) { if (!fgets(fsroot, sizeof fsroot, f)) fsroot[0] = 0; pclose(f); }
        fsroot[strcspn(fsroot, "\n")] = 0;
        if (!strcmp(fsroot, "/")) fsroot[0] = 0;
    }
    snprintf(rel, relcap, "%s%s", fsroot, !strcmp(r, "/") ? "" : r);
    return 0;
}

/* ---- GRUB on a Linux host ---------------------------------------------------- */

static int run(const char *const argv[])
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) { execvp(argv[0], (char *const *)argv); _exit(127); }
    int st;
    if (waitpid(p, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* §usb-allow.  The device's own strings are not to be trusted in a rule: anything but the plainest characters becomes `?`
 * (one character of any kind).  udev gives the seat's active user the access (uaccess — the file must sort before
 * 73-seat-late.rules). */
static int usb_attr(const char *port, const char *name, char *out, size_t cap)
{
    char p[200];
    snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", port, name);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) n--;
    out[n] = 0;
    return 0;
}
int osi_usb_allow(const char *port, const char *id, char *err, size_t errcap)
{
    char vid[16], pid[16], cls[16], ser[130], line[400], sys[200];
    if (!port[0] || strspn(port, "0123456789-.") != strlen(port) || strlen(port) > 31
        || usb_attr(port, "idVendor", vid, sizeof vid) || usb_attr(port, "idProduct", pid, sizeof pid)
        || usb_attr(port, "bDeviceClass", cls, sizeof cls)) {
        snprintf(err, errcap, "there is no USB device at %.40s", port);
        return -1;
    }
    char now[40];
    snprintf(now, sizeof now, "%s:%s", vid, pid);
    if (strspn(now, "0123456789abcdef:") != 9 || strlen(now) != 9 || strcmp(now, id)) {
        snprintf(err, errcap, "the USB device at %s is another one now", port);
        return -1;
    }
    if (!strcmp(cls, "09")) { snprintf(err, errcap, "%s is a hub", id); return -1; }
    if (usb_attr(port, "serial", ser, sizeof ser)) ser[0] = 0;
    for (char *c = ser; *c; c++)
        if (!(*c >= '0' && *c <= '9') && !(*c >= 'A' && *c <= 'Z') && !(*c >= 'a' && *c <= 'z') && !strchr("-_.:", *c)) *c = '?';
    snprintf(line, sizeof line, "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"%s\", ATTR{idProduct}==\"%s\"%s%s%s, "
             "TAG+=\"uaccess\"\n", vid, pid, ser[0] ? ", ATTR{serial}==\"" : "", ser, ser[0] ? "\"" : "");
    static char txt[65536];
    size_t n = 0;
    if (osi_plat_read(OSI_USB_RULES, txt, sizeof txt, &n) != 0) n = 0;
    txt[n < sizeof txt ? n : sizeof txt - 1] = 0;
    if (!n) n = (size_t)snprintf(txt, sizeof txt, "# OS Adapter - USB devices the user at this computer may hand to a guest (Setup, USB Configuration).\n"
                                 "# Delete a line, or this file, to take the permission back.\n");
    if (!strstr(txt, line)) {
        if (n + strlen(line) >= sizeof txt) { snprintf(err, errcap, "%s is full", OSI_USB_RULES); return -1; }
        strcpy(txt + n, line);
        if (osi_plat_mkdirs("/etc/udev/rules.d") != 0 || osi_plat_write_atomic(OSI_USB_RULES, txt, strlen(txt)) != 0
            || chmod(OSI_USB_RULES, 0644) != 0) {
            snprintf(err, errcap, "cannot write %s: %s", OSI_USB_RULES, strerror(errno));
            return -1;
        }
    }
    snprintf(sys, sizeof sys, "/sys/bus/usb/devices/%s", port);
    const char *rl[] = { "udevadm", "control", "--reload", NULL };
    const char *tr[] = { "udevadm", "trigger", "--action=change", "--settle", sys, NULL };
    if (run(rl) != 0 || run(tr) != 0) { snprintf(err, errcap, "udev did not take the new rule"); return -1; }
    return 0;
}

static int on_path(const char *cmd)
{
    const char *path = getenv("PATH");
    char buf[4096];
    snprintf(buf, sizeof buf, "%s:/usr/sbin:/sbin", path ? path : "/usr/bin:/bin");
    for (char *s = strtok(buf, ":"); s; s = strtok(NULL, ":")) {
        char q[OSI_PATH_CAP];
        snprintf(q, sizeof q, "%s/%s", s, cmd);
        if (access(q, X_OK) == 0) return 1;
    }
    return 0;
}

int osi_linux_grub_update(char *which, size_t whichcap, char *err, size_t errcap)
{
    /* Debian family · Fedora/openSUSE · Arch and the rest. */
    if (on_path("update-grub")) {
        snprintf(which, whichcap, "update-grub");
        const char *a[] = { "update-grub", NULL };
        if (run(a) == 0) return 0;
    } else if (on_path("grub2-mkconfig")) {
        snprintf(which, whichcap, "grub2-mkconfig -o /boot/grub2/grub.cfg");
        const char *a[] = { "grub2-mkconfig", "-o", "/boot/grub2/grub.cfg", NULL };
        if (run(a) == 0) return 0;
    } else if (on_path("grub-mkconfig")) {
        snprintf(which, whichcap, "grub-mkconfig -o /boot/grub/grub.cfg");
        const char *a[] = { "grub-mkconfig", "-o", "/boot/grub/grub.cfg", NULL };
        if (run(a) == 0) return 0;
    } else {
        snprintf(which, whichcap, "(none)");
        if (err) snprintf(err, errcap, "no GRUB on this system (update-grub · grub2-mkconfig · grub-mkconfig not found)");
        return -1;
    }
    if (err) snprintf(err, errcap, "%s failed", which);
    return -1;
}

/* `tools` = ③ the management programs only: the folder was installed elsewhere, its boot side is not this Linux's */
static int conf_write(const char *root, const char *dest, const char *uuid, const char *rel, int menu, int tools, char *err, size_t errcap)
{
    char boot[64] = "";
    char p[OSI_PATH_CAP + 64], txt[OSI_PATH_CAP * 2 + 1024];
    if (!root) root = "";
    if (!dest) dest = "";
    if (!rel) rel = "";
    if (!tools) osi_place_uuid(dest, boot, sizeof boot);       /* §own-grub */
    if (strchr(dest, '\'') || strchr(rel, '\'') || strchr(rel, '"') || strchr(uuid, '\'')) {
        if (err) snprintf(err, errcap, "the install folder path cannot contain quotes");
        return -1;
    }
    /* values that survive `. CONF` with spaces in the path */
    int n = snprintf(txt, sizeof txt,
        "# OS Adapter — the install folder the GRUB script (" OSI_LINUX_GRUBD ") puts in the menu.\n"
        "# OSA_VOL_UUID + OSA_VOL_REL = where GRUB finds it; OSA_INSTALL_DIR = the same folder as this Linux sees it.\n"
        "# OSA_BOOT_UUID = the EFI system partition with OS Adapter's own GRUB, which an entry hands over to (empty: none - this GRUB reads the folder).\n"
        "# OSA_GRUB_MENU = no: not in this Linux's GRUB menu (the firmware's boot menu has OS Adapter).\n"
        "%sOSA_INSTALL_DIR='%s'\nOSA_VOL_UUID='%s'\nOSA_VOL_REL='%s'\nOSA_BOOT_UUID='%s'\nOSA_GRUB_MENU='%s'\n%s",
        tools ? "# OSA_TOOLS_ONLY = yes: installed from another system; this Linux only manages it (its boot menu is left alone).\n" : "",
        dest, uuid, rel, boot, menu ? "yes" : "no", tools ? "OSA_TOOLS_ONLY='yes'\n" : "");
    snprintf(p, sizeof p, "%s" OSI_LINUX_CONF, root);
    if (osi_plat_write_atomic(p, txt, (size_t)n) != 0) { if (err) snprintf(err, errcap, "cannot write %s", p); return -1; }
    if (tools) return 0;
    snprintf(p, sizeof p, "%s" OSI_LINUX_GRUBD, root);
    if (!menu && access(p, F_OK) != 0) return 0;               /* (a package's script is there anyway: it reads OSA_GRUB_MENU) */
    const char *s = osi_grubd_script();
    if (osi_plat_write_atomic(p, s, strlen(s)) != 0 || chmod(p, 0755) != 0) {
        if (err) snprintf(err, errcap, "cannot write %s", p);
        return -1;
    }
    return 0;
}

void osi_linux_conf_get(const char *key, char *out, size_t cap)
{
    char t[8192], k[64]; size_t n = 0;
    out[0] = 0;
    if (osi_plat_read(OSI_LINUX_CONF, t, sizeof t - 1, &n) != 0) return;
    t[n] = 0;
    snprintf(k, sizeof k, "\n%s='", key);
    const char *v = strstr(t, k);
    if (v) { v += strlen(k); snprintf(out, cap, "%.*s", (int)strcspn(v, "'\n"), v); }
}

int osi_linux_menu_there(void)
{
    static const char *const at[] = { "/boot/grub2/grub.cfg", "/boot/grub/grub.cfg" };
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(at[i], "r");
        char l[1024]; int hit = 0;
        while (f && !hit && fgets(l, sizeof l, f)) hit = strstr(l, "osa_boot") || strstr(l, "osa_root");
        if (f) fclose(f);
        if (hit) return 1;
    }
    return 0;
}

int osi_linux_menu_can(char *why, size_t wcap)
{
    osi_owner_t o;
    why[0] = 0;
    if (!on_path("update-grub") && !on_path("grub2-mkconfig") && !on_path("grub-mkconfig")) {
        snprintf(why, wcap, "this Linux has no GRUB");
        return 0;
    }
    osi_linux_boot_owner(&o);
    if (o.kind != OSI_OWNER_OTHER) return 1;
    snprintf(why, wcap, "this computer starts another system's GRUB (%s), which only that system may change", o.esp_dir);
    return 0;
}

int osi_linux_grub_install(const char *root, const char *dest, int menu, char *err, size_t errcap)
{
    osi_volume_t v; char rel[OSI_PATH_CAP];
    if (osi_volume_of(dest, &v, rel, sizeof rel) != 0) { if (err) snprintf(err, errcap, "%s is not on a local volume", dest); return -1; }
    return conf_write(root, dest, v.uuid, rel, menu, 0, err, errcap);
}

/* ---- ③ the management programs only (2026-12-26 user) ---------------------------------------------------- */

int osi_linux_tools_only(void)
{
    char t[16];
    osi_linux_conf_get("OSA_TOOLS_ONLY", t, sizeof t);
    return !strcmp(t, "yes");
}

/* udisksctl, in C so its words can be read; its output → out.  Exit status, or -1. */
int osi_udisksctl(char *out, size_t cap, const char *a1, const char *a2, const char *a3, const char *a4)
{
    int fd[2];
    if (pipe(fd)) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (pid == 0) {
        dup2(fd[1], 1); dup2(fd[1], 2); close(fd[0]); close(fd[1]);
        setenv("LC_ALL", "C", 1);
        execlp("udisksctl", "udisksctl", a1, a2, a3, a4, (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    size_t o = 0;
    ssize_t r;
    while ((r = read(fd[0], out + o, o + 1 < cap ? cap - o - 1 : 0)) > 0) o += (size_t)r;
    out[o] = 0;
    close(fd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    for (size_t i = o; i > 0 && (out[i - 1] == '\n' || out[i - 1] == ' '); i--) out[i - 1] = 0;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* This Linux's install folder.  A volume that only the desktop mounts (Windows' drive, a stick) is not there after a start, or
 * is at another place: found by its UUID, and with `mount` mounted the way the file manager does it. */
int osi_linux_own_dir(char *out, size_t cap, int mount, char *err, size_t errcap)
{
    static osi_volume_t v[128];
    char dir[OSI_PATH_CAP], uuid[64], rel[OSI_PATH_CAP], o[1024];
    out[0] = err[0] = 0;
    osi_linux_conf_get("OSA_INSTALL_DIR", dir, sizeof dir);
    osi_linux_conf_get("OSA_VOL_UUID", uuid, sizeof uuid);
    osi_linux_conf_get("OSA_VOL_REL", rel, sizeof rel);
    if (!dir[0]) { snprintf(err, errcap, "not set up"); return -1; }
    if (osi_marker_read(dir, NULL, 0, NULL, 0) == 0) { snprintf(out, cap, "%s", dir); return 0; }
    for (int turn = 0; uuid[0] && turn < 2; turn++) {
        const int n = osi_volumes(v, 128, NULL, 0);
        int i = 0;
        while (i < n && strcasecmp(v[i].uuid, uuid)) i++;
        if (i >= n) { snprintf(err, errcap, "its drive is not connected"); break; }
        if (v[i].mount[0]) {
            snprintf(dir, sizeof dir, "%.2000s%.2000s", strcmp(v[i].mount, "/") ? v[i].mount : "", rel);
            if (osi_marker_read(dir, NULL, 0, NULL, 0) == 0) { snprintf(out, cap, "%s", dir); return 0; }
            break;
        }
        if (!mount || turn) { snprintf(err, errcap, "its volume (%s) is not mounted", v[i].dev); break; }
        if (osi_udisksctl(o, sizeof o, "mount", "-b", v[i].dev, NULL) != 0) { snprintf(err, errcap, "its volume (%s) could not be mounted: %.300s", v[i].dev, o); break; }
    }
    if (!err[0]) snprintf(err, errcap, "%.300s is not there", dir);
    return -1;
}

int osi_linux_bundle(const char *dest, char *err, size_t errcap)
{
    osi_volume_t v; char rel[OSI_PATH_CAP], own[OSI_PATH_CAP], id[64], oid[64], real[PATH_MAX];
    struct stat st;
    if (!realpath(dest, real) || strlen(real) >= OSI_PATH_CAP || osi_marker_read(real, id, sizeof id, NULL, 0) != 0) {
        snprintf(err, errcap, "%s is not an OS Adapter install folder", dest); return -1; }
    if (osi_volume_of(real, &v, rel, sizeof rel) != 0) { snprintf(err, errcap, "%s is not on a local volume", dest); return -1; }
    osi_linux_conf_get("OSA_INSTALL_DIR", own, sizeof own);
    if (own[0] && !osi_linux_tools_only() && osi_marker_read(own, oid, sizeof oid, NULL, 0) == 0) {
        if (!strcmp(id, oid)) return 1;                        /* this Linux's own install: managed already, its boot side stays recorded */
        snprintf(err, errcap, "this Linux has its own OS Adapter at %s - remove that one first", own); return -1;
    }
    if (conf_write(NULL, real, v.uuid, rel, 0, 1, err, errcap) != 0) return -1;
    /* made without a user (OS Adapter's own Manager, a root shell): the desktop user could not change its machines */
    if ((!strcmp(v.fstype, "ext4") || !strcmp(v.fstype, "btrfs")) && stat(real, &st) == 0 && st.st_uid == 0) osi_linux_give_to_user(real);
    return 0;
}

int osi_linux_grub_remove(const char *root, char *err, size_t errcap)
{
    char p[OSI_PATH_CAP + 64];
    if (!root) root = "";
    snprintf(p, sizeof p, "%s" OSI_LINUX_GRUBD, root);
    if (unlink(p) != 0 && errno != ENOENT) { if (err) snprintf(err, errcap, "cannot remove %s", p); return -1; }
    snprintf(p, sizeof p, "%s" OSI_LINUX_CONF, root);
    if (unlink(p) != 0 && errno != ENOENT) { if (err) snprintf(err, errcap, "cannot remove %s", p); return -1; }
    return 0;
}

/* ---- ② boot USB ----------------------------------------------------------------- */

#include <sys/mount.h>
#include <time.h>

/* Mount points that make a disk «the system's» — never offered, never written. */
static int is_system_mount(const char *mp)
{
    static const char *sys[] = { "/", "/boot", "/boot/efi", "/efi", "/usr", "/var", "/home", NULL };
    for (int i = 0; sys[i]; i++) if (!strcmp(mp, sys[i])) return 1;
    return 0;
}

int osi_disks(osi_disk_t *d, int cap, char *err, size_t errcap)
{
    FILE *f = popen("lsblk -P -b -o NAME,PATH,TYPE,SIZE,VENDOR,MODEL,RM,HOTPLUG,TRAN,PKNAME,MOUNTPOINT 2>/dev/null", "r");
    if (!f) { if (err) snprintf(err, errcap, "cannot run lsblk"); return -1; }
    static char lines[512][1024];
    int nl = 0;
    while (nl < 512 && fgets(lines[nl], sizeof lines[nl], f)) nl++;
    pclose(f);
    int n = 0;
    char t[256], name[64], vendor[64], model[64];
    for (int i = 0; i < nl && n < cap; i++) {
        kv(lines[i], "TYPE", t, sizeof t);
        if (strcmp(t, "disk")) continue;
        osi_disk_t *x = &d[n];
        memset(x, 0, sizeof *x);
        kv(lines[i], "NAME", name, sizeof name);
        kv(lines[i], "PATH", x->dev, sizeof x->dev);
        kv(lines[i], "SIZE", t, sizeof t); x->size = strtoull(t, NULL, 10);
        if (!x->size) continue;                                   /* an empty card reader */
        if (!strncmp(name, "fd", 2)) continue;                    /* a floppy drive is removable too — not a stick */
        kv(lines[i], "VENDOR", vendor, sizeof vendor);
        kv(lines[i], "MODEL", model, sizeof model);
        for (int k = (int)strlen(vendor) - 1; k >= 0 && vendor[k] == ' '; k--) vendor[k] = 0;   /* lsblk pads VENDOR */
        for (int k = (int)strlen(model) - 1; k >= 0 && model[k] == ' '; k--) model[k] = 0;
        snprintf(x->model, sizeof x->model, "%s%s%s", vendor, vendor[0] && model[0] ? " " : "", model);
        kv(lines[i], "RM", t, sizeof t);      x->removable  = atoi(t);
        kv(lines[i], "HOTPLUG", t, sizeof t); x->removable |= atoi(t);
        kv(lines[i], "TRAN", t, sizeof t);    x->removable |= !strcmp(t, "usb");
        /* any of its partitions (or the disk itself) mounted as part of the system? */
        for (int k = 0; k < nl; k++) {
            char pk[64], mp[OSI_PATH_CAP], nm[64];
            kv(lines[k], "PKNAME", pk, sizeof pk);
            kv(lines[k], "NAME", nm, sizeof nm);
            kv(lines[k], "MOUNTPOINT", mp, sizeof mp);
            if ((!strcmp(pk, name) || !strcmp(nm, name)) && is_system_mount(mp)) x->system = 1;
        }
        n++;
    }
    return n;
}

static void step(const osi_usb_req_t *r, const char *s)
{
    if (r->progress) r->progress(s, r->ctx);
}

/* /dev/sdb → /dev/sdb1 · /dev/nvme0n1 → /dev/nvme0n1p1 · /dev/mmcblk0 → /dev/mmcblk0p1 */
static void part_path(const char *dev, int k, char *out, size_t cap)
{
    size_t l = strlen(dev);
    int digit = l && dev[l - 1] >= '0' && dev[l - 1] <= '9';
    snprintf(out, cap, "%s%s%d", dev, digit ? "p" : "", k);
}

static int run_quiet(const char *const argv[])
{
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) { dup2(fd, 1); }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int st;
    if (waitpid(p, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* What is mounted from `dev` or its partitions, in mount order */
static int disk_mounts(const char *dev, char mps[][OSI_PATH_CAP], int cap)
{
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    char line[2048];
    int nm = 0;
    size_t dl = strlen(dev);
    while (nm < cap && fgets(line, sizeof line, f)) {
        char src[512], mp[OSI_PATH_CAP];
        if (sscanf(line, "%511s %1023s", src, mp) != 2) continue;
        if (strncmp(src, dev, dl)) continue;
        /* /proc/mounts escapes a space as \040 */
        char *o = mps[nm];
        for (const char *q = mp; *q; q++) {
            if (q[0] == '\\' && q[1] >= '0' && q[1] <= '7' && q[2] && q[3]) { *o++ = (char)strtol((char[]){q[1], q[2], q[3], 0}, NULL, 8); q += 3; }
            else *o++ = *q;
        }
        *o = 0;
        nm++;
    }
    fclose(f);
    return nm;
}

/* §usb-busy (2026-12-27): the program that keeps `dev` from being unmounted — a file or folder of it open, or its
 * current folder there.  A file manager holds the folder its window shows; the desktop's own unmount (gio) is refused
 * just the same, so all that helps is to say who it is.  A user sees only their own programs, root all.  1 = who. */
int osi_drive_in_use(const char *dev, char *who, size_t cap)
{
    static char mps[64][OSI_PATH_CAP];
    const int nm = disk_mounts(dev, mps, 64);
    struct dirent *e, *x;
    DIR *d = nm ? opendir("/proc") : NULL;
    int hit = 0;
    while (d && !hit && (e = readdir(d))) {
        const long pid = strtol(e->d_name, NULL, 10);
        if (pid <= 0 || pid == (long)getpid()) continue;
        char p[128], l[4096];
        snprintf(p, sizeof p, "/proc/%ld/fd", pid);
        DIR *q = opendir(p);
        for (int k = 0; !hit; k++) {                       /* cwd, then each open file */
            if (k == 0) snprintf(p, sizeof p, "/proc/%ld/cwd", pid);
            else if (q && (x = readdir(q))) snprintf(p, sizeof p, "/proc/%ld/fd/%.32s", pid, x->d_name);
            else break;
            const ssize_t n = readlink(p, l, sizeof l - 1);
            if (n <= 0) continue;
            l[n] = 0;
            for (int i = 0; i < nm && !hit; i++) {
                const size_t ml = strlen(mps[i]);
                hit = !strncmp(l, mps[i], ml) && (l[ml] == '/' || !l[ml]);
            }
        }
        if (q) closedir(q);
        if (!hit) continue;
        size_t n = 0;
        snprintf(p, sizeof p, "/proc/%ld/comm", pid);
        if (osi_plat_read(p, l, sizeof l - 1, &n) != 0) n = 0;
        l[n] = 0; l[strcspn(l, "\n")] = 0;
        snprintf(who, cap, "%.60s", l[0] ? l : "?");
    }
    if (d) closedir(d);
    return hit;
}

/* Unmount everything mounted from `dev` or its partitions (a desktop auto-mounts a USB). */
static int unmount_disk(const char *dev, char *err, size_t errcap)
{
    static char mps[64][OSI_PATH_CAP];
    for (int pass = 0; pass < 2; pass++) {
        char busy[OSI_PATH_CAP] = "", who[80];
        const int nm = disk_mounts(dev, mps, 64);
        if (!nm) return 0;
        for (int i = nm - 1; i >= 0; i--)          /* deepest last-mounted first */
            if (umount2(mps[i], 0) != 0 && pass == 1) snprintf(busy, sizeof busy, "%s", mps[i]);
        if (busy[0]) {
            if (!osi_drive_in_use(dev, who, sizeof who)) snprintf(who, sizeof who, "a program");
            if (err) snprintf(err, errcap, "%s is using %s — close it and try again", who, busy);
            return -1;
        }
    }
    return 0;
}

static int wait_node(const char *path)
{
    for (int i = 0; i < 100; i++) {           /* udev / devtmpfs make the nodes — up to 10 s */
        struct stat st;
        if (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) return 0;
        usleep(100000);
    }
    return -1;
}

static int read_uuid(const char *part, char *out, size_t cap)
{
    char cmd[256];
    snprintf(cmd, sizeof cmd, "blkid -p -o value -s UUID '%s' 2>/dev/null", part);
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    out[0] = 0;
    if (!fgets(out, (int)cap, f)) out[0] = 0;
    pclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return out[0] ? 0 : -1;
}

int osi_usb_write(const osi_usb_req_t *r, char *err, size_t errcap)
{
    #define FAIL(...) do { if (err) snprintf(err, errcap, __VA_ARGS__); goto fail; } while (0)
    char p1[80], p2[80], efi[OSI_PATH_CAP + 64], mnt_esp[64] = "", mnt_vol[64] = "";
    struct stat st;
    if (!r || !r->dev || !r->payload) { if (err) snprintf(err, errcap, "no device / payload"); return -1; }
    snprintf(efi, sizeof efi, "%s/EFI/BOOTX64.EFI", r->payload);
    if (!osi_plat_exists(efi)) { if (err) snprintf(err, errcap, "the payload has no EFI/BOOTX64.EFI (GRUB)"); return -1; }
    if (stat(r->dev, &st) != 0 || !S_ISBLK(st.st_mode)) { if (err) snprintf(err, errcap, "%s is not a disk", r->dev); return -1; }

    /* The guards are the same list the wizard shows: a whole, removable, non-system disk. */
    static osi_disk_t d[64];
    int nd = osi_disks(d, 64, err, errcap), found = -1;
    for (int i = 0; i < nd; i++) if (!strcmp(d[i].dev, r->dev)) found = i;
    if (found < 0) { if (err) snprintf(err, errcap, "%s is not a whole disk", r->dev); return -1; }
    if (d[found].system) { if (err) snprintf(err, errcap, "%s holds this computer's system — refused", r->dev); return -1; }
    {   /* room for the payload + the ESP + a margin (a 4 KB «disk» once reached this point) */
        uint64_t need = osi_plat_tree_bytes(r->payload) + ((uint64_t)OSI_USB_ESP_MB << 20) + (64ull << 20);
        if (d[found].size < need) {
            if (err) snprintf(err, errcap, "%s is too small: OS Adapter needs %llu MB", r->dev, (unsigned long long)(need >> 20));
            return -1;
        }
    }
    if (!d[found].removable && !(r->allow_fixed && !strcmp(r->allow_fixed, r->dev))) {
        if (err) snprintf(err, errcap, "%s is not a removable drive — refused", r->dev);
        return -1;
    }

    step(r, "Unmounting the drive");
    if (unmount_disk(r->dev, err, errcap) != 0) return -1;

    step(r, "Partitioning");
    {
        /* §one-entry: NoBlockIOProtocol (GPT attribute bit 1) = «the firmware ignores this partition» — an ASUS
         * boot menu listed the stick twice, «Partition 1» and «Partition 2».  GRUB reads the whole disk and
         * parses the table itself; Linux does not look at the bit. */
        char cmd[256];
        snprintf(cmd, sizeof cmd, "sfdisk --quiet --wipe always --wipe-partitions always '%s' >/dev/null 2>&1", r->dev);
        FILE *f = popen(cmd, "w");
        if (!f) FAIL("cannot run sfdisk");
        fprintf(f,
            "label: gpt\n"
            "start=2048, size=%dMiB, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name=\"EFI system partition\"\n"
            "type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=\"OS Adapter\", attrs=\"NoBlockIOProtocol\"\n", OSI_USB_ESP_MB);
        if (pclose(f) != 0) FAIL("partitioning %s failed (sfdisk)", r->dev);
    }
    part_path(r->dev, 1, p1, sizeof p1);
    part_path(r->dev, 2, p2, sizeof p2);
    {
        const char *a[] = { "udevadm", "settle", NULL };
        run_quiet(a);
    }
    if (wait_node(p1) != 0 || wait_node(p2) != 0) FAIL("the new partitions did not appear (%s)", p2);

    step(r, "Formatting");
    {
        const char *a[] = { "mkfs.vfat", "-F", "32", "-n", "OSA-EFI", p1, NULL };
        if (run_quiet(a) != 0) FAIL("formatting %s failed (mkfs.vfat)", p1);
        const char *b[] = { "mkfs.exfat", "-L", "OS Adapter", p2, NULL };
        if (run_quiet(b) != 0) FAIL("formatting %s failed (mkfs.exfat — is exfatprogs installed?)", p2);
    }
    char uuid[64];
    if (read_uuid(p2, uuid, sizeof uuid) != 0) FAIL("no filesystem UUID on %s", p2);

    step(r, "Copying OS Adapter");
    snprintf(mnt_vol, sizeof mnt_vol, "/tmp/osa-usb-vol.XXXXXX");
    if (!mkdtemp(mnt_vol)) { mnt_vol[0] = 0; FAIL("cannot make a mount point"); }
    if (mount(p2, mnt_vol, "exfat", 0, NULL) != 0) FAIL("cannot mount %s (exfat): %s", p2, strerror(errno));
    {
        osi_folder_req_t fr = { .payload = r->payload, .dest = mnt_vol, .bare_metal = !r->test_serial,
                                .vol_uuid = uuid, .vol_rel = "" };
        if (osi_folder_install(&fr, err, errcap) != 0) goto fail;
    }

    step(r, "Installing the boot loader");
    snprintf(mnt_esp, sizeof mnt_esp, "/tmp/osa-usb-esp.XXXXXX");
    if (!mkdtemp(mnt_esp)) { mnt_esp[0] = 0; FAIL("cannot make a mount point"); }
    if (mount(p1, mnt_esp, "vfat", 0, NULL) != 0) FAIL("cannot mount %s (vfat): %s", p1, strerror(errno));
    {
        char dst[128], cfg[4096];
        snprintf(dst, sizeof dst, "%s/EFI/BOOT", mnt_esp);
        if (osi_plat_mkdirs(dst) != 0) FAIL("cannot create %s", dst);
        snprintf(dst, sizeof dst, "%s/EFI/BOOT/BOOTX64.EFI", mnt_esp);
        if (osi_plat_copy_tree(efi, dst, err, errcap) != 0) goto fail;
        snprintf(dst, sizeof dst, "%s/EFI/BOOT/grub.cfg", mnt_esp);
        if (osi_usb_grub_cfg(uuid, r->test_serial, cfg, sizeof cfg) != 0 ||
            osi_plat_write_atomic(dst, cfg, strlen(cfg)) != 0) FAIL("cannot write %s", dst);
    }

    step(r, "Finishing");
    sync();
    if (umount2(mnt_esp, 0) != 0) FAIL("cannot unmount %s", p1);
    rmdir(mnt_esp); mnt_esp[0] = 0;
    if (umount2(mnt_vol, 0) != 0) FAIL("cannot unmount %s", p2);
    rmdir(mnt_vol); mnt_vol[0] = 0;
    sync();
    return 0;

fail:
    if (mnt_esp[0]) { umount2(mnt_esp, 0); rmdir(mnt_esp); }
    if (mnt_vol[0]) { umount2(mnt_vol, 0); rmdir(mnt_vol); }
    return -1;
    #undef FAIL
}

/* ---- §mok — Secure Boot: the project certificate (DESIGN-SELF-UPDATE.md §Secure Boot (A)) ---- */

#include "install/project_sb_cert.h"

int osi_secure_boot_on(void)
{
    FILE *f = fopen("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c", "rb");
    if (!f) return 0;
    unsigned char b[5] = {0};
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    return n == 5 && b[4] == 1;
}

static int sh(const char *cmd) { int r = system(cmd); return WIFEXITED(r) ? WEXITSTATUS(r) : -1; }

/* the built-in certificate as a file (mokutil · sbverify want one): «dir»/project-sb.{der,pem} */
static int sb_cert_files(char *dir, size_t cap)
{
    const char *t = getenv("TMPDIR");
    snprintf(dir, cap, "%s/osa-sb.XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(dir)) return -1;
    char p[OSI_PATH_CAP];
    snprintf(p, sizeof p, "%s/project-sb.der", dir);
    int ok = osi_plat_write_atomic(p, (const char *)osi_sb_cert_der, sizeof osi_sb_cert_der) == 0;
    snprintf(p, sizeof p, "%s/project-sb.pem", dir);
    ok = ok && osi_plat_write_atomic(p, osi_sb_cert_pem, strlen(osi_sb_cert_pem)) == 0;
    return ok ? 0 : -1;
}
static void sb_cert_drop(const char *dir)
{
    char p[OSI_PATH_CAP];
    snprintf(p, sizeof p, "%s/project-sb.der", dir); unlink(p);
    snprintf(p, sizeof p, "%s/project-sb.pem", dir); unlink(p);
    rmdir(dir);
}
static int sb_force(void) { return getenv("OSA_MOK_FORCE") != NULL; }     /* tests: act as if Secure Boot were on */

/* ---- MokTimeout: noted before we set it, put back after the enrolment ---- */
static int efivar_mutable(const char *path);
#ifndef EFI_GLOBAL
#define EFI_GLOBAL "8be4df61-93ca-11d2-aa0d-00e098032b8c"
#endif
#define SHIM_GUID   "605dab50-e046-4300-abb6-3dd810dd8b23"
#define MOKTIMEOUT  "/sys/firmware/efi/efivars/MokTimeout-" SHIM_GUID
#define MOKNEW      "/sys/firmware/efi/efivars/MokNew-" SHIM_GUID
#define MOK_NOTE    "manager/MOKTIMEOUT.TXT"

/* «osa-moktimeout 1» · «prev absent» | «prev N» — kept from the FIRST time (a second install must not note our -1) */
static void mok_timeout_note(const char *dest)
{
    char p[OSI_PATH_CAP + 32], t[96];
    if (!dest || !*dest) return;
    snprintf(p, sizeof p, "%s/" MOK_NOTE, dest);
    if (osi_plat_exists(p)) return;
    unsigned char b[8];
    int fd = open(MOKTIMEOUT, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? read(fd, b, sizeof b) : -1;
    if (fd >= 0) close(fd);
    if (n == 8) {
        int32_t v = (int32_t)((uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24);
        snprintf(t, sizeof t, "osa-moktimeout 1\nprev %d\n", (int)v);
    } else snprintf(t, sizeof t, "osa-moktimeout 1\nprev absent\n");
    snprintf(p, sizeof p, "%s/manager", dest);
    osi_plat_mkdirs(p);
    snprintf(p, sizeof p, "%s/" MOK_NOTE, dest);
    osi_plat_write_atomic(p, t, strlen(t));
}

int osi_linux_mok_timeout_restore(const char *install, char *msg, size_t mcap)
{
    char p[OSI_PATH_CAP + 32], t[128];
    size_t n = 0;
    msg[0] = 0;
    snprintf(p, sizeof p, "%s/" MOK_NOTE, install);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return 0;          /* nothing noted */
    t[n] = 0;
    if (osi_plat_exists(MOKNEW)) { snprintf(msg, mcap, "enrolment still pending — MokTimeout stays -1"); return 0; }
    if (access("/sys/firmware/efi/efivars", W_OK) != 0 || !osi_plat_exists("/sys/firmware/efi/efivars/SecureBoot-" EFI_GLOBAL))
        { snprintf(msg, mcap, "efivarfs not writable — MokTimeout left"); return -1; }
    const char *pv = strstr(t, "\nprev ");
    if (!pv) { unlink(p); snprintf(msg, mcap, "odd %s — dropped", MOK_NOTE); return -1; }
    pv += 6;
    if (!strncmp(pv, "absent", 6)) {
        if (osi_plat_exists(MOKTIMEOUT)) { efivar_mutable(MOKTIMEOUT); if (unlink(MOKTIMEOUT) != 0) { snprintf(msg, mcap, "cannot delete MokTimeout: %s", strerror(errno)); return -1; } }
        snprintf(msg, mcap, "MokTimeout removed (shim's own 10 s again)");
    } else {
        int32_t v = (int32_t)strtol(pv, NULL, 10);
        unsigned char b[8] = { 0x07, 0, 0, 0, (unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16), (unsigned char)(v >> 24) };
        if (osi_plat_exists(MOKTIMEOUT)) efivar_mutable(MOKTIMEOUT);
        int fd = open(MOKTIMEOUT, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0 || write(fd, b, sizeof b) != (ssize_t)sizeof b) {
            if (fd >= 0) close(fd);
            snprintf(msg, mcap, "cannot write MokTimeout: %s", strerror(errno)); return -1;
        }
        close(fd);
        snprintf(msg, mcap, "MokTimeout back to %d", (int)v);
    }
    unlink(p);
    return 1;
}

/* ---- §luks-tpm ---------------------------------------------------------------- */

static size_t b64url_dec(const char *s, size_t n, unsigned char *o, size_t cap)
{
    unsigned acc = 0; int bits = 0; size_t k = 0;
    for (size_t i = 0; i < n && k < cap; i++) {
        int c = (unsigned char)s[i], v;
        if (c >= 'A' && c <= 'Z') v = c - 'A'; else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52; else if (c == '-' || c == '+') v = 62;
        else if (c == '_' || c == '/') v = 63; else break;
        acc = (acc << 6) | (unsigned)v; bits += 6;
        if (bits >= 8) { bits -= 8; o[k++] = (unsigned char)(acc >> bits); }
    }
    return k;
}

/* PCR numbers in `s` up to the closing `end` char (`]` of a JSON array · `"` of clevis' "7,14") → a bit mask */
static unsigned pcr_mask(const char *s, char end)
{
    unsigned m = 0;
    for (; *s && *s != end; s++)
        if (*s >= '0' && *s <= '9') { long v = strtol(s, (char **)&s, 10); if (v >= 0 && v < 32) m |= 1u << v; s--; }
    return m;
}

static void pcr_str(unsigned m, char *o, size_t cap)
{
    size_t k = 0; o[0] = 0;
    for (int i = 0; i < 32 && k + 4 < cap; i++)
        if (m & (1u << i)) k += (size_t)snprintf(o + k, cap - k, "%s%d", k ? "+" : "", i);
}

int osi_linux_luks_tpm_at_risk(int mok_new, int menu, char *out, size_t cap)
{
    /* 1 = the firmware's boot entries and order (§boot-name) · 8 · 9 = this Linux's GRUB's commands and files */
    const unsigned risky = (1u << 1) | (menu ? (1u << 8) | (1u << 9) : 0u) | (mok_new ? 1u << 14 : 0u);
    size_t o = 0; int n = 0;
    if (cap) out[0] = 0;
    FILE *f = popen("lsblk -rno PATH,FSTYPE 2>/dev/null", "r");
    if (!f) return 0;
    char line[512];
    static char devs[32][256]; int nd = 0;
    while (nd < 32 && fgets(line, sizeof line, f)) {
        char p[256], t[64];
        if (sscanf(line, "%255s %63s", p, t) == 2 && !strcmp(t, "crypto_LUKS") && !strchr(p, '\''))
            snprintf(devs[nd++], sizeof devs[0], "%s", p);
    }
    pclose(f);
    static char js[1 << 16];
    for (int d = 0; d < nd; d++)
        for (int tid = 0; tid < 32; tid++) {           /* one token at a time: its type · keyslots · PCRs are its own */
            char cmd[400];
            snprintf(cmd, sizeof cmd, "cryptsetup token export --token-id %d '%.255s' 2>/dev/null", tid, devs[d]);
            if (!(f = popen(cmd, "r"))) break;
            size_t len = fread(js, 1, sizeof js - 1, f);
            pclose(f);
            js[len] = 0;
            if (!len) continue;
            unsigned m = 0;
            int clevis = 0;
            const char *t;
            if ((t = strstr(js, "\"tpm2-pcrs\"")) && (t = strchr(t, '[')))        /* systemd-cryptenroll */
                m = pcr_mask(t + 1, ']');
            else if (strstr(js, "\"clevis\"") && (t = strstr(js, "\"protected\""))) {   /* clevis: base64url JSON */
                const char *q = strchr(t + 11, ':'), *e;
                if (!q || !(q = strchr(q, '"')) || !(e = strchr(q + 1, '"'))) continue;
                static unsigned char hdr[8192];
                size_t hl = b64url_dec(q + 1, (size_t)(e - q - 1), hdr, sizeof hdr - 1);
                hdr[hl] = 0;
                const char *pc = strstr((char *)hdr, "\"pcr_ids\""), *v;
                if (!pc || !strstr((char *)hdr, "tpm2") || !(v = strchr(pc + 9, ':'))) continue;
                while (*++v == ' ') ;
                m = *v == '[' ? pcr_mask(v + 1, ']') : *v == '"' ? pcr_mask(v + 1, '"') : 0;
                clevis = 1;
            }
            const unsigned bad = m & risky;
            if (!bad) continue;
            char all[96], hit[96], slot[16] = "?";
            pcr_str(m, all, sizeof all); pcr_str(bad, hit, sizeof hit);
            if ((t = strstr(js, "\"keyslots\"")) && (t = strchr(t, '[')))
                snprintf(slot, sizeof slot, "%ld", strtol(t + 1 + (t[1] == '"'), NULL, 10));
            if (o < cap) o += (size_t)snprintf(out + o, cap - o, clevis
                ? "%s unlocks with a clevis TPM key sealed to PCR %s - PCR %s changes with this install, so at the next "
                  "start the passphrase is asked once; then seal it again: sudo clevis luks regen -d %s -s %s\n"
                : "%s unlocks with a TPM key sealed to PCR %s - PCR %s changes with this install, so at the next "
                  "start the passphrase is asked once; then seal it again: sudo systemd-cryptenroll --wipe-slot=%s "
                  "--tpm2-device=auto --tpm2-pcrs=%s %s\n",
                devs[d], all, hit, clevis ? devs[d] : slot, clevis ? slot : all, devs[d]);
            n++;
        }
    return n;
}

int osi_pe_signed(const char *path)
{
    unsigned char h[1024];
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    return osi_pe_head_signed(h, n);
}

int osi_linux_sb_state(void)
{
    if (!osi_secure_boot_on() && !sb_force()) return OSI_SB_OFF;
    char d[256], cmd[OSI_PATH_CAP];
    if (sb_cert_files(d, sizeof d) != 0) return OSI_SB_ENROLL;
    /* mokutil --test-key: «… is already enrolled» (MokListRT — readable without root) */
    snprintf(cmd, sizeof cmd, "mokutil --test-key '%s/project-sb.der' 2>&1 | grep -q 'is already enrolled'", d);
    int r = sh(cmd) == 0 ? OSI_SB_ENROLLED : OSI_SB_ENROLL;
    sb_cert_drop(d);
    return r;
}

int osi_linux_sb_enroll(const char *kernel, const char *dest, const char *pw, char *msg, size_t msgcap, char *err, size_t errcap)
{
    if (msg && msgcap) msg[0] = 0;
    if (!osi_secure_boot_on() && !sb_force()) return 0;
    if (strchr(kernel, '\'') || (pw && strchr(pw, '\''))) { snprintf(err, errcap, "a quote in the path or password"); return -1; }
    char d[256], cmd[OSI_PATH_CAP * 4];
    if (sb_cert_files(d, sizeof d) != 0) { snprintf(err, errcap, "cannot write the project certificate to a temporary folder"); return -1; }
    int rc = -1;
    /* the kernel comes signed (tools/make-release.sh): a development build's is not, and the firmware would refuse it */
    snprintf(cmd, sizeof cmd, "command -v sbverify >/dev/null 2>&1 || exit 2; "
             "sbverify --cert '%s/project-sb.pem' '%s' >/dev/null 2>&1", d, kernel);
    int v = sh(cmd);
    if (v == 1 || osi_pe_signed(kernel) == 0) { snprintf(err, errcap, "Secure Boot is on, but this build's kernel is not signed with the OS Adapter project key "
                                        "(a development build) — the firmware would refuse it"); goto out; }
    snprintf(cmd, sizeof cmd, "mokutil --test-key '%s/project-sb.der' 2>&1 | grep -q 'is already enrolled'", d);
    if (sh(cmd) == 0) {
        if (msg) snprintf(msg, msgcap, "the OS Adapter project certificate is enrolled already");
        rc = 0; goto out;
    }
    if (!pw || !*pw) { snprintf(err, errcap, "Secure Boot is on: a one-time password for enrolling the OS Adapter certificate is needed "
                                             "(--mok-password-stdin)"); goto out; }
    snprintf(cmd, sizeof cmd, "mokutil --generate-hash='%s' > '%s/hash' && mokutil --import '%s/project-sb.der' "
             "--hash-file '%s/hash' >/dev/null 2>&1; r=$?; rm -f '%s/hash'; exit $r", pw, d, d, d, d);
    if (sh(cmd) != 0) { snprintf(err, errcap, "cannot stage the certificate for enrolment (mokutil --import)"); goto out; }
    /* MokManager waits 10 s for a key, then boots on — and the request is gone (2026-11-24, VM).  -1 = it waits
     * for the user.  It shows only while a request is pending, so normal starts are not slowed (user: -1).
     * The setting is the whole computer's: the value it had is noted in the install folder and the appliance
     * puts it back once the enrolment is done (osi_linux_mok_timeout_restore). */
    mok_timeout_note(dest);
    int to = sh("mokutil --timeout -1 >/dev/null 2>&1");
    if (msg) snprintf(msg, msgcap, "at the next start a blue «MOK management» screen appears (it waits for a key): choose "
                                   "Enroll MOK, Continue, Yes, type the password chosen here, then Reboot — once%s%s",
                      v == 2 ? " (sbverify not found: the kernel's signature was not checked)" : "",
                      to != 0 ? " (★could not make it wait — press a key within 10 seconds)" : "");
    rc = 0;
out:
    sb_cert_drop(d);
    return rc;
}

#ifndef EFI_GLOBAL
#define EFI_GLOBAL "8be4df61-93ca-11d2-aa0d-00e098032b8c"
#endif
#define EFIVARS    "/sys/firmware/efi/efivars/"

static int efivar_mutable(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int fl = 0;
    if (ioctl(fd, FS_IOC_GETFLAGS, &fl) == 0 && (fl & FS_IMMUTABLE_FL)) {
        fl &= ~FS_IMMUTABLE_FL;
        ioctl(fd, FS_IOC_SETFLAGS, &fl);
    }
    close(fd);
    return 0;
}

/* ---- §boot-owner: whose GRUB does this computer boot? ------------------------------ */

/* an EFI variable's data (efivarfs: the 4-byte attribute word dropped) — bytes read, -1 = none */
static ssize_t efivar_read(const char *name, unsigned char *buf, size_t cap)
{
    char p[256];
    unsigned char t[8192];
    snprintf(p, sizeof p, EFIVARS "%s-" EFI_GLOBAL, name);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, t, sizeof t);
    close(fd);
    if (n < 4) return -1;
    n -= 4;
    if ((size_t)n > cap) n = (ssize_t)cap;
    memcpy(buf, t + 4, (size_t)n);
    return n;
}

/* /proc/self/mountinfo, octal escapes (\040) undone in place */
static void mi_unescape(char *s)
{
    char *o = s;
    for (const char *q = s; *q; q++) {
        if (q[0] == '\\' && q[1] >= '0' && q[1] <= '3' && q[2] && q[3]) { *o++ = (char)strtol((char[]){q[1], q[2], q[3], 0}, NULL, 8); q += 3; }
        else *o++ = *q;
    }
    *o = 0;
}

/* The mount holding `path` (the longest mount point that prefixes it): its source device, mount point and
 * the root of the mount within its filesystem (btrfs: the subvolume «/root» · «/@»).  0 = found. */
static int mount_of(const char *path, char *src, size_t scap, char *mnt, size_t mcap, char *fsroot, size_t fcap)
{
    char real[PATH_MAX];
    if (!realpath(path, real)) return -1;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return -1;
    char line[4096];
    size_t best = 0;
    int found = 0;      /* «/» counts as length 1; a later line wins a tie (mounted over) */
    while (fgets(line, sizeof line, f)) {
        char root[OSI_PATH_CAP], mp[OSI_PATH_CAP], dev[512];
        if (sscanf(line, "%*s %*s %*s %1023s %1023s", root, mp) != 2) continue;
        const char *d = strstr(line, " - ");
        if (!d || sscanf(d + 3, "%*s %511s", dev) != 1) continue;
        mi_unescape(root); mi_unescape(mp);
        size_t ml = strlen(mp), eff = !strcmp(mp, "/") ? 1 : ml;
        int hit = eff == 1 || (!strncmp(real, mp, ml) && (real[ml] == '/' || real[ml] == 0));
        if (hit && eff >= best) {
            best = eff;
            snprintf(src, scap, "%s", dev);
            snprintf(mnt, mcap, "%s", mp);
            snprintf(fsroot, fcap, "%s", !strcmp(root, "/") ? "" : root);
            found = 1;
        }
    }
    fclose(f);
    return found ? 0 : -1;
}

/* where `dev` (a block device) is mounted — "" = not */
static void mounted_at(const char *dev, char *mnt, size_t cap)
{
    mnt[0] = 0;
    char want[PATH_MAX];
    if (!realpath(dev, want)) return;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (!f) return;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        char root[OSI_PATH_CAP], mp[OSI_PATH_CAP], src[512], rs[PATH_MAX];
        if (sscanf(line, "%*s %*s %*s %1023s %1023s", root, mp) != 2) continue;
        const char *d = strstr(line, " - ");
        if (!d || sscanf(d + 3, "%*s %511s", src) != 1) continue;
        mi_unescape(mp);
        if (strcmp(root, "/") || !realpath(src, rs) || strcmp(rs, want)) continue;
        snprintf(mnt, cap, "%s", mp);
        break;
    }
    fclose(f);
}

/* the partition whose GPT GUID is `guid` → /dev/… */
static int dev_by_partuuid(const char *guid, char *dev, size_t cap)
{
    char p[160], r[PATH_MAX];
    snprintf(p, sizeof p, "/dev/disk/by-partuuid/%s", guid);
    if (realpath(p, r)) { snprintf(dev, cap, "%s", r); return 0; }
    FILE *f = popen("lsblk -rno PATH,PARTUUID 2>/dev/null", "r");
    if (!f) return -1;
    char line[512];
    int ok = -1;
    while (fgets(line, sizeof line, f)) {
        char a[256], b[128];
        if (sscanf(line, "%255s %127s", a, b) == 2 && !strcasecmp(b, guid)) { snprintf(dev, cap, "%s", a); ok = 0; }
    }
    pclose(f);
    return ok;
}

/* `dev` mounted somewhere (its mount point), or mounted by us at a fresh directory (*ours = 1) */
int osi_esp_open(const char *dev, int rw, char *mnt, size_t cap, int *ours)
{
    *ours = 0;
    mounted_at(dev, mnt, cap);
    if (mnt[0]) return 0;
    char t[] = "/run/osa-esp.XXXXXX";
    if (!mkdtemp(t)) return -1;
    if (mount(dev, t, "vfat", rw ? 0 : MS_RDONLY, NULL) != 0) { rmdir(t); return -1; }
    snprintf(mnt, cap, "%s", t);
    *ours = 1;
    return 0;
}

void osi_esp_close(const char *mnt, int ours)
{
    if (!ours) return;
    sync();
    umount2(mnt, 0);
    rmdir(mnt);
}

/* this Linux's GRUB config folder: /boot/grub2 (Fedora · openSUSE) or /boot/grub */
static const char *own_grub_dir(void)
{
    return access("/boot/grub2/grub.cfg", F_OK) == 0 ? "/boot/grub2" : "/boot/grub";
}

/* this Linux's GRUB config as an ESP stub names it: the filesystem UUID of its volume + the path on it.  -1 + why */
static int own_grub_vol(char *uuid, size_t ucap, char *rel, size_t rcap, char *why, size_t wcap)
{
    const char *gd = own_grub_dir();
    char src[512], mp[OSI_PATH_CAP], fsroot[OSI_PATH_CAP];
    if (mount_of(gd, src, sizeof src, mp, sizeof mp, fsroot, sizeof fsroot) != 0) { snprintf(why, wcap, "cannot find the volume of %s", gd); return -1; }
    {   /* lsblk reads udev's database (no root needed); blkid probes the device itself */
        char c[640];
        snprintf(c, sizeof c, "lsblk -dno UUID '%s' 2>/dev/null", src);
        FILE *f = strchr(src, '\'') ? NULL : popen(c, "r");
        uuid[0] = 0;
        if (f) { if (!fgets(uuid, (int)ucap, f)) uuid[0] = 0; pclose(f); }
        uuid[strcspn(uuid, "\r\n")] = 0;
        if (!uuid[0] && read_uuid(src, uuid, ucap) != 0) { snprintf(why, wcap, "no filesystem UUID for %s (%s)", src, gd); return -1; }
    }
    char real[PATH_MAX];
    if (!realpath(gd, real)) { snprintf(why, wcap, "cannot resolve %s", gd); return -1; }
    snprintf(rel, rcap, "%s%s", fsroot, !strcmp(mp, "/") ? real : real + strlen(mp));
    return 0;
}

int osi_linux_boot_owner(osi_owner_t *o)
{
    memset(o, 0, sizeof *o);
    o->kind = OSI_OWNER_UNKNOWN;
    #define WHY(...) do { snprintf(o->why, sizeof o->why, __VA_ARGS__); return o->kind; } while (0)
    if (access("/sys/firmware/efi", F_OK) != 0) WHY("this computer started in legacy BIOS mode — the GRUB in the disk's MBR is assumed to be this Linux's");
    unsigned char ord[512];
    ssize_t no = efivar_read("BootOrder", ord, sizeof ord);
    if (no < 2) WHY("no BootOrder in the firmware (efivarfs not mounted?)");
    unsigned char v[4096];
    char guid[64] = "", path[512] = "";
    unsigned num = 0;
    int have = 0;
    for (ssize_t i = 0; i + 1 < no && !have; i += 2) {
        num = ord[i] | ord[i + 1] << 8;
        char nm[16]; unsigned at = 0;
        snprintf(nm, sizeof nm, "Boot%04X", num);
        ssize_t n = efivar_read(nm, v, sizeof v);
        if (n < 0 || osi_efi_load_option_parse(v, (size_t)n, &at, guid, sizeof guid, path, sizeof path) != 0) continue;
        if (!(at & OSI_LOAD_OPTION_ACTIVE)) continue;
        have = 1;                                     /* the firmware starts this one */
    }
    if (!have) WHY("no active entry in BootOrder");
    snprintf(o->entry, sizeof o->entry, "Boot%04X %s", num, path);
    /* the default is a file on a disk partition: a removable-media path or a network boot is not a GRUB we can name */
    if (!guid[0] || !path[0]) WHY("the first boot entry (Boot%04X) names no file on a disk — cannot tell whose GRUB it starts", num);
    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    for (char *c = dir; *c; c++) if (*c == '\\') *c = '/';
    char *sl = strrchr(dir, '/');
    if (!sl || sl == dir) WHY("odd boot path %s", path);
    *sl = 0;
    if (!strcasecmp(dir, "/EFI/Microsoft/Boot")) {
        o->kind = OSI_OWNER_SELF;
        WHY("the computer starts Windows Boot Manager by default; this Linux is reached through its own GRUB");
    }
    if (dev_by_partuuid(guid, o->esp_dev, sizeof o->esp_dev) != 0) WHY("the partition of the first boot entry (%s) was not found", guid);
    char mnt[OSI_PATH_CAP];
    int ours;
    if (osi_esp_open(o->esp_dev, 0, mnt, sizeof mnt, &ours) != 0) WHY("cannot read the EFI system partition %s (%s)", o->esp_dev, strerror(errno));
    /* ESP folder names are case-insensitive (FAT); find the folder as spelled on the disk */
    char stub[OSI_PATH_CAP + 600], real_dir[512] = "";
    {
        char cur[OSI_PATH_CAP + 600];
        snprintf(cur, sizeof cur, "%s", mnt);
        char rest[512];
        snprintf(rest, sizeof rest, "%s", dir + 1);
        int ok = 1;
        for (char *tok = strtok(rest, "/"); tok && ok; tok = strtok(NULL, "/")) {
            DIR *dd = opendir(cur);
            ok = 0;
            if (dd) {
                struct dirent *e;
                while ((e = readdir(dd))) if (!strcasecmp(e->d_name, tok)) {
                    size_t l = strlen(cur);
                    snprintf(cur + l, sizeof cur - l, "/%s", e->d_name);
                    l = strlen(real_dir);
                    snprintf(real_dir + l, sizeof real_dir - l, "/%s", e->d_name);
                    ok = 1; break;
                }
                closedir(dd);
            }
        }
        if (!ok) { osi_esp_close(mnt, ours); WHY("the first boot entry's folder %s is not on %s", dir, o->esp_dev); }
        snprintf(stub, sizeof stub, "%s/grub.cfg", cur);
    }
    snprintf(o->esp_dir, sizeof o->esp_dir, "%s", real_dir);
    static char txt[16384];
    size_t tn = 0;
    int rd = osi_plat_read(stub, txt, sizeof txt - 1, &tn);
    osi_esp_close(mnt, ours);
    if (!strcasecmp(real_dir, "/EFI/OSAdapter")) WHY("the computer starts OS Adapter's own GRUB by default");
    if (rd != 0) WHY("no GRUB stub %s/grub.cfg on the EFI system partition — cannot tell whose GRUB it is", real_dir);
    txt[tn] = 0;
    char su[128], spre[512], why[200];
    if (osi_grub_stub_parse(txt, su, sizeof su, spre, sizeof spre, why, sizeof why) != 0) WHY("%s/grub.cfg: %s", real_dir, why);
    /* this Linux's GRUB config: its volume + path on it, as the stub would name them */
    char uuid[128], rel[OSI_PATH_CAP * 2];
    if (own_grub_vol(uuid, sizeof uuid, rel, sizeof rel, o->why, sizeof o->why) != 0) return o->kind;
    while (strlen(spre) > 1 && spre[strlen(spre) - 1] == '/') spre[strlen(spre) - 1] = 0;
    if (!strcasecmp(su, uuid) && !strcmp(spre, rel)) { o->kind = OSI_OWNER_SELF; o->why[0] = 0; return o->kind; }
    o->kind = OSI_OWNER_OTHER;
    WHY("the computer starts the GRUB in %s (config on %s%s); this Linux's is on %s%s", real_dir, su, spre, uuid, rel);
    #undef WHY
}

/* the file named `name` (any case — FAT) in `dir`: its name as spelled there.  0 = found */
int osi_find_ci(const char *dir, const char *name, char *out, size_t cap)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    struct dirent *e;
    int rc = -1;
    while ((e = readdir(d))) if (!strcasecmp(e->d_name, name)) { snprintf(out, cap, "%s", e->d_name); rc = 0; break; }
    closedir(d);
    return rc;
}

/* ---- this Linux's own GRUB -------------------------------------------------------------------------------------- */

/* «menu» = this Linux's GRUB folder on an ESP and that ESP's device.  The default boot entry's when it is ours
 * (boot_owner SELF with a stub); else the mounted ESPs (/boot/efi · /efi · /boot) are searched for a folder whose
 * stub names this Linux's GRUB config (Windows Boot Manager or another system's GRUB first in the order).  -1 + why */
int osi_own_esp(char *dev, size_t dcap, char *menu, size_t mcap, char *why, size_t wcap)
{
    osi_owner_t o;
    osi_linux_boot_owner(&o);
    if (o.kind == OSI_OWNER_SELF && o.esp_dir[0] && o.esp_dev[0]) {
        snprintf(dev, dcap, "%s", o.esp_dev); snprintf(menu, mcap, "%s", o.esp_dir);
        return 0;
    }
    char uuid[128], rel[OSI_PATH_CAP * 2];
    if (own_grub_vol(uuid, sizeof uuid, rel, sizeof rel, why, wcap) != 0) return -1;
    static const char *const at[] = { "/boot/efi", "/efi", "/boot" };
    for (unsigned k = 0; k < sizeof at / sizeof at[0]; k++) {
        char src[512], mp[OSI_PATH_CAP], fsroot[OSI_PATH_CAP], efi[OSI_PATH_CAP + 16], e[256];
        if (mount_of(at[k], src, sizeof src, mp, sizeof mp, fsroot, sizeof fsroot) != 0 || strcmp(mp, at[k])) continue;
        if (osi_find_ci(mp, "EFI", e, sizeof e) != 0) continue;
        snprintf(efi, sizeof efi, "%s/%s", mp, e);
        char names[64][256];
        int n = osi_plat_list_dirs(efi, names, 64);
        for (int i = 0; i < n; i++) {
            char stub[OSI_PATH_CAP + 600], su[128], spre[512], w[200];
            static char txt[16384];
            size_t tn = 0;
            snprintf(stub, sizeof stub, "%s/%s/grub.cfg", efi, names[i]);
            if (osi_plat_read(stub, txt, sizeof txt - 1, &tn) != 0) continue;
            txt[tn] = 0;
            if (osi_grub_stub_parse(txt, su, sizeof su, spre, sizeof spre, w, sizeof w) != 0) continue;
            while (strlen(spre) > 1 && spre[strlen(spre) - 1] == '/') spre[strlen(spre) - 1] = 0;
            if (strcasecmp(su, uuid) || strcmp(spre, rel)) continue;
            snprintf(dev, dcap, "%s", src);
            snprintf(menu, mcap, "/%s/%s", e, names[i]);
            return 0;
        }
    }
    snprintf(why, wcap, "this Linux's GRUB was not found on a mounted EFI system partition");
    return -1;
}

int osi_fat_uuid(const char *dev, char *out, size_t cap)
{
    unsigned char b[512];
    out[0] = 0;
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = pread(fd, b, sizeof b, 0);
    close(fd);
    if (n != sizeof b || b[510] != 0x55 || b[511] != 0xaa) return -1;
    const unsigned char *u = !memcmp(b + 82, "FAT32", 5) ? b + 67 : !memcmp(b + 54, "FAT1", 4) ? b + 39 : NULL;
    if (!u) return -1;
    snprintf(out, cap, "%02X%02X-%02X%02X", u[3], u[2], u[1], u[0]);
    return 0;
}

int osi_fat_by_uuid(const char *uuid, char *dev, size_t cap)
{
    DIR *d = opendir("/sys/class/block");
    struct dirent *e;
    int rc = -1;
    while (d && rc != 0 && (e = readdir(d))) {
        char p[400], u[64];
        snprintf(p, sizeof p, "/sys/class/block/%s/partition", e->d_name);
        if (access(p, F_OK) != 0) continue;
        snprintf(p, sizeof p, "/dev/%s", e->d_name);
        if (osi_fat_uuid(p, u, sizeof u) == 0 && !strcasecmp(u, uuid)) { snprintf(dev, cap, "%s", p); rc = 0; }
    }
    if (d) closedir(d);
    return rc;
}

/* ---- §host-clock --------------------------------------------------------------------------------------------- */

int osi_plat_timezone(char *out, size_t cap)
{
    /* a TZif file (v2+) ends with «\n<POSIX TZ>\n» */
    static char t[1 << 16]; size_t n = 0;
    out[0] = 0;
    if (osi_plat_read("/etc/localtime", t, sizeof t - 1, &n) != 0 || n < 8 || memcmp(t, "TZif", 4) || t[n - 1] != '\n') return -1;
    t[n - 1] = 0;
    size_t i = n - 1;
    while (i && t[i - 1] != '\n') i--;
    if (!i || !t[i] || strlen(t + i) >= cap) return -1;
    for (const char *c = t + i; *c; c++) if (*c < 0x21 || *c > 0x7e) return -1;
    snprintf(out, cap, "%s", t + i);
    return 0;
}

void osi_linux_chip_seed(const char *dest)
{
    char id[64] = "", p[OSI_PATH_CAP + 128], adj[512] = ""; size_t n = 0;
    if (osi_plat_read("/sys/class/dmi/id/product_uuid", id, sizeof id - 1, &n) != 0) return;
    id[n] = 0; id[strcspn(id, "\r\n")] = 0;
    int same = 1, hex = 0;                                    /* a junk UUID: config/host_cfg.c names the file otherwise */
    for (char *c = id; *c; c++) { *c = (char)tolower((unsigned char)*c); if (*c != '-') { hex++; same &= *c == id[0]; } }
    if (hex != 32 || same) return;
    snprintf(p, sizeof p, "%s/manager/hosts/%s.ini", dest, id);
    if (osi_plat_exists(p)) return;
    n = 0;
    if (osi_plat_read("/etc/adjtime", adj, sizeof adj - 1, &n) == 0) adj[n] = 0;
    char dir[OSI_PATH_CAP + 32], txt[128];
    snprintf(dir, sizeof dir, "%s/manager/hosts", dest);
    snprintf(txt, sizeof txt, "; This computer's settings for OS Adapter.\n[clock]\nchip_seen = %s\n", strstr(adj, "LOCAL") ? "local" : "utc");
    if (osi_plat_mkdirs(dir) == 0) osi_plat_write_atomic(p, txt, strlen(txt));
}

/* one SNTP exchange: *utc_ms = the server's time now */
static int sntp(const char *host, long long *utc_ms, char *why, size_t wcap)
{
    struct addrinfo h = { .ai_socktype = SOCK_DGRAM }, *ai = NULL;
    int rc = -1, g = getaddrinfo(host, "123", &h, &ai);
    if (g != 0) { snprintf(why, wcap, "%s: %s", host, gai_strerror(g)); return -1; }
    for (struct addrinfo *a = ai; a && rc != 0; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        struct timeval to = { 2, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
        unsigned char q[48] = { 0x23 }, r[48];                 /* version 4, client */
        struct timespec t0, t1;
        snprintf(why, wcap, "%s: no answer", host);
        /* our transmit stamp = random bytes: the answer must echo them, and they say nothing about this computer */
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 && getrandom(q + 40, 8, 0) == 8) {
            clock_gettime(CLOCK_BOOTTIME, &t0);
            if (send(fd, q, 48, 0) == 48 && recv(fd, r, 48, 0) == 48) {
                clock_gettime(CLOCK_BOOTTIME, &t1);
                unsigned s = (unsigned)r[40] << 24 | r[41] << 16 | r[42] << 8 | r[43];
                unsigned long long sec = (s & 0x80000000u ? 0ull : 1ull << 32) + s - 2208988800ull;    /* 2036: era 1 */
                if ((r[0] & 7) == 4 && r[0] >> 6 != 3 && r[1] >= 1 && r[1] <= 15 && !memcmp(r + 24, q + 40, 8) &&
                    sec > 1780000000ull) {                      /* later than this program: 2026 */
                    long long rt = (t1.tv_sec - t0.tv_sec) * 1000ll + (t1.tv_nsec - t0.tv_nsec) / 1000000;
                    *utc_ms = (long long)sec * 1000 + (r[44] * 1000 >> 8) + rt / 2;
                    rc = 0;
                } else snprintf(why, wcap, "%s: not a usable answer", host);
            }
        }
        close(fd);
    }
    freeaddrinfo(ai);
    return rc;
}

int osi_linux_clock_net(const char *install, const char *out, char *msg, size_t mcap)
{
    char tz[64]; int net;
    osi_clock_get(install, tz, sizeof tz, &net);
    if (!tz[0]) { snprintf(msg, mcap, "no time zone chosen - not asked"); return 0; }
    if (!net)   { snprintf(msg, mcap, "Internet Time is off - not asked"); return 0; }
    const char *env = getenv("OSA_NTP_SERVER");
    const char *srv[] = { env && *env ? env : "time.cloudflare.com", env && *env ? env : "time.google.com" };
    long long ms = 0; int ok = -1;
    for (int i = 0; i < 4 && ok != 0; i++) ok = sntp(srv[i & 1], &ms, msg, mcap);
    if (ok != 0) return -1;
    struct timespec b;
    clock_gettime(CLOCK_BOOTTIME, &b);
    long long now = ms / 1000, d = ms - (b.tv_sec * 1000ll + b.tv_nsec / 1000000);
    struct tm l;
    time_t tnow = (time_t)now;
    setenv("TZ", tz, 1); tzset();
    localtime_r(&tnow, &l);
    const long long off = l.tm_gmtoff;
    /* what does the chip hold?  within 20 minutes of UTC or of local time (the same thing when they are equal) */
    const char *chip = "?";
    int fd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    struct rtc_time r;
    if (fd >= 0 && ioctl(fd, RTC_RD_TIME, &r) == 0) {
        struct tm t = { .tm_sec = r.tm_sec, .tm_min = r.tm_min, .tm_hour = r.tm_hour, .tm_mday = r.tm_mday,
                        .tm_mon = r.tm_mon, .tm_year = r.tm_year };
        long long diff = (long long)timegm(&t) - now;
        if (off && llabs(diff) < 1200) chip = "utc";
        else if (off && llabs(diff - off) < 1200) chip = "local";
    }
    if (fd >= 0) close(fd);
    char txt[64];
    snprintf(txt, sizeof txt, "%lld %s\n", d, chip);
    if (osi_plat_write_atomic(out, txt, strlen(txt)) != 0) { snprintf(msg, mcap, "cannot write %s", out); return -1; }
    snprintf(msg, mcap, "internet time taken, the clock chip holds %s", !strcmp(chip, "?") ? "neither UTC nor local time" : chip);
    return 0;
}

/* ---- §boot-name — «OS Adapter» in the firmware's own boot menu (DESIGN-INSTALL-LAYOUT §boot-name) --------------- */

#define FW_DIR   OSI_ESP_DIR

/* Boot#### that start a file in \EFI\OSAdapter on the partition `guid` ("" = any): their numbers.  `good` = the
 * first whose file is `file`. */
static int fw_entries(const char *guid, const char *file, unsigned *num, int cap, int *good)
{
    DIR *d = opendir(EFIVARS);
    if (good) *good = -1;
    if (!d) return 0;
    struct dirent *e;
    int n = 0;
    while (n < cap && (e = readdir(d))) {
        unsigned k; int used = 0;
        if (sscanf(e->d_name, "Boot%4x-%n", &k, &used) != 1 || used != 9 || strcasecmp(e->d_name + 9, EFI_GLOBAL)) continue;
        char nm[16], g[64] = "", p[512] = "";
        unsigned char v[4096]; unsigned at;
        snprintf(nm, sizeof nm, "Boot%04X", k);
        ssize_t l = efivar_read(nm, v, sizeof v);
        if (l < 0 || osi_efi_load_option_parse(v, (size_t)l, &at, g, sizeof g, p, sizeof p) != 0) continue;
        for (char *c = p; *c; c++) if (*c == '\\') *c = '/';
        if (strncasecmp(p, FW_DIR "/", sizeof FW_DIR) || (guid[0] && strcasecmp(g, guid))) continue;
        if (good && *good < 0 && file && !strcasecmp(p + sizeof FW_DIR, file)) *good = n;
        num[n++] = k;
    }
    closedir(d);
    return n;
}

/* a partition → its disk («/dev/sda»), its number and its GPT GUID */
int osi_part_of(const char *dev, char *disk, size_t dcap, int *part, char *guid, size_t gcap)
{
    char real[PATH_MAX], p[PATH_MAX + 64], sys[PATH_MAX], t[64];
    size_t n = 0;
    if (!realpath(dev, real)) return -1;
    snprintf(p, sizeof p, "/sys/class/block/%s/partition", strrchr(real, '/') + 1);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return -1;
    t[n] = 0; *part = atoi(t);
    snprintf(p, sizeof p, "/sys/class/block/%s", strrchr(real, '/') + 1);
    if (!realpath(p, sys)) return -1;
    *strrchr(sys, '/') = 0;                                   /* …/block/sda/sda1 → …/block/sda */
    snprintf(disk, dcap, "/dev/%s", strrchr(sys, '/') + 1);
    snprintf(p, sizeof p, "lsblk -dno PARTUUID '%s' 2>/dev/null", real);
    FILE *f = strchr(real, '\'') ? NULL : popen(p, "r");
    guid[0] = 0;
    if (f) { if (!fgets(guid, (int)gcap, f)) guid[0] = 0; pclose(f); }
    guid[strcspn(guid, "\r\n")] = 0;
    return *part > 0 && guid[0] ? 0 : -1;
}

/* BootOrder's numbers */
static int boot_order(unsigned *o, int cap)
{
    unsigned char b[1024];
    ssize_t n = efivar_read("BootOrder", b, sizeof b);
    int k = 0;
    for (ssize_t i = 0; i + 1 < n && k < cap; i += 2) o[k++] = b[i] | b[i + 1] << 8;
    return k;
}

static int boot_order_set(const unsigned *o, int n)
{
    char s[2048]; size_t l = 0;
    s[0] = 0;
    for (int i = 0; i < n && l + 8 < sizeof s; i++) l += (size_t)snprintf(s + l, sizeof s - l, "%s%04X", i ? "," : "", o[i]);
    const char *a[] = { "efibootmgr", "-q", "-o", s, NULL };
    return run_quiet(a);
}

/* `dir` on the ESP is this function's own: no grub.cfg, or one that starts with FW_MARK (a Windows install of
 * OS Adapter keeps its loader in the same folder — never touched from here) */
int osi_fw_ours(const char *dir)
{
    char p[OSI_PATH_CAP + 900], t[8192]; size_t n = 0;
    snprintf(p, sizeof p, "%s/grub.cfg", dir);
    if (osi_plat_read(p, t, sizeof t - 1, &n) != 0) return osi_plat_exists(p) ? 0 : 1;
    t[n] = 0;
    return !strncmp(t, OSI_FW_MARK, strlen(OSI_FW_MARK)) ? 2 : 0;
}

const char *osi_linux_folder_name(const char *fs)
{
    return !strncmp(fs, "ext", 3) || !strcmp(fs, "btrfs") || !strcmp(fs, "xfs") || !strcmp(fs, "f2fs") ? "os-adapter" : "OS Adapter";
}

/* The volume `uuid` in this computer: what it is called (its label · else its disk's model) and where the whole of it is mounted
 * (not a folder of it, as a btrfs subvolume or a bind mount is; "" = nowhere).  -1 = not here */
int osi_vol_says(const char *uuid, char *tag, size_t tcap, char *mnt, size_t mcap)
{
    static char l[256][1200];
    char u[80], pk[80] = "", nm[80];
    int n = 0, at = -1;
    tag[0] = mnt[0] = 0;
    FILE *f = popen("lsblk -P -o NAME,UUID,LABEL,MODEL,PKNAME,MAJ:MIN 2>/dev/null", "r");
    while (f && n < 256 && fgets(l[n], sizeof l[n], f)) { kv(l[n], "UUID", u, sizeof u); if (at < 0 && !strcasecmp(u, uuid)) at = n; n++; }
    if (f) pclose(f);
    if (at < 0) return -1;
    kv(l[at], "LABEL", tag, tcap);
    kv(l[at], "MAJ:MIN", u, sizeof u);
    if (!u[0]) kv(l[at], "MAJ_MIN", u, sizeof u);
    f = fopen("/proc/self/mountinfo", "r");
    char ln[4096], mm[32], root[1024], to[1024];
    while (f && !mnt[0] && fgets(ln, sizeof ln, f)) {
        if (sscanf(ln, "%*s %*s %31s %1023s %1023s", mm, root, to) != 3 || strcmp(mm, u) || strcmp(root, "/")) continue;
        size_t o = 0;
        for (const char *c = to; *c && o + 1 < mcap; c++)         /* \040 = a space */
            if (*c == '\\' && c[1] && c[2] && c[3]) { mnt[o++] = (char)((c[1] - '0') << 6 | (c[2] - '0') << 3 | (c[3] - '0')); c += 3; }
            else mnt[o++] = *c;
        mnt[o] = 0;
    }
    if (f) fclose(f);
    if (!tag[0]) kv(l[at], "MODEL", tag, tcap);
    kv(l[at], "PKNAME", pk, sizeof pk);
    for (int i = 0; i < n && pk[0] && !tag[0]; i++) { kv(l[i], "NAME", nm, sizeof nm); if (!strcmp(nm, pk)) kv(l[i], "MODEL", tag, tcap); }
    return 0;
}

/* every Boot#### of ours on the partition `dev` out (and out of BootOrder) */
int osi_fw_entry_there(void) { unsigned num[32]; return fw_entries("", NULL, num, 32, NULL) > 0; }
int osi_fw_entries_drop(const char *dev)
{
    char disk[128], guid[64]; unsigned num[32]; int part, rc = 0;
    if (access("/sys/firmware/efi", F_OK) != 0 || osi_part_of(dev, disk, sizeof disk, &part, guid, sizeof guid) != 0) return 0;
    int n = fw_entries(guid, NULL, num, 32, NULL);
    for (int i = 0; i < n; i++) {
        char b[8];
        snprintf(b, sizeof b, "%04X", num[i]);
        const char *a[] = { "efibootmgr", "-q", "-b", b, "-B", NULL };
        if (run_quiet(a) != 0) rc = -1;
    }
    return rc;
}

/* The ESP for our GRUB (§own-grub): the one of the entry the firmware starts by default · else this Linux's own ·
 * else the mounted one · else one on the install folder's disk · else any.  Never a USB stick's.  -1 + why */
typedef struct { char path[64], disk[64], mnt[OSI_PATH_CAP]; int usb; } esp_t;
static int esp_list(esp_t *e, int cap)
{
    char line[2048], t[256];
    int n = 0;
    FILE *f = popen("lsblk -P -o PATH,PKNAME,PARTTYPE,FSTYPE,MOUNTPOINT,RM,HOTPLUG,TRAN 2>/dev/null", "r");
    while (f && n < cap && fgets(line, sizeof line, f)) {
        kv(line, "PARTTYPE", t, sizeof t);
        if (strcasecmp(t, ESP_GUID)) continue;
        kv(line, "FSTYPE", t, sizeof t);
        if (strcmp(t, "vfat")) continue;
        kv(line, "PATH", e[n].path, sizeof e[n].path);
        kv(line, "PKNAME", t, sizeof t); snprintf(e[n].disk, sizeof e[n].disk, "/dev/%.50s", t);
        kv(line, "MOUNTPOINT", e[n].mnt, sizeof e[n].mnt);
        kv(line, "RM", t, sizeof t); e[n].usb = atoi(t);
        kv(line, "HOTPLUG", t, sizeof t); e[n].usb |= atoi(t);
        n++;
    }
    if (f) pclose(f);
    return n;
}
/* every ESP of the fixed disks (Windows' own may be another one than this Linux's) */
int osi_esps(char (*dev)[64], int cap)
{
    static esp_t e[32];
    const int n = esp_list(e, 32);
    int k = 0;
    for (int i = 0; i < n && k < cap; i++) if (!e[i].usb) snprintf(dev[k++], 64, "%s", e[i].path);
    return k;
}

int osi_boot_esp(const char *dest, char *dev, size_t dcap, char *why, size_t wcap)
{
    static esp_t e[32];
    char t[256], home[80] = "", rel[OSI_PATH_CAP], menu[256], w[300];
    osi_volume_t v;
    dev[0] = 0;
    const int n = esp_list(e, 32);
    #define TAKE(cond) do { for (int i = 0; i < n; i++) if (!e[i].usb && (cond)) { snprintf(dev, dcap, "%s", e[i].path); return 0; } } while (0)
    {   /* the firmware's default */
        unsigned ord[256]; int no = boot_order(ord, 250);
        for (int k = 0; k < no; k++) {
            unsigned char b[4096]; unsigned at = 0; char nm[16], g[64] = "", p[512] = "", d[64] = "";
            snprintf(nm, sizeof nm, "Boot%04X", ord[k]);
            ssize_t l = efivar_read(nm, b, sizeof b);
            if (l < 0 || osi_efi_load_option_parse(b, (size_t)l, &at, g, sizeof g, p, sizeof p) != 0 || !(at & OSI_LOAD_OPTION_ACTIVE)) continue;
            if (g[0] && dev_by_partuuid(g, d, sizeof d) == 0) TAKE(!strcmp(e[i].path, d));
            break;
        }
    }
    if (osi_own_esp(t, sizeof t, menu, sizeof menu, w, sizeof w) == 0) TAKE(!strcmp(e[i].path, t));
    TAKE(!strcmp(e[i].mnt, "/boot/efi") || !strcmp(e[i].mnt, "/efi") || !strcmp(e[i].mnt, "/boot"));
    if (dest && osi_volume_of(dest, &v, rel, sizeof rel) == 0) snprintf(home, sizeof home, "%s", v.disk);
    TAKE(!strcmp(e[i].disk, home));
    TAKE(1);
    #undef TAKE
    snprintf(why, wcap, "this computer has no EFI system partition on a fixed disk");
    return -1;
}

int osi_linux_fw_entry(const char *dest, char *msg, size_t mcap)
{
    char dev[64], mnt[OSI_PATH_CAP], disk[128], guid[64], uuid[64], p[OSI_PATH_CAP + 64];
    unsigned num[32], ord[256];
    int ours, part, good;
    msg[0] = 0;
    if (access("/sys/firmware/efi", F_OK) != 0) { snprintf(msg, mcap, "legacy BIOS start - no firmware boot entry"); return -1; }
    if (osi_place_uuid(dest, uuid, sizeof uuid) != 0 || osi_fat_by_uuid(uuid, dev, sizeof dev) != 0) {
        snprintf(msg, mcap, "no firmware boot entry: OS Adapter's GRUB is on no EFI system partition"); return -1; }
    if (osi_part_of(dev, disk, sizeof disk, &part, guid, sizeof guid) != 0) { snprintf(msg, mcap, "no firmware boot entry: %s is not a GPT partition", dev); return -1; }
    if (osi_esp_open(dev, 0, mnt, sizeof mnt, &ours) != 0) { snprintf(msg, mcap, "no firmware boot entry: cannot mount %s", dev); return -1; }
    snprintf(p, sizeof p, "%s" FW_DIR "/shimx64.efi", mnt);
    const char *file = access(p, F_OK) == 0 ? "shimx64.efi" : "grubx64.efi";           /* §mok: shim → our signed GRUB */
    osi_esp_close(mnt, ours);
    int no = boot_order(ord, 250), n = fw_entries(guid, file, num, 32, &good);
    for (int i = 0; i < n; i++) if (i != good) {              /* the other loader's entry (Secure Boot switched) · doubles */
        char b[8];
        snprintf(b, sizeof b, "%04X", num[i]);
        const char *a[] = { "efibootmgr", "-q", "-b", b, "-B", NULL };
        run_quiet(a);
        for (int k = 0; k < no; k++) if (ord[k] == num[i]) { memmove(ord + k, ord + k + 1, (size_t)(--no - k) * sizeof *ord); k--; }
    }
    if (good < 0) {
        char ps[16], path[64];
        snprintf(ps, sizeof ps, "%d", part);
        snprintf(path, sizeof path, "\\EFI\\OSAdapter\\%s", file);
        /* -C: made without touching BootOrder — the computer keeps starting what it started */
        const char *a[] = { "efibootmgr", "-q", "-C", "-d", disk, "-p", ps, "-L", "OS Adapter", "-l", path, NULL };
        if (run_quiet(a) != 0 || (n = fw_entries(guid, file, num, 32, &good), good < 0)) {
            snprintf(msg, mcap, "no firmware boot entry: the firmware did not take it (efibootmgr)");
            return -1;
        }
    }
    {   /* in the order, last (an entry outside it is not shown by some firmware menus) */
        int in = 0;
        for (int i = 0; i < no; i++) in |= ord[i] == num[good];
        if (!in) {
            ord[no++] = num[good];
            if (boot_order_set(ord, no) != 0) { snprintf(msg, mcap, "firmware boot entry Boot%04X made, but not put in the boot order", num[good]); return -1; }
        }
    }
    snprintf(msg, mcap, "firmware boot menu: «OS Adapter» (Boot%04X, %s) — the start order is unchanged, OS Adapter last", num[good], dev);
    return 0;
}

/* ---- §owner — the install folder to the installing user ------------------------------------- */
static uid_t g_own_uid;
static gid_t g_own_gid;
static int g_own_fail;
static int own_one(const char *p, const struct stat *st, int flag, struct FTW *f)
{
    (void)st; (void)flag; (void)f;
    if (lchown(p, g_own_uid, g_own_gid) != 0) g_own_fail = errno;
    return g_own_fail == EPERM || g_own_fail == EOPNOTSUPP;     /* a volume with no Unix owners: stop */
}
void osi_linux_give_to(const char *dest, uid_t u, gid_t g)
{
    g_own_uid = u; g_own_gid = g; g_own_fail = 0;
    nftw(dest, own_one, 32, FTW_PHYS | FTW_MOUNT);
}
static int own_root(const char *p, const struct stat *st, int f, struct FTW *w) { return st->st_uid == 0 ? own_one(p, st, f, w) : 0; }
void osi_linux_give_roots_to(const char *dest, uid_t u, gid_t g)         /* only what root owns there */
{
    g_own_uid = u; g_own_gid = g; g_own_fail = 0;
    nftw(dest, own_root, 32, FTW_PHYS | FTW_MOUNT);
}
void osi_linux_give_to_user(const char *dest)
{
    const char *u = getenv("PKEXEC_UID");
    if (!u || !*u) u = getenv("SUDO_UID");
    long uid = u && *u ? strtol(u, NULL, 10) : 0;
    if (uid <= 0 || geteuid() != 0) return;
    struct passwd *pw = getpwuid((uid_t)uid);
    osi_linux_give_to(dest, (uid_t)uid, pw ? pw->pw_gid : (gid_t)uid);
    if (g_own_fail == EPERM || g_own_fail == EOPNOTSUPP)
        printf("[osa-install] %s: this volume has no Unix owners — left as it is\n", dest);
    else
        printf("[osa-install] %s belongs to %s (uid %ld)%s\n", dest, pw ? pw->pw_name : "?", uid,
               g_own_fail ? " — some files could not be given" : "");
}

/* ---- §ins-move (2026-12-18 user): the install to another disk, under a running Linux -------------------------- */

static int under(const char *path, const char *dir) { const size_t l = strlen(dir); return !strncmp(path, dir, l) && (path[l] == '/' || !path[l]); }

int osi_folder_in_use(const char *dir, char *who, size_t cap)
{
    char top[4096], p[4400], l[4096], env[32768];
    struct dirent *e;
    if (!realpath(dir, top)) return 0;
    DIR *d = opendir("/sys/block");                        /* an image mounted into this Linux («OS Adapter Disks») */
    while (d && (e = readdir(d))) {
        size_t n = 0;
        snprintf(p, sizeof p, "/sys/block/%.200s/loop/backing_file", e->d_name);
        if (strncmp(e->d_name, "loop", 4) || osi_plat_read(p, l, sizeof l - 1, &n) != 0) continue;
        l[n] = 0; l[strcspn(l, "\n")] = 0;
        if (under(l, top)) { snprintf(who, cap, "%.200s", strrchr(l, '/') + 1); closedir(d); return 1; }
    }
    if (d) closedir(d);
    d = opendir("/proc");
    while (d && (e = readdir(d))) {
        const long pid = strtol(e->d_name, NULL, 10);
        if (pid <= 0 || pid == (long)getpid()) continue;
        char comm[64] = "";
        size_t n = 0;
        int hit = 0;
        snprintf(p, sizeof p, "/proc/%ld/comm", pid);
        if (osi_plat_read(p, comm, sizeof comm - 1, &n) == 0) { comm[n] = 0; comm[strcspn(comm, "\n")] = 0; } else comm[0] = 0;
        /* a machine · the Manager: started with the folder's place (the launcher's shell has it too) */
        snprintf(p, sizeof p, "/proc/%ld/environ", pid);
        int f = open(p, O_RDONLY | O_CLOEXEC);
        size_t got = 0;
        for (ssize_t r; f >= 0 && got < sizeof env - 1 && (r = read(f, env + got, sizeof env - 1 - got)) > 0; ) got += (size_t)r;
        if (f >= 0) close(f);
        env[got] = 0;
        for (const char *v = env; v < env + got; v += strlen(v) + 1) {
            if (strncmp(v, "META_MOUNT=", 11)) continue;
            char at[4096];
            if (!realpath(v + 11, at)) snprintf(at, sizeof at, "%.4095s", v + 11);
            if (!under(at, top)) continue;
            const char *m = strstr(at + strlen(top), "/machines/");
            snprintf(who, cap, "%.200s", m ? m + 10 : OSI_NAME_MANAGER);
            hit = 1;
        }
        /* any program with a file of it open for writing */
        snprintf(p, sizeof p, "/proc/%ld/fd", pid);
        DIR *q = hit ? NULL : opendir(p); struct dirent *x;
        while (q && !hit && (x = readdir(q))) {
            struct stat st;
            snprintf(p, sizeof p, "/proc/%ld/fd/%.32s", pid, x->d_name);
            const ssize_t k = readlink(p, l, sizeof l - 1);
            if (k <= 0) continue;
            l[k] = 0;
            if (!under(l, top) || lstat(p, &st) != 0 || !(st.st_mode & S_IWUSR)) continue;      /* (the link's mode = how it was opened) */
            snprintf(who, cap, "%s", comm[0] ? comm : "?");
            hit = 1;
        }
        if (q) closedir(q);
        if (hit) { closedir(d); return 1; }
    }
    if (d) closedir(d);
    return 0;
}
