/*
 * host/net_tunnel.c — raw-L2-over-UDP host network backend (the IPX tunnel).
 *
 * WHY THIS EXISTS ────────────────────────────────────────────────────────────
 * libslirp is a TCP/IP NAT: it terminates the guest's IP conversation and
 * re-originates it from a host socket, so it must understand every protocol it
 * carries — and `slirp_input()` silently drops every ethertype that is not
 * ARP/IP/IPv6.  IPX (0x8137, or 802.3 raw / 802.2 LLC / SNAP) therefore never
 * leaves the machine, and two DOS boxes can never see each other.
 *
 * This backend does the opposite of a NAT: it does not look inside.  A frame
 * from the guest NIC is stuffed into a UDP datagram verbatim and shipped; the
 * far side hands the identical bytes to its own NE2000.  Because the envelope
 * is ordinary UDP, it goes wherever IP goes — past the router, over wifi,
 * across the internet — which is exactly the reach IPX itself does not have
 * (no router forwards ethertype 0x8137).
 *
 * TWO CANONS, BECAUSE OURS IS NEITHER ────────────────────────────────────────
 *   - Topology from DOSBox (`src/hardware/network/ipxserver.cpp`): one instance
 *     is the server; everyone else connects to it; the server re-floods what it
 *     receives to all the others.  A star, i.e. a hub lifted onto IP.  Games
 *     find each other by BROADCAST and a router never forwards one, so a
 *     unicast-only tunnel leaves two connected nodes unable to see each other
 *     in the game's player list — the relay is not an optimization, it is the
 *     feature.
 *   - Framing from QEMU (`net/socket.c`, `-netdev socket`): in the datagram
 *     mode the whole UDP payload IS the Ethernet frame — no length prefix
 *     (that exists only in QEMU's TCP mode, where the stream needs framing).
 *
 * What we deliberately do NOT copy from DOSBox: it hooks the guest's INT 7Ah
 * and hands DOS a fake IPX driver, and its "node address" is really the
 * client's IP:port.  We can't — the guest owns a real NE2000 and a real packet
 * driver (device-separation), so our addresses are honest 48-bit MACs and the
 * relay decides by nothing at all: it floods.  With the 2–8 nodes a DOS game
 * has, flooding is a hub, is correct, and needs no MAC table to go stale.
 *
 * SETTINGS ──────────────────────────────────────────────────────────────────
 *   SETUP.INI [network] ipx_tunnel = server[:<port>]   run the relay here (this node plays too)
 *                       ipx_tunnel = <host>[:<port>]   join a relay
 *                       ipx_tunnel = off               (default)
 *   DBG_CLASSES=IPX                             2 s counter summary
 * Default port 213 (IANA "ipx", the port DOSBox uses).  Off by default — then
 * this file costs nothing and the machine behaves exactly as it did before the
 * tunnel existed.
 *
 * Linux-only (pthread + BSD sockets), same as the SLIRP backend.
 */
#include "net.h"          /* host_net_rx_notify — §net-rx-wake */
#include "net_backend.h"
#include "tools/debug/debug_printf.h"   /* DBG_CLS_NET / DBG_CLS_IPX */

#include <pthread.h>
#ifdef _WIN32
/* §win-tunnel — the same UDP socket through Winsock: WSAPoll · closesocket · a non-inheritable socket (the execv of a
 * reset is CreateProcess with inheritance — the reason for SOCK_CLOEXEC below holds here too) */
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET tun_sock_t;
#define TUN_BAD           INVALID_SOCKET
#define tun_close(s)      closesocket(s)
#define tun_err()         WSAGetLastError()
#else
#include <poll.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
typedef int tun_sock_t;
#define TUN_BAD           (-1)
#define tun_close(s)      close(s)
#define tun_err()         errno
#endif
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>

#define TUN_FRAME_MAX    1600
#define TUN_RING_DEPTH   256
#define TUN_MAX_PEERS    16
#define TUN_DEFAULT_PORT 213
#define TUN_HELLO_MS     5000     /* keepalive: registers us, and keeps a NAT
                                   * binding alive if we sit behind one */
#define TUN_PEER_IDLE_MS 60000    /* forget a peer we have not heard from */

typedef struct { uint8_t data[TUN_FRAME_MAX]; int len; } tframe_t;

static struct {
    tframe_t        buf[TUN_RING_DEPTH];
    int             head, tail;
    pthread_mutex_t lk;
} g_rx;

typedef struct {
    struct sockaddr_in addr;
    int64_t            last_ms;
    int                used;
} peer_t;

