/*
 * com_host.c — serial ports of this computer on Linux (host/com_host.h).
 * docs/device/DESIGN-SERIAL-LPT.md §9.
 */

#define _GNU_SOURCE   /* strverscmp · ppoll */
#include "host/com_host.h"
#include "tools/serial.h"

/* termios2 (any baud rate) lives in the kernel's header, which cannot meet <termios.h>. */
#include <asm/termbits.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCSER_TEMT
#define TIOCSER_TEMT 0x01
#endif

struct hcom_s {
    int     fd, ev;
    struct termios2 saved;
    BOOLEAN have_saved, brk, no_msr;
    UINT8   pend[1024];         /* read, not yet unmarked (PARMRK sequences may be split) */
    int     npend;
    UINT8   lcr;
    BOOLEAN sent, no_temt;      /* written since the chip was last seen empty · its TEMT cannot be believed */
    UINT64  t_q0;               /* when the driver's queue ran empty (0 = it has not) */
    UINT32  cus;                /* one character, us */
    int     con1, con2;         /* our stdout / stderr while this port was the console (-1 = it is not) */
    int     conr;               /* ttynull, where /dev/console goes meanwhile */
};

/* ---- listing ---- */

static BOOLEAN rd(const char *dir, const char *file, char *out, size_t cap)
{
    char p[PATH_MAX + 64];
    snprintf(p, sizeof p, "%s/%s", dir, file);
    out[0] = 0;
    FILE *f = fopen(p, "r");
    if (!f) return FALSE;
    if (!fgets(out, (int)cap, f)) out[0] = 0;
    fclose(f);
    size_t n = strcspn(out, "\r\n");
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
    return out[0] != 0;
}

/* The USB device above a tty: walk up from its device link; the interface is on the way. */
static BOOLEAN usb_of(const char *tty, hcom_info_t *o)
{
    char link[300], dir[PATH_MAX], v[8], p[8], ser[48], prod[48], ifn[8] = "0", t[8];
    snprintf(link, sizeof link, "/sys/class/tty/%s/device", tty);
    if (!realpath(link, dir)) return FALSE;
    for (char *s; (s = strrchr(dir, '/')) && s != dir; *s = 0) {
        if (rd(dir, "bInterfaceNumber", t, sizeof t)) snprintf(ifn, sizeof ifn, "%lx", strtoul(t, NULL, 16));
        if (!rd(dir, "idVendor", v, sizeof v)) continue;
        rd(dir, "idProduct", p, sizeof p);
        rd(dir, "serial", ser, sizeof ser);
        if (!rd(dir, "product", prod, sizeof prod)) snprintf(prod, sizeof prod, "USB serial %s:%s", v, p);
        snprintf(o->id, sizeof o->id, "usb:%s:%s:%s:%s", v, p, ser, ifn);
        snprintf(o->label, sizeof o->label, "%.44s (%.16s)", prod, tty);
        snprintf(o->path, sizeof o->path, "%.31s", strrchr(dir, '/') + 1);
        o->adapter = !strncmp(tty, "ttyUSB", 6);
        return TRUE;
    }
    return FALSE;
}

static int by_node(const void *a, const void *b) { return strverscmp(((const hcom_info_t *)a)->node, ((const hcom_info_t *)b)->node); }

