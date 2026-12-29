/*
 * prt_host.c — the guest printer's pages onto a printer of this computer.
 * docs/device/DESIGN-SERIAL-LPT.md §8.6.
 *
 *   CUPS   libcups is dlopen'ed (it is not linked: the appliance carries no CUPS
 *          unless we put it there).  List = cupsGetDests, print = cupsPrintFile
 *          with the job's PDF — CUPS has the driver.
 *   IPP    a printer on the LAN that speaks IPP Everywhere (driverless — what
 *          every networked printer since ~2015 does).  Found with one mDNS
 *          query for _ipp._tcp (legacy unicast, RFC 6762 §6.7: sent from our own
 *          port, so it needs no daemon and does not fight avahi for 5353).
 *          Printed with Print-Job over plain HTTP: the PDF if the printer lists
 *          application/pdf, else PWG raster — the format IPP Everywhere makes
 *          mandatory.  ipps (TLS) is not spoken.
 *   USB    prt_usb.c — IPP over USB through the same client (another xport),
 *          or the printer class with a document from prt_doc.c.
 */

#include "guest/port/prt_host.h"
#include "guest/port/prt_xport.h"
#include "config/setup_cfg.h"
#include "tools/serial.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ================================================================== */
/* CUPS (dlopen)                                                       */
/* ================================================================== */

typedef struct { char *name, *value; } cups_option_t;
typedef struct { char *name, *instance; int is_default; int num_options; cups_option_t *options; } cups_dest_t;

static struct {
    BOOLEAN tried, ok;
    int (*get_dests)(cups_dest_t **);
    void (*free_dests)(int, cups_dest_t *);
    int (*print_file)(const char *, const char *, const char *, int, cups_option_t *);
    const char *(*last_error)(void);
} g_cups;
static pthread_mutex_t g_cups_mtx = PTHREAD_MUTEX_INITIALIZER;

static BOOLEAN cups_load(void)
{
    pthread_mutex_lock(&g_cups_mtx);
    if (!g_cups.tried) {
        g_cups.tried = TRUE;
        void *h = dlopen("libcups.so.2", RTLD_NOW | RTLD_LOCAL);
        if (h) {
            g_cups.get_dests  = (int (*)(cups_dest_t **))dlsym(h, "cupsGetDests");
            g_cups.free_dests = (void (*)(int, cups_dest_t *))dlsym(h, "cupsFreeDests");
            g_cups.print_file = (int (*)(const char *, const char *, const char *, int, cups_option_t *))
                                dlsym(h, "cupsPrintFile");
            g_cups.last_error = (const char *(*)(void))dlsym(h, "cupsLastErrorString");
            g_cups.ok = g_cups.get_dests && g_cups.free_dests && g_cups.print_file;
        }
    }
    pthread_mutex_unlock(&g_cups_mtx);
    return g_cups.ok;
}

static int cups_list(prt_host_t *out, int max)
{
    if (!cups_load()) return 0;
    cups_dest_t *d = NULL;
    int nd = g_cups.get_dests(&d), n = 0;
    for (int i = 0; i < nd && n < max; i++) {
        if (d[i].instance) continue;
        const char *info = NULL;
        for (int k = 0; k < d[i].num_options; k++)
            if (!strcmp(d[i].options[k].name, "printer-info")) info = d[i].options[k].value;
        snprintf(out[n].id, sizeof out[n].id, "cups:%s", d[i].name);
        snprintf(out[n].label, sizeof out[n].label, "%s (CUPS)", info && *info ? info : d[i].name);
        n++;
    }
    if (d) g_cups.free_dests(nd, d);
    return n;
}

/* ================================================================== */
/* mDNS — one legacy-unicast PTR query for _ipp._tcp.local             */
/* ================================================================== */

#define MDNS_MAX 16
typedef struct {
    char inst[128];             /* "Office Printer._ipp._tcp.local" */
    char target[128];           /* SRV host */
    uint16_t port;
    char rp[64], ty[64];        /* TXT rp= (resource path) · ty= (make and model) */
    uint32_t ip;                /* network order, 0 = unknown */
} mdns_svc_t;

