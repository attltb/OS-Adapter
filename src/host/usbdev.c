/*
 * host/usbdev.c — USB devices of this computer (host/usbdev.h).
 */
#define _GNU_SOURCE
#include "host/usbdev.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "host/win/usb_win.h"
#endif

BOOLEAN usbdev_same(const char *a, const char *b)
{
    size_t n = strcspn(a, " "), m = strcspn(b, " ");
    if (!n || !m || strncasecmp(a, b, n < m ? n : m)) return FALSE;
    return n == m || (n == 9 && b[9] == ':') || (m == 9 && a[9] == ':');      /* a pick without a serial number: any of them */
}

const char *usbdev_name(const char *id)
{
    const char *s = strchr(id, ' ');
    return s && s[1] ? s + 1 : id;
}

/* A high-speed stream does not fit through a USB 1.1 port, and the descriptors of a SuperSpeed one say nothing about how it
 * would stream slower — plugged into a USB 2.0 socket the same device is a high-speed one. */
const char *usbdev_refuse(const usbdev_info_t *d, BOOLEAN usb2)
{
    if (d->deny) return d->why;
    if (d->iso && d->mbit > 480)            return "plug it into a USB 2.0 socket of this computer";
    if (d->iso && d->mbit == 480 && !usb2)  return "it needs a port of the USB 2.0 Card";
    if (d->noperm)                          return "not allowed here yet - pick it again in Setup";
    return NULL;
}

/* Printable ASCII: the name also goes into an ini line and onto the CP437 screen. */
static void tidy(char *s, BOOLEAN word)
{
    char *o = s;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (word) { *o++ = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '.' ? (char)c : '_'; continue; }
        if (c < 0x20 || c > 0x7E || c == ';' || c == '#' || c == '"' || c == '=') c = ' ';
        if (c == ' ' && (o == s || o[-1] == ' ')) continue;
        *o++ = (char)c;
    }
    while (!word && o > s && o[-1] == ' ') o--;
    *o = 0;
}

static void label(usbdev_info_t *u, int vid, int pid, char *ser, char *mf, char *pr)
{
    tidy(ser, TRUE); tidy(mf, FALSE); tidy(pr, FALSE);
    if (!pr[0]) snprintf(u->name, sizeof u->name, "%.20s%sUSB device %04x:%04x", mf, mf[0] ? " " : "", vid, pid);
    else if (!mf[0] || !strncasecmp(pr, mf, strlen(mf))) snprintf(u->name, sizeof u->name, "%.47s", pr);
    else snprintf(u->name, sizeof u->name, "%.20s %.26s", mf, pr);
    snprintf(u->id, sizeof u->id, "%04x:%04x%s%s %.42s", vid, pid, ser[0] ? ":" : "", ser, u->name);
}

/* What the interfaces are.  b = the device descriptor, then every configuration. */
static void scan(usbdev_info_t *u, const UINT8 *b, int n, BOOLEAN *msc, BOOLEAN *kbd)
{
    BOOLEAN other = FALSE;
    *msc = *kbd = FALSE;
    for (int o = 0; o + 2 <= n && b[o] >= 2 && o + b[o] <= n; o += b[o]) {
        if (b[o + 1] == 4 && b[o] >= 9) {
            const UINT8 cls = b[o + 5];
            if (cls == 8) *msc = TRUE; else other = TRUE;
            if (cls == 3 && b[o + 6] == 1 && b[o + 7] == 1) *kbd = TRUE;
            if (cls == 3 && b[o + 6] == 1 && (b[o + 7] == 1 || b[o + 7] == 2)) u->input = TRUE;      /* a boot keyboard / mouse */
        } else if (b[o + 1] == 5 && b[o] >= 7 && (b[o + 3] & 3) == 1)
            u->iso = TRUE;
    }
    u->msc     = *msc;
    u->storage = *msc && !other;
}

