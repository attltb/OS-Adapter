/*
 * A real USB device of this computer on a guest port — §usb-pass (docs/device/DESIGN-P4-CLASS.md §3 U9).
 *
 * The guest's own driver talks to the device: every transfer it asks for is made on the real one through usbfs
 * (/dev/bus/usb).  The controllers here are synchronous — a packet is answered on the spot — so a packet the device has
 * not answered yet gets NAK, which is what a slow device says, and the guest's controller tries again a frame later.
 *
 * ── Packets and transfers ────────────────────────────────────────────────────────────────────────────────────────────
 * A round trip per packet would be 64 bytes per frame.  The controller therefore says how much the guest's transfer still
 * asks for (usb_packet_t.want), and one URB does it all: IN — asked for whole, handed out packet by packet; OUT — the
 * packets are taken one by one and sent with the last one, whose answer is the device's.  An IN is never larger than what
 * the guest asked for: a device that has nothing more to say would leave it hanging with the data already here.
 * A guest that gives up a transfer shows as a different packet at the same endpoint: the URB is cancelled, and what the
 * device had already sent is kept for the next one, as the device itself would have.
 *
 * ── Speed ────────────────────────────────────────────────────────────────────────────────────────────────────────────
 * The board's ports are USB 1.1 and the card's go to high speed, while the device runs at the best this computer has.
 * The descriptors the guest reads are the device's, with the sizes and intervals of the speed the guest sees (cfg_for).
 *
 * ── Threads ──────────────────────────────────────────────────────────────────────────────────────────────────────────
 * One per port, made before the guest runs (a clone from the vCPU inside the ring-0 VM is not possible — §usb-live); it
 * does everything that can take time: open · claim · reset · configuration · URBs.  The vCPU only touches the port's
 * state under its lock.
 *
 * ── Streams (sound · video — §usb-iso) ───────────────────────────────────────────────────────────────────────────────
 * An isochronous packet cannot wait: the guest's controller asks once per (micro)frame and takes what there is.  The
 * device is kept busy with several URBs and a ring lies between (iso_t).  The two sides run on different clocks and
 * their work comes in lumps, so for PCM the ring is held at a few milliseconds by making a packet one sample longer or
 * shorter now and then — what an asynchronous device does anyway; nothing is lost or repeated.  Video sends empty
 * packets when it has nothing to say: those are left out, and the ring empties by itself.
 * A high-speed stream needs a port of the USB 2.0 card (usbdev_refuse).
 */
#include "guest/usb/usb_host.h"

#include "config/setup_cfg.h"
#include "guest/sound/audio.h"   /* audio_output_switch */
#include "guest/usb/usb_core.h"
#include "guest/usb/usb_ports.h"
#include "host/audio.h"
#include "host/usbdev.h"
#include "tools/debug/debug_printf.h"
#include "tools/serial.h"
#include "ui/ui_toast.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#ifndef _WIN32
#include <sys/socket.h>
#include <linux/netlink.h>
#endif
#include <time.h>
#include <unistd.h>
#include <linux/usbdevice_fs.h>        /* Windows: host/win/usbfs_win.c */
#ifdef _WIN32
#include "host/win/usb_win.h"
#endif

#define PORTS      SETUP_USB_PORTS
#define XBUF       16384                 /* one transfer (usbfs takes more; a guest's own are 4-20 KB) */
#define CTL_MAX    4096                  /* usbfs: a control transfer */
#define FOLLOW_MS  5000

enum { X_IDLE, X_FILL, X_QUEUED, X_FLYING, X_DONE };
typedef struct {
    UINT8   st, type;                    /* type = USBDEVFS_URB_TYPE_* */
    BOOLEAN cancel, cancelled, zlp;      /* zlp = the device ended the transfer here and the last packet was a full one */
    UINT8   ep;                          /* with 0x80 for IN */
    UINT32  tag, want, len, pos;
    int     status;                      /* USB_RET_* */
    UINT8  *buf;                         /* control: the 8 setup bytes first */
    struct usbdevfs_urb urb;
} xf_t;

/* type 0 = no such endpoint · its interface · the device's packet size · the guest's */
typedef struct { UINT8 type, ifn; UINT16 mps, gmps; } epi_t;

/* A stream: ring + URBs of one isochronous endpoint.  `lens` = how the bytes came in packets; for PCM only a guide. */
#define ISO_URBS   5
#define ISO_MS     4                     /* one URB */
#define ISO_LENS   1024
typedef struct { BOOLEAN flying; UINT32 bytes; struct iso *s; UINT8 *buf; struct usbdevfs_urb *u; } isou_t;
typedef struct iso {
    BOOLEAN conf, on, drop, bad;         /* bad = the device refused the stream (until the next SET_INTERFACE) */
    BOOLEAN fb;                          /* feedback of an asynchronous output: only the newest value counts */
    UINT8   ep, frame, ppms;             /* frame = bytes of one PCM sample of all channels, 0 = not PCM · packets per ms */
    UINT32  mps, npkt;                   /* bytes per packet · packets per URB */
    UINT8  *ring;
    UINT32  size, r, w;                  /* bytes, free-running (size = 2^n) */
    UINT16  lens[ISO_LENS];
    UINT32  lr, lw, last, avg8;          /* avg8 = mean packet × 256 */
    BOOLEAN primed;
    UINT32  target, low, cnt;            /* ms to gather before the first packet · the lowest level of the window */
    int     adj;
    UINT32  fly;                         /* OUT: bytes on the way to the device */
    UINT32  polls, seen, unders, overs, errs;
    long long seen_ms, under_ms;
    isou_t  u[ISO_URBS];
} iso_t;

enum { C_IDLE, C_OUT, C_WAIT, C_IN };                       /* the guest's side of a control transfer */
enum { OP_NONE, OP_URB, OP_CONFIG, OP_ALT, OP_CLEAR };      /* … and what it takes on the device's */

typedef struct {
    usb_device_t d;                      /* MUST be first */
    int      port;
    pthread_mutex_t mtx;
    int      ev;
    BOOLEAN  has;                        /* the machine has this port */

    char     want[USBDEV_ID_LEN];
    BOOLEAN  look;                       /* the devices changed: look for it (again) */
    BOOLEAN  ready, on_port;
    BOOLEAN  do_reset, used;             /* used = configured since the last real reset */
    BOOLEAN  gone;
    char     told[USBDEV_ID_LEN + 96];   /* the reason last shown */

    /* the device (the worker's; the vCPU reads them while ready) */
    int      fd;
    usbdev_info_t inf;
    int      cfg;                        /* the real configuration */
    UINT32   claimed;
    UINT8    alt[32];
    UINT8    desc[8192], scratch[4096];
    int      ndesc;
    long long left_ms;                   /* when it went away — the same maker's device at the same place soon after is it
                                          * again: scanners and dongles come back as another product once the driver has
                                          * sent them their firmware */

    /* the guest's view */
    UINT8    gcfg, galt[32], new_addr;
    UINT8    setup[8];
    UINT8    cst;
    BOOLEAN  c_done;                     /* C_WAIT: the answer is in ctl */
    int      c_status;
    UINT32   c_len, c_pos;
    UINT8    c_buf[CTL_MAX];
    UINT8    op;                         /* for the worker, once ctl is free */
    xf_t     ctl;
    epi_t    ei[2][16];                  /* [0] OUT · [1] IN */
    xf_t     x[2][16];
    iso_t   *iso[2][16];                 /* made by the worker, kept */
    BOOLEAN  sound;                      /* it was a sound card of this computer */
    BOOLEAN  other;                      /* another program has it open like us (claim_ifs) */
} uh_t;

static uh_t            g_h[PORTS];
static BOOLEAN         g_on, g_quit;
static char            g_taken[PORTS][32];                  /* which device (sysfs path) each port holds */
static pthread_mutex_t g_take = PTHREAD_MUTEX_INITIALIZER;