static int dns_name(const uint8_t *m, int len, int off, char *out, int cap)
{
    int o = 0, jumps = 0, end = -1;
    while (off < len) {
        uint8_t l = m[off];
        if (l == 0) { off++; break; }
        if ((l & 0xC0) == 0xC0) {
            if (off + 1 >= len || ++jumps > 16) return -1;
            if (end < 0) end = off + 2;
            off = ((l & 0x3F) << 8) | m[off + 1];
            continue;
        }
        off++;
        if (off + l > len) return -1;
        if (o && o < cap - 1) out[o++] = '.';
        for (int i = 0; i < l && o < cap - 1; i++) out[o++] = (char)m[off + i];
        off += l;
    }
    out[o] = 0;
    return end >= 0 ? end : off;
}

static void put_name(uint8_t *b, int *n, const char *name)
{
    while (*name) {
        const char *dot = strchr(name, '.');
        int l = dot ? (int)(dot - name) : (int)strlen(name);
        b[(*n)++] = (uint8_t)l;
        memcpy(b + *n, name, l); *n += l;
        name += l + (dot ? 1 : 0);
    }
    b[(*n)++] = 0;
}

static int send_query(int s, const char *name, uint16_t type)
{
    uint8_t q[300]; int n = 12;
    memset(q, 0, 12);
    q[5] = 1;                                   /* QDCOUNT */
    put_name(q, &n, name);
    q[n++] = type >> 8; q[n++] = type & 0xFF;
    q[n++] = 0; q[n++] = 1;                     /* IN */
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(5353) };
    to.sin_addr.s_addr = inet_addr("224.0.0.251");
    return (int)sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof to);
}

static mdns_svc_t *svc_get(mdns_svc_t *v, int *nv, const char *inst)
{
    for (int i = 0; i < *nv; i++) if (!strcasecmp(v[i].inst, inst)) return &v[i];
    if (*nv >= MDNS_MAX) return NULL;
    mdns_svc_t *s = &v[(*nv)++];
    memset(s, 0, sizeof *s);
    snprintf(s->inst, sizeof s->inst, "%s", inst);
    return s;
}

typedef struct { char name[128]; uint32_t ip; } mdns_a_t;

static void mdns_parse(const uint8_t *m, int len, mdns_svc_t *v, int *nv, mdns_a_t *a, int *na)
{
    if (len < 12) return;
    int qd = (m[4] << 8) | m[5];
    int rr = ((m[6] << 8) | m[7]) + ((m[8] << 8) | m[9]) + ((m[10] << 8) | m[11]);
    int off = 12;
    char nm[256], rd[256];
    for (int i = 0; i < qd; i++) {
        if ((off = dns_name(m, len, off, nm, sizeof nm)) < 0) return;
        off += 4;
    }
    for (int i = 0; i < rr && off < len; i++) {
        if ((off = dns_name(m, len, off, nm, sizeof nm)) < 0 || off + 10 > len) return;
        uint16_t type = (m[off] << 8) | m[off + 1];
        uint16_t rdlen = (m[off + 8] << 8) | m[off + 9];
        int r = off + 10;
        if (r + rdlen > len) return;
        if (type == 12 && strstr(nm, "_ipp._tcp")) {                 /* PTR */
            if (dns_name(m, len, r, rd, sizeof rd) > 0) svc_get(v, nv, rd);
        } else if (type == 33 && rdlen > 6) {                          /* SRV */
            mdns_svc_t *s = svc_get(v, nv, nm);
            if (s) {
                s->port = (m[r + 4] << 8) | m[r + 5];
                dns_name(m, len, r + 6, s->target, sizeof s->target);
            }
        } else if (type == 16) {                                       /* TXT */
            mdns_svc_t *s = svc_get(v, nv, nm);
            for (int t = r; s && t < r + rdlen;) {
                int l = m[t++];
                if (t + l > r + rdlen) break;
                if (l > 3 && !memcmp(m + t, "rp=", 3))
                    snprintf(s->rp, sizeof s->rp, "%.*s", l - 3, (const char *)m + t + 3);
                if (l > 3 && !memcmp(m + t, "ty=", 3))
                    snprintf(s->ty, sizeof s->ty, "%.*s", l - 3, (const char *)m + t + 3);
                t += l;
            }
        } else if (type == 1 && rdlen == 4 && *na < 32) {              /* A */
            snprintf(a[*na].name, sizeof a[*na].name, "%s", nm);
            memcpy(&a[*na].ip, m + r, 4);
            (*na)++;
        }
        off = r + rdlen;
    }
}