int hcom_list(hcom_info_t *out, int max)
{
    int n = 0;
    DIR *d = opendir("/sys/class/tty");
    for (struct dirent *e; d && n < max && (e = readdir(d)); ) {
        const char *t = e->d_name;
        hcom_info_t *o = &out[n];
        memset(o, 0, sizeof *o);
        if (!strncmp(t, "ttyS", 4) && isdigit((unsigned char)t[4])) {
            char dir[300], ty[16];
            snprintf(dir, sizeof dir, "/sys/class/tty/%s", t);
            if (!rd(dir, "type", ty, sizeof ty) || !atoi(ty)) continue;      /* 0 = no UART behind the node */
            int k = atoi(t + 4) + 1;
            snprintf(o->id, sizeof o->id, "com:%d", k);
            snprintf(o->label, sizeof o->label, "COM%d (%.16s)", k, t);
        } else if (strncmp(t, "ttyUSB", 6) && strncmp(t, "ttyACM", 6)) continue;
        else if (!usb_of(t, o)) continue;
        snprintf(o->node, sizeof o->node, "/dev/%.50s", t);
        o->denied = access(o->node, R_OK | W_OK) != 0 && errno == EACCES;
        n++;
    }
    if (d) closedir(d);
    qsort(out, (size_t)n, sizeof *out, by_node);
    for (int i = 1; i < n; i++) {                       /* alike, no serial number: #2, #3 … */
        int same = 1; size_t len = strlen(out[i].id);
        for (int j = 0; j < i; j++)
            if (!strncmp(out[j].id, out[i].id, len) && (!out[j].id[len] || out[j].id[len] == '#')) same++;
        if (same > 1) snprintf(out[i].id + len, sizeof out[i].id - len, "#%d", same);
    }
    return n;
}

/* ---- §4.3 rule 1: the guest's port is not our log's ----
 * Our stdout is the kernel console on the appliance; on a test image (console=ttyS0) that is this
 * very port.  While the guest has it, stdout and stderr go nowhere, the Host Log keeps everything
 * (serial_hw_tx_nowhere), the kernel prints no messages to its console, and what others write to
 * /dev/console (the background jobs of appliance-init) is redirected to ttynull (TIOCCONS). */
static BOOLEAN out_is(int fd, dev_t rdev, const char *tty)
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode)) return FALSE;
    if (st.st_rdev == rdev) return TRUE;
    if (st.st_rdev != makedev(5, 1)) return FALSE;      /* /dev/console */
    char act[128];
    if (!rd("/sys/class/tty/console", "active", act, sizeof act)) return FALSE;
    char *last = strrchr(act, ' ');                     /* the last one named is /dev/console */
    return !strcmp(last ? last + 1 : act, tty);
}
static int out_away(int fd, dev_t rdev, const char *tty)
{
    if (!out_is(fd, rdev, tty)) return -1;
    int keep = fcntl(fd, F_DUPFD_CLOEXEC, 3), nul = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (keep >= 0 && nul >= 0) dup2(nul, fd);
    if (nul >= 0) close(nul);
    return keep;
}
static void console_leave(hcom_t *h, const char *node)
{
    struct stat st;
    if (fstat(h->fd, &st)) return;
    const char *tty = strrchr(node, '/'); tty = tty ? tty + 1 : node;
    if (!out_is(1, st.st_rdev, tty) && !out_is(2, st.st_rdev, tty)) return;
    serial_printf("[com-host] %a was this log's port too — the log stays in the Host Log while the guest has it\n", node);
    serial_log_flush();
    { extern void log_ring_drain_sync(void); log_ring_drain_sync(); }
    fflush(NULL);
    serial_hw_tx_set_nowhere(TRUE);
    h->con1 = out_away(1, st.st_rdev, tty);
    h->con2 = out_away(2, st.st_rdev, tty);
    h->conr = open("/dev/ttynull", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (h->conr >= 0) ioctl(h->conr, TIOCCONS);         /* root; ends when it is closed */
    klogctl(6, NULL, 0);                                /* SYSLOG_ACTION_CONSOLE_OFF (root) */
}
static void console_back(hcom_t *h)
{
    if (h->con1 < 0 && h->con2 < 0) return;
    if (h->con1 >= 0) { dup2(h->con1, 1); close(h->con1); h->con1 = -1; }
    if (h->con2 >= 0) { dup2(h->con2, 2); close(h->con2); h->con2 = -1; }
    if (h->conr >= 0) { close(h->conr); h->conr = -1; }
    klogctl(7, NULL, 0);                                /* SYSLOG_ACTION_CONSOLE_ON */
    serial_hw_tx_set_nowhere(FALSE);
}

/* ---- open / close ---- */

hcom_t *hcom_new(void)
{
    hcom_t *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->fd = h->con1 = h->con2 = h->conr = -1;
    h->ev = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (h->ev < 0) { free(h); return NULL; }
    return h;
}
void hcom_free(hcom_t *h) { hcom_close(h); close(h->ev); free(h); }

BOOLEAN hcom_open(hcom_t *h, const hcom_info_t *info, char *why, size_t cap)
{
    int fd = open(info->node, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EACCES)     snprintf(why, cap, "no permission to open %s (the group of that file may)", info->node);
        else if (errno == EBUSY) snprintf(why, cap, "%s is in use by another program", info->node);
        else                     snprintf(why, cap, "%s: %s", info->node, strerror(errno));
        return FALSE;
    }
    struct termios2 t;
    if (ioctl(fd, TCGETS2, &t)) { snprintf(why, cap, "%s is not a serial port", info->node); close(fd); return FALSE; }
    ioctl(fd, TIOCEXCL);
    h->saved = t; h->have_saved = TRUE;
    h->brk = h->no_msr = h->sent = h->no_temt = FALSE;
    h->cus = 1042;
    h->npend = 0;
    h->lcr = 0x03;
    t.c_iflag = PARMRK | INPCK;                         /* errors and breaks come marked: FF 00 xx */
    t.c_oflag = t.c_lflag = 0;
    t.c_cflag = CS8 | CREAD | CLOCAL | HUPCL | B9600;
    memset(t.c_cc, 0, sizeof t.c_cc);
    ioctl(fd, TCSETS2, &t);
    ioctl(fd, TCFLSH, TCIOFLUSH);                       /* what lay there from before is not the guest's */
    h->fd = fd;
    console_leave(h, info->node);
    return TRUE;
}