static void wake(uh_t *h) { uint64_t one = 1; if (write(h->ev, &one, sizeof one) < 0) { /* already awake */ } }
static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ll + t.tv_nsec / 1000000; }

/* ================================================================== */
/* Descriptors as the guest sees them                                   */
/* ================================================================== */

/* Packet size and interval of an endpoint at the guest's speed.  (USB 2.0 §5.5-5.8 · Table 9-13) */
static void ep_for(const uh_t *h, BOOLEAN hs, UINT8 *e)
{
    const int type = e[3] & 3, real_hs = h->inf.mbit >= 480;
    int mps = (e[4] | e[5] << 8) & 0x7FF;
    if (hs) {
        if (type == 2) mps = 512;
        else if (h->inf.mbit > 480 && mps > 1024) mps = 1024;
        if (type != 2 && h->inf.mbit == 480) mps = e[4] | e[5] << 8;      /* with the packets-per-microframe bits */
    } else if (real_hs) {
        if (type == 2 && mps > 64) mps = 64;
        if (type == 3 && mps > 64) mps = 64;
        if (type == 1 && mps > 1023) mps = 1023;
        if (type == 3) {                                                  /* 2^(n-1) microframes → ms */
            const int n = e[6] < 1 ? 1 : e[6] > 16 ? 16 : e[6];
            const int ms = (1 << (n - 1)) / 8;
            e[6] = (UINT8)(ms < 1 ? 1 : ms > 255 ? 255 : ms);
        } else if (type == 2)
            e[6] = 0;
    }
    e[4] = (UINT8)mps; e[5] = (UINT8)(mps >> 8);
}

/* Configuration `idx` (or, idx < 0, the one numbered `value`) at the guest's speed.  Returns its length, 0 = none. */
static int cfg_for(const uh_t *h, int idx, int value, BOOLEAN hs, UINT8 *out, int cap)
{
    int o = 18, k = 0;
    while (o + 9 <= h->ndesc && h->desc[o + 1] == 2) {
        const UINT8 *c = h->desc + o;
        int total = c[2] | c[3] << 8;
        if (total < 9 || o + total > h->ndesc) total = h->ndesc - o;
        if (idx >= 0 ? k == idx : c[5] == value) {
            int n = 0;
            for (int i = 0; i + 2 <= total && c[i] >= 2 && i + c[i] <= total; i += c[i]) {
                if (c[i + 1] == 0x30 || c[i + 1] == 0x31) continue;       /* SuperSpeed companions */
                if (n + c[i] > cap) break;
                memcpy(out + n, c + i, c[i]);
                if (c[i + 1] == 5 && c[i] >= 7) ep_for(h, hs, out + n);
                n += c[i];
            }
            out[2] = (UINT8)n; out[3] = (UINT8)(n >> 8);
            return n;
        }
        o += total; k++;
    }
    return 0;
}

/* ================================================================== */
/* Streams — the ring (both sides · under the port's lock)              */
/* ================================================================== */

/* PCM: held by its lowest level per window of 128 packets.  IN = the ring when the guest takes a packet; OUT = ring + what
 * is on the way when an URB is made.  One sample every 16 packets ≈ 0.1 % — more than two crystals differ. */
#define ISO_LOW_IN    3
#define ISO_LOW_OUT   10

static UINT32 iso_ms(const iso_t *s, UINT32 ms) { return (UINT32)((UINT64)s->avg8 * s->ppms * ms >> 8); }

static void iso_start(iso_t *s)
{
    s->r = s->w = s->lr = s->lw = s->last = s->avg8 = 0;
    s->primed = FALSE; s->adj = 0; s->target = (s->ep & 0x80) ? 8 : 12;
    s->unders = s->overs = s->errs = 0; s->under_ms = 0;
    s->seen = s->polls; s->seen_ms = now_ms();
    s->on = TRUE;
}

static void iso_skip(iso_t *s) { s->r += s->lens[s->lr++ % ISO_LENS]; s->overs++; }

static void iso_put(iso_t *s, const UINT8 *p, UINT32 n)
{
    if (!n) return;
    if (s->fb) { memcpy(s->ring, p, n < 4 ? n : 4); s->last = n < 4 ? n : 4; return; }
    s->avg8 = s->avg8 ? (UINT32)((int)s->avg8 + ((int)(n << 8) - (int)s->avg8) / 64) : n << 8;
    if (s->frame) {
        if (s->lw - s->lr >= ISO_LENS) s->lr++;
        /* far too much (the guest stood still): back to the cushion */
        const UINT32 keep = iso_ms(s, s->target);
        if (s->w - s->r + n > s->size || s->w - s->r > keep + iso_ms(s, 60)) {
            const UINT32 k = (keep < s->size / 2 ? keep : s->size / 2) / s->frame * s->frame;
            if (s->w - s->r > k) s->r = s->w - k;
            s->overs++;
        }
    } else
        while (s->lw != s->lr && (s->w - s->r + n > s->size || s->lw - s->lr >= ISO_LENS)) iso_skip(s);
    const UINT32 o = s->w & (s->size - 1), k = s->size - o < n ? s->size - o : n;
    memcpy(s->ring + o, p, k); memcpy(s->ring, p + k, n - k);
    s->w += n;
    s->lens[s->lw++ % ISO_LENS] = (UINT16)n;
}

static BOOLEAN iso_primed(iso_t *s)
{
    if (s->primed) return TRUE;
    if (s->frame ? s->w - s->r < iso_ms(s, s->target) || s->w == s->r : s->lw - s->lr < ((s->ep & 0x80) ? 1u : s->target * s->ppms)) return FALSE;
    if (s->under_ms && now_ms() - s->under_ms < 200 && s->target < 32) s->target += 4;       /* it ran dry in mid-stream */
    s->primed = TRUE; s->low = ~0u; s->cnt = 0; s->adj = 0;
    return TRUE;
}

static UINT32 iso_get(iso_t *s, UINT8 *out, UINT32 max)
{
    UINT32 n, have = s->w - s->r;
    if (s->fb) { n = s->last < max ? s->last : max; memcpy(out, s->ring, n); return n; }
    if (!iso_primed(s)) return 0;
    if (!s->frame) {
        if (s->lw == s->lr) { s->primed = FALSE; return 0; }
        n = have = s->lens[s->lr++ % ISO_LENS];
        if (n > max) n = max;
    } else {
        if (s->lw != s->lr) s->last = s->lens[s->lr++ % ISO_LENS];
        n = s->last;
        const UINT32 level = have + s->fly;
        if (level < s->low) s->low = level;
        if (++s->cnt >= 128) {
            const UINT32 want = iso_ms(s, (s->ep & 0x80) ? ISO_LOW_IN : ISO_LOW_OUT) + iso_ms(s, s->target - ((s->ep & 0x80) ? 8 : 12)), ms = iso_ms(s, 1);
            s->adj = s->low > want + ms ? 1 : s->low + ms < want ? -1 : 0;
            s->low = ~0u; s->cnt = 0;
        }
        if (s->adj && !(s->cnt & 15) && n > s->frame && n + s->frame <= s->mps) n = (UINT32)((int)n + s->adj * s->frame);
        if (n > max) n = max / s->frame * s->frame;
        if (n > have) { n = have / s->frame * s->frame; s->primed = FALSE; s->unders++; s->under_ms = now_ms(); }
        have = n;
    }
    const UINT32 o = s->r & (s->size - 1), k = s->size - o < n ? s->size - o : n;
    memcpy(out, s->ring + o, k); memcpy(out + k, s->ring, n - k);
    s->r += have;
    return n;
}