static void mdns_collect(int s, int ms, mdns_svc_t *v, int *nv, mdns_a_t *a, int *na)
{
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
        int left = ms - (int)((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
        if (left <= 0) break;
        struct pollfd p = { .fd = s, .events = POLLIN };
        if (poll(&p, 1, left) <= 0) break;
        uint8_t buf[4096];
        int n = (int)recv(s, buf, sizeof buf, 0);
        if (n > 0) mdns_parse(buf, n, v, nv, a, na);
    }
}

static int ipp_list(prt_host_t *out, int max)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    struct sockaddr_in any = { .sin_family = AF_INET };          /* ephemeral port: legacy unicast */
    bind(s, (struct sockaddr *)&any, sizeof any);
    mdns_svc_t v[MDNS_MAX]; int nv = 0;
    mdns_a_t a[32]; int na = 0;
    send_query(s, "_ipp._tcp.local", 12);
    mdns_collect(s, 700, v, &nv, a, &na);
    /* Responders may leave SRV/TXT/A out of the answer — ask for what is missing. */
    BOOLEAN more = FALSE;
    for (int i = 0; i < nv; i++) {
        if (!v[i].port) { send_query(s, v[i].inst, 33); send_query(s, v[i].inst, 16); more = TRUE; }
    }
    if (more) mdns_collect(s, 400, v, &nv, a, &na);
    more = FALSE;
    for (int i = 0; i < nv; i++) {
        BOOLEAN have = FALSE;
        for (int k = 0; k < na; k++) if (v[i].target[0] && !strcasecmp(a[k].name, v[i].target)) have = TRUE;
        if (v[i].target[0] && !have) { send_query(s, v[i].target, 1); more = TRUE; }
    }
    if (more) mdns_collect(s, 400, v, &nv, a, &na);
    close(s);

    int n = 0;
    for (int i = 0; i < nv && n < max; i++) {
        for (int k = 0; k < na; k++)
            if (v[i].target[0] && !strcasecmp(a[k].name, v[i].target)) v[i].ip = a[k].ip;
        if (!v[i].port || !v[i].ip) continue;
        char ip[16];
        inet_ntop(AF_INET, &v[i].ip, ip, sizeof ip);
        snprintf(out[n].id, sizeof out[n].id, "ipp://%s:%u/%s", ip, v[i].port, v[i].rp[0] ? v[i].rp : "ipp/print");
        char inst[64];
        snprintf(inst, sizeof inst, "%s", v[i].inst);
        char *cut = strstr(inst, "._ipp");
        if (cut) *cut = 0;
        /* The instance name is the printer's own name (what CUPS calls it too); ty= is
         * only the model, the same for every unit of it. */
        snprintf(out[n].label, sizeof out[n].label, "%s (network)", inst);
        n++;
    }
    return n;
}

/* ================================================================== */
/* List · labels                                                       */
/* ================================================================== */

static prt_host_t g_last[16];
static int g_nlast;
static pthread_mutex_t g_last_mtx = PTHREAD_MUTEX_INITIALIZER;

/* An IPP response, walked (ipp_parse): status and what the printer prints. */
typedef struct ipp_caps {
    uint16_t status;
    BOOLEAN pdf, pwg;
    unsigned res[8]; int nres;
    BOOLEAN sgray8;
} ipp_caps_t;
static BOOLEAN ipp_caps(const char *id, ipp_caps_t *c);

/* USB printers we can open (root — the appliance).  A desktop user cannot, and
 * there the printer is CUPS's / ipp-usb's anyway and is listed as that. */
