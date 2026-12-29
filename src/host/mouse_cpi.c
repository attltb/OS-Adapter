/*
 * mouse_cpi.c — §mouse-cpi: the host mouse's counts per inch, from the device.
 *
 * mouse_dev scales host counts to what the guest's PS/2 mouse would have sent
 * for the same hand motion (§mouse-dpi), and that needs the host mouse's cpi.
 * A knob cannot hold it: today's mice switch cpi with a button on the mouse,
 * and the host only sees more counts.  Plain evdev/HID carries no cpi, so:
 *   1. Logitech HID++ 2.0 (hidraw, feature 0x2201 Adjustable DPI) — the sensor's
 *      CURRENT cpi; a thread re-reads it every 500 ms so a button press follows.
 *      Measured 10-31 on a G502 HERO: 6400 → 2400 → 1600 → 3200 within a second.
 *   2. udev hwdb MOUSE_DPI (70-mouse.hwdb, the starred entry = the model's
 *      factory default) — right until the button is pressed.
 *   3. unknown (0) — mouse_dev falls back to its assumption and says so.
 * hidraw and /run/udev need root; the dev-box and DRM tiers run the VMM as root.
 */
#include "tools/serial.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

static volatile int g_cpi;            /* 0 = unknown */
int host_mouse_cpi(void) { return __atomic_load_n(&g_cpi, __ATOMIC_RELAXED); }

/* ---- HID++ 2.0 long report: 0x11 devidx feat (fn<<4|swid) params[16] ---- */
#define HIDPP_SWID 0xB                /* ours; Solaar / G HUB use their own */
static int hidpp_xfer(int fd, unsigned feat, unsigned fn, const unsigned char *par, int npar,
                      unsigned char out[16])
{
    unsigned char req[20] = { 0x11, 0xFF, (unsigned char)feat, (unsigned char)((fn << 4) | HIDPP_SWID) };
    memcpy(req + 4, par, (size_t)npar);
    if (write(fd, req, sizeof req) != (ssize_t)sizeof req) return -1;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms >= 300) return -1;
        struct pollfd p = { fd, POLLIN, 0 };
        if (poll(&p, 1, (int)(300 - ms)) <= 0) return -1;
        unsigned char rep[64];
        ssize_t n = read(fd, rep, sizeof rep);
        if (n < 4 || rep[0] != 0x11 || rep[1] != 0xFF) continue;   /* other reports on this iface */
        if (rep[2] == 0xFF && rep[3] == req[2]) return -1;          /* HID++ 2.0 error */
        if (rep[2] != req[2] || rep[3] != req[3]) continue;
        memset(out, 0, 16);
        memcpy(out, rep + 4, (size_t)(n - 4 > 16 ? 16 : n - 4));
        return 0;
    }
}
static int hidpp_dpi(int fd, unsigned idx)
{
    unsigned char z = 0, d[16];
    if (hidpp_xfer(fd, idx, 2, &z, 1, d)) return 0;                /* getSensorDpi(sensor 0) */
    return (d[1] << 8) | d[2];
}
static int g_hp_fd = -1;
static unsigned g_hp_idx;
static void *hidpp_poll_fn(void *arg)
{
    (void)arg;
    int fails = 0;
    for (;;) {
        usleep(500000);
        int c = hidpp_dpi(g_hp_fd, g_hp_idx);
        if (c <= 0) {
            if (++fails == 10) serial_printf("[mouse] §mouse-cpi: HID++ stopped answering — keeping %d cpi\n",
                                             (INT64)host_mouse_cpi());
            continue;
        }
        fails = 0;
        if (c != host_mouse_cpi()) {
            __atomic_store_n(&g_cpi, c, __ATOMIC_RELAXED);
            serial_printf("[mouse] §mouse-cpi: host mouse now %d cpi (HID++)\n", (INT64)c);
        }
    }
    return NULL;
}
static int hidpp_open(void)
{
    DIR *d = opendir("/sys/class/hidraw");
    if (!d) return 0;
    struct dirent *e;
    int ok = 0;
    while (!ok && (e = readdir(d))) {
        if (strncmp(e->d_name, "hidraw", 6)) continue;
        char path[300], ue[512] = {0};
        snprintf(path, sizeof path, "/sys/class/hidraw/%s/device/uevent", e->d_name);
        int u = open(path, O_RDONLY | O_CLOEXEC);
        if (u < 0) continue;
        ssize_t n = read(u, ue, sizeof ue - 1);
        close(u);
        if (n <= 0 || !strstr(ue, ":0000046D:")) continue;          /* Logitech */
        snprintf(path, sizeof path, "/dev/%s", e->d_name);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned char par[2] = { 0x22, 0x01 }, r[16];
        if (hidpp_xfer(fd, 0x00, 0, par, 2, r) == 0 && r[0]) {    /* root.getFeature(0x2201) */
            int c = hidpp_dpi(fd, r[0]);
            if (c > 0) {
                g_hp_fd = fd; g_hp_idx = r[0];
                __atomic_store_n(&g_cpi, c, __ATOMIC_RELAXED);
                serial_printf("[mouse] §mouse-cpi: host mouse %d cpi (HID++ %s, followed every 500 ms)\n",
                              (INT64)c, path);
                ok = 1;
                continue;
            }
        }
        close(fd);                                                 /* the boot-mouse iface refuses writes */
    }
    closedir(d);
    return ok;
}

/* ---- udev hwdb: E:MOUSE_DPI=1200@1000 *2400@1000 3200@1000 … in /run/udev/data ---- */
static int hwdb_cpi(void)
{
    for (int i = 0; i < 32; i++) {
        char path[64], buf[4096];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        struct stat st;
        if (stat(path, &st)) continue;
        snprintf(path, sizeof path, "/run/udev/data/c%u:%u", major(st.st_rdev), minor(st.st_rdev));
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = 0;
        if (!strstr(buf, "E:ID_INPUT_MOUSE=1")) continue;
        char *m = strstr(buf, "E:MOUSE_DPI=");
        if (!m) continue;
        m += 12;
        char *nl = strchr(m, '\n'); if (nl) *nl = 0;
        char *star = strchr(m, '*');
        int c = atoi(star ? star + 1 : m);
        if (c > 0) {
            serial_printf("[mouse] §mouse-cpi: host mouse %d cpi (udev hwdb default of event%d: %a) — "
                          "a cpi button press is not seen\n", (INT64)c, (INT64)i, m);
            return c;
        }
    }
    return 0;
}

void host_mouse_cpi_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    if (hidpp_open()) {
        pthread_t th;
        if (pthread_create(&th, NULL, hidpp_poll_fn, NULL) == 0) pthread_detach(th);
        return;
    }
    int c = hwdb_cpi();
    if (c > 0) __atomic_store_n(&g_cpi, c, __ATOMIC_RELAXED);
}