/* The worker, with nothing of this endpoint in flight: the stream as the alternate setting describes it. */
static void iso_conf(uh_t *h, const UINT8 *e, UINT8 frame)
{
    const int in = e[2] >> 7;
    iso_t *s = h->iso[in][e[2] & 15];
    if (!s && !(s = h->iso[in][e[2] & 15] = calloc(1, sizeof *s))) return;
    const BOOLEAN hs = h->d.speed == USB_SPEED_HIGH;
    const int b = e[6] < 1 ? 0 : e[6] > 6 ? 5 : e[6] - 1;
    const UINT32 mps = ((e[4] | e[5] << 8) & 0x7FF) * (hs ? 1 + (e[5] >> 3 & 3) : 1);
    const UINT32 per = (hs ? 8u : 1u) * ISO_MS >> b;
    s->conf = s->on = s->bad = s->drop = FALSE;
    s->ep = e[2]; s->mps = mps; s->npkt = per ? per : 1; s->ppms = (UINT8)(s->npkt / ISO_MS ? s->npkt / ISO_MS : 1);
    s->fb = in && ((e[3] >> 4 & 3) == 1 || mps <= 4);
    s->frame = s->fb ? 0 : frame;
    s->fly = 0;
    if (!mps) return;
    UINT32 size = 4096;
    while (size < mps * s->ppms * 80) size <<= 1;
    free(s->ring);
    s->size = size;
    BOOLEAN ok = (s->ring = calloc(1, size)) != NULL;
    for (int i = 0; i < ISO_URBS; i++) {
        isou_t *u = &s->u[i];
        free(u->buf); free(u->u);
        u->s = s; u->flying = FALSE;
        u->buf = malloc(s->npkt * mps);
        u->u = calloc(1, sizeof *u->u + s->npkt * sizeof(struct usbdevfs_iso_packet_desc));
        ok &= u->buf && u->u;
    }
    s->conf = ok;
}

/* The endpoints of the configuration and alternate settings in force; the streams of interface `ifn` (-1 = all) anew. */
static void ep_map(uh_t *h, int ifn)
{
    UINT8 *g = h->scratch;
    memset(h->ei, 0, sizeof h->ei);
    const int n = h->gcfg ? cfg_for(h, -1, h->gcfg, h->d.speed == USB_SPEED_HIGH, g, sizeof h->scratch) : 0;
    BOOLEAN in = FALSE, pcm = FALSE;
    UINT8 cur = 0, frame = 0;
    for (int i = 0; i + 2 <= n && g[i] >= 2 && i + g[i] <= n; i += g[i]) {
        if (g[i + 1] == 4 && g[i] >= 9) { cur = g[i + 2]; frame = 0; pcm = FALSE; in = cur < 32 && g[i + 3] == h->galt[cur]; }
        /* USB Audio 1.0 §4.5.2 AS_GENERAL (wFormatTag 1 PCM · 2 PCM8 · 3 float) · Formats §2.2.5 Type I */
        else if (g[i + 1] == 0x24 && g[i + 2] == 1 && g[i] == 7) pcm = g[i + 6] == 0 && g[i + 5] >= 1 && g[i + 5] <= 3;
        else if (g[i + 1] == 0x24 && g[i + 2] == 2 && g[i] >= 8 && g[i + 3] == 1 && pcm) frame = (UINT8)(g[i + 4] * g[i + 5]);
        else if (g[i + 1] == 5 && g[i] >= 7 && in) {
            epi_t *e = &h->ei[g[i + 2] >> 7][g[i + 2] & 15];
            const int type = g[i + 3] & 3;
            e->gmps = (UINT16)((g[i + 4] | g[i + 5] << 8) & 0x7FF);
            e->mps  = e->gmps;
            e->type = (UINT8)(type + 1);
            e->ifn  = cur;
            if (type == 1 && (ifn < 0 || ifn == cur)) iso_conf(h, g + i, frame);
            if (type == 3) e->mps = (UINT16)(e->gmps * (1 + (g[i + 5] >> 3 & 3)));       /* packets per microframe */
            if (type == 2) e->mps = h->inf.mbit > 480 ? 1024 : h->inf.mbit == 480 ? 512 : e->gmps;
        }
    }
    /* an interrupt endpoint cut down to 64 for a USB 1.1 port: its own size, from the real descriptor */
    if (h->gcfg && h->inf.mbit >= 480 && h->d.speed != USB_SPEED_HIGH) {
        in = FALSE; BOOLEAN mine = FALSE;
        for (int i = 18; i + 2 <= h->ndesc && h->desc[i] >= 2 && i + h->desc[i] <= h->ndesc; i += h->desc[i]) {
            const UINT8 *q = h->desc + i;
            if (q[1] == 2 && q[0] >= 9) mine = q[5] == h->gcfg;
            else if (q[1] == 4 && q[0] >= 9) in = mine && q[2] < 32 && q[3] == h->galt[q[2]];
            else if (q[1] == 5 && q[0] >= 7 && in && (q[3] & 3) == 3) h->ei[q[2] >> 7][q[2] & 15].mps = (UINT16)((q[4] | q[5] << 8) & 0x7FF);
        }
    }
}

static int dev_for(const uh_t *h, UINT8 *out)
{
    memcpy(out, h->desc, 18);
    if (h->inf.mbit > 480) out[7] = 64;                                   /* SuperSpeed gives it as a power of two */
    if ((out[2] | out[3] << 8) > 0x0200) { out[2] = 0; out[3] = 2; }      /* no BOS to ask for */
    return 18;
}

/* ================================================================== */
/* The guest's side (vCPU · under the port's lock)                      */
/* ================================================================== */

static void x_cancel(xf_t *x)
{
    if (x->st == X_FLYING) x->cancel = TRUE;
    else { x->st = X_IDLE; x->pos = x->len = 0; x->zlp = FALSE; }
}
/* Nothing the old state asked for may come through: a URB in flight is thrown away when it returns. */
static void x_drop(xf_t *x) { x_cancel(x); x->cancelled = TRUE; }

static void iso_drop(iso_t *s) { if (s) { if (s->on) debug_printf(DBG_CLS_USB, "[usb-pass] stream %x: %d packets · dry %d · cut %d · device errors %d\n", (UINT64)s->ep, (INT64)s->polls, (INT64)s->unders, (INT64)s->overs, (INT64)s->errs); s->on = FALSE; s->drop = TRUE; } }

static void drop_all(uh_t *h)
{
    for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) iso_drop(h->iso[k][i]);
    for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) x_drop(&h->x[k][i]);
    x_drop(&h->ctl);
    h->op = OP_NONE;
    h->cst = C_IDLE;
}

static void uh_reset(usb_device_t *d)
{
    uh_t *h = (uh_t *)d;
    pthread_mutex_lock(&h->mtx);
    d->addr = 0;
    if (d->hs_capable) d->speed = USB_SPEED_FULL;                         /* the port raises it (ehci.c) */
    drop_all(h);
    h->gcfg = 0; h->new_addr = 0;
    memset(h->galt, 0, sizeof h->galt);
    ep_map(h, -1);
    /* A guest resets the port two or three times before it has even used the device: only one that was used is worth the
     * real thing (up to half a second). */
    if (h->used) { h->do_reset = TRUE; h->used = FALSE; }
    pthread_mutex_unlock(&h->mtx);
    wake(h);
}

static void c_answer(uh_t *h, const UINT8 *p, int n)          /* n < 0 = STALL */
{
    const UINT32 w = h->setup[6] | (UINT32)h->setup[7] << 8;
    h->cst = C_WAIT; h->c_done = TRUE; h->c_pos = 0;
    h->c_status = n < 0 ? USB_RET_STALL : USB_RET_SUCCESS;
    h->c_len = n < 0 ? 0 : (UINT32)n < w ? (UINT32)n : w;
    if (n > 0 && p != h->c_buf) memcpy(h->c_buf, p, h->c_len);
}
static void c_ask(uh_t *h, UINT8 op) { h->cst = C_WAIT; h->c_done = FALSE; h->op = op; wake(h); }