static int usb_list(prt_host_t *out, int max)
{
    const setup_cfg_t *c = setup_cfg_get();
    if (c && !c->usb_printer) return 0;           /* Host USB ▶ Allow Printer Conversion = No */
    usbprt_t v[PRT_USB_MAX];
    int nv = prt_usb_scan(v, PRT_USB_MAX), n = 0;
    for (int i = 0; i < nv && n < max; i++) {
        char node[64];
        snprintf(node, sizeof node, "/dev/bus/usb/%03u/%03u", v[i].bus, v[i].dev);
        BOOLEAN lp_ok  = v[i].lp[0] && access(v[i].lp, W_OK) == 0;
        BOOLEAN ipp_ok = v[i].ipp && access(node, R_OK | W_OK) == 0;
        /* IPP over USB is also how scanners and multi-function devices scan
         * (eSCL) — the class/protocol says «IPP», not «printer».  Ask: a
         * printer answers Get-Printer-Attributes with formats it prints. */
        if (ipp_ok && !lp_ok) {
            ipp_caps_t c;
            if (!ipp_caps(v[i].id, &c) || !(c.pdf || c.pwg)) {
                serial_printf("[PRT] %a: IPP over USB, but not a printer we can drive\n", v[i].label);
                continue;
            }
        }
        if (!lp_ok && !ipp_ok) continue;
        snprintf(out[n].id, sizeof out[n].id, "%s", v[i].id);
        snprintf(out[n].label, sizeof out[n].label, "%s", v[i].label);
        n++;
    }
    return n;
}

int prt_host_list(prt_host_t *out, int max)
{
    int n = usb_list(out, max);
    n += cups_list(out + n, max - n);
    int nc = n;
    n += ipp_list(out + n, max - n);
    /* CUPS makes a queue of its own for a driverless printer it sees (same name):
     * list the printer once, as the CUPS queue. */
    for (int i = nc; i < n;) {
        BOOLEAN dup = FALSE;
        size_t l = strlen(out[i].label) - strlen(" (network)");
        for (int c = 0; c < nc; c++)
            if (!strncmp(out[c].label, out[i].label, l) && !strcmp(out[c].label + l, " (CUPS)")) dup = TRUE;
        if (dup) { memmove(&out[i], &out[i + 1], (size_t)(n - i - 1) * sizeof *out); n--; }
        else i++;
    }
    pthread_mutex_lock(&g_last_mtx);
    g_nlast = n < 16 ? n : 16;
    memcpy(g_last, out, g_nlast * sizeof *out);
    pthread_mutex_unlock(&g_last_mtx);
    return n;
}

BOOLEAN prt_host_id_at(int i, char *out, size_t cap)
{
    BOOLEAN ok = FALSE;
    pthread_mutex_lock(&g_last_mtx);
    if (i >= 0 && i < g_nlast) { snprintf(out, cap, "%s", g_last[i].id); ok = TRUE; }
    pthread_mutex_unlock(&g_last_mtx);
    return ok;
}

void prt_host_label(const char *id, char *out, size_t cap)
{
    pthread_mutex_lock(&g_last_mtx);
    for (int i = 0; i < g_nlast; i++)
        if (!strcmp(g_last[i].id, id)) {
            snprintf(out, cap, "%s", g_last[i].label);
            pthread_mutex_unlock(&g_last_mtx);
            return;
        }
    pthread_mutex_unlock(&g_last_mtx);
    if (!strncmp(id, "cups:", 5)) snprintf(out, cap, "%s (CUPS)", id + 5);
    else if (!strncmp(id, "ipp://", 6)) {
        snprintf(out, cap, "%s", id + 6);
        char *sl = strchr(out, '/');
        if (sl) *sl = 0;
    } else if (!strncmp(id, "usb:", 4)) {
        snprintf(out, cap, "USB %s (USB)", id + 4);
    } else snprintf(out, cap, "%s", id);
}

/* ================================================================== */
/* IPP over HTTP                                                       */
/* ================================================================== */

typedef struct { char host[64]; uint16_t port; char path[128]; } ipp_uri_t;

static BOOLEAN parse_uri(const char *id, ipp_uri_t *u)
{
    if (strncmp(id, "ipp://", 6)) return FALSE;
    const char *h = id + 6, *sl = strchr(h, '/'), *co = strchr(h, ':');
    if (!sl) sl = h + strlen(h);
    if (co && co < sl) {
        snprintf(u->host, sizeof u->host, "%.*s", (int)(co - h), h);
        u->port = (uint16_t)atoi(co + 1);
    } else {
        snprintf(u->host, sizeof u->host, "%.*s", (int)(sl - h), h);
        u->port = 631;
    }
    snprintf(u->path, sizeof u->path, "%s", *sl ? sl : "/ipp/print");
    return u->host[0] != 0;
}