static tun_sock_t          g_fd = TUN_BAD;
static int                 g_available;
static int                 g_is_server;
static struct sockaddr_in  g_server;        /* client mode: where we send */
static peer_t              g_peers[TUN_MAX_PEERS];
static pthread_mutex_t     g_peers_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_t           g_thread;
static volatile int        g_running;

static struct {
    unsigned long tx, tx_err, rx, rx_ringfull, rx_deliver, relayed, hello_rx;
} g_st;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ------------------------------- rx ring ------------------------------ */

static int rx_push(const void *d, int len)
{
    if (len > TUN_FRAME_MAX) len = TUN_FRAME_MAX;
    pthread_mutex_lock(&g_rx.lk);
    int nh = (g_rx.head + 1) % TUN_RING_DEPTH;
    if (nh == g_rx.tail) { pthread_mutex_unlock(&g_rx.lk); return 0; }
    memcpy(g_rx.buf[g_rx.head].data, d, (size_t)len);
    g_rx.buf[g_rx.head].len = len;
    g_rx.head = nh;
    pthread_mutex_unlock(&g_rx.lk);
    return 1;
}

static int rx_pop(tframe_t *out)
{
    pthread_mutex_lock(&g_rx.lk);
    if (g_rx.head == g_rx.tail) { pthread_mutex_unlock(&g_rx.lk); return 0; }
    *out = g_rx.buf[g_rx.tail];
    g_rx.tail = (g_rx.tail + 1) % TUN_RING_DEPTH;
    pthread_mutex_unlock(&g_rx.lk);
    return 1;
}

/* ------------------------------- peers -------------------------------- */

static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* Server: any datagram registers (or refreshes) its sender.  A client's first
 * act is a zero-length hello, so a node that has not transmitted a frame yet is
 * still in the flood set — otherwise the very first broadcast of a game
 * ("who is out there?") would go to an empty table. */
