/*
 * host/net_slirp.c — user-mode (SLIRP) host network backend for the pivot.
 *
 * Satisfies the host/net.h host-net seam (the guest NE2000 model, ne2k.c, calls
 * it) over libslirp instead of the bare-metal iPXE e1000 driver (§5.1 REMOVE).
 * SLIRP gives the guest a self-contained NAT'd network — a virtual gateway
 * (10.0.2.2), DHCP server (lease from 10.0.2.15), and DNS (10.0.2.3) — so the
 * user configures networking entirely INSIDE the guest OS (packet driver + a
 * TCP/IP stack) with zero host-side setup (no bridge, no tap, no root).  This is
 * QEMU's "-net user" model.
 *
 * Threading: libslirp is NOT thread-safe, so ALL slirp_* calls are confined to a
 * single dedicated thread (slirp_main).  The guest-side seam hands off across the
 * thread boundary via two lock-protected frame rings:
 *   - slirp_be_tx (vCPU thread)  -> g_tx ring -> slirp_input   (on slirp thread)
 *   - send_packet (slirp thread) -> g_rx ring -> slirp_be_poll (rx-poll thread)
 * A wake eventfd kicks the slirp thread out of poll() when the guest transmits.
 *
 * Linux (libslirp + pthread) and Windows (§win-slirp: libslirp hands out SOCKETs — the slirp thread waits in
 * WSAPoll, and its wake is a loopback UDP socket instead of an eventfd); the EFI build filters this file out.
 */
#include "net.h"
#include "net_backend.h"
#include "tools/debug/debug_printf.h"   /* DBG_CLS_NET / DBG_CLS_IPX */

#include <slirp/libslirp.h>
#include <pthread.h>
#ifdef _WIN32
#include <winsock2.h>                   /* WSAPoll · POLLIN … (not host/win/include/poll.h — that one is for fds) */
#else
#include <poll.h>
#include <sys/eventfd.h>
#endif
#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <sys/time.h>

#define FRAME_MAX   1600
#define RING_DEPTH  256
#define MAX_PFDS    256

typedef struct { UINT8 data[FRAME_MAX]; int len; } frame_t;
typedef struct {
    frame_t         buf[RING_DEPTH];
    int             head, tail;
    pthread_mutex_t lk;
} ring_t;

static Slirp        *g_slirp;
static int           g_available;
static int           g_wakefd = -1;
static pthread_t     g_thread;
static volatile int  g_running;
static ring_t        g_tx, g_rx;   /* guest->slirp ; slirp->guest */

/* App-managed SLIRP timers (touched only on the slirp thread, plus during
 * slirp_new on the init thread before the thread starts — no overlap). */
typedef struct stimer {
    SlirpTimerCb    cb;
    void           *opaque;
    int64_t         expire_ms;
    int             armed;
    struct stimer  *next;
} stimer_t;
static stimer_t     *g_timers;

/* ------------------------------- pcap tap -----------------------------
 *
 * §net-pcap — 프레임을 볼 수단.  기본 OFF 이고, 켜는 것은 `NET_PCAP=<path>`
 * 하나다.  덤프는 **libpcap savefile**(linktype EN10MB) 이라 Wireshark 가 그대로
 * 연다 — 자체 포맷을 만들지 않는다.
 *
 * 탭 자리는 «슬립이 본 전선» 이다:
 *   TX  host_net_tx     — 게스트 NIC 이 내보낸 것 (demux 에서 찍는다: 분류 전
 *                         이라 NAT 으로 갈 것도 터널로 갈 것도 한 파일에 남는다)
 *   RX  cb_send_packet  — SLIRP 가 게스트에게 주려고 만든 것
 * RX 를 slirp_be_poll 이 아니라 여기서 찍는 이유: g_rx 링이 차서 떨어진 프레임은
 * slirp_be_poll 에 영영 안 나타나므로, 그 자리에서 찍으면 「호스트가 안 보냈다」와
 * 「우리가 떨어뜨렸다」가 구분이 안 된다 — 그 구분이 이 계측의 존재 이유다.
 * 떨군 것은 pcap 에 남고 카운터(g_st.rx_ringfull)가 몇 개인지 말한다.
 *
 * ★핫패스 상시 계측 금지: 노브가 없으면 g_pcap 이 NULL 이라 함수 진입 즉시 반환한다.
 */
static int64_t now_ns(void);   /* defined with the SlirpCb block below */