typedef struct { uint8_t *b; size_t n, cap; } buf_t;
static void bput(buf_t *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap : 1024;
        while (c < b->n + n) c *= 2;
        uint8_t *nb = realloc(b->b, c);
        if (!nb) return;
        b->b = nb; b->cap = c;
    }
    memcpy(b->b + b->n, p, n); b->n += n;
}
static void b8(buf_t *b, uint8_t v) { bput(b, &v, 1); }
static void b16(buf_t *b, uint16_t v) { uint8_t x[2] = { v >> 8, v & 0xFF }; bput(b, x, 2); }
static void battr(buf_t *b, uint8_t tag, const char *name, const char *val)
{
    b8(b, tag);
    b16(b, (uint16_t)(name ? strlen(name) : 0)); if (name) bput(b, name, strlen(name));
    b16(b, (uint16_t)strlen(val)); bput(b, val, strlen(val));
}

static void ipp_head(buf_t *b, uint16_t op, const char *uri)
{
    static uint32_t req = 1;
    b8(b, 2); b8(b, 0); b16(b, op);
    uint32_t r = __atomic_add_fetch(&req, 1, __ATOMIC_RELAXED);
    uint8_t x[4] = { r >> 24, r >> 16, r >> 8, r }; bput(b, x, 4);
    b8(b, 0x01);                                        /* operation-attributes */
    battr(b, 0x47, "attributes-charset", "utf-8");
    battr(b, 0x48, "attributes-natural-language", "en");
    battr(b, 0x45, "printer-uri", uri);
    battr(b, 0x42, "requesting-user-name", "OS Adapter");
}

static int tcp_connect(const ipp_uri_t *u)
{
    char port[8]; snprintf(port, sizeof port, "%u", u->port);
    struct addrinfo hint = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *ai = NULL;
    if (getaddrinfo(u->host, port, &hint, &ai) || !ai) return -1;
    int s = -1;
    for (struct addrinfo *p = ai; p; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, 0);
        if (s < 0) continue;
        struct timeval tv = { .tv_sec = 30 };
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(s, p->ai_addr, p->ai_addrlen) == 0) break;
        close(s); s = -1;
    }
    freeaddrinfo(ai);
    return s;
}

static BOOLEAN tcp_send(xport_t *x, const void *p, size_t n)
{
    const uint8_t *c = p;
    while (n) {
        ssize_t w = send(x->fd, c, n, MSG_NOSIGNAL);
        if (w <= 0) return FALSE;
        c += w; n -= (size_t)w;
    }
    return TRUE;
}
static ssize_t tcp_recv(xport_t *x, void *p, size_t cap) { return recv(x->fd, p, cap, 0); }
static void tcp_close(xport_t *x) { close(x->fd); x->fd = -1; }

/* The pipe to printer `id`: TCP for ipp://, the IPP-over-USB interface for usb:. */
static BOOLEAN xport_open(const char *id, xport_t *x)
{
    memset(x, 0, sizeof *x);
    if (!strncmp(id, "usb:", 4)) {
        usbprt_t p;
        if (!prt_usb_find(id, &p)) { serial_printf("[PRT] %a is not plugged in\n", id); return FALSE; }
        return prt_usb_ipp_open(&p, x);
    }
    ipp_uri_t u;
    if (!parse_uri(id, &u)) return FALSE;
    x->fd = tcp_connect(&u);
    if (x->fd < 0) return FALSE;
    x->send = tcp_send; x->recv = tcp_recv; x->close = tcp_close;
    snprintf(x->host_hdr, sizeof x->host_hdr, "%s:%u", u.host, u.port);
    snprintf(x->path, sizeof x->path, "%s", u.path);
    snprintf(x->uri, sizeof x->uri, "%s", id);
    snprintf(x->name, sizeof x->name, "%s", id);
    return TRUE;
}

/* POST an IPP request (+ an optional document file) and return the IPP response
 * body (HTTP chunked or not).  NULL = no answer. */