void hcom_close(hcom_t *h)
{
    if (h->fd < 0) return;
    if (h->brk) ioctl(h->fd, TIOCCBRK);
    if (h->have_saved) ioctl(h->fd, TCSETS2, &h->saved);
    ioctl(h->fd, TIOCNXCL);
    close(h->fd);
    h->fd = -1;
    console_back(h);
}

/* ---- data ---- */

int hcom_read(hcom_t *h, UINT16 *out, int max)
{
    ssize_t r = read(h->fd, h->pend + h->npend, sizeof h->pend - (size_t)h->npend);
    if (r > 0) h->npend += (int)r;
    else if (r < 0 && errno != EAGAIN && errno != EINTR) return -1;
    else if (r == 0) {                                  /* nothing — or hung up (then POLLHUP says so) */
        struct pollfd p = { .fd = h->fd, .events = POLLIN };
        if (poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL))) return -1;
    }
    int n = 0, i = 0;
    while (i < h->npend && n < max) {
        UINT8 b = h->pend[i];
        if (b != 0xFF) { out[n++] = b; i++; continue; }
        if (i + 1 >= h->npend) break;
        if (h->pend[i + 1] != 0) { out[n++] = 0xFF; i += 2; continue; }           /* FF FF */
        if (i + 2 >= h->npend) break;
        b = h->pend[i + 2];                                                       /* FF 00 xx */
        out[n++] = (UINT16)(b | (b == 0 ? 0x1000 : (h->lcr & 0x08) ? 0x0400 : 0x0800));
        i += 3;
    }
    memmove(h->pend, h->pend + i, (size_t)(h->npend - i));
    h->npend -= i;
    return n;
}

int hcom_write(hcom_t *h, const UINT8 *b, int n)
{
    ssize_t w = write(h->fd, b, (size_t)n);
    if (w >= 0) { h->sent = TRUE; h->t_q0 = 0; return (int)w; }
    return errno == EAGAIN || errno == EINTR ? 0 : -1;
}

