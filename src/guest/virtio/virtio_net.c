/*
 * virtio_net.c — virtio network device (VIRTIO 1.x §5.1 · DESIGN-PARAVIRT-DEVICES V1).
 *
 * Fitted when the Devices tab's Network Adapter is «VirtIO Network» (devspec `virtio_net` · PCI classes) — in place of the
 * NE2000, on the same host backend (host/net.h — SLIRP NAT · bridge · tunnel): one NIC carries it (ne2k_apply_setup_cfg
 * hides the NE2000 then).
 *
 * Queues: 0 = receiveq · 1 = transmitq (no control queue).  Features: MAC · STATUS (link up).  No offloads — every frame
 * is a whole Ethernet frame with a zero virtio_net_hdr in front: 12 bytes when the driver negotiated VERSION_1 (the
 * modern header carries num_buffers), 10 bytes on the legacy interface without MRG_RXBUF (§5.1.6).
 *
 * TX: the notify pops each chain, gathers its readable bytes, drops the header and hands the frame to host_net_tx.
 * RX: a BSP timer (lazy while idle, fired at once when the backend signals a frame — §fire-now) moves frames
 * from host_net_poll into posted receive buffers; a frame that finds no buffer waits in one held slot.
 */
#include "guest/virtio/virtio.h"
#include "host/net.h"
#include "config/setup_cfg.h"
#include "config/devcfg.h"
#include "tools/timer.h"
#include "tools/serial.h"
#include <stdlib.h>
#include <string.h>

#define NET_QMAX        256
#define NET_FRAME_MAX   1518u
#define NET_HDR_LEGACY  10u
#define NET_HDR_MODERN  12u

#define VIRTIO_NET_F_MAC     5
#define VIRTIO_NET_F_STATUS  16
#define VIRTIO_NET_S_LINK_UP 1

static virtio_dev_t *g_net;
static UINT8         g_mac[6];
static int           g_poll_h = -1;
static volatile int  g_urgent;
static UINT8         g_held[NET_FRAME_MAX];        /* a received frame waiting for a receive buffer */
static UINT32        g_held_len;
static UINT64        g_tx, g_rx, g_rx_drop;

static UINT32 hdr_len(const virtio_dev_t *d) { return d->modern ? NET_HDR_MODERN : NET_HDR_LEGACY; }

/* device config (§5.1.4): mac[6] @0 · status u16 @6 */
static UINT8 net_cfg_read(virtio_dev_t *d, UINT32 off)
{
    (void)d;
    if (off < 6) return g_mac[off];
    if (off == 6) return VIRTIO_NET_S_LINK_UP;
    return 0;
}

/* ---- TX ---- */
static void net_tx(virtio_dev_t *d, UINT16 q)
{
    virtq_chain_t c;
    static UINT8 buf[NET_HDR_MODERN + 65536u];
    BOOLEAN any = FALSE;
    const UINT32 hl = hdr_len(d);
    while (virtq_pop(d, q, &c)) {
        UINT32 n = 0;
        BOOLEAN ok = TRUE;
        for (UINT16 i = 0; i < c.n && ok; i++) {
            if (c.b[i].write) continue;
            UINT32 k = c.b[i].len;
            if (n + k > sizeof buf) { ok = FALSE; break; }
            ok = virtio_read_guest(c.b[i].addr, buf + n, k);
            n += k;
        }
        if (ok && n > hl && host_net_available()) {
            host_net_tx(buf + hl, n - hl);
            g_tx++;
        }
        virtq_push(d, q, c.head, 0);
        any = TRUE;
    }
    if (any) virtq_notify_guest(d, q);
}

/* ---- RX ---- */
/* one frame into one posted chain — FALSE = no buffer posted (the frame is kept) */
static BOOLEAN rx_deliver(virtio_dev_t *d, const UINT8 *frame, UINT32 len)
{
    virtq_chain_t c;
    if (!(d->status & VIRTIO_S_DRIVER_OK) || !d->q[0].enabled) return FALSE;
    if (!virtq_pop(d, 0, &c)) return FALSE;
    UINT8 hdr[NET_HDR_MODERN];
    const UINT32 hl = hdr_len(d);
    memset(hdr, 0, sizeof hdr);
    if (hl == NET_HDR_MODERN) hdr[10] = 1;              /* num_buffers = 1 (le16) */
    /* the header, then the frame, across the chain's writable buffers */
    UINT32 put = 0, total = hl + len;
    for (UINT16 i = 0; i < c.n && put < total; i++) {
        if (!c.b[i].write) continue;
        UINT32 room = c.b[i].len, at = 0;
        while (room && put < total) {
            const UINT8 *src = put < hl ? hdr + put : frame + (put - hl);
            UINT32 k = put < hl ? hl - put : total - put;
            if (k > room) k = room;
            if (!virtio_write_guest(c.b[i].addr + at, src, k)) { room = 0; break; }
            at += k; room -= k; put += k;
        }
    }
    if (put < total) g_rx_drop++;                       /* buffer too small — the guest gets what fit (as QEMU without MRG) */
    virtq_push(d, 0, c.head, put);
    g_rx++;
    return TRUE;
}