static uint8_t *ipp_post(xport_t *x, const buf_t *req, const char *file, size_t *rlen)
{
    FILE *f = NULL; long flen = 0;
    if (file) {
        if (!(f = fopen(file, "rb"))) { x->close(x); return NULL; }
        fseek(f, 0, SEEK_END); flen = ftell(f); fseek(f, 0, SEEK_SET);
    }
    char hdr[512];
    int hn = snprintf(hdr, sizeof hdr,
                      "POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/ipp\r\n"
                      "Content-Length: %ld\r\nConnection: close\r\n\r\n",
                      x->path, x->host_hdr, (long)req->n + flen);
    BOOLEAN ok = x->send(x, hdr, (size_t)hn) && x->send(x, req->b, req->n);
    if (ok && f) {
        uint8_t chunk[65536]; size_t r;
        while (ok && (r = fread(chunk, 1, sizeof chunk, f)) > 0) ok = x->send(x, chunk, r);
    }
    if (f) fclose(f);
    buf_t resp = { 0 };
    if (ok) {
        /* Read until the response is complete — by Content-Length or the last
         * chunk — not until the peer closes: printers keep the connection open
         * (HTTP keep-alive) whatever «Connection: close» asked, and waiting for
         * the close cost the whole receive timeout on every job. */
        uint8_t chunk[16384]; ssize_t r;
        while ((r = x->recv(x, chunk, sizeof chunk)) > 0) {
            bput(&resp, chunk, (size_t)r);
            bput(&resp, "", 1); resp.n--;                          /* NUL for strstr */
            char *txt = (char *)resp.b;
            char *he;
            /* past any interim 1xx response */
            for (;;) {
                he = strstr(txt, "\r\n\r\n");
                if (!he) break;
                int code = 0;
                sscanf(txt, "HTTP/%*s %d", &code);
                if (code >= 100 && code < 200) { txt = he + 4; continue; }
                break;
            }
            if (!he) continue;
            size_t body = (size_t)((uint8_t *)he + 4 - resp.b);
            char *cl = strcasestr(txt, "content-length:");
            if (cl && cl < he) {
                if (resp.n >= body + strtoul(cl + 15, NULL, 10)) break;
            } else if (strcasestr(txt, "transfer-encoding: chunked") &&
                       (char *)strcasestr(txt, "transfer-encoding: chunked") < he) {
                if (resp.n >= body + 5 && !memcmp(resp.b + resp.n - 5, "0\r\n\r\n", 5)) break;
            }
        }
    }
    x->close(x);
    if (!resp.n) { free(resp.b); return NULL; }
    bput(&resp, "", 1);                                         /* NUL for the header strstr */
    resp.n--;
    /* Skip interim 1xx responses, then split header / body. */
    uint8_t *p = resp.b, *end = resp.b + resp.n;
    for (;;) {
        uint8_t *he = (uint8_t *)strstr((char *)p, "\r\n\r\n");
        if (!he) { free(resp.b); return NULL; }
        int code = 0;
        sscanf((char *)p, "HTTP/%*s %d", &code);
        if (code >= 100 && code < 200) { p = he + 4; continue; }
        if (code != 200) {
            serial_printf("[PRT] %a answered HTTP %d\n", x->name, (INT64)code);
            free(resp.b); return NULL;
        }
        BOOLEAN chunked = strcasestr((char *)p, "transfer-encoding: chunked") &&
                          (uint8_t *)strcasestr((char *)p, "transfer-encoding: chunked") < he;
        p = he + 4;
        buf_t body = { 0 };
        if (!chunked) bput(&body, p, (size_t)(end - p));
        else {
            while (p < end) {
                unsigned long cl = strtoul((char *)p, NULL, 16);
                uint8_t *ce = (uint8_t *)strstr((char *)p, "\r\n");
                if (!ce || cl == 0) break;
                p = ce + 2;
                if (p + cl > end) cl = (unsigned long)(end - p);
                bput(&body, p, cl);
                p += cl + 2;
            }
        }
        free(resp.b);
        *rlen = body.n;
        return body.b;
    }
}

/* Walk an IPP response: status, and the values of three printer attributes. */


