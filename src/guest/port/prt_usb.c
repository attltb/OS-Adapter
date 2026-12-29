/*
 * prt_usb.c — USB printers of this computer.  docs/device/DESIGN-SERIAL-LPT.md §8.7.
 *
 * Found in sysfs: a device with an interface of class 7 (printer) / subclass 1.
 * Its interface descriptors (all alternate settings, from the raw `descriptors`
 * file — sysfs directories show only the active setting, and IPP-over-USB is
 * often an alternate one) say what it can do:
 *   protocol 4      IPP over USB — HTTP over the bulk pair; spoken through usbfs
 *                   (/dev/bus/usb/BBB/DDD), the same IPP client as the network.
 *   protocol 1·2·3  the classic printer class — the kernel's usblp gives
 *                   /dev/usb/lpN; what language it takes is in its IEEE 1284
 *                   Device ID (CMD:).
 * Root (the appliance) can do both; a desktop user usually cannot open these
 * nodes — there the printer is CUPS's or ipp-usb's and shows up as such.
 */

#include "guest/port/prt_xport.h"
#include "tools/serial.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/usbdevice_fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SYS_USB "/sys/bus/usb/devices"
/* linux/lp.h: LPIOC_GET_DEVICE_ID(len) = _IOC(_IOC_READ, 'P', 1, len) */
#define LPIOC_GET_DEVICE_ID(len) _IOC(_IOC_READ, 'P', 1, len)

static BOOLEAN read_line(const char *dir, const char *file, char *out, size_t cap)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f) { out[0] = 0; return FALSE; }
    if (!fgets(out, (int)cap, f)) out[0] = 0;
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return out[0] != 0;
}

/* Walk the first configuration's descriptors. */
static BOOLEAN parse_descriptors(const char *dir, usbprt_t *p, int *lp_if)
{
    char path[512];
    snprintf(path, sizeof path, "%s/descriptors", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return FALSE;
    uint8_t d[4096];
    size_t n = fread(d, 1, sizeof d, f);
    fclose(f);
    BOOLEAN printer = FALSE;
    int cur_if = -1, cur_alt = 0, cur_proto = -1, configs = 0;
    uint8_t in = 0, out = 0;
    p->ipp = FALSE; *lp_if = -1;
    for (size_t o = 0; o + 2 <= n;) {
        uint8_t len = d[o], type = d[o + 1];
        if (len < 2 || o + len > n) break;
        if (type == 2 && ++configs > 1) break;                  /* first configuration only */
        if (type == 4 && len >= 9) {                            /* interface */
            if (cur_proto == 4 && !p->ipp && in && out) {
                p->ipp = TRUE; p->ipp_if = cur_if; p->ipp_alt = cur_alt; p->ipp_in = in; p->ipp_out = out;
            }
            in = out = 0;
            cur_if = d[o + 2]; cur_alt = d[o + 3];
            cur_proto = (d[o + 5] == 7 && d[o + 6] == 1) ? d[o + 7] : -1;
            if (cur_proto >= 0) printer = TRUE;
            if (cur_proto >= 1 && cur_proto <= 3 && *lp_if < 0) *lp_if = cur_if;
        } else if (type == 5 && len >= 7 && (d[o + 3] & 3) == 2) {   /* bulk endpoint */
            if (d[o + 2] & 0x80) { if (!in) in = d[o + 2]; }
            else if (!out) out = d[o + 2];
        }
        o += len;
    }
    if (cur_proto == 4 && !p->ipp && in && out) {
        p->ipp = TRUE; p->ipp_if = cur_if; p->ipp_alt = cur_alt; p->ipp_in = in; p->ipp_out = out;
    }
    return printer;
}

int prt_usb_scan(usbprt_t *out, int max)
{
    DIR *dp = opendir(SYS_USB);
    if (!dp) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dp)) && n < max) {
        if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;   /* interfaces have ':' */
        char dir[300], s[96];
        snprintf(dir, sizeof dir, SYS_USB "/%s", e->d_name);
        usbprt_t *p = &out[n];
        memset(p, 0, sizeof *p);
        int lp_if;
        if (!parse_descriptors(dir, p, &lp_if)) continue;
        unsigned vid = 0, pid = 0;
        if (read_line(dir, "idVendor", s, sizeof s))  vid = (unsigned)strtoul(s, NULL, 16);
        if (read_line(dir, "idProduct", s, sizeof s)) pid = (unsigned)strtoul(s, NULL, 16);
        if (read_line(dir, "busnum", s, sizeof s))    p->bus = (unsigned)atoi(s);
        if (read_line(dir, "devnum", s, sizeof s))    p->dev = (unsigned)atoi(s);
        char serial[64], mfr[64], prod[64];
        read_line(dir, "serial", serial, sizeof serial);
        read_line(dir, "manufacturer", mfr, sizeof mfr);
        read_line(dir, "product", prod, sizeof prod);
        snprintf(p->id, sizeof p->id, "usb:%04x:%04x:%s", vid, pid, serial);
        if (prod[0] && mfr[0] && strncasecmp(prod, mfr, strlen(mfr)))
            snprintf(p->label, sizeof p->label, "%s %s (USB)", mfr, prod);
        else
            snprintf(p->label, sizeof p->label, "%s (USB)", prod[0] ? prod : "USB printer");
        if (lp_if >= 0) {
            char pat[400];
            glob_t g;
            snprintf(pat, sizeof pat, "%s/%s:*.%d/usbmisc/lp*", dir, e->d_name, lp_if);
            if (glob(pat, 0, NULL, &g) == 0 && g.gl_pathc) {
                const char *b = strrchr(g.gl_pathv[0], '/');
                snprintf(p->lp, sizeof p->lp, "/dev/usb/%s", b ? b + 1 : "lp0");
            }
            globfree(&g);
        }
        if (p->ipp || p->lp[0]) n++;
    }
    closedir(dp);
    return n;
}