#ifdef _WIN32
BOOLEAN usbdev_card_is_guests(int card) { (void)card; return FALSE; }
int  usbdev_card_of(const char *path) { (void)path; return -1; }
int  usbdev_list(usbdev_info_t *v, int max)
{
    struct osa_usb_dev *w = malloc(64 * sizeof *w);
    int n = w ? osa_usb_list(w, max < 64 ? max : 64) : 0;
    const BOOLEAN driver = osa_usb_driver() != 0;
    for (int i = 0; i < n; i++) {
        usbdev_info_t *u = &v[i];
        char mf[2] = "";
        BOOLEAN msc, kbd;
        memset(u, 0, sizeof *u);
        snprintf(u->path, sizeof u->path, "%s", w[i].path);
        u->bus = 1; u->dev = w[i].slot; u->mbit = w[i].mbit;
        scan(u, w[i].desc, w[i].ndesc, &msc, &kbd);
        u->cfg = w[i].ndesc > 18 + 5 ? w[i].desc[18 + 5] : w[i].cfg;                 /* UsbDk sets the first one */
        label(u, w[i].vid, w[i].pid, w[i].serial, mf, w[i].product);
        if (w[i].busy[0])       { u->deny = TRUE; snprintf(u->why, sizeof u->why, "%s", w[i].busy); }
        else if (w[i].only_kbd) { u->deny = TRUE; snprintf(u->why, sizeof u->why, "the only keyboard of this computer"); }
        else u->noperm = !driver;
    }
    free(w);
    return n;
}
BOOLEAN usbdev_allow_start(const usbdev_info_t *d, char *why, UINTN cap)
{
    extern void fb_drop_capture(void);
    (void)d;
    fb_drop_capture();
    return osa_usb_driver_install(why, (unsigned)cap) != 0;
}
int  usbdev_allow_poll(char *why, UINTN cap) { return osa_usb_driver_poll(why, (unsigned)cap); }
/* nothing is left behind, however the program ended: usbfs_win.c §usb-keep */
void usbdev_recover(BOOLEAN (*keep)(const char *id)) { (void)keep; }
#else
#include "config/setup_cfg.h"
#include "guest/disk/disk_internal.h"
#include "host/audio.h"
#include "tools/host_disk.h"
#include "ui/ui_manager.h"   /* osa_install_path */
#include "tools/serial.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <linux/usbdevice_fs.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define SYS "/sys/bus/usb/devices"

static BOOLEAN rd(const char *dir, const char *file, char *out, size_t cap)
{
    char p[PATH_MAX + 64];
    snprintf(p, sizeof p, "%s/%s", dir, file);
    out[0] = 0;
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return FALSE;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) n = 0;
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) n--;
    out[n] = 0;
    return TRUE;
}
static int rd_int(const char *dir, const char *file, int base)
{
    char b[32];
    return rd(dir, file, b, sizeof b) ? (int)strtol(b, NULL, base) : 0;
}

/* A keyboard that can type (keys + autorepeat) and is not on this device: the way back to Setup. */
static BOOLEAN other_keyboard(const char *devdir)
{
    DIR *d = opendir("/sys/class/input");
    if (!d) return FALSE;
    BOOLEAN found = FALSE;
    const size_t n = strlen(devdir);
    for (struct dirent *e; !found && (e = readdir(d)); ) {
        if (strncmp(e->d_name, "input", 5)) continue;
        char dir[320], ev[64], key[256], real[PATH_MAX];
        snprintf(dir, sizeof dir, "/sys/class/input/%s", e->d_name);
        if (!rd(dir, "capabilities/ev", ev, sizeof ev) || (strtoul(ev, NULL, 16) & 0x100002) != 0x100002) continue;
        if (!rd(dir, "capabilities/key", key, sizeof key)) continue;
        const char *low = strrchr(key, ' ');                       /* KEY_Q … KEY_P (16-25) */
        if ((strtoull(low ? low + 1 : key, NULL, 16) & 0x3FF0000) != 0x3FF0000) continue;
        if (!realpath(dir, real) || strstr(real, "/virtual/")) continue;
        found = strncmp(real, devdir, n) != 0 || real[n] != '/';
    }
    closedir(d);
    return found;
}