int hcom_outq(hcom_t *h)
{
    int q = 0;
    if (!h->sent) return 0;
    if (!ioctl(h->fd, TIOCOUTQ, &q) && q) return q;
    /* The driver has none left; the chip's own FIFO may.  Asking is a USB round trip on an adapter, hence
     * only after a write.  One that never says «empty» is not asked again: a FIFO is 128 characters or so. */
    unsigned int st;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    UINT64 t = (UINT64)ts.tv_sec * 1000000u + (UINT64)ts.tv_nsec / 1000u + 1;
    if (!h->t_q0) h->t_q0 = t;
    if (!h->no_temt && !ioctl(h->fd, TIOCSERGETLSR, &st) && !(st & TIOCSER_TEMT)) {
        if (t - h->t_q0 < 50000u + 256u * h->cus) return 1;
        serial_printf("[com-host] this port never says its transmitter is empty — taken as empty from now on\n");
        h->no_temt = TRUE;
    }
    h->sent = FALSE;
    return 0;
}

/* ---- line ---- */

void hcom_set_line(hcom_t *h, UINT8 lcr, UINT32 baud)
{
    static const tcflag_t cs[4] = { CS5, CS6, CS7, CS8 };
    struct termios2 t;
    BOOLEAN brk = !!(lcr & 0x40);
    if (baud && !ioctl(h->fd, TCGETS2, &t)) {
        t.c_cflag &= ~(tcflag_t)(CSIZE | CSTOPB | PARENB | PARODD | CMSPAR | CBAUD | (CBAUD << IBSHIFT) | CRTSCTS);
        t.c_cflag |= cs[lcr & 3] | BOTHER | CREAD | CLOCAL;
        if (lcr & 0x04) t.c_cflag |= CSTOPB;
        if (lcr & 0x08) {
            t.c_cflag |= PARENB;
            if (!(lcr & 0x10)) t.c_cflag |= PARODD;
            if (lcr & 0x20)    t.c_cflag |= CMSPAR;     /* stick: odd = mark, even = space */
        }
        t.c_ispeed = t.c_ospeed = baud;
        if (ioctl(h->fd, TCSETS2, &t))
            serial_printf("[com-host] ★%u baud, LCR %x: %a\n", (UINT64)baud, (UINT64)lcr, strerror(errno));
        h->lcr = lcr;
        h->cus = 11u * 1000000u / baud + 1;
    }
    if (brk != h->brk) { ioctl(h->fd, brk ? TIOCSBRK : TIOCCBRK); h->brk = brk; }
}

void hcom_set_mctrl(hcom_t *h, BOOLEAN dtr, BOOLEAN rts)
{
    int on = (dtr ? TIOCM_DTR : 0) | (rts ? TIOCM_RTS : 0), off = (TIOCM_DTR | TIOCM_RTS) & ~on;
    if (on)  ioctl(h->fd, TIOCMBIS, &on);
    if (off) ioctl(h->fd, TIOCMBIC, &off);
}

int hcom_get_msr(hcom_t *h)
{
    int m;
    if (h->no_msr) return -1;
    if (ioctl(h->fd, TIOCMGET, &m)) {
        if (errno == ENOTTY || errno == EINVAL) h->no_msr = TRUE;      /* a pty — for good */
        return -1;
    }
    return ((m & TIOCM_CTS) ? 0x10 : 0) | ((m & TIOCM_DSR) ? 0x20 : 0) | ((m & TIOCM_RI) ? 0x40 : 0) | ((m & TIOCM_CD) ? 0x80 : 0);
}

/* ---- waiting ---- */

void hcom_wait(hcom_t *h, UINT32 us, BOOLEAN want_rx)
{
    struct pollfd p[2] = { { .fd = h->ev, .events = POLLIN }, { .fd = want_rx ? h->fd : -1, .events = POLLIN } };
    struct timespec ts = { us / 1000000u, (long)(us % 1000000u) * 1000 };
    if (ppoll(p, 2, &ts, NULL) > 0 && (p[0].revents & POLLIN)) {
        UINT64 v;
        (void)!read(h->ev, &v, sizeof v);
    }
}
void hcom_wake(hcom_t *h) { UINT64 one = 1; (void)!write(h->ev, &one, sizeof one); }