static void peer_touch(const struct sockaddr_in *from)
{
    int64_t t = now_ms();
    pthread_mutex_lock(&g_peers_lk);
    int free_slot = -1;
    for (int i = 0; i < TUN_MAX_PEERS; i++) {
        if (g_peers[i].used) {
            if (same_addr(&g_peers[i].addr, from)) {
                g_peers[i].last_ms = t;
                pthread_mutex_unlock(&g_peers_lk);
                return;
            }
        } else if (free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) {
        g_peers[free_slot].addr    = *from;
        g_peers[free_slot].last_ms = t;
        g_peers[free_slot].used    = 1;
        fprintf(stderr, "[ipxtun] peer joined: %s:%u\n",
                inet_ntoa(from->sin_addr), (unsigned)ntohs(from->sin_port));
    } else {
        fprintf(stderr, "[ipxtun] peer table full (%d) — dropping %s:%u\n",
                TUN_MAX_PEERS, inet_ntoa(from->sin_addr),
                (unsigned)ntohs(from->sin_port));
    }
    pthread_mutex_unlock(&g_peers_lk);
}

static void peer_age(void)
{
    int64_t t = now_ms();
    pthread_mutex_lock(&g_peers_lk);
    for (int i = 0; i < TUN_MAX_PEERS; i++) {
        if (g_peers[i].used && t - g_peers[i].last_ms > TUN_PEER_IDLE_MS) {
            fprintf(stderr, "[ipxtun] peer left: %s:%u (idle)\n",
                    inet_ntoa(g_peers[i].addr.sin_addr),
                    (unsigned)ntohs(g_peers[i].addr.sin_port));
            g_peers[i].used = 0;
        }
    }
    pthread_mutex_unlock(&g_peers_lk);
}

/* Flood one frame to every registered peer except `skip` (NULL = all).
 * `skip` is how a relayed frame avoids going back to the station that sent it —
 * a hub does not echo a port to itself. */
static void peers_flood(const void *d, int len, const struct sockaddr_in *skip)
{
    pthread_mutex_lock(&g_peers_lk);
    for (int i = 0; i < TUN_MAX_PEERS; i++) {
        if (!g_peers[i].used) continue;
        if (skip && same_addr(&g_peers[i].addr, skip)) continue;
        ssize_t n = sendto(g_fd, d, (size_t)len, 0,
                           (struct sockaddr *)&g_peers[i].addr,
                           sizeof g_peers[i].addr);
        if (n < 0) g_st.tx_err++;
    }
    pthread_mutex_unlock(&g_peers_lk);
}

/* ------------------------------ rx thread ----------------------------- */

static void *tunnel_main(void *arg)
{
    (void)arg;
    int64_t next_hello = 0, next_age = 0, next_diag = 0;

    while (g_running) {
#ifdef _WIN32
        WSAPOLLFD pfd = { .fd = g_fd, .events = POLLRDNORM, .revents = 0 };
        int r = WSAPoll(&pfd, 1, 500);
        if (r > 0 && (pfd.revents & POLLRDNORM)) {
#else
        struct pollfd pfd = { .fd = g_fd, .events = POLLIN, .revents = 0 };
        int r = poll(&pfd, 1, 500);

        if (r > 0 && (pfd.revents & POLLIN)) {
#endif
            uint8_t buf[TUN_FRAME_MAX];
            struct sockaddr_in from;
            socklen_t flen = sizeof from;
            ssize_t n = recvfrom(g_fd, (char *)buf, sizeof buf, 0,
                                 (struct sockaddr *)&from, &flen);
            if (n >= 0) {
                if (g_is_server) peer_touch(&from);
                if (n == 0) {
                    g_st.hello_rx++;          /* registration/keepalive only */
                } else {
                    /* A datagram can arrive shorter than a real Ethernet
                     * segment ever is (the far NE2000 pads, but a future peer
                     * or a NAT'd stack might not).  Pad HERE, where the frame
                     * enters our wire — the same rule the SLIRP backend
                     * follows, and for the same reason: the card is right to
                     * reject a runt, so the producer owes the pad. */
                    uint8_t pad[ETH_MIN_FRAME];
                    const void *frame = buf;
                    int fl = (int)n;
                    if (fl < ETH_MIN_FRAME) {
                        memcpy(pad, buf, (size_t)fl);
                        memset(pad + fl, 0, (size_t)(ETH_MIN_FRAME - fl));
                        frame = pad;
                        fl = ETH_MIN_FRAME;
                    }
                    g_st.rx++;
                    net_pcap_frame(frame, fl);
                    if (!rx_push(frame, fl)) g_st.rx_ringfull++;
                    else host_net_rx_notify();          /* §net-rx-wake */
                    if (g_is_server) { peers_flood(frame, fl, &from); g_st.relayed++; }
                }
            }
        }

        int64_t t = now_ms();
        if (!g_is_server && t >= next_hello) {
            next_hello = t + TUN_HELLO_MS;
            if (sendto(g_fd, "", 0, 0,
                       (struct sockaddr *)&g_server, sizeof g_server) < 0)
                g_st.tx_err++;
        }
        if (g_is_server && t >= next_age) { next_age = t + 5000; peer_age(); }
        if (debug_class_is_on(DBG_CLS_IPX) && t >= next_diag) {
            next_diag = t + 2000;
            int np = 0;
            pthread_mutex_lock(&g_peers_lk);
            for (int i = 0; i < TUN_MAX_PEERS; i++) np += g_peers[i].used;
            pthread_mutex_unlock(&g_peers_lk);
            debug_printf(DBG_CLS_IPX, "[ipxtun] %a peers=%d tx=%d(err %d) rx=%d(drop %d) "
                                      "delivered=%d relayed=%d hello=%d\n",
                         g_is_server ? "server" : "client", (INT64)np,
                         (UINT64)g_st.tx, (UINT64)g_st.tx_err, (UINT64)g_st.rx,
                         (UINT64)g_st.rx_ringfull, (UINT64)g_st.rx_deliver,
                         (UINT64)g_st.relayed, (UINT64)g_st.hello_rx);
        }
    }
    return NULL;
}

/* -------------------------------- init -------------------------------- */

/* "host" or "host:port".  A missing host is refused rather than defaulted —
 * a typo should fail loudly, not quietly talk to nobody. */
static int parse_connect(const char *s, struct sockaddr_in *out)
{
    char host[256];
    const char *colon = strrchr(s, ':');
    unsigned port = TUN_DEFAULT_PORT;
    size_t hl;

    if (colon) {
        hl = (size_t)(colon - s);
        port = (unsigned)strtoul(colon + 1, NULL, 10);
    } else {
        hl = strlen(s);
    }
    if (hl == 0 || hl >= sizeof host || port == 0 || port > 65535) return 0;
    memcpy(host, s, hl);
    host[hl] = 0;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return 0;
    memcpy(out, res->ai_addr, sizeof *out);
    out->sin_port = htons((uint16_t)port);
    freeaddrinfo(res);
    return 1;
}

void tunnel_be_init(void)
{
    if (g_available) return;

    /* network.ipx_tunnel: "off" | "server[:<port>]" | "<host>[:<port>]".  One value
     * names one role, so «both roles at once» cannot be written. */
    const char *ipx = net_cfg_ipx();
    const char *srv = NULL, *con = NULL;
    if (!*ipx || !strcmp(ipx, "off")) return;    /* tunnel off — the default */
    if (!strcmp(ipx, "server"))               srv = "";
    else if (!strncmp(ipx, "server:", 7))     srv = ipx + 7;
    else                                      con = ipx;

    pthread_mutex_init(&g_rx.lk, NULL);

    /* ★SOCK_CLOEXEC is load-bearing, not hygiene.  A guest reset makes the VMM
     * re-exec ITSELF in place (src/host/reset.c: "warm reset — re-exec the VMM"),
     * same pid, and an fd without CLOEXEC survives that exec.  The relay's bound
     * socket would then still hold the port when the fresh process tries to bind
     * it, so the tunnel dies on the FIRST guest reboot — and a guest that reboots
     * is the normal case, not an edge one.  Measured: Win95 restarting after a
     * settings change left `bind :13213 failed: Address already in use` and a
     * machine whose IPX silently went nowhere. */
#ifdef _WIN32
    { WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd); }
    g_fd = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
#else
    g_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
#endif
    if (g_fd == TUN_BAD) { fprintf(stderr, "[ipxtun] socket failed (%d)\n", tun_err()); return; }
    {
        /* Belt and braces for the lingering-socket case CLOEXEC cannot cover
         * (a peer process still winding down). */
        int one = 1;
        setsockopt(g_fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    }

    if (srv) {
        unsigned port = (unsigned)strtoul(srv, NULL, 10);
        if (port == 0 || port > 65535) port = TUN_DEFAULT_PORT;
        struct sockaddr_in b;
        memset(&b, 0, sizeof b);
        b.sin_family      = AF_INET;
        b.sin_addr.s_addr = htonl(INADDR_ANY);
        b.sin_port        = htons((uint16_t)port);
        if (bind(g_fd, (struct sockaddr *)&b, sizeof b) < 0) {
            fprintf(stderr, "[ipxtun] bind :%u failed: error %d — THE TUNNEL IS OFF for this "
                            "run; IPX will go nowhere\n", port, tun_err());
            tun_close(g_fd); g_fd = TUN_BAD; return;
        }
        g_is_server = 1;
        printf("[ipxtun] relay server on UDP :%u (raw L2 in UDP; flood topology)\n",
               port);
    } else {
        if (!parse_connect(con, &g_server)) {
            fprintf(stderr, "[ipxtun] network.ipx_tunnel=\"%s\" is not server[:<port>] or <host>[:<port>] "
                            "(or the host does not resolve); tunnel disabled\n", con);
            tun_close(g_fd); g_fd = TUN_BAD; return;
        }
        printf("[ipxtun] client → %s:%u\n",
               inet_ntoa(g_server.sin_addr), (unsigned)ntohs(g_server.sin_port));
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, tunnel_main, NULL) != 0) {
        fprintf(stderr, "[ipxtun] thread create failed\n");
        tun_close(g_fd); g_fd = TUN_BAD; g_running = 0; g_is_server = 0; return;
    }
    g_available = 1;
}

/* ---------------------------- backend seam ---------------------------- */

BOOLEAN tunnel_be_available(void) { return g_available ? TRUE : FALSE; }

BOOLEAN tunnel_be_tx(const void *frame, UINTN len)
{
    if (!g_available) return FALSE;
    g_st.tx++;
    if (g_is_server) {
        /* We are a station on our own hub: our frame goes to every peer.  No
         * local echo — the frame came FROM the local guest. */
        peers_flood(frame, (int)len, NULL);
    } else {
        if (sendto(g_fd, frame, (size_t)len, 0,
                   (struct sockaddr *)&g_server, sizeof g_server) < 0) {
            g_st.tx_err++;
            return FALSE;
        }
    }
    return TRUE;
}

BOOLEAN tunnel_be_poll(void *buf, UINTN *len)
{
    if (!g_available) { if (len) *len = 0; return FALSE; }
    tframe_t f;
    if (!rx_pop(&f)) { if (len) *len = 0; return FALSE; }
    UINTN cap = len ? *len : 0;
    UINTN n = (UINTN)f.len;
    if (n > cap) n = cap;
    memcpy(buf, f.data, n);
    if (len) *len = n;
    g_st.rx_deliver++;
    return TRUE;
}