int usbdev_card_of(const char *path)
{
    char dev[96], real[PATH_MAX];
    snprintf(dev, sizeof dev, SYS "/%.40s", path);
    if (!realpath(dev, real)) return -1;
    const size_t n = strlen(real);
    for (int c = 0; c < 32; c++) {
        char p[64], r[PATH_MAX];
        snprintf(p, sizeof p, "/sys/class/sound/card%d", c);
        if (realpath(p, r) && !strncmp(r, real, n) && r[n] == '/') return c;
    }
    return -1;
}

BOOLEAN usbdev_card_is_guests(int card)
{
    const setup_cfg_t *c = setup_cfg_get();
    BOOLEAN any = FALSE;
    for (int q = 0; c && q < SETUP_USB_PORTS; q++) any |= setup_usb_port_live(c, q) && c->usb_port[q] == SETUP_USB_DEVICE;
    if (!any || card < 0) return FALSE;
    usbdev_info_t v[32];
    const int n = usbdev_list(v, 32);
    for (int i = 0; i < n; i++) {
        BOOLEAN set = FALSE;
        for (int q = 0; q < SETUP_USB_PORTS; q++)
            set |= setup_usb_port_live(c, q) && c->usb_port[q] == SETUP_USB_DEVICE && usbdev_same(c->usb_port_dev[q], v[i].id)
                   && !usbdev_refuse(&v[i], q >= 4);
        if (set && usbdev_card_of(v[i].path) == card) return TRUE;
    }
    return FALSE;
}

/* The disks behind the device must be nobody's. */
static void disk_check(usbdev_info_t *u, const char *devdir)
{
    const size_t n = strlen(devdir);
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        const char *p = hd && hd->present && !hd->is_guest_image ? host_disk_blockdev_path(hd) : NULL;
        char sys[96], real[PATH_MAX], why[64] = "";
        if (!p || strncmp(p, "/dev/", 5)) continue;
        snprintf(sys, sizeof sys, "/sys/block/%.60s", p + 5);
        if (!realpath(sys, real) || strncmp(real, devdir, n) || real[n] != '/') continue;
        if (hd->is_host_disk) snprintf(u->why, sizeof u->why, "OS Adapter runs from it");
        else if (disk_host_guest_bound(hd, NULL, NULL)) snprintf(u->why, sizeof u->why, "its disk is already the guest's");
        else if (host_disk_host_in_use(hd, why, sizeof why)) snprintf(u->why, sizeof u->why, "%.70s", why);
        else if (host_disk_files_open(hd)) snprintf(u->why, sizeof u->why, "a file on it is open");
        else continue;
        u->deny = TRUE;
        return;
    }
}

/* §usb-place — what the kernel made of it: a CD/DVD drive (an sr disk) · a serial adapter (usb-serial).  Remembered: with a
 * guest's port holding the whole device the kernel has neither. */
typedef struct { char known[8][USBDEV_ID_LEN]; int n; } made_t;
static BOOLEAN made_check(made_t *k, const char *cls, const char *prefix, const usbdev_info_t *u, const char *devdir)
{
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    const size_t n = strlen(devdir);
    BOOLEAN is = FALSE;
    DIR *d = opendir(cls);
    for (struct dirent *e; d && !is && (e = readdir(d)); ) {
        char p[400], real[PATH_MAX];
        if (strncmp(e->d_name, prefix, strlen(prefix))) continue;
        snprintf(p, sizeof p, "%s/%s", cls, e->d_name);
        is = realpath(p, real) && !strncmp(real, devdir, n) && real[n] == '/';
    }
    if (d) closedir(d);
    pthread_mutex_lock(&m);
    BOOLEAN had = FALSE;
    for (int i = 0; i < k->n && i < 8; i++) had |= !strcmp(k->known[i], u->id);
    if (is && !had) snprintf(k->known[k->n++ % 8], USBDEV_ID_LEN, "%s", u->id);
    pthread_mutex_unlock(&m);
    return is || had;
}