static void c_setup(uh_t *h, const UINT8 *s)
{
    UINT8 *t = h->c_buf;
    const int req = s[0] << 8 | s[1], val = s[2] | s[3] << 8, idx = s[4] | s[5] << 8, len = s[6] | s[7] << 8;
    const BOOLEAN hs = h->d.speed == USB_SPEED_HIGH;
    memcpy(h->setup, s, 8);
    x_drop(&h->ctl);
    h->op = OP_NONE; h->new_addr = 0; h->c_pos = 0;
    if (len > CTL_MAX) {
        if (req != (DeviceRequest | USB_REQ_GET_DESCRIPTOR)) { c_answer(h, NULL, -1); return; }
        h->setup[7] = CTL_MAX >> 8; h->setup[6] = 0;
    }
    switch (req) {
    case DeviceOutRequest | USB_REQ_SET_ADDRESS:       h->new_addr = (UINT8)(val & 0x7F) | 0x80; c_answer(h, NULL, 0); return;
    case DeviceRequest | USB_REQ_GET_CONFIGURATION:    c_answer(h, &h->gcfg, 1); return;
    case DeviceOutRequest | USB_REQ_SET_CONFIGURATION: c_ask(h, OP_CONFIG); return;
    case InterfaceOutRequest | USB_REQ_SET_INTERFACE:  c_ask(h, OP_ALT); return;
    case EndpointOutRequest | USB_REQ_CLEAR_FEATURE:
        if (val == USB_ENDPOINT_HALT && (idx & 15)) { x_drop(&h->x[(idx >> 7) & 1][idx & 15]); c_ask(h, OP_CLEAR); return; }
        break;
    case DeviceRequest | USB_REQ_GET_DESCRIPTOR:
        switch (val >> 8) {
        case USB_DT_DEVICE:                c_answer(h, t, dev_for(h, t)); return;
        case USB_DT_CONFIG:                { int n = cfg_for(h, val & 0xFF, 0, hs, t, CTL_MAX); c_answer(h, t, n ? n : -1); } return;
        case USB_DT_OTHER_SPEED_CONFIG:
        case USB_DT_DEVICE_QUALIFIER:
            if (!h->d.hs_capable) { c_answer(h, NULL, -1); return; }      /* USB 2.0 §9.6.2 */
            if ((val >> 8) == USB_DT_OTHER_SPEED_CONFIG) {
                int n = cfg_for(h, val & 0xFF, 0, !hs, t, CTL_MAX);
                t[1] = USB_DT_OTHER_SPEED_CONFIG;
                c_answer(h, t, n ? n : -1);
                return;
            }
            t[0] = 10; t[1] = USB_DT_DEVICE_QUALIFIER; t[2] = 0; t[3] = 2;
            memcpy(t + 4, h->desc + 4, 3); t[7] = 64; t[8] = h->desc[17]; t[9] = 0;
            c_answer(h, t, 10);
            return;
        case 0x0F:                         c_answer(h, NULL, -1); return;  /* BOS */
        default: break;
        }
        break;
    default: break;
    }
    if (!(s[0] & USB_DIR_IN) && len) { h->cst = C_OUT; h->c_len = 0; return; }
    c_ask(h, OP_URB);
}

static void ep0(uh_t *h, usb_packet_t *p)
{
    const UINT32 w = h->setup[6] | (UINT32)h->setup[7] << 8;
    const BOOLEAN dir_in = (h->setup[0] & USB_DIR_IN) != 0;
    if (p->pid == USB_TOKEN_SETUP) {
        if (p->len != 8) { p->status = USB_RET_STALL; return; }
        c_setup(h, p->buf);
        p->actual = 8;
        return;
    }
    if (h->cst == C_WAIT) {
        if (!h->c_done) {
            /* the status stage of a read the guest cut short is not what it waits for */
            if (dir_in && p->pid == USB_TOKEN_OUT) { h->cst = C_IDLE; return; }
            p->status = USB_RET_NAK;
            return;
        }
        if (h->c_status != USB_RET_SUCCESS) { h->cst = C_IDLE; p->status = (INT16)h->c_status; return; }
        if (dir_in && w) h->cst = C_IN;
        else {                                                /* the status stage of a write */
            h->cst = C_IDLE;
            if (h->new_addr) { h->d.addr = h->new_addr & 0x7F; h->new_addr = 0; }
            return;
        }
    }
    if (h->cst == C_OUT) {
        if (p->pid != USB_TOKEN_OUT) { h->cst = C_IDLE; p->status = USB_RET_STALL; return; }
        UINT32 n = p->len < w - h->c_len ? p->len : w - h->c_len;
        memcpy(h->c_buf + h->c_len, p->buf, n);
        h->c_len += n;
        if (h->c_len >= w) c_ask(h, OP_URB);
        return;
    }
    if (h->cst == C_IN) {
        if (p->pid == USB_TOKEN_OUT) { h->cst = C_IDLE; return; }         /* status */
        UINT32 n = h->c_len - h->c_pos;
        if (n > p->len) n = p->len;
        memcpy(p->buf, h->c_buf + h->c_pos, n);
        h->c_pos += n;
        p->actual = (UINT16)n;
        return;
    }
    if (p->pid == USB_TOKEN_IN) p->status = USB_RET_STALL;
}

static void x_queue(uh_t *h, xf_t *x, const epi_t *e, UINT8 ep, UINT32 len)
{
    if (!x->buf && !(x->buf = malloc(XBUF))) return;
    x->ep = ep; x->type = e->type == 4 ? USBDEVFS_URB_TYPE_INTERRUPT : USBDEVFS_URB_TYPE_BULK;
    x->len = len; x->pos = 0; x->cancel = x->cancelled = x->zlp = FALSE;
    x->st = X_QUEUED;
    wake(h);
}

static void ep_in(uh_t *h, usb_packet_t *p)
{
    const epi_t *e = &h->ei[1][p->ep];
    xf_t *x = &h->x[1][p->ep];
    if (x->st == X_DONE) {
        if (x->pos < x->len) {
            UINT32 n = x->len - x->pos;
            if (n > p->len) n = p->len;
            memcpy(p->buf, x->buf + x->pos, n);
            x->pos += n;
            p->actual = (UINT16)n;
            if (x->pos >= x->len) { if (n < e->gmps) x->zlp = FALSE; if (!x->zlp && x->status == USB_RET_SUCCESS) x->st = X_IDLE; }
            return;
        }
        x->st = X_IDLE;
        if (x->status != USB_RET_SUCCESS) { p->status = (INT16)x->status; return; }
        if (x->zlp) { x->zlp = FALSE; return; }                           /* actual = 0 */
    }
    p->status = USB_RET_NAK;
    if (x->st == X_IDLE) {
        /* whole packets of the device's own size: a shorter buffer would be overrun by a full one */
        UINT32 want = p->want < XBUF ? p->want : XBUF;
        UINT32 len = e->type == 4 ? e->mps : (want + e->mps - 1) / e->mps * e->mps;
        if (len < e->mps) len = e->mps;
        if (len > XBUF) len = XBUF / e->mps * e->mps;
        x->tag = p->tag; x->want = p->want;
        x_queue(h, x, e, (UINT8)(p->ep | 0x80), len);
    } else if (!x->cancel && e->type != 4 && (x->tag != p->tag || p->want < x->want)) {
        x->cancel = TRUE;                                                 /* another transfer: what came stays */
        wake(h);
    }
}