static FILE            *g_pcap;
static pthread_mutex_t  g_pcap_lk = PTHREAD_MUTEX_INITIALIZER;

static struct {
    unsigned long tx, tx_ringfull, rx, rx_ringfull, rx_deliver;
} g_st;


void net_pcap_open_if_armed(void)
{
    if (g_pcap) return;                    /* idempotent — the demux calls first */
    const char *path = getenv("NET_PCAP");
    if (!path || !*path) return;
    g_pcap = fopen(path, "wb");
    if (!g_pcap) { fprintf(stderr, "[slirp] pcap open failed: %s\n", path); return; }
    /* libpcap global header — microsecond timestamps, EN10MB. */
    const uint32_t magic = 0xa1b2c3d4u, thiszone = 0, sigfigs = 0,
                   snaplen = 65535u, network = 1u;
    const uint16_t vmaj = 2, vmin = 4;
    fwrite(&magic, 4, 1, g_pcap);
    fwrite(&vmaj,  2, 1, g_pcap);
    fwrite(&vmin,  2, 1, g_pcap);
    fwrite(&thiszone, 4, 1, g_pcap);
    fwrite(&sigfigs,  4, 1, g_pcap);
    fwrite(&snaplen,  4, 1, g_pcap);
    fwrite(&network,  4, 1, g_pcap);
    fflush(g_pcap);
    fprintf(stderr, "[slirp] pcap → %s (EN10MB)\n", path);
}

/* One frame into the savefile.  Flushed per record so the file is readable
 * while the run is still going (a live run is the normal case here). */