/* sysfs `descriptors`: the device descriptor, then every configuration. */
static void classify(usbdev_info_t *u, const char *dir, const char *devdir)
{
    UINT8 b[4096];
    char p[PATH_MAX + 32];
    snprintf(p, sizeof p, "%s/descriptors", dir);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b);
    if (fd >= 0) close(fd);
    BOOLEAN msc, kbd;
    scan(u, b, (int)n, &msc, &kbd);
    /* the sound card the user named as this computer's output — one it only came upon is let go (usb_host.c) */
    char id[32], want[48];
    const int card = usbdev_card_of(u->path);
    snprintf(p, sizeof p, "/sys/class/sound/card%d", card);
    if (card >= 0 && rd(p, "id", id, sizeof id)) snprintf(want, sizeof want, "CARD=%s,", id); else want[0] = 0;
    if (want[0] && strstr(host_audio_output_id(), want)) {
        u->deny = TRUE;
        snprintf(u->why, sizeof u->why, "it is the Output Device in Host Audio");
    } else if (kbd && !other_keyboard(devdir)) {
        u->deny = TRUE;
        snprintf(u->why, sizeof u->why, "the only keyboard of this computer");
    } else if (msc)
        disk_check(u, devdir);
    static made_t sr, tty;
    if (msc) u->optical = made_check(&sr, "/sys/block", "sr", u, devdir);
    else     u->serial  = made_check(&tty, "/sys/bus/usb-serial/devices", "ttyUSB", u, devdir);
    if (!u->deny) {
        snprintf(p, sizeof p, "/dev/bus/usb/%03d/%03d", u->bus, u->dev);
        u->noperm = access(p, R_OK | W_OK) != 0;
    }
}

int usbdev_list(usbdev_info_t *v, int max)
{
    int n = 0;
    DIR *d = opendir(SYS);
    if (!d) return 0;
    for (struct dirent *e; n < max && (e = readdir(d)); ) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9' || strchr(e->d_name, ':') || strlen(e->d_name) >= sizeof v->path) continue;
        char dir[320], real[PATH_MAX], ser[41], mf[64], pr[64], num[16];
        snprintf(dir, sizeof dir, SYS "/%s", e->d_name);
        if (!rd(dir, "idVendor", num, sizeof num) || rd_int(dir, "bDeviceClass", 16) == 9 || !realpath(dir, real)) continue;
        usbdev_info_t *u = &v[n];
        memset(u, 0, sizeof *u);
        snprintf(u->path, sizeof u->path, "%.31s", e->d_name);
        u->bus  = rd_int(dir, "busnum", 10);
        u->dev  = rd_int(dir, "devnum", 10);
        u->cfg  = rd_int(dir, "bConfigurationValue", 10);
        u->mbit = rd_int(dir, "speed", 10);
        if (!u->bus || !u->dev) continue;                       /* it is leaving */
        rd(dir, "serial", ser, sizeof ser);
        rd(dir, "manufacturer", mf, sizeof mf);
        rd(dir, "product", pr, sizeof pr);
        label(u, rd_int(dir, "idVendor", 16), rd_int(dir, "idProduct", 16), ser, mf, pr);
        classify(u, dir, real);
        n++;
    }
    closedir(d);
    return n;
}

