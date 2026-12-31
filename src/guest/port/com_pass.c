/*
 * com_pass.c — a guest COM port wired to a serial port of this computer.
 * docs/device/DESIGN-SERIAL-LPT.md §9.
 *
 * One worker thread per plugged port does all the host I/O; the UART (vCPU) side only
 * queues, so a slow host port never stops the guest.  Everything shared is under com.c's lock.
 *
 * Guest -> wire: one ordered queue of bytes and line changes (LCR/baud, DTR/RTS), so a change
 * the guest makes after a byte reaches the wire after it.  The UART model sends a byte the moment
 * it is written; here the guest is held to the wire's pace instead by THRE staying down while
 * about 4 ms of bytes (never under one 16-byte FIFO) are on their way — no more, so that a guest
 * that stops sending when CTS drops really stops.
 *
 * Wire -> guest: a ring in front of the 16-byte FIFO.  Host ports hand over bytes in batches (USB:
 * every few ms), which the bare FIFO would overrun though the wire never went faster than the guest
 * reads.  The next byte goes in as soon as the guest makes room.  Clearing the receive FIFO
 * empties the ring too — those bytes had already arrived.
 */

#include "guest/port/com_pass.h"
#include "guest/port/com.h"
#include "guest/quiesce.h"
#include "guest/usb/usb_auto.h"
#include "ui/ui_toast.h"
#include "tools/serial.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define Q_SIZE   2048u      /* powers of two */
#define RX_SIZE 16384u

enum { OP_BYTE = 0, OP_LINE, OP_MCTRL };
typedef struct { UINT8 op, val; UINT32 baud; } cop_t;

typedef struct {
    int         port;
    char        id[HCOM_ID_LEN];
    com_port_t *com;
    hcom_t     *h;
    pthread_t   th;
    volatile int stop;

    /* com_lock */
    BOOLEAN open;
    BOOLEAN sleeping;       /* the worker is in a long wait: wake it */
    BOOLEAN held;           /* the guest was refused THRE */
    cop_t   q[Q_SIZE];
    UINT32  qh, qt, qbytes; /* qbytes = OP_BYTE entries in q */
    UINT32  hostq;          /* bytes given to the host, not on the wire yet */
    UINT32  limit;
    UINT16  rx[RX_SIZE];
    UINT32  rh, rt;
    UINT64  rx_lost, tx_lost;
} pass_t;

static pass_t *g_pass[COM_PORT_MAX];

static UINT64 now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (UINT64)ts.tv_sec * 1000000u + (UINT64)ts.tv_nsec / 1000u;
}

/* ---- §com-auto — who has which port of this computer ---- */

static pthread_mutex_t g_use_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct { BOOLEAN on, is_auto; char id[HCOM_ID_LEN], node[64], path[32]; } g_use[COM_PORT_MAX];     /* node = the one it has or is opening */
static char g_say[4][120];
static int  g_nsay;

static BOOLEAN autos_work(void)
{
#ifdef _WIN32
    return FALSE;
#else
    return getenv("OSA_REMOTE") == NULL && getenv("KVM_HOST_DISKS") == NULL;      /* a harness: not the developer's adapters */
#endif
}