void net_pcap_frame(const void *d, int len)
{
    if (!g_pcap || len <= 0) return;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint32_t rec[4] = { (uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec,
                        (uint32_t)len, (uint32_t)len };
    pthread_mutex_lock(&g_pcap_lk);
    fwrite(rec, sizeof rec, 1, g_pcap);
    fwrite(d, (size_t)len, 1, g_pcap);
    fflush(g_pcap);
    pthread_mutex_unlock(&g_pcap_lk);
}

/* Counter summary.  Called from the slirp thread's idle path, so it costs
 * nothing when the knob is off. */
static void diag_tick(void)
{
    static int64_t next_ms;
    if (!debug_class_is_on(DBG_CLS_NET)) return;
    int64_t now = now_ns() / 1000000;
    if (now < next_ms) return;
    next_ms = now + 2000;
    debug_printf(DBG_CLS_NET, "[slirp] tx=%d(drop %d) rx=%d(drop %d) delivered=%d\n",
                 (UINT64)g_st.tx, (UINT64)g_st.tx_ringfull, (UINT64)g_st.rx,
                 (UINT64)g_st.rx_ringfull, (UINT64)g_st.rx_deliver);
    /* The demux's split rides the same 2 s tick — one knob, both halves of the
     * picture, so "IP fine but IPX missing" is one line apart from its cause. */
    net_demux_diag();
}

/* ----------------------------- frame rings ---------------------------- */

static int ring_push(ring_t *r, const void *d, int len)
{
    if (len > FRAME_MAX) len = FRAME_MAX;
    pthread_mutex_lock(&r->lk);
    int nh = (r->head + 1) % RING_DEPTH;
    if (nh == r->tail) { pthread_mutex_unlock(&r->lk); return 0; }  /* full → drop */
    memcpy(r->buf[r->head].data, d, (size_t)len);
    r->buf[r->head].len = len;
    r->head = nh;
    pthread_mutex_unlock(&r->lk);
    return 1;
}

static int ring_pop(ring_t *r, frame_t *out)
{
    pthread_mutex_lock(&r->lk);
    if (r->head == r->tail) { pthread_mutex_unlock(&r->lk); return 0; }
    *out = r->buf[r->tail];
    r->tail = (r->tail + 1) % RING_DEPTH;
    pthread_mutex_unlock(&r->lk);
    return 1;
}

/* ----------------------------- SlirpCb -------------------------------- */

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* SLIRP → guest: enqueue for slirp_be_poll.
 *
 * ── net-minframe ───────────────────────────────────────────────────────────
 * ★libslirp hands us the frame exactly as it built it — 58 B for a bare TCP
 * SYN-ACK/ACK, 42 B for an ARP reply.  **A real Ethernet segment never carries
 * those.**  The *transmitting* MAC pads every frame to the 60-byte minimum
 * (64 with FCS), so a sub-60 frame on a real wire is a collision fragment and
 * the DP8390 is right to drop it (`RCR.AR` off = reject runts).
 *
 * libslirp is the peer *station* on our wire, so the padding it does not do
 * belongs **here, where the frame enters the wire** — not inside the NIC.
 * QEMU (`ne2000_receive` → MIN_BUF_SIZE) and 86Box/Bochs (`dp8390_rx_common`:
 * reject below 40, then `if (io_len < 60) io_len = 60`) both patch it up in
 * the device instead; that is emulator convenience for a backend that emits
 * malformed frames, not silicon — and it makes every future NIC model pay the
 * same tax ([[feedback_reference_may_be_convenience_not_silicon]],
 * [[feedback_a_single_device_workaround_hides_a_core_bug]]).
 *
 * Measured (2026-08-22, R9 rung 2): without this every SYN-ACK from SLIRP was
 * 58 B and died in the card's runt check (`[NE2K] … drop runt=`), so the guest
 * never completed a handshake — IE 3 sat on 「연결 중: 10.0.2.2」 retransmitting
 * SYN forever while the wire looked perfectly healthy.  DHCP/NetBIOS never
 * caught it because those frames are all comfortably over 60 bytes. */
/* ETH_MIN_FRAME (60) is in net_backend.h — the tunnel backend owes the same
 * pad for the same reason, so the constant belongs to the seam. */

static ssize_t cb_send_packet(const void *buf, size_t len, void *opaque)
{
    (void)opaque;
    uint8_t pad[ETH_MIN_FRAME];
    const void *frame = buf;
    int flen = (int)len;
    if (len > 0 && len < ETH_MIN_FRAME) {
        memcpy(pad, buf, len);
        memset(pad + len, 0, ETH_MIN_FRAME - len);
        frame = pad;
        flen  = ETH_MIN_FRAME;
    }
    net_pcap_frame(frame, flen);
    g_st.rx++;
    if (!ring_push(&g_rx, frame, flen)) g_st.rx_ringfull++;
    else host_net_rx_notify();          /* §net-rx-wake */
    /* Report what SLIRP asked us to send, not what went on the wire. */
    return (ssize_t)len;
}

static void cb_guest_error(const char *msg, void *opaque)
{
    (void)opaque;
    fprintf(stderr, "[slirp] guest error: %s\n", msg);
}

static int64_t cb_clock_ns(void *opaque) { (void)opaque; return now_ns(); }

static void *cb_timer_new(SlirpTimerCb cb, void *cb_opaque, void *opaque)
{
    (void)opaque;
    stimer_t *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->cb = cb;
    t->opaque = cb_opaque;
    t->next = g_timers;
    g_timers = t;
    return t;
}

static void cb_timer_free(void *timer, void *opaque)
{
    (void)opaque;
    stimer_t **pp = &g_timers;
    while (*pp) {
        if (*pp == timer) { stimer_t *d = *pp; *pp = d->next; free(d); return; }
        pp = &(*pp)->next;
    }
}

static void cb_timer_mod(void *timer, int64_t expire_ms, void *opaque)
{
    (void)opaque;
    stimer_t *t = timer;
    if (!t) return;
    t->expire_ms = expire_ms;
    t->armed = 1;
}

static void cb_register_poll_fd(int fd, void *opaque)   { (void)fd; (void)opaque; }
static void cb_unregister_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }

#ifdef _WIN32
/* §win-slirp — the wake: a UDP socket on 127.0.0.1 connected to itself.  A datagram makes it readable in the
 * same WSAPoll as slirp's sockets (an event object cannot sit in a WSAPoll set). */
static SOCKET g_wakesock = INVALID_SOCKET;
static int wake_open(void)
{
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return -1;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
    struct sockaddr_in a;
    int al = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    u_long nb = 1;
    if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &al) ||
        connect(s, (struct sockaddr *)&a, sizeof a) || ioctlsocket(s, FIONBIO, &nb)) { closesocket(s); return -1; }
    g_wakesock = s;
    return 0;
}
static void wake_drain(void) { char b[64]; while (recv(g_wakesock, b, sizeof b, 0) > 0) {} }
#endif

static void cb_notify(void *opaque)
{
    (void)opaque;
#ifdef _WIN32
    if (g_wakesock != INVALID_SOCKET) send(g_wakesock, "w", 1, 0);
#else
    uint64_t one = 1;
    if (g_wakefd >= 0) { ssize_t w = write(g_wakefd, &one, sizeof one); (void)w; }
#endif
}