static void ep_out(uh_t *h, usb_packet_t *p)
{
    const epi_t *e = &h->ei[0][p->ep];
    xf_t *x = &h->x[0][p->ep];
    /* `want` may grow between two tries (UHCI: the guest queues more behind this one) — the packet is still the same one. */
    const BOOLEAN same = x->tag == p->tag;
    if (x->st == X_DONE) {
        x->st = X_IDLE; x->pos = 0;
        if (same) { p->status = (INT16)x->status; return; }               /* the last packet's answer */
    }
    if (x->st == X_QUEUED || x->st == X_FLYING) {
        if (!same && !x->cancel) { x->cancel = TRUE; wake(h); }
        p->status = USB_RET_NAK;
        return;
    }
    if (!x->buf && !(x->buf = malloc(XBUF))) { p->status = USB_RET_NAK; return; }
    if (x->st != X_FILL) x->pos = 0;       /* what was taken before stays, whatever the guest does next: the device has it */
    if (p->len > XBUF - x->pos) { x->pos = 0; p->status = USB_RET_IOERROR; return; }
    memcpy(x->buf + x->pos, p->buf, p->len);
    const UINT32 n = x->pos + p->len;
    if (p->len >= p->want || p->len < e->gmps || n + e->gmps > XBUF) {
        x->tag = p->tag;
        x_queue(h, x, e, p->ep, n);
        p->status = USB_RET_NAK;
        return;
    }
    x->st = X_FILL; x->pos = n;
}

static void ep_iso(uh_t *h, usb_packet_t *p)
{
    iso_t *s = h->iso[p->pid == USB_TOKEN_IN][p->ep];
    if (!s || !s->conf || s->drop || s->bad) return;                      /* nothing · thrown away */
    s->polls++;
    const BOOLEAN start = !s->on;
    if (start) iso_start(s);
    if (p->pid == USB_TOKEN_IN) {
        p->actual = (UINT16)iso_get(s, p->buf, p->len);
        if (start) wake(h);
        return;
    }
    iso_put(s, p->buf, p->len);
    BOOLEAN idle = FALSE;
    for (int i = 0; i < ISO_URBS; i++) idle |= !s->u[i].flying;
    if (idle && iso_primed(s) && (s->frame ? s->w - s->r >= iso_ms(s, ISO_MS) : s->lw - s->lr >= s->npkt)) wake(h);
}

static void uh_packet(usb_device_t *d, usb_packet_t *p)
{
    uh_t *h = (uh_t *)d;
    pthread_mutex_lock(&h->mtx);
    if (!h->ready)                          p->status = USB_RET_NODEV;
    else if (h->do_reset)                   p->status = USB_RET_NAK;      /* the real reset is under way */
    else if (p->ep == 0)                    ep0(h, p);
    else {
        const epi_t *e = &h->ei[p->pid == USB_TOKEN_IN][p->ep];
        if (p->pid == USB_TOKEN_SETUP || !e->type || !e->mps) p->status = USB_RET_STALL;
        else if (e->type == 2)              ep_iso(h, p);
        else if (p->pid == USB_TOKEN_IN)    ep_in(h, p);
        else                                ep_out(h, p);
    }
    pthread_mutex_unlock(&h->mtx);
}

/* ================================================================== */
/* The device's side (the port's thread)                                */
/* ================================================================== */

static int ret_of(int st)
{
    return st == 0 ? USB_RET_SUCCESS : st == -EPIPE ? USB_RET_STALL : st == -EOVERFLOW ? USB_RET_BABBLE : USB_RET_IOERROR;
}

static void stays(uh_t *h, const char *id, const char *why)
{
    char m[sizeof h->told];
    snprintf(m, sizeof m, "%.47s stays with this PC: %s", usbdev_name(id), why);
    if (!strcmp(m, h->told)) return;
    snprintf(h->told, sizeof h->told, "%s", m);
    serial_printf("[usb-pass] %d: %a\n", (INT64)(h->port + 1), m);
    ui_toast_show(m);
}

static void release_ifs(uh_t *h)
{
    for (unsigned i = 0; i < 32; i++) if (h->claimed >> i & 1) ioctl(h->fd, USBDEVFS_RELEASEINTERFACE, &i);
    h->claimed = 0;
    memset(h->alt, 0, sizeof h->alt);
}

/* Every interface of the configuration in force, taken from this computer's driver — not from another program that has it
 * open the same way (§multi: another machine): EBUSY then. */
static BOOLEAN claim_ifs(uh_t *h)
{
    BOOLEAN mine = FALSE, ok = TRUE;
    for (int i = 18; i + 2 <= h->ndesc && h->desc[i] >= 2 && i + h->desc[i] <= h->ndesc; i += h->desc[i]) {
        const UINT8 *q = h->desc + i;
        if (q[1] == 2 && q[0] >= 9) mine = q[5] == h->cfg;
        if (!mine || q[1] != 4 || q[0] < 9 || q[2] >= 32 || (h->claimed >> q[2] & 1)) continue;
        struct usbdevfs_disconnect_claim c = { .interface = q[2], .flags = USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER, .driver = "usbfs" };
        errno = 0;
        if (ioctl(h->fd, USBDEVFS_DISCONNECT_CLAIM, &c) < 0) {
            if (errno == EBUSY) h->other = TRUE;
            serial_printf("[usb-pass] %d: interface %d: %a\n", (INT64)(h->port + 1), (INT64)q[2], strerror(errno));
            ok = FALSE;
        } else h->claimed |= 1u << q[2];
    }
    return ok;
}

static BOOLEAN real_reset(uh_t *h)
{
    release_ifs(h);                                   /* usbfs would be thrown off them by the reset */
    int r = ioctl(h->fd, USBDEVFS_RESET, 0);
    if (r < 0) serial_printf("[usb-pass] %d: reset: %a\n", (INT64)(h->port + 1), strerror(errno));
    if (r < 0 && (errno == ENODEV || errno == ENOENT)) return FALSE;
    claim_ifs(h);
    return TRUE;
}

static void close_dev(uh_t *h, BOOLEAN alive)
{
    if (h->fd < 0) return;
    if (alive) {
        const UINT32 had = h->claimed;
        release_ifs(h);
        ioctl(h->fd, USBDEVFS_RESET, 0);              /* this computer's driver finds it as if just plugged in */
        for (int i = 0; i < 32; i++) if (had >> i & 1) {
            struct usbdevfs_ioctl c = { .ifno = i, .ioctl_code = USBDEVFS_CONNECT };
            ioctl(h->fd, USBDEVFS_IOCTL, &c);
        }
    }
    close(h->fd);
    h->fd = -1; h->claimed = 0;
    pthread_mutex_lock(&g_take); g_taken[h->port][0] = 0; pthread_mutex_unlock(&g_take);
    serial_printf("[usb-pass] %d: %a %a\n", (INT64)(h->port + 1), h->inf.name, alive ? "back with this computer" : "unplugged");
    if (alive && h->sound && !g_quit && host_audio_output_card() == -2) (void)audio_output_switch();
}