static void say(const char *msg)
{
    serial_printf("[com-auto] %a\n", msg);
    pthread_mutex_lock(&g_use_mtx);
    if (g_nsay < 4) snprintf(g_say[g_nsay++], sizeof g_say[0], "%s", msg);
    pthread_mutex_unlock(&g_use_mtx);
}
void com_pass_ui_tick(void)
{
    char m[120] = "";
    if (!__atomic_load_n(&g_nsay, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g_use_mtx);
    if (g_nsay) { memcpy(m, g_say[g_nsay - 1], sizeof m); g_nsay = 0; }         /* one toast at a time: the last word */
    pthread_mutex_unlock(&g_use_mtx);
    if (m[0]) ui_toast_show(m);
}

static BOOLEAN any_auto(BOOLEAN free_only)
{
    BOOLEAN r = FALSE;
    if (!autos_work()) return FALSE;
    pthread_mutex_lock(&g_use_mtx);
    for (int i = 0; i < COM_PORT_MAX; i++) r |= g_use[i].on && g_use[i].is_auto && !(free_only && g_use[i].node[0]);
    pthread_mutex_unlock(&g_use_mtx);
    return r;
}
BOOLEAN com_pass_has_auto(void)  { return any_auto(FALSE); }
BOOLEAN com_pass_auto_free(void) { return any_auto(TRUE); }

int com_pass_paths(char (*path)[USBDEV_ID_LEN])
{
    int n = 0;
    pthread_mutex_lock(&g_use_mtx);
    for (int i = 0; i < COM_PORT_MAX; i++) if (g_use[i].on && g_use[i].path[0]) snprintf(path[n++], USBDEV_ID_LEN, "%s", g_use[i].path);
    pthread_mutex_unlock(&g_use_mtx);
    return n;
}

int com_pass_of(const char *path, BOOLEAN *named)
{
    int at = -1;
    pthread_mutex_lock(&g_use_mtx);
    for (int i = 0; path[0] && i < COM_PORT_MAX && at < 0; i++)
        if (g_use[i].on && !strcmp(g_use[i].path, path)) { at = i; if (named) *named = !g_use[i].is_auto; }
    pthread_mutex_unlock(&g_use_mtx);
    return at;
}

/* Port `port` takes l[k] (k ≥ 0), or for an (auto) one the adapter it may have: the one it had before, else the first.
 * -1 = none.  use_drop gives it back. */
static int use_take(int port, const hcom_info_t *l, int n, int k, const char *last)
{
    BOOLEAN may[32] = { FALSE };
    const BOOLEAN pick = k < 0;
    if (pick && !autos_work()) return -1;
    for (int i = 0; pick && i < n && i < 32; i++) may[i] = l[i].adapter && usb_auto_com_may(l[i].path);
    pthread_mutex_lock(&g_use_mtx);
    for (int i = 0; pick && i < n && i < 32; i++) {
        for (int j = 0; j < COM_PORT_MAX && may[i]; j++)
            if (j != port && g_use[j].on && (!strcmp(g_use[j].node, l[i].node) || (!g_use[j].is_auto && com_pass_find(g_use[j].id, l, n) == i))) may[i] = FALSE;
        if (may[i] && (k < 0 || !strcmp(l[i].id, last))) k = i;
    }
    if (k >= 0) {
        memcpy(g_use[port].node, l[k].node, sizeof g_use[port].node);
        memcpy(g_use[port].path, l[k].path, sizeof g_use[port].path);
    }
    pthread_mutex_unlock(&g_use_mtx);
    return k;
}
static void use_drop(int port)
{
    pthread_mutex_lock(&g_use_mtx);
    g_use[port].node[0] = g_use[port].path[0] = 0;
    pthread_mutex_unlock(&g_use_mtx);
}

/* ---- UART side (com_lock held) ---- */

static void kick(pass_t *c) { if (c->sleeping) { c->sleeping = FALSE; hcom_wake(c->h); } }

static void q_put(pass_t *c, UINT8 op, UINT8 val, UINT32 baud)
{
    if (!c->open) return;                       /* a wire that ends in air */
    if (c->qh - c->qt >= Q_SIZE) { if (op == OP_BYTE) c->tx_lost++; return; }    /* only a guest that ignores THRE */
    c->q[c->qh++ % Q_SIZE] = (cop_t){ op, val, baud };
    if (op == OP_BYTE) c->qbytes++;
    kick(c);
}

static void pump_rx(pass_t *c)
{
    while (c->rt != c->rh && com_rx_room(c->com)) {
        UINT16 u = c->rx[c->rt++ % RX_SIZE];
        com_rx_push_err(c->com, (UINT8)u, (UINT8)(u >> 8));
    }
}

static void p_tx(com_port_t *p, void *priv, UINT8 b)      { (void)p; q_put(priv, OP_BYTE, b, 0); }
static void p_line(com_port_t *p, void *priv, UINT8 lcr, UINT32 baud)
{
    (void)p;
    if (!(lcr & 0x80)) q_put(priv, OP_LINE, lcr, baud);   /* DLAB up = the divisor is half written */
}
static void p_mctrl(com_port_t *p, void *priv, UINT8 old, UINT8 mcr)
{
    (void)p;
    pass_t *c = priv;
    /* Loopback takes the pins off the outputs: the wire sees both lines drop. */
    UINT8 was = (old & COM_MCR_LOOPBACK) ? 0 : (old & 3), is = (mcr & COM_MCR_LOOPBACK) ? 0 : (mcr & 3);
    if (mcr & COM_MCR_LOOPBACK) c->rt = c->rh;            /* what arrives meanwhile is not received */
    if (was != is) q_put(c, OP_MCTRL, is, 0);
}
static void p_space(com_port_t *p, void *priv)            { (void)p; pump_rx(priv); }
static void p_flush(com_port_t *p, void *priv)            { (void)p; pass_t *c = priv; c->rt = c->rh; }
static com_tx_t p_txstate(com_port_t *p, void *priv)
{
    (void)p;
    pass_t *c = priv;
    if (!c->open) return COM_TX_EMPTY;
    UINT32 n = c->qbytes + c->hostq;
    if (n >= c->limit) { c->held = TRUE; return COM_TX_FULL; }
    if (n || c->qh != c->qt) { c->held = TRUE; return COM_TX_ROOM; }
    return COM_TX_EMPTY;
}

static const com_dev_ops_t pass_ops = {
    .tx_byte = p_tx, .mctrl_changed = p_mctrl, .line_changed = p_line,
    .rx_space = p_space, .rx_flush = p_flush, .tx_state = p_txstate,
};

/* ---- worker ---- */

static void set_msr(pass_t *c, int msr)
{
    com_set_line(c->com, COM_LINE_CTS, !!(msr & 0x10));
    com_set_line(c->com, COM_LINE_DSR, !!(msr & 0x20));
    com_set_line(c->com, COM_LINE_RI,  !!(msr & 0x40));
    com_set_line(c->com, COM_LINE_DCD, !!(msr & 0x80));
}

static UINT32 char_us(UINT8 lcr, UINT32 baud)
{
    UINT32 bits = 1 + 5 + (lcr & 3) + ((lcr >> 3) & 1) + 1 + ((lcr >> 2) & 1);
    UINT32 us = baud ? bits * 1000000u / baud : 0;
    return us ? us : 1;
}

static void *pass_main(void *arg)
{
    pass_t *c = arg;
    char last_why[160] = "";
    UINT32 cus = 1000;          /* one character on the wire */
    UINT8  buf[256];
    int    n = 0, off = 0;      /* bytes popped, waiting for the host to take them */
    int    msr = -2;
    UINT64 t_msr = 0, t_may = 0;
    const BOOLEAN is_auto = !strcmp(c->id, COM_PASS_AUTO);
    char last[HCOM_ID_LEN] = "", name[HCOM_LABEL_LEN] = "", path[32] = "", msg[120];

    while (!c->stop) {
        if (!c->open) {
            hcom_info_t l[32];
            char why[160] = "not connected to this computer";
            int k;
            if (!strncmp(c->id, "/dev/", 5)) {          /* a tty by path (ini only): not in the list */
                memset(&l[0], 0, sizeof l[0]);
                snprintf(l[0].node, sizeof l[0].node, "%.63s", c->id);
                snprintf(l[0].label, sizeof l[0].label, "%.63s", c->id);
                k = 0;
            } else {
                const int nl = hcom_list(l, 32);
                k = is_auto ? use_take(c->port, l, nl, -1, last) : com_pass_find(c->id, l, nl);
                if (!is_auto && k >= 0) use_take(c->port, l, nl, k, "");
            }
            if (is_auto && k < 0) { hcom_wait(c->h, 1000000, FALSE); continue; }      /* none here: nothing to say */
            if (k < 0 || !hcom_open(c->h, &l[k], why, sizeof why)) {
                use_drop(c->port);
                if (strcmp(why, last_why)) {            /* once per reason, not once a second */
                    serial_printf("[COM%u] host port %a: %a — the guest's port is unconnected until it is there\n",
                                  (UINT64)(c->port + 1), c->id, why);
                    snprintf(last_why, sizeof last_why, "%s", why);
                }
                if (!c->stop) hcom_wait(c->h, 1000000, FALSE);
                continue;
            }
            last_why[0] = 0;
            serial_printf("[COM%u] connected to %a (%a)\n", (UINT64)(c->port + 1), l[k].label, l[k].node);
            if (is_auto) {
                snprintf(last, sizeof last, "%s", l[k].id);
                snprintf(name, sizeof name, "%s", l[k].label);
                snprintf(path, sizeof path, "%s", l[k].path);
                char *sfx = strstr(name, " (tty");
                if (sfx) *sfx = 0;
                snprintf(msg, sizeof msg, "%s -> guest, COM%d", name, c->port + 1);
                if (!usb_auto_said_in_front(name)) say(msg);
            }
            UINT8 lcr, mcr; UINT32 baud;
            com_lock();
            c->qh = c->qt = c->qbytes = c->hostq = 0;
            c->rh = c->rt = 0;
            com_get_setup(c->com, &lcr, &baud, &mcr);
            c->open = TRUE;
            q_put(c, OP_LINE, lcr & 0x7F, baud ? baud : 9600);
            q_put(c, OP_MCTRL, (mcr & COM_MCR_LOOPBACK) ? 0 : (mcr & 3), 0);
            com_unlock();
            n = off = 0; msr = -2; t_msr = 0;
        }

        /* guest -> wire */
        BOOLEAN gone = FALSE, back = FALSE;
        if (is_auto && now_us() - t_may > 500000u) {        /* hidden from this machine, or named on a USB port, meanwhile */
            t_may = now_us();
            if (com_pass_of(path, NULL) == c->port && !usb_auto_com_may(path)) gone = back = TRUE;
        }
        int outq = hcom_outq(c->h);
        cop_t lop; BOOLEAN have = FALSE;
        com_lock();
        if (off == n) {
            n = off = 0;
            while (c->qt != c->qh && n < (int)sizeof buf && (UINT32)(outq + n) < c->limit) {
                cop_t *o = &c->q[c->qt % Q_SIZE];
                if (o->op != OP_BYTE) {
                    if (!n && !outq) { lop = *o; have = TRUE; c->qt++; }     /* after the bytes before it */
                    break;
                }
                buf[n++] = o->val; c->qt++; c->qbytes--;
            }
        }
        c->hostq = (UINT32)(outq + n - off);
        com_unlock();
        if (have) {
            if (lop.op == OP_LINE) {
                hcom_set_line(c->h, lop.val, lop.baud);
                if (lop.baud) {
                    cus = char_us(lop.val, lop.baud);
                    UINT32 lim = 4000u / cus;
                    com_lock(); c->limit = lim < 16 ? 16 : lim > 512 ? 512 : lim; com_unlock();
                }
            } else hcom_set_mctrl(c->h, !!(lop.val & 1), !!(lop.val & 2));
            t_msr = 0;
        }
        if (off < n) {
            int w = hcom_write(c->h, buf + off, n - off);
            if (w < 0) gone = TRUE; else off += w;
        }

        /* wire -> guest, and what the UART shows of both */
        UINT16 rb[512];
        int r = gone ? -1 : hcom_read(c->h, rb, 512);
        if (r < 0) gone = TRUE;
        outq = gone ? 0 : hcom_outq(c->h);
        UINT64 t = now_us();
        com_lock();
        BOOLEAN busy = off < n || outq || c->qh != c->qt;
        com_unlock();
        int m = msr;
        if (!gone && t - t_msr >= (busy ? 5000u : 20000u)) {
            t_msr = t;
            m = hcom_get_msr(c->h);
            if (m < 0) m = 0x10 | 0x20 | 0x80;          /* no such lines: a cable with them tied up */
        }
        guest_dev_enter();
        com_lock();
        for (int i = 0; i < r; i++) {
            if (c->rh - c->rt >= RX_SIZE) { c->rt++; c->rx_lost++; }     /* nobody reads: the newest stay */
            c->rx[c->rh++ % RX_SIZE] = rb[i];
        }
        if (gone) {
            c->open = FALSE; c->hostq = 0; c->qt = c->qh; c->qbytes = 0;
            m = 0;
        }
        if (m != msr) { set_msr(c, m); msr = m; }
        pump_rx(c);
        c->hostq = gone ? 0 : (UINT32)(outq + n - off);
        if (c->held && (c->hostq + c->qbytes < c->limit)) {
            c->held = FALSE;
            com_tx_ready(c->com);                       /* asks tx_state again, which re-arms `held` */
        }
        busy = c->open && (off < n || c->hostq || c->qh != c->qt);
        c->sleeping = !busy && !gone;
        com_unlock();
        guest_dev_leave();

        if (gone) {
            hcom_close(c->h);
            use_drop(c->port);
            if (is_auto && !back) { snprintf(msg, sizeof msg, "%s unplugged (COM%d)", name, c->port + 1); say(msg); }
            serial_printf("[COM%u] the host port is gone — unconnected until it is back\n", (UINT64)(c->port + 1));
            snprintf(last_why, sizeof last_why, "not connected to this computer");
            continue;
        }
        if (busy) {
            UINT32 us = (c->hostq ? c->hostq : 1) * cus / 2;
            hcom_wait(c->h, us < 100 ? 100 : us > 2000 ? 2000 : us, TRUE);
        } else
            hcom_wait(c->h, 20000, TRUE);
        com_lock(); c->sleeping = FALSE; com_unlock();
    }
    /* Unplugged or quitting: what the guest already sent still goes out — for a moment. */
    if (c->open) {
        UINT64 end = now_us() + 200000;
        while (now_us() < end) {
            com_lock();
            while (off == n && c->qt != c->qh) {
                cop_t o = c->q[c->qt++ % Q_SIZE];
                if (o.op == OP_BYTE) { buf[0] = o.val; off = 0; n = 1; }
            }
            com_unlock();
            if (off < n) { int w = hcom_write(c->h, buf + off, n - off); if (w < 0) break; off += w; }
            else if (!hcom_outq(c->h)) break;
            if (off < n || c->qt == c->qh) hcom_wait(c->h, 1000, FALSE);
        }
        hcom_close(c->h);
    }
    use_drop(c->port);
    return NULL;
}

/* ---- plug / unplug (machine_port_devices_sync) ---- */

BOOLEAN com_pass_plug(int port, const char *id)
{
    if (port < 0 || port >= COM_PORT_MAX) return FALSE;
    if (g_pass[port] && !strcmp(g_pass[port]->id, id)) return TRUE;
    com_pass_unplug(port);
    if (!id[0] || !com_port_get(port)) return FALSE;
    for (int i = 0; i < COM_PORT_MAX; i++)
        if (g_pass[i] && strcmp(id, COM_PASS_AUTO) && !strcmp(g_pass[i]->id, id)) {
            serial_printf("[COM%u] ★host port %a is already COM%u's — not connected\n",
                          (UINT64)(port + 1), id, (UINT64)(i + 1));
            return FALSE;
        }
    pass_t *c = calloc(1, sizeof *c);
    if (!c) return FALSE;
    c->port = port;
    snprintf(c->id, sizeof c->id, "%s", id);
    c->com = com_port_get(port);
    c->limit = 16;
    c->h = hcom_new();
    if (!c->h || !com_attach(port, &pass_ops, c)) { if (c->h) hcom_free(c->h); free(c); return FALSE; }
    pthread_mutex_lock(&g_use_mtx);
    memset(&g_use[port], 0, sizeof g_use[port]);
    g_use[port].on = TRUE;
    g_use[port].is_auto = !strcmp(id, COM_PASS_AUTO);
    snprintf(g_use[port].id, sizeof g_use[port].id, "%s", id);
    pthread_mutex_unlock(&g_use_mtx);
    if (pthread_create(&c->th, NULL, pass_main, c) != 0) {
        serial_printf("[COM%u] ★no thread for the host port\n", (UINT64)(port + 1));
        com_detach(port); hcom_free(c->h); free(c);
        g_use[port].on = FALSE;
        return FALSE;
    }
    g_pass[port] = c;
    return TRUE;
}

void com_pass_unplug(int port)
{
    if (port < 0 || port >= COM_PORT_MAX || !g_pass[port]) return;
    pass_t *c = g_pass[port];
    g_pass[port] = NULL;
    com_detach(port);                       /* first: no callback touches c from here on */
    c->stop = 1;
    hcom_wake(c->h);
    pthread_join(c->th, NULL);
    pthread_mutex_lock(&g_use_mtx);
    g_use[port].on = FALSE;
    pthread_mutex_unlock(&g_use_mtx);
    if (c->rx_lost || c->tx_lost)
        serial_printf("[COM%u] host port: %lu received bytes nobody read in time, %lu sent past a full port\n",
                      (UINT64)(port + 1), c->rx_lost, c->tx_lost);
    hcom_free(c->h);
    free(c);
}

/* ---- names ---- */

/* usb:<vid>:<pid>:<serial>:<iface> → the parts around the serial number; it may itself hold ':'. */
static BOOLEAN usb_parts(const char *id, char *key, size_t kcap, char *ser, size_t scap)
{
    if (strncmp(id, "usb:", 4) || strlen(id) < 14) return FALSE;
    const char *s = id + 14, *e = strrchr(id, ':');        /* "usb:vvvv:pppp:" */
    if (e < s) return FALSE;
    snprintf(key, kcap, "%.13s%s", id, e);
    snprintf(ser, scap, "%.*s", (int)(e - s), s);
    return TRUE;
}

int com_pass_find(const char *id, const hcom_info_t *l, int n)
{
    for (int i = 0; i < n; i++) if (!strcmp(l[i].id, id)) return i;
    char k1[64], s1[HCOM_ID_LEN], k2[64], s2[HCOM_ID_LEN];
    int hit = -1;
    if (usb_parts(id, k1, sizeof k1, s1, sizeof s1))
        for (int i = 0; i < n; i++)
            if (usb_parts(l[i].id, k2, sizeof k2, s2, sizeof s2) && !strcmp(k1, k2) && (!s1[0] || !s2[0])) {
                if (hit >= 0) return -1;                   /* two could be meant */
                hit = i;
            }
    return hit;
}

void com_pass_label(const char *id, char *out, size_t cap)
{
    hcom_info_t l[32];
    int k = com_pass_find(id, l, hcom_list(l, 32));
    if (k >= 0)                         snprintf(out, cap, "%s", l[k].label);
    else if (!strncmp(id, "com:", 4))   snprintf(out, cap, "COM%s", id + 4);
    else if (!strncmp(id, "usb:", 4))   snprintf(out, cap, "USB %.9s", id + 4);
    else                                snprintf(out, cap, "%s", id);
}