static const SlirpCb g_cb = {
    .send_packet        = cb_send_packet,
    .guest_error        = cb_guest_error,
    .clock_get_ns       = cb_clock_ns,
    .timer_new          = cb_timer_new,
    .timer_free         = cb_timer_free,
    .timer_mod          = cb_timer_mod,
    .register_poll_fd   = cb_register_poll_fd,
    .unregister_poll_fd = cb_unregister_poll_fd,
    .notify             = cb_notify,
};

/* ------------------------- poll-set plumbing -------------------------- */

#ifdef _WIN32
/* §win-slirp — WSAPoll takes only the request bits in `events` (POLLRDNORM · POLLRDBAND · POLLWRNORM — an error or
 * hang-up is reported without asking, and POLLPRI / POLLERR / POLLHUP there make the call fail with WSAEINVAL). */
typedef struct { WSAPOLLFD fds[MAX_PFDS]; int n; } pollctx_t;

static short slirp_to_poll(int ev)
{
    short r = 0;
    if (ev & SLIRP_POLL_IN)  r |= POLLRDNORM;
    if (ev & SLIRP_POLL_OUT) r |= POLLWRNORM;
    if (ev & SLIRP_POLL_PRI) r |= POLLRDBAND;
    return r;
}

static int poll_to_slirp(short ev)
{
    int r = 0;
    if (ev & POLLRDNORM) r |= SLIRP_POLL_IN;
    if (ev & POLLWRNORM) r |= SLIRP_POLL_OUT;
    if (ev & POLLRDBAND) r |= SLIRP_POLL_PRI;
    if (ev & POLLERR)    r |= SLIRP_POLL_ERR;
    if (ev & POLLHUP)    r |= SLIRP_POLL_HUP;
    return r;
}

static int add_poll_cb(slirp_os_socket fd, int events, void *opaque)
#else
typedef struct { struct pollfd fds[MAX_PFDS]; int n; } pollctx_t;

static short slirp_to_poll(int ev)
{
    short r = 0;
    if (ev & SLIRP_POLL_IN)  r |= POLLIN;
    if (ev & SLIRP_POLL_OUT) r |= POLLOUT;
    if (ev & SLIRP_POLL_PRI) r |= POLLPRI;
    if (ev & SLIRP_POLL_ERR) r |= POLLERR;
    if (ev & SLIRP_POLL_HUP) r |= POLLHUP;
    return r;
}

static int poll_to_slirp(short ev)
{
    int r = 0;
    if (ev & POLLIN)  r |= SLIRP_POLL_IN;
    if (ev & POLLOUT) r |= SLIRP_POLL_OUT;
    if (ev & POLLPRI) r |= SLIRP_POLL_PRI;
    if (ev & POLLERR) r |= SLIRP_POLL_ERR;
    if (ev & POLLHUP) r |= SLIRP_POLL_HUP;
    return r;
}

static int add_poll_cb(int fd, int events, void *opaque)
#endif
{
    pollctx_t *c = opaque;
    if (c->n >= MAX_PFDS) return -1;
    int i = c->n++;
    c->fds[i].fd = fd;
    c->fds[i].events = slirp_to_poll(events);
    c->fds[i].revents = 0;
    return i;
}

static int get_revents_cb(int idx, void *opaque)
{
    pollctx_t *c = opaque;
    if (idx < 0 || idx >= c->n) return 0;
    return poll_to_slirp(c->fds[idx].revents);
}