static void try_open(uh_t *h, const char *want)
{
    static __thread usbdev_info_t v[64];
    const int n = usbdev_list(v, 64);
    const BOOLEAN follow = h->left_ms && now_ms() - h->left_ms < FOLLOW_MS;
    int at = -1;
    pthread_mutex_lock(&g_take);
    for (int pass = 0; pass < 2 && at < 0; pass++)
        for (int i = 0; i < n && at < 0; i++) {
            BOOLEAN used = FALSE;
            for (int q = 0; q < PORTS; q++) used |= !strcmp(g_taken[q], v[i].path);
            if (used) continue;
            if (pass == 0 ? usbdev_same(v[i].id, want)
                          : follow && !strcmp(v[i].path, h->inf.path) && !strncasecmp(v[i].id, h->inf.id, 5)) at = i;
        }
    if (at >= 0 && !usbdev_refuse(&v[at], h->port >= 4)) snprintf(g_taken[h->port], sizeof g_taken[0], "%s", v[at].path);
    pthread_mutex_unlock(&g_take);
    if (at < 0) return;
    const char *no = usbdev_refuse(&v[at], h->port >= 4);
    if (no) { stays(h, v[at].id, no); return; }

    char path[48];
    snprintf(path, sizeof path, "/dev/bus/usb/%03d/%03d", v[at].bus, v[at].dev);
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    const int nd = fd < 0 ? -1 : (int)read(fd, h->desc, sizeof h->desc);
    if (nd < 18 + 9) {
        if (fd >= 0) close(fd);
        pthread_mutex_lock(&g_take); g_taken[h->port][0] = 0; pthread_mutex_unlock(&g_take);
        stays(h, v[at].id, fd < 0 ? strerror(errno) : "its descriptors cannot be read");
        return;
    }
    h->fd = fd; h->ndesc = nd; h->inf = v[at]; h->cfg = v[at].cfg; h->claimed = 0;
    const int card = usbdev_card_of(h->inf.path);
    h->sound = card >= 0;
    if (h->sound && host_audio_output_card() == card) (void)audio_output_switch();     /* this computer's sound moves on */
    h->other = FALSE;
    const BOOLEAN ok = claim_ifs(h) && real_reset(h);
    pthread_mutex_lock(&h->mtx);
    h->told[0] = 0;
    h->gone = FALSE; h->do_reset = h->used = FALSE;
    h->d.speed = h->inf.mbit < 12 ? USB_SPEED_LOW : USB_SPEED_FULL;
    h->d.hs_capable = h->inf.mbit >= 480;
    h->ready = ok && !strcmp(h->want, want);
    pthread_mutex_unlock(&h->mtx);
    if (!ok) { close_dev(h, FALSE); stays(h, v[at].id, h->other ? "another machine or program is using it" : "it could not be taken over"); return; }
    serial_printf("[usb-pass] %d: %a (%a · %d Mbit/s) taken from this computer\n", (INT64)(h->port + 1), h->inf.id, h->inf.path, (INT64)h->inf.mbit);
    usb_ports_kick();
}

static void submit(uh_t *h, xf_t *x)                          /* locked */
{
    memset(&x->urb, 0, sizeof x->urb);
    x->urb.type = x->type; x->urb.endpoint = x->ep;
    x->urb.buffer = x->buf; x->urb.buffer_length = (int)x->len;
    x->urb.usercontext = x;
    if (ioctl(h->fd, USBDEVFS_SUBMITURB, &x->urb) == 0) { x->st = X_FLYING; return; }
    if (errno == ENODEV) h->gone = TRUE;
    else serial_printf("[usb-pass] %d: endpoint %x: %a\n", (INT64)(h->port + 1), (UINT64)x->ep, strerror(errno));
    x->st = X_DONE; x->status = ret_of(-errno); x->len = x->pos = 0;
}

static void reaped(uh_t *h, xf_t *x)                          /* locked */
{
    const int st = x->urb.status, n = x->urb.actual_length;
    const BOOLEAN undone = st == -ENOENT || st == -ECONNRESET;
    x->cancel = FALSE;
    if (st == -ENODEV || st == -ESHUTDOWN) h->gone = TRUE;
    if (x->cancelled) { x->cancelled = FALSE; x->st = X_IDLE; x->pos = x->len = 0; return; }
    if (x == &h->ctl) {
        x->st = X_IDLE;
        if (h->cst != C_WAIT || h->c_done) return;
        h->c_done = TRUE; h->c_pos = 0;
        h->c_status = undone ? USB_RET_IOERROR : ret_of(st);
        h->c_len = (h->setup[0] & USB_DIR_IN) && n > 0 ? (UINT32)n : 0;
        memcpy(h->c_buf, x->buf + 8, h->c_len);
        return;
    }
    if (!(x->ep & 0x80)) {
        x->st = undone ? X_IDLE : X_DONE; x->pos = 0;
        x->status = ret_of(st);
        return;
    }
    const UINT32 asked = x->len;
    x->len = (UINT32)n; x->pos = 0;
    x->status = undone ? USB_RET_SUCCESS : ret_of(st);
    const epi_t *e = &h->ei[1][x->ep & 15];
    /* the device ended with a short packet; where the guest's packets divide the data evenly it has to see an empty one */
    x->zlp = st == 0 && x->len < asked && e->gmps && x->len % e->gmps == 0 && (x->len == 0 || (e->type != 4 && x->len < x->want));
    x->st = x->len || x->zlp || x->status != USB_RET_SUCCESS ? X_DONE : X_IDLE;
}

static void iso_submit(uh_t *h, iso_t *s, isou_t *u, UINT32 bytes)      /* locked · the packet lengths are filled in */
{
    struct usbdevfs_urb *b = u->u;
    b->type = USBDEVFS_URB_TYPE_ISO; b->endpoint = s->ep; b->flags = USBDEVFS_URB_ISO_ASAP; b->status = 0;
    b->buffer = u->buf; b->buffer_length = (int)bytes; b->actual_length = 0; b->start_frame = 0;
    b->number_of_packets = (int)s->npkt; b->error_count = 0;
    b->usercontext = (void *)((uintptr_t)u | 1);                          /* 1 = a stream's (reap) */
    if (ioctl(h->fd, USBDEVFS_SUBMITURB, b) == 0) { u->flying = TRUE; u->bytes = bytes; if (!(s->ep & 0x80)) s->fly += bytes; return; }
    if (errno == ENODEV) { h->gone = TRUE; return; }
    serial_printf("[usb-pass] %d: stream %x: %a\n", (INT64)(h->port + 1), (UINT64)s->ep, strerror(errno));
    s->on = FALSE; s->bad = TRUE;
}

static void iso_serve(uh_t *h, iso_t *s)                                 /* locked */
{
    BOOLEAN fly = FALSE;
    for (int i = 0; i < ISO_URBS; i++) fly |= s->u[i].flying;
    if (s->drop || !s->on) {
        for (int i = 0; i < ISO_URBS; i++) if (s->u[i].flying) ioctl(h->fd, USBDEVFS_DISCARDURB, s->u[i].u);
        if (!fly) s->drop = FALSE;
        return;
    }
    for (int i = 0; i < ISO_URBS && s->on; i++) {
        isou_t *u = &s->u[i];
        UINT32 sum = 0;
        if (u->flying) continue;
        if (s->ep & 0x80) {
            for (UINT32 p = 0; p < s->npkt; p++) u->u->iso_frame_desc[p].length = s->mps;
            sum = s->npkt * s->mps;
        } else {
            /* a whole URB's worth — or, when the device is about to run dry, what there is */
            if (!iso_primed(s)) return;
            if (s->fly && (s->frame ? s->w - s->r < iso_ms(s, ISO_MS) + s->frame : s->lw - s->lr < s->npkt)) return;
            for (UINT32 p = 0; p < s->npkt; p++) sum += u->u->iso_frame_desc[p].length = iso_get(s, u->buf + sum, s->mps);
            if (!sum) return;
        }
        iso_submit(h, s, u, sum);
    }
}

static void iso_reaped(uh_t *h, isou_t *u)                               /* locked */
{
    iso_t *s = u->s;
    const int st = u->u->status;
    u->flying = FALSE;
    if (st == -ENODEV || st == -ESHUTDOWN) h->gone = TRUE;
    if (!(s->ep & 0x80)) { s->fly -= u->bytes; return; }
    if (!s->on || s->drop) return;
    for (UINT32 p = 0, o = 0; p < s->npkt; o += u->u->iso_frame_desc[p++].length) {
        const struct usbdevfs_iso_packet_desc *d = &u->u->iso_frame_desc[p];
        if (d->status) s->errs++; else iso_put(s, u->buf + o, d->actual_length);
    }
    const long long t = now_ms();
    if (s->polls != s->seen) { s->seen = s->polls; s->seen_ms = t; }
    else if (t - s->seen_ms > 300) s->on = FALSE;                        /* the guest stopped asking */
}