void usbdev_recover(BOOLEAN (*keep)(const char *id))
{
    static usbdev_info_t v[64];
    const int n = usbdev_list(v, 64);
    DIR *d = opendir(SYS);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d)); ) {
        const char *c = strchr(e->d_name, ':');
        char p[320];
        if (!c) continue;
        BOOLEAN skip = FALSE;
        const usbdev_info_t *u = NULL;
        for (int i = 0; i < n; i++)
            if (strlen(v[i].path) == (size_t)(c - e->d_name) && !strncmp(v[i].path, e->d_name, (size_t)(c - e->d_name)))
                { u = &v[i]; skip = keep && keep(u->id); }
        snprintf(p, sizeof p, SYS "/%s/driver", e->d_name);
        if (skip || access(p, F_OK) == 0) continue;
        if (geteuid()) {                                       /* §usb-allow — through the device itself */
            const char *dot = strrchr(e->d_name, '.');
            if (!u || !dot || dot < c) continue;
            snprintf(p, sizeof p, "/dev/bus/usb/%03d/%03d", u->bus, u->dev);
            const int df = open(p, O_RDWR | O_CLOEXEC);
            struct usbdevfs_ioctl io = { .ifno = atoi(dot + 1), .ioctl_code = USBDEVFS_CONNECT };
            if (df >= 0) { ioctl(df, USBDEVFS_IOCTL, &io); close(df); }
            continue;
        }
        int fd = open("/sys/bus/usb/drivers_probe", O_WRONLY | O_CLOEXEC);
        if (fd < 0) break;
        if (write(fd, e->d_name, strlen(e->d_name)) < 0) { /* no driver for it: as before */ }
        close(fd);
    }
    closedir(d);
}

/* ---- §usb-allow ------------------------------------------------------------------------------------------------------ */
static pid_t g_allow_pid;
static char  g_allow_node[64];

BOOLEAN usbdev_allow_start(const usbdev_info_t *d, char *why, UINTN cap)
{
    const char *tool = osa_install_path();
    if (g_allow_pid > 0) { snprintf(why, cap, "the password is being asked already"); return FALSE; }
    if (!tool) { snprintf(why, cap, "osa-install is missing - reinstall OS Adapter"); return FALSE; }
    /* pkexec — OSA_BOX_ELEVATE replaces it (tests: «sudo -n») */
    char elev[128], id[10];
    snprintf(elev, sizeof elev, "%s", getenv("OSA_BOX_ELEVATE") ? getenv("OSA_BOX_ELEVATE") : "pkexec");
    snprintf(id, sizeof id, "%.9s", d->id);
    char *argv[16]; int n = 0;
    for (char *sv, *t = strtok_r(elev, " ", &sv); t && n < 8; t = strtok_r(NULL, " ", &sv)) argv[n++] = t;
    argv[n++] = (char *)tool; argv[n++] = "allow-usb"; argv[n++] = "--port"; argv[n++] = (char *)d->path;
    argv[n++] = "--id"; argv[n++] = id; argv[n] = NULL;
    snprintf(g_allow_node, sizeof g_allow_node, "/dev/bus/usb/%03d/%03d", d->bus, d->dev);
    extern void fb_drop_capture(void) __attribute__((weak));
    if (fb_drop_capture) fb_drop_capture();                  /* a grabbed keyboard would keep the password window from opening */
    const pid_t pid = fork();
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (pid < 0) { snprintf(why, cap, "%s", strerror(errno)); return FALSE; }
    serial_printf("[usb-pass] asking to use %a (%a)\n", id, d->path);
    g_allow_pid = pid;
    return TRUE;
}

int usbdev_allow_poll(char *why, UINTN cap)
{
    int st;
    if (g_allow_pid <= 0) { snprintf(why, cap, "nothing was asked"); return -1; }
    const pid_t r = waitpid(g_allow_pid, &st, WNOHANG);
    if (r == 0) return 0;
    g_allow_pid = 0;
    const int rc = r > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    serial_printf("[usb-pass] asked: exit %d\n", (INT64)rc);
    if (rc == 126 || rc == 127) snprintf(why, cap, "the administrator password was not given");
    else if (rc)                snprintf(why, cap, "it could not be allowed (osa-install allow-usb: %d)", rc);
    else if (access(g_allow_node, R_OK | W_OK))                 /* the rule is for who sits at this computer (uaccess) */
        snprintf(why, cap, "it is allowed only for the user logged in at this computer's own screen");
    else return 1;
    return -1;
}
#endif