BOOLEAN prt_usb_find(const char *id, usbprt_t *out)
{
    usbprt_t v[PRT_USB_MAX];
    int n = prt_usb_scan(v, PRT_USB_MAX);
    for (int i = 0; i < n; i++)
        if (!strcmp(v[i].id, id)) { *out = v[i]; return TRUE; }
    return FALSE;
}

/* ---- IPP over USB (usbfs bulk) ---- */

static BOOLEAN usb_send(xport_t *x, const void *p, size_t n)
{
    const uint8_t *c = p;
    while (n) {
        size_t k = n > 16384 ? 16384 : n;
        struct usbdevfs_bulktransfer bt = { .ep = x->ep_out, .len = (unsigned)k, .timeout = 30000, .data = (void *)c };
        int r = ioctl(x->fd, USBDEVFS_BULK, &bt);
        if (r <= 0) return FALSE;
        c += r; n -= (size_t)r;
    }
    return TRUE;
}

static ssize_t usb_recv(xport_t *x, void *p, size_t cap)
{
    /* A zero-length packet ends a transfer without carrying data; the HTTP
     * response is not over until its length says so — read on, a few times. */
    for (int zlp = 0; zlp < 8; zlp++) {
        struct usbdevfs_bulktransfer bt = { .ep = x->ep_in, .len = (unsigned)(cap > 16384 ? 16384 : cap),
                                            .timeout = 30000, .data = p };
        int r = ioctl(x->fd, USBDEVFS_BULK, &bt);
        if (r != 0) return r;
    }
    return 0;
}

static void usb_close(xport_t *x)
{
    unsigned int ifno = (unsigned)x->iface;
    ioctl(x->fd, USBDEVFS_RELEASEINTERFACE, &ifno);
    if (x->reattach) {
        struct usbdevfs_ioctl c = { .ifno = x->iface, .ioctl_code = USBDEVFS_CONNECT };
        ioctl(x->fd, USBDEVFS_IOCTL, &c);
    }
    close(x->fd);
    x->fd = -1;
}