static void *slirp_main(void *arg)
{
    (void)arg;
    while (g_running) {
        pollctx_t c;
        /* index 0 = our wake eventfd; slirp's add_poll appends from index 1. */
        c.n = 0;
#ifdef _WIN32
        c.fds[c.n].fd = g_wakesock;
        c.fds[c.n].events = POLLRDNORM;
#else
        c.fds[c.n].fd = g_wakefd;
        c.fds[c.n].events = POLLIN;
#endif
        c.fds[c.n].revents = 0;
        c.n++;

        uint32_t timeout = UINT32_MAX;
#ifdef _WIN32
        slirp_pollfds_fill_socket(g_slirp, &timeout, add_poll_cb, &c);
#else
        slirp_pollfds_fill(g_slirp, &timeout, add_poll_cb, &c);
#endif

        /* Bound the poll timeout by the nearest armed app-timer. */
        int to = (timeout == UINT32_MAX) ? -1 : (int)timeout;
        int64_t now_ms = now_ns() / 1000000;
        for (stimer_t *t = g_timers; t; t = t->next) {
            if (!t->armed) continue;
            int64_t d = t->expire_ms - now_ms;
            if (d < 0) d = 0;
            if (to < 0 || d < to) to = (int)d;
        }

#ifdef _WIN32
        int r = WSAPoll(c.fds, (ULONG)c.n, to);
        slirp_pollfds_poll(g_slirp, r < 0, get_revents_cb, &c);
        if (c.fds[0].revents & POLLRDNORM) wake_drain();
#else
        int r = poll(c.fds, (nfds_t)c.n, to);
        slirp_pollfds_poll(g_slirp, r < 0, get_revents_cb, &c);

        /* Drain the wake eventfd + the guest TX ring into slirp. */
        if (c.fds[0].revents & POLLIN) {
            uint64_t v; ssize_t rd = read(g_wakefd, &v, sizeof v); (void)rd;
        }
#endif
        frame_t f;
        while (ring_pop(&g_tx, &f))
            slirp_input(g_slirp, f.data, f.len);

        diag_tick();

        /* Fire expired app-timers. */
        now_ms = now_ns() / 1000000;
        for (stimer_t *t = g_timers; t; t = t->next) {
            if (t->armed && now_ms >= t->expire_ms) {
                t->armed = 0;
                t->cb(t->opaque);
            }
        }
    }
    return NULL;
}

/* ----------------------------- host/net.h ----------------------------- */

void slirp_be_init(void)
{
    if (g_available) return;


#ifdef _WIN32
    if (wake_open() != 0) { fprintf(stderr, "[slirp] wake socket failed (%d)\n", WSAGetLastError()); return; }
#else
    g_wakefd = eventfd(0, EFD_NONBLOCK);
    if (g_wakefd < 0) { fprintf(stderr, "[slirp] eventfd failed\n"); return; }
#endif
    pthread_mutex_init(&g_tx.lk, NULL);
    pthread_mutex_init(&g_rx.lk, NULL);

    SlirpConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.version          = 1;
    cfg.restricted       = 0;
    cfg.in_enabled       = true;
    cfg.vnetwork.s_addr    = htonl(0x0A000200);  /* 10.0.2.0    */
    cfg.vnetmask.s_addr    = htonl(0xFFFFFF00);  /* 255.255.255.0 */
    cfg.vhost.s_addr       = htonl(0x0A000202);  /* 10.0.2.2  (gateway) */
    cfg.vdhcp_start.s_addr = htonl(0x0A00020F);  /* 10.0.2.15 (first lease) */
    cfg.vnameserver.s_addr = htonl(0x0A000203);  /* 10.0.2.3  (DNS) */
    cfg.if_mtu           = 0;   /* default */
    cfg.if_mru           = 0;

    g_slirp = slirp_new(&cfg, &g_cb, NULL);
    if (!g_slirp) { fprintf(stderr, "[slirp] slirp_new failed\n"); return; }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, slirp_main, NULL) != 0) {
        fprintf(stderr, "[slirp] thread create failed\n");
        slirp_cleanup(g_slirp);
        g_slirp = NULL;
        g_running = 0;
        return;
    }
    g_available = 1;
    printf("[slirp] user-mode net up: guest 10.0.2.15/24, gw 10.0.2.2, dns 10.0.2.3\n");
}

BOOLEAN slirp_be_available(void) { return g_available ? TRUE : FALSE; }

BOOLEAN slirp_be_tx(const void *frame, UINTN len)
{
    if (!g_available) return FALSE;
    /* TX pcap tap is in the demux now — it must see the frames that go out the
     * tunnel too, and it is the only place that still sees the whole stream. */
    g_st.tx++;
    if (!ring_push(&g_tx, frame, (int)len)) { g_st.tx_ringfull++; return FALSE; }
    cb_notify(NULL);   /* kick the slirp thread to drain + slirp_input */
    return TRUE;
}

BOOLEAN slirp_be_poll(void *buf, UINTN *len)
{
    if (!g_available) { if (len) *len = 0; return FALSE; }
    frame_t f;
    if (!ring_pop(&g_rx, &f)) { if (len) *len = 0; return FALSE; }
    UINTN cap = len ? *len : 0;
    UINTN n = (UINTN)f.len;
    if (n > cap) n = cap;
    memcpy(buf, f.data, n);
    if (len) *len = n;
    g_st.rx_deliver++;
    return TRUE;
}