/* SET_CONFIGURATION · SET_INTERFACE · CLEAR_FEATURE(halt): the kernel keeps books on these, so they have calls of their own. */
static int do_op(uh_t *h, UINT8 op, const UINT8 *s)
{
    if (op == OP_CLEAR) {
        unsigned ep = s[4];
        return ioctl(h->fd, USBDEVFS_CLEAR_HALT, &ep);
    }
    if (op == OP_ALT) {
        struct usbdevfs_setinterface a = { .interface = s[4], .altsetting = s[2] };
        if (s[4] >= 32) { errno = EINVAL; return -1; }
        const int r = ioctl(h->fd, USBDEVFS_SETINTERFACE, &a);
        if (r == 0) h->alt[s[4]] = s[2];
        return r;
    }
    int v = s[2];
    if (v == 0) return 0;                                       /* the device stays configured: nobody talks to it */
    if (v != h->cfg) {
        release_ifs(h);
        if (ioctl(h->fd, USBDEVFS_SETCONFIGURATION, &v) < 0) { const int e = errno; claim_ifs(h); errno = e; return -1; }
        h->cfg = v;
        return claim_ifs(h) ? 0 : -1;
    }
    for (unsigned i = 0; i < 32; i++) if (h->alt[i]) {
        struct usbdevfs_setinterface a = { .interface = i, .altsetting = 0 };
        if (ioctl(h->fd, USBDEVFS_SETINTERFACE, &a) == 0) h->alt[i] = 0;
    }
    return 0;
}

/* Anything under way on the device — or, ifn >= 0, on that interface's endpoints. */
static BOOLEAN flying(const uh_t *h, int ifn)
{
    for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) {
        if (ifn >= 0 && (!h->ei[k][i].type || h->ei[k][i].ifn != ifn)) continue;
        if (h->x[k][i].st == X_FLYING) return TRUE;
        const iso_t *s = h->iso[k][i];
        for (int q = 0; s && q < ISO_URBS; q++) if (s->u[q].flying) return TRUE;
    }
    return ifn < 0 && h->ctl.st == X_FLYING;
}

/* One round with the device open.  Locked on entry and exit. */
static void serve(uh_t *h)
{
    struct usbdevfs_urb *u;
    while (ioctl(h->fd, USBDEVFS_REAPURBNDELAY, &u) == 0) {
        const uintptr_t c = (uintptr_t)u->usercontext;
        if (c & 1) iso_reaped(h, (isou_t *)(c & ~(uintptr_t)1)); else reaped(h, (xf_t *)c);
    }
    if (errno == ENODEV) h->gone = TRUE;
    if (h->gone) return;

    xf_t *all[31]; int n = 0;
    all[n++] = &h->ctl;
    for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) all[n++] = &h->x[k][i];
    for (int i = 0; i < n; i++) {
        if (!all[i]->cancel) continue;
        if (all[i]->st == X_FLYING) ioctl(h->fd, USBDEVFS_DISCARDURB, &all[i]->urb);      /* returns through REAPURB */
        else { if (all[i]->st == X_QUEUED) all[i]->st = X_IDLE; all[i]->cancel = FALSE; }
    }
    for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) {           /* streams being given up */
        iso_t *s = h->iso[k][i];
        if (s && (s->drop || !s->on)) iso_serve(h, s);
    }
    if (h->do_reset) {
        if (flying(h, -1)) return;
        pthread_mutex_unlock(&h->mtx);
        const BOOLEAN ok = real_reset(h);
        pthread_mutex_lock(&h->mtx);
        h->do_reset = FALSE;
        if (!ok) { h->gone = TRUE; return; }
    }
    if (h->op == OP_URB && h->ctl.st == X_IDLE) {
        xf_t *x = &h->ctl;
        const UINT32 w = h->setup[6] | (UINT32)h->setup[7] << 8;
        h->op = OP_NONE;
        memcpy(x->buf, h->setup, 8);
        if (!(h->setup[0] & USB_DIR_IN)) memcpy(x->buf + 8, h->c_buf, w);
        x->type = USBDEVFS_URB_TYPE_CONTROL; x->ep = 0; x->len = 8 + w; x->pos = 0;
        x->cancel = x->cancelled = FALSE;
        submit(h, x);
        if (x->st == X_DONE) { x->st = X_IDLE; h->c_done = TRUE; h->c_len = 0; h->c_status = USB_RET_STALL; }
    } else if (h->op > OP_URB && h->ctl.st == X_IDLE) {
        const UINT8 op = h->op;
        UINT8 s[8];
        memcpy(s, h->setup, 8);
        if (op != OP_CLEAR) {                                   /* the endpoints are about to change: nothing in flight */
            const int ifn = op == OP_ALT ? s[4] : -1;           /* the other interfaces go on (a microphone beside a speaker) */
            for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) {
                if (ifn >= 0 && (!h->ei[k][i].type || h->ei[k][i].ifn != ifn)) continue;
                x_drop(&h->x[k][i]);
                if (h->x[k][i].st == X_FLYING) ioctl(h->fd, USBDEVFS_DISCARDURB, &h->x[k][i].urb);
                iso_drop(h->iso[k][i]);
                if (h->iso[k][i]) iso_serve(h, h->iso[k][i]);
            }
            if (flying(h, ifn)) return;
        }
        h->op = OP_NONE;
        pthread_mutex_unlock(&h->mtx);
        const int r = do_op(h, op, s);
        const int err = r < 0 ? errno : 0;
        pthread_mutex_lock(&h->mtx);
        if (err == ENODEV) { h->gone = TRUE; return; }
        if (err) serial_printf("[usb-pass] %d: request %x (value %d · index %x): %a\n", (INT64)(h->port + 1),
                               (UINT64)(s[0] << 8 | s[1]), (INT64)(s[2] | s[3] << 8), (UINT64)s[4], strerror(err));
        if (h->cst == C_WAIT && !h->c_done && h->op == OP_NONE && !memcmp(s, h->setup, 8)) {
            if (!err && op == OP_CONFIG) { h->gcfg = s[2]; memset(h->galt, 0, sizeof h->galt); h->used = TRUE; ep_map(h, -1); }
            if (!err && op == OP_ALT)    { h->galt[s[4] & 31] = s[2]; ep_map(h, s[4]); }
            h->c_done = TRUE; h->c_len = 0; h->c_status = err ? USB_RET_STALL : USB_RET_SUCCESS;
        }
    }
    for (int i = 1; i < n; i++) if (all[i]->st == X_QUEUED) submit(h, all[i]);
    if (h->op == OP_NONE || h->op == OP_URB)
        for (int k = 0; k < 2; k++) for (int i = 1; i < 16; i++) if (h->iso[k][i] && h->iso[k][i]->on) iso_serve(h, h->iso[k][i]);
}