static void net_rx_wake(void)                           /* backend thread */
{
    if (g_poll_h >= 0 && !__atomic_exchange_n(&g_urgent, 1, __ATOMIC_SEQ_CST))
        timer_fire_now(g_poll_h);                       /* §fire-now — not the next NET_POLL_US tick */
}
static void net_rx_idle(void)                           /* ★before the drain: a frame that lands after it must wake us again */
{
    if (g_poll_h < 0 || !__atomic_load_n(&g_urgent, __ATOMIC_SEQ_CST)) return;
    timer_set_lazy(g_poll_h, TRUE);
    __atomic_store_n(&g_urgent, 0, __ATOMIC_SEQ_CST);
}

static void net_rx_retry(void)                          /* something is left — every NET_POLL_US until it goes */
{
    __atomic_store_n(&g_urgent, 1, __ATOMIC_SEQ_CST);
    timer_set_lazy(g_poll_h, FALSE);
}

static void net_rx_deliver(virtio_dev_t *d);
static void net_rx_poll(void *arg, UINT64 sched)          /* BSP timer — §virtio-lock: the queues under the device's lock */
{
    (void)arg; (void)sched;
    virtio_dev_t *d = g_net;
    if (!d || !host_net_available()) { net_rx_idle(); return; }
    virtio_lock(d);
    net_rx_deliver(d);
    virtio_unlock(d);
}
static void net_rx_deliver(virtio_dev_t *d)
{
    BOOLEAN any = FALSE;
    net_rx_idle();
    if (g_held_len) {
        if (!rx_deliver(d, g_held, g_held_len)) { net_rx_retry(); return; }  /* still no buffer (the driver's next post fires us too) */
        g_held_len = 0; any = TRUE;
    }
    int burst;
    for (burst = 0; burst < 1024; burst++) {          /* bounded by the posted buffers (ring 256) */
        UINT8 f[NET_FRAME_MAX];
        UINTN n = sizeof f;
        if (!host_net_poll(f, &n)) break;
        if (!n) continue;
        if (!rx_deliver(d, f, (UINT32)n)) { memcpy(g_held, f, n); g_held_len = (UINT32)n; net_rx_retry(); break; }
        any = TRUE;
    }
    if (burst == 1024) net_rx_retry();
    if (any) virtq_notify_guest(d, 0);
}

static void net_notify(virtio_dev_t *d, UINT16 q)
{
    if (q == 1) { net_tx(d, q); return; }
    if (q == 0 && g_held_len) timer_fire_now(g_poll_h); /* the driver posted receive buffers — a held frame can go */
}
static void net_reset(virtio_dev_t *d) { (void)d; g_held_len = 0; }

static const virtio_dev_ops_t k_net = {
    .name = "net", .device_id = VIRTIO_ID_NET, .pci_class = 0x0200,   /* network · Ethernet */
    .features = (1ull << VIRTIO_NET_F_MAC) | (1ull << VIRTIO_NET_F_STATUS),
    .nq = 2, .qmax = NET_QMAX, .cfg_size = 8,
    .cfg_read = net_cfg_read,
    .notify = net_notify,
    .reset = net_reset,
};

void virtio_net_init(void)
{
    const setup_cfg_t *sc = setup_cfg_get();
    if (!sc || !devcfg_nic_virtio(&sc->devs) || !setup_virtio_on(sc)) return;   /* §virtio-opt */
    if (host_net_available()) host_net_get_mac(g_mac);
    else { g_mac[0] = 0x52; g_mac[1] = 0x54; g_mac[2] = 0x00; g_mac[3] = 0x12; g_mac[4] = 0x34; g_mac[5] = 0x56; }
    g_net = virtio_pci_add(&k_net, NULL);
    if (!g_net) return;
    {   const char *e = getenv("NET_POLL_US");                  /* the NE2000's knob — here only the lazy fallback cadence */
        UINT64 us = e ? (UINT64)atoi(e) : 10000;
        if (us < 100) us = 100;
        if (us > 1000000) us = 1000000;
        g_poll_h = timer_register_bsp(net_rx_poll, NULL, us);
        host_net_set_rx_notify(net_rx_wake);               /* one NIC on the backend — the NE2000 is not brought up then (machine.c) */
    }
    serial_printf("[virtio-net] MAC %02x:%02x:%02x:%02x:%02x:%02x · backend %a\n",
                  (UINT64)g_mac[0], (UINT64)g_mac[1], (UINT64)g_mac[2], (UINT64)g_mac[3], (UINT64)g_mac[4], (UINT64)g_mac[5],
                  host_net_available() ? "up" : "absent");
}