static void ipp_parse(const uint8_t *r, size_t n, ipp_caps_t *c)
{
    memset(c, 0, sizeof *c);
    if (n < 8) { c->status = 0xFFFF; return; }
    c->status = (r[2] << 8) | r[3];
    size_t o = 8;
    char cur[64] = "";
    while (o < n) {
        uint8_t tag = r[o++];
        if (tag == 0x03) break;
        if (tag < 0x10) continue;                          /* a group delimiter */
        if (o + 2 > n) break;
        uint16_t nl = (r[o] << 8) | r[o + 1]; o += 2;
        if (o + nl + 2 > n) break;
        if (nl) snprintf(cur, sizeof cur, "%.*s", nl, (const char *)r + o);
        o += nl;
        uint16_t vl = (r[o] << 8) | r[o + 1]; o += 2;
        if (o + vl > n) break;
        const uint8_t *v = r + o;
        if (!strcmp(cur, "document-format-supported")) {
            if (vl == 15 && !memcmp(v, "application/pdf", 15)) c->pdf = TRUE;
            if (vl == 16 && !memcmp(v, "image/pwg-raster", 16)) c->pwg = TRUE;
        } else if (!strcmp(cur, "pwg-raster-document-resolution-supported") && tag == 0x32 && vl == 9) {
            if (c->nres < 8 && v[8] == 3)
                c->res[c->nres++] = (unsigned)((v[0] << 24) | (v[1] << 16) | (v[2] << 8) | v[3]);
        } else if (!strcmp(cur, "pwg-raster-document-type-supported")) {
            if (vl == 7 && !memcmp(v, "sgray_8", 7)) c->sgray8 = TRUE;
        }
        o += vl;
    }
}

static BOOLEAN ipp_caps(const char *id, ipp_caps_t *c)
{
    xport_t x;
    if (!xport_open(id, &x)) return FALSE;
    buf_t q = { 0 };
    ipp_head(&q, 0x000B, x.uri);                         /* Get-Printer-Attributes */
    battr(&q, 0x44, "requested-attributes", "document-format-supported");
    battr(&q, 0x44, NULL, "pwg-raster-document-resolution-supported");
    battr(&q, 0x44, NULL, "pwg-raster-document-type-supported");
    b8(&q, 0x03);
    size_t rn = 0;
    uint8_t *r = ipp_post(&x, &q, NULL, &rn);
    free(q.b);
    if (!r) return FALSE;
    ipp_parse(r, rn, c);
    free(r);
    return c->status < 0x0100;
}

/* The command set of a 1284 ID holds a token (whole, between commas). */
static BOOLEAN has_tok(const char *set, const char *tok)
{
    size_t l = strlen(tok);
    for (const char *s = set; (s = strstr(s, tok)); s += l)
        if ((s == set || s[-1] == ',') && (s[l] == 0 || s[l] == ',')) return TRUE;
    return FALSE;
}