BOOLEAN prt_usb_ipp_open(const usbprt_t *p, xport_t *x)
{
    if (!p->ipp) return FALSE;
    char node[64];
    snprintf(node, sizeof node, "/dev/bus/usb/%03u/%03u", p->bus, p->dev);
    int fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        serial_printf("[PRT] %a: cannot open %a (errno %d)\n", p->label, node, (INT64)errno);
        return FALSE;
    }
    memset(x, 0, sizeof *x);
    x->fd = fd; x->iface = p->ipp_if; x->ep_in = p->ipp_in; x->ep_out = p->ipp_out;
    /* A driver on the IPP interface (none, normally — usblp takes protocols 1–3)
     * is moved aside for the job and given back after. */
    struct usbdevfs_getdriver gd = { .interface = (unsigned)p->ipp_if };
    if (ioctl(fd, USBDEVFS_GETDRIVER, &gd) == 0) {
        struct usbdevfs_ioctl c = { .ifno = p->ipp_if, .ioctl_code = USBDEVFS_DISCONNECT };
        if (ioctl(fd, USBDEVFS_IOCTL, &c) == 0) x->reattach = TRUE;
    }
    unsigned int ifno = (unsigned)p->ipp_if;
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifno) != 0) {
        serial_printf("[PRT] %a: interface %u busy (errno %d)\n", p->label, (UINT64)ifno, (INT64)errno);
        close(fd);
        return FALSE;
    }
    struct usbdevfs_setinterface si = { .interface = (unsigned)p->ipp_if, .altsetting = (unsigned)p->ipp_alt };
    ioctl(fd, USBDEVFS_SETINTERFACE, &si);
    x->send = usb_send; x->recv = usb_recv; x->close = usb_close;
    snprintf(x->host_hdr, sizeof x->host_hdr, "localhost");
    snprintf(x->path, sizeof x->path, "/ipp/print");
    snprintf(x->uri, sizeof x->uri, "ipp://localhost/ipp/print");
    snprintf(x->name, sizeof x->name, "%s", p->label);
    return TRUE;
}

/* ---- usblp ---- */

BOOLEAN prt_usb_parse_cmdset(const char *devid, char *out, size_t cap)
{
    /* «MFG:…;MDL:…;CMD:PCL,PJL,PWGRaster;» — the key is CMD or COMMAND SET. */
    const char *k = NULL;
    for (const char *s = devid; *s; s++) {
        if (s == devid || s[-1] == ';' || s[-1] == ' ') {
            if (!strncasecmp(s, "CMD:", 4)) { k = s + 4; break; }
            if (!strncasecmp(s, "COMMAND SET:", 12)) { k = s + 12; break; }
        }
    }
    if (!k) { out[0] = 0; return FALSE; }
    size_t o = 0;
    for (; *k && *k != ';' && o + 1 < cap; k++)
        if (*k != ' ') out[o++] = (char)toupper((unsigned char)*k);
    out[o] = 0;
    return o > 0;
}

BOOLEAN prt_usb_cmdset(const usbprt_t *p, char *out, size_t cap)
{
    if (!p->lp[0]) return FALSE;
    int fd = open(p->lp, O_RDWR | O_CLOEXEC);
    if (fd < 0) fd = open(p->lp, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        serial_printf("[PRT] %a: cannot open %a (errno %d)\n", p->label, p->lp, (INT64)errno);
        return FALSE;
    }
    uint8_t buf[1024];
    memset(buf, 0, sizeof buf);
    BOOLEAN ok = ioctl(fd, LPIOC_GET_DEVICE_ID(sizeof buf), buf) == 0;
    close(fd);
    if (!ok) return FALSE;
    size_t len = ((size_t)buf[0] << 8) | buf[1];       /* big-endian length, includes itself */
    if (len < 2 || len > sizeof buf - 1) len = sizeof buf - 1;
    buf[len] = 0;
    serial_printf("[PRT] %a 1284 ID: %a\n", p->label, (const char *)buf + 2);
    return prt_usb_parse_cmdset((const char *)buf + 2, out, cap);
}

BOOLEAN prt_usb_write(const usbprt_t *p, const char *file)
{
    FILE *f = fopen(file, "rb");
    if (!f) return FALSE;
    int fd = open(p->lp, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        serial_printf("[PRT] %a: cannot open %a (errno %d)\n", p->label, p->lp, (INT64)errno);
        fclose(f);
        return FALSE;
    }
    uint8_t chunk[16384];
    size_t r;
    BOOLEAN ok = TRUE;
    while (ok && (r = fread(chunk, 1, sizeof chunk, f)) > 0) {
        const uint8_t *c = chunk;
        while (r) {
            ssize_t w = write(fd, c, r);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { ok = FALSE; break; }
            c += w; r -= (size_t)w;
        }
    }
    fclose(f);
    close(fd);
    return ok;
}