static void *port_thread(void *arg)
{
    uh_t *h = arg;
    char want[USBDEV_ID_LEN];
    for (;;) {
        pthread_mutex_lock(&h->mtx);
        const BOOLEAN quit = __atomic_load_n(&g_quit, __ATOMIC_ACQUIRE);
        snprintf(want, sizeof want, "%s", h->want);
        if (h->fd >= 0) {
            if (h->gone || quit || (!h->ready && !h->on_port)) {          /* pulled out · not wanted any more */
                const BOOLEAN alive = !h->gone;
                h->ready = FALSE;
                drop_all(h);
                pthread_mutex_unlock(&h->mtx);
                if (!alive) h->left_ms = now_ms(); else h->left_ms = 0;
                close_dev(h, alive);                                      /* the kernel ends what was in flight */
                pthread_mutex_lock(&h->mtx);
                for (int k = 0; k < 2; k++) for (int i = 0; i < 16; i++) {
                    h->x[k][i].st = X_IDLE; h->x[k][i].cancel = h->x[k][i].cancelled = FALSE;
                    iso_t *s = h->iso[k][i];
                    if (s) { s->conf = s->on = s->drop = FALSE; s->fly = 0; for (int q = 0; q < ISO_URBS; q++) s->u[q].flying = FALSE; }
                }
                h->ctl.st = X_IDLE; h->ctl.cancel = h->ctl.cancelled = FALSE;
                h->gone = FALSE; h->look = TRUE;
                pthread_mutex_unlock(&h->mtx);
                usb_ports_kick();
                continue;
            }
            if (h->ready) serve(h);
            if (h->gone) { pthread_mutex_unlock(&h->mtx); continue; }
        }
        const BOOLEAN look = h->fd < 0 && h->look && want[0] && !h->on_port && !quit;
        if (look) h->look = FALSE;
        pthread_mutex_unlock(&h->mtx);
        if (quit) return NULL;
        if (look) { try_open(h, want); continue; }

        struct pollfd p[2] = { { .fd = h->ev, .events = POLLIN }, { .fd = h->fd, .events = POLLOUT } };
        poll(p, h->fd >= 0 ? 2 : 1, -1);
        if (p[0].revents) { uint64_t v; if (read(h->ev, &v, sizeof v) < 0) { /* nothing */ } }
        if (h->fd >= 0 && (p[1].revents & (POLLHUP | POLLERR)) && !(p[1].revents & POLLOUT)) {
            pthread_mutex_lock(&h->mtx); h->gone = TRUE; pthread_mutex_unlock(&h->mtx);
        }
    }
}

static UINT32 g_gen;
UINT32 usb_host_gen(void) { return __atomic_load_n(&g_gen, __ATOMIC_ACQUIRE); }

int usb_host_port_of(const usbdev_info_t *d)
{
    for (int i = 0; i < PORTS; i++) {
        uh_t *h = &g_h[i];
        if (!h->has) continue;
        pthread_mutex_lock(&h->mtx);
        const BOOLEAN it = (h->fd >= 0 || (h->left_ms && h->want[0] && now_ms() - h->left_ms < FOLLOW_MS))
                           && !strcmp(h->inf.path, d->path) && !strncasecmp(h->inf.id, d->id, 5);
        pthread_mutex_unlock(&h->mtx);
        if (it) return i;
    }
    return -1;
}

void usb_host_look(void)
{
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < PORTS; i++) if (g_h[i].has) {
        pthread_mutex_lock(&g_h[i].mtx); g_h[i].look = TRUE; g_h[i].told[0] = 0; pthread_mutex_unlock(&g_h[i].mtx);
        wake(&g_h[i]);
    }
}

#ifndef _WIN32
/* The kernel says when a device comes or goes; what is there is then read again. */
static void *watch_thread(void *arg)
{
    const int s = (int)(intptr_t)arg;
    char buf[8192];
    for (;;) {
        struct pollfd p = { .fd = s, .events = POLLIN };
        int r = poll(&p, 1, -1);
        BOOLEAN usb = FALSE;
        while (r > 0) {                                                   /* act once it is quiet: the node, its drivers */
            const ssize_t n = recv(s, buf, sizeof buf, MSG_DONTWAIT);
            if (n > 0) { if (memmem(buf, (size_t)n, "DEVTYPE=usb_device", 18)) usb = TRUE; }
            else { if (n < 0 && errno == ENOBUFS) usb = TRUE; r = poll(&p, 1, 200); }
        }
        if (usb) usb_host_look();
    }
    return NULL;
}

#endif

void usb_host_give_back(void)                                             /* atexit · host_end — a reboot (exec) keeps them */
{
    __atomic_store_n(&g_quit, TRUE, __ATOMIC_RELEASE);
    for (int p = 0; p < PORTS; p++) if (g_h[p].has) wake(&g_h[p]);
    for (int t = 0; t < 150; t++) {
        BOOLEAN any = FALSE;
        for (int p = 0; p < PORTS; p++) any |= g_h[p].has && __atomic_load_n(&g_h[p].fd, __ATOMIC_ACQUIRE) >= 0;
        if (!any) return;
        usleep(10000);
    }
}

/* ================================================================== */
/* usb_ports.c                                                          */
/* ================================================================== */

static BOOLEAN wanted(const char *id)
{
    for (int p = 0; p < PORTS; p++) if (g_h[p].want[0] && usbdev_same(g_h[p].want, id)) return TRUE;
    return FALSE;
}

void usb_host_start(const BOOLEAN has[], const char *const want[], int ports)
{
    if (g_on) return;
    g_on = TRUE;
    for (int p = 0; p < PORTS && p < ports; p++) {
        uh_t *h = &g_h[p];
        h->port = p; h->fd = -1;
        pthread_mutex_init(&h->mtx, NULL);
        if (!has[p] || !(h->ctl.buf = malloc(8 + CTL_MAX)) || (h->ev = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) continue;
        h->d.handle_packet = uh_packet; h->d.reset = uh_reset; h->d.wants_queue = 1;
        snprintf(h->want, sizeof h->want, "%s", want[p]);
        h->look = TRUE;
        h->has = TRUE;
    }
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_RELEASE);
    usbdev_recover(wanted);
    for (int p = 0; p < PORTS; p++) {
        pthread_t t;
        if (!g_h[p].has) continue;
        if (pthread_create(&t, NULL, port_thread, &g_h[p])) g_h[p].has = FALSE; else pthread_detach(t);
    }
#ifdef _WIN32
    if (osa_usb_watch(usb_host_look)) serial_print("[usb-pass] devices plugged in later are not seen\n");
#else
    int s = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    pthread_t t;
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || pthread_create(&t, NULL, watch_thread, (void *)(intptr_t)s)) {
        serial_print("[usb-pass] no uevent socket — devices plugged in later are not seen\n");
        if (s >= 0) close(s);
    } else pthread_detach(t);
#endif
    atexit(usb_host_give_back);
}

void usb_host_want(int port, const char *id)
{
    uh_t *h = &g_h[port];
    if (!h->has) return;
    pthread_mutex_lock(&h->mtx);
    const BOOLEAN change = strcmp(h->want, id) != 0;
    if (change) {
        snprintf(h->want, sizeof h->want, "%s", id);
        h->ready = FALSE;                                                 /* the one that is here goes back */
        h->look = TRUE;
        h->told[0] = 0;
    }
    pthread_mutex_unlock(&h->mtx);
    if (change) wake(h);
}

BOOLEAN usb_host_ready(int port)
{
    uh_t *h = &g_h[port];
    if (!h->has) return FALSE;
    pthread_mutex_lock(&h->mtx);
    const BOOLEAN r = h->ready && !h->gone;
    pthread_mutex_unlock(&h->mtx);
    return r;
}

usb_device_t *usb_host_device(int port)
{
    uh_t *h = &g_h[port];
    pthread_mutex_lock(&h->mtx);
    const BOOLEAN r = h->ready && !h->gone;
    h->on_port = r;
    pthread_mutex_unlock(&h->mtx);
    return r ? &h->d : NULL;
}

void usb_host_remove(int port)
{
    uh_t *h = &g_h[port];
    if (!h->has) return;
    pthread_mutex_lock(&h->mtx);
    h->on_port = FALSE;
    h->d.addr = 0;
    drop_all(h);
    if (h->used) { h->do_reset = TRUE; h->used = FALSE; }                 /* the next to see it finds it fresh */
    pthread_mutex_unlock(&h->mtx);
    wake(h);
}

void usb_host_name(int port, char *out, UINTN cap) { snprintf(out, cap, "%s", g_h[port].inf.name); }