BOOLEAN prt_host_format(const char *id, prt_fmt_t *fmt, unsigned *dpi, BOOLEAN *pjl)
{
    *fmt = PRT_FMT_PDF; *dpi = 360; *pjl = FALSE;
    if (!strncmp(id, "cups:", 5)) return cups_load();
    if (!strncmp(id, "usb:", 4)) {
        const setup_cfg_t *sc = setup_cfg_get();
        if (sc && !sc->usb_printer) {
            serial_printf("[PRT] %a: Host USB > Allow Printer Conversion is No\n", id);
            return FALSE;
        }
        usbprt_t p;
        if (!prt_usb_find(id, &p)) { serial_printf("[PRT] %a is not plugged in\n", id); return FALSE; }
        if (!p.ipp) {
            /* The printer class: what it speaks is its 1284 command set. */
            char set[256];
            if (!prt_usb_cmdset(&p, set, sizeof set)) {
                serial_printf("[PRT] %a gave no 1284 command set\n", p.label);
                return FALSE;
            }
            *pjl = has_tok(set, "PJL");
            if (has_tok(set, "PWGRASTER") || has_tok(set, "PWG")) { *fmt = PRT_FMT_PWG; *dpi = 300; return TRUE; }
            if (has_tok(set, "PDF"))                              { *fmt = PRT_FMT_PDF; return TRUE; }
            if (has_tok(set, "PCL") || has_tok(set, "PCL5") || has_tok(set, "PCL5E") ||
                has_tok(set, "PCL5C") || has_tok(set, "PCL3"))   { *fmt = PRT_FMT_PCL; *dpi = 300; return TRUE; }
            if (has_tok(set, "POSTSCRIPT") || has_tok(set, "PS") || has_tok(set, "BRSCRIPT3"))
                                                                   { *fmt = PRT_FMT_PS;  *dpi = 300; return TRUE; }
            serial_printf("[PRT] %a speaks none of PWG raster · PDF · PCL · PostScript (CMD:%a) — it needs "
                          "its maker's driver\n", p.label, set);
            return FALSE;
        }
        /* IPP over USB: on, as for a network printer. */
    }
    ipp_caps_t c;
    if (!ipp_caps(id, &c)) { serial_printf("[PRT] %a: no answer to Get-Printer-Attributes\n", id); return FALSE; }
    if (c.pdf) return TRUE;
    if (!c.pwg) { serial_printf("[PRT] %a takes neither PDF nor PWG raster\n", id); return FALSE; }
    *fmt = PRT_FMT_PWG;
    unsigned best = 0;
    for (int i = 0; i < c.nres; i++) {
        unsigned d = c.res[i];
        if (!best || (d >= 300 && (best < 300 || d < best)) || (best < 300 && d > best)) best = d;
    }
    *dpi = best ? best : 300;
    return TRUE;
}

BOOLEAN prt_host_print(const char *id, const char *file, prt_fmt_t fmt, const char *title)
{
    if (!strncmp(id, "cups:", 5)) {
        if (!cups_load()) { serial_printf("[PRT] no libcups — cannot print to %a\n", id); return FALSE; }
        int job = g_cups.print_file(id + 5, file, title, 0, NULL);
        if (job <= 0) {
            serial_printf("[PRT] CUPS refused the job: %a\n", g_cups.last_error ? g_cups.last_error() : "?");
            return FALSE;
        }
        serial_printf("[PRT] sent to CUPS %a as job %u\n", id + 5, (UINT64)job);
        return TRUE;
    }
    if (!strncmp(id, "usb:", 4)) {
        usbprt_t p;
        if (!prt_usb_find(id, &p)) { serial_printf("[PRT] %a is not plugged in\n", id); return FALSE; }
        if (!p.ipp) {
            if (!prt_usb_write(&p, file)) { serial_printf("[PRT] %a: writing to %a failed\n", p.label, p.lp); return FALSE; }
            serial_printf("[PRT] sent to %a over %a\n", p.label, p.lp);
            return TRUE;
        }
    }
    ipp_caps_t c;
    /* busy (0x507) · temporary error (0x505) · service unavailable (0x502): the
     * printer is still on the previous job (a single-job queue answers this way)
     * — ask again, for about a minute. */
    for (int attempt = 0;; attempt++) {
        xport_t x;
        if (!xport_open(id, &x)) { serial_printf("[PRT] %a cannot be reached\n", id); return FALSE; }
        buf_t q = { 0 };
        ipp_head(&q, 0x0002, x.uri);                     /* Print-Job */
        battr(&q, 0x42, "job-name", title);
        battr(&q, 0x49, "document-format", fmt == PRT_FMT_PDF ? "application/pdf" : "image/pwg-raster");
        b8(&q, 0x03);
        size_t rn = 0;
        uint8_t *r = ipp_post(&x, &q, file, &rn);
        free(q.b);
        if (!r) { serial_printf("[PRT] %a: no answer to Print-Job\n", id); return FALSE; }
        ipp_parse(r, rn, &c);
        free(r);
        if ((c.status == 0x0507 || c.status == 0x0505 || c.status == 0x0502) && attempt < 30) {
            sleep(2);
            continue;
        }
        break;
    }
    if (c.status >= 0x0100) {
        serial_printf("[PRT] %a refused the job (IPP status 0x%x)\n", id, (UINT64)c.status);
        return FALSE;
    }
    serial_printf("[PRT] sent to %a (%a)\n", id, fmt == PRT_FMT_PDF ? "PDF" : "PWG raster");
    return TRUE;
}
