/*
 * host/net_bridge.c — L2 bridge host network backend (AF_PACKET).
 *
 * WHERE THIS SITS ───────────────────────────────────────────────────────────
 * Three backends, two axes:
 *
 *   연결 모드 (배타 — 둘 다 IP 를 요구한다)   NAT (net_slirp.c) | 브리지 (여기)
 *   IPX 터널 (직교 — 비-IP 만 요구한다)        off | server | connect
 *
 * NAT terminates the guest's IP and re-originates it from a host socket, so the
 * guest hides behind the host and never touches the wire.  The bridge does the
 * opposite: the guest's frame goes onto the real LAN **unchanged**, with the
 * guest's own MAC, and the guest becomes an ordinary station on that segment —
 * it gets its address from the real router, other machines can address it, and
 * (the reason this round exists) it can speak IPX to a REAL period PC sitting
 * on the same switch.  The UDP tunnel cannot do that: it only reaches other
 * copies of us.
 *
 * WHY NOT libpcap ──────────────────────────────────────────────────────────
 * DOSBox uses libpcap because it must cover Windows(Npcap)/macOS(BPF)/BSD from
 * one API.  That is a PORTABILITY layer, not a mechanism: on Linux libpcap is
 * an AF_PACKET socket underneath.  We are Linux-only and live one line above
 * the syscall boundary by design, so we open the socket ourselves.  No extra
 * library, and the kernel needs nothing beyond CONFIG_PACKET=y (already on;
 * CONFIG_BRIDGE/CONFIG_TUN stay off — we are not making a kernel bridge
 * device, the VMM carries the frames in userspace).
 *
 * THE AXIS SPLIT — KNOW IT BEFORE DEBUGGING ────────────────────────────────
 * AF_PACKET requires **CAP_NET_RAW**:
 *      prun (dev-box, ordinary user) ✗ EPERM     ← the bridge cannot run here
 *      qrun (appliance, VMM is PID 1) ✓
 *      real hardware                  ✓
 * The tunnel is a plain UDP socket and runs anywhere; the bridge is verified on
 * the qrun axis.  An EPERM
 * here is not a defect; it is the dev-box telling you to change axis, and the
 * message says so rather than leaving a silent "no network".
 *
 * PROMISCUOUS IS REQUIRED, AND THE CARD STILL FILTERS ──────────────────────
 * The guest's MAC differs from the host NIC's, so without PACKET_MR_PROMISC the
 * kernel would never hand us frames addressed to the guest.  We then pass
 * EVERYTHING up: ne2k.c implements the DP8390's real RCR address filtering
 * (broadcast/multicast/PAR match/promisc, with a drop_filter counter), which is
 * where a real card filters too — in the card, not before it.  Filtering here
 * would be faster but would break a guest-side sniffer, and it would put a
 * policy that belongs to the device into the backend.
 *
 * KNOBS ────────────────────────────────────────────────────────────────────
 *   SETUP.INI [network] nic_backend = bridge | bridge:<ifname>   bridge onto the first
 *                              real NIC, or onto that host interface
 *   DBG_CLASSES=NET            2 s counter summary
 * Setting it selects BRIDGE MODE, which turns the NAT off — the two cannot
 * coexist (both want the guest's IP frames; two DHCP servers and two default
 * gateways is a machine that half-works in a way nobody can debug).
 */
#include "net.h"          /* host_net_get_mac — the MAC the guest shows */
#include "net_backend.h"
#include "fs/meta.h"
#include "tools/debug/debug_printf.h"   /* DBG_CLS_NET / DBG_CLS_IPX */

#include <pthread.h>
#include <poll.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <stdarg.h>
#include <errno.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>

#define BR_FRAME_MAX   1600
#define BR_RING_DEPTH  512      /* deeper than the tunnel's: a real LAN is noisy
                                 * and we hand every frame to the card */

typedef struct { uint8_t data[BR_FRAME_MAX]; int len; } bframe_t;

static struct {
    bframe_t        buf[BR_RING_DEPTH];
    int             head, tail;
    pthread_mutex_t lk;
} g_rx;

static int          g_fd = -1;
static int          g_available;
static int          g_ifindex;
static char         g_ifname[IFNAMSIZ];
static pthread_t    g_thread;
static volatile int g_running;

static struct {
    unsigned long tx, tx_err, rx, rx_ringfull, rx_deliver, skipped_out;
} g_st;

/* ── §bridge-report ────────────────────────────────────────────────────────
 * On real hardware there is NO way to read the VMM's stderr: appliance-init
 * does not redirect it and the console is taken over by our own display the
 * moment we start.  A bridge that fails therefore looks exactly like "the guest
 * has no network" with no reason attached — and a bare-metal round trip is
 * expensive enough that guessing costs a burn.
 *
 * So the outcome goes to META as /BRIDGE.TXT, the same channel appliance-init
 * uses for /meta/NETINIT.TXT.  Pull the USB, read the file, know why.
 *
 * The file is written whenever the knob was SET — success included.  A report
 * that only appears on failure cannot distinguish "it worked" from "the code
 * never ran". */
#define BRPT_MAX 1024
static char  g_rpt[BRPT_MAX];
static UINTN g_rpt_len;

static void rpt(const char *fmt, ...)
{
    va_list ap;
    if (g_rpt_len >= BRPT_MAX - 1) return;
    va_start(ap, fmt);
    int n = vsnprintf(g_rpt + g_rpt_len, BRPT_MAX - g_rpt_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_rpt_len += (UINTN)n;
    if (g_rpt_len >= BRPT_MAX) g_rpt_len = BRPT_MAX - 1;
}

static void rpt_flush(void)
{
    if (!g_rpt_len) return;
    if (!meta_is_mounted()) {
        fprintf(stderr, "[bridge] META not mounted — /BRIDGE.TXT not written "
                        "(this axis can read stderr instead)\n");
        return;
    }
    meta_write_file("/BRIDGE.TXT", g_rpt, g_rpt_len);
}

/* One line of /sys/class/net/<if>/<what>, trimmed.  Best-effort diagnostics. */
static void sysnet(const char *ifn, const char *what, char *out, size_t n)
{
    char path[64 + IFNAMSIZ];
    FILE *f;
    out[0] = 0;
    snprintf(path, sizeof path, "/sys/class/net/%s/%s", ifn, what);
    if (!(f = fopen(path, "r"))) { snprintf(out, n, "?"); return; }
    if (fgets(out, (int)n, f)) out[strcspn(out, "\r\n")] = 0;
    fclose(f);
}

/* ------------------------------- rx ring ------------------------------ */

static int rx_push(const void *d, int len)
{
    if (len > BR_FRAME_MAX) len = BR_FRAME_MAX;
    pthread_mutex_lock(&g_rx.lk);
    int nh = (g_rx.head + 1) % BR_RING_DEPTH;
    if (nh == g_rx.tail) { pthread_mutex_unlock(&g_rx.lk); return 0; }
    memcpy(g_rx.buf[g_rx.head].data, d, (size_t)len);
    g_rx.buf[g_rx.head].len = len;
    g_rx.head = nh;
    pthread_mutex_unlock(&g_rx.lk);
    return 1;
}

static int rx_pop(bframe_t *out)
{
    pthread_mutex_lock(&g_rx.lk);
    if (g_rx.head == g_rx.tail) { pthread_mutex_unlock(&g_rx.lk); return 0; }
    *out = g_rx.buf[g_rx.tail];
    g_rx.tail = (g_rx.tail + 1) % BR_RING_DEPTH;
    pthread_mutex_unlock(&g_rx.lk);
    return 1;
}

/* ----------------------------- interface ------------------------------ */

/* Is this a REAL card?  `/sys/class/net/<if>/device` is a symlink to the PCI/USB
 * node, so it exists only for actual hardware.
 *
 * ★Filtering by name (skip "lo") is NOT enough.  The kernel creates virtual
 * pseudo-interfaces (e.g. `sit0`, IPv6-in-IPv4) that report carrier at once or
 * sit at carrier=down while being the first name readdir returns — binding one
 * sends the guest's DHCP into a tunnel to nowhere.  A real NIC has a `device`
 * link in sysfs; appliance-init uses the same rule (ifs_now:
 * `[ -e $_i/device ]`). */
static int is_real_nic(const char *ifn)
{
    char p[64];
    snprintf(p, sizeof p, "/sys/class/net/%s/device", ifn);
    return access(p, F_OK) == 0;
}

static void nic_driver(const char *ifn, char *out, size_t n)
{
    char p[64], buf[256];
    ssize_t k;
    out[0] = 0;
    snprintf(p, sizeof p, "/sys/class/net/%s/device/driver", ifn);
    k = readlink(p, buf, sizeof buf - 1);
    if (k <= 0) { snprintf(out, n, "?"); return; }
    buf[k] = 0;
    const char *base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    /* Copy with an explicit bound: the link target is a path of arbitrary length
     * and the compiler cannot see that its last component is short. */
    size_t bl = strlen(base);
    if (bl >= n) bl = n - 1;
    memcpy(out, base, bl);
    out[bl] = 0;
}

/* Choose the interface to bridge onto: a real card, preferring one whose link is
 * already up.
 *
 * ★Carrier is a PREFERENCE, not a requirement, and that asymmetry is deliberate.
 * A PHY takes seconds to autonegotiate (measured: r8169 six seconds) while the
 * VMM starts in about two, so demanding carrier at this moment would refuse a
 * perfectly good card for being slow.  Binding a down-but-real card is fine —
 * frames simply start flowing when the link comes up, long before the guest OS
 * finishes booting and asks for DHCP.
 * What we must NEVER do is fall back to something that is not a card at all.
 *
 * Returns 1 = real card with carrier, 2 = real card, link still down, 0 = none. */
static int pick_iface(char *out, size_t n)
{
    DIR *d = opendir("/sys/class/net");
    struct dirent *e;
    char first[IFNAMSIZ] = "";
    int found = 0;

    if (!d) return 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
        /* A name that does not fit IFNAMSIZ cannot be a real interface — skip it
         * rather than truncate, because a truncated name would name a DIFFERENT
         * interface (or none) and the failure would show up as "no traffic". */
        size_t nl = strlen(e->d_name);
        if (nl == 0 || nl >= IFNAMSIZ) continue;
        if (!is_real_nic(e->d_name)) continue;      /* ← the sit0 filter */

        if (!first[0]) memcpy(first, e->d_name, nl + 1);

        char path[64], buf[8] = "";
        FILE *f;
        snprintf(path, sizeof path, "/sys/class/net/%s/carrier", e->d_name);
        if ((f = fopen(path, "r"))) {
            if (fgets(buf, sizeof buf, f) && buf[0] == '1') {
                if (nl < n) { memcpy(out, e->d_name, nl + 1); found = 1; }
            }
            fclose(f);
        }
        if (found) break;
    }
    closedir(d);
    if (!found && first[0] && strlen(first) < n) {
        memcpy(out, first, strlen(first) + 1);
        found = 2;
    }
    return found;
}

/* ------------------------------ rx thread ----------------------------- */

static void *bridge_main(void *arg)
{
    (void)arg;
    int64_t ticks = 0;

    while (g_running) {
        struct pollfd pfd = { .fd = g_fd, .events = POLLIN, .revents = 0 };
        int r = poll(&pfd, 1, 500);

        if (r > 0 && (pfd.revents & POLLIN)) {
            uint8_t buf[BR_FRAME_MAX];
            struct sockaddr_ll from;
            socklen_t flen = sizeof from;
            ssize_t n = recvfrom(g_fd, buf, sizeof buf, 0,
                                 (struct sockaddr *)&from, &flen);
            if (n > 0) {
                /* What this PC sends (PACKET_OUTGOING): the guest's own frames would be an echo of everything it says —
                 * an IPX broadcast then loops, and the guest cannot tell it from a peer.  But another machine of ours that
                 * runs beside this one sends from this PC too, and no switch sends those frames back (2026-12-31 user:
                 * several machines on one network) — so what has another card's address goes in. */
                if (from.sll_pkttype == PACKET_OUTGOING) {
                    UINT8 me[6];
                    host_net_get_mac(me);
                    if (n < 12 || !memcmp(buf + 6, me, 6)) { g_st.skipped_out++; continue; }
                }

                uint8_t pad[ETH_MIN_FRAME];
                const void *frame = buf;
                int fl = (int)n;
                if (fl < ETH_MIN_FRAME) {          /* same rule as the other backends */
                    memcpy(pad, buf, (size_t)fl);
                    memset(pad + fl, 0, (size_t)(ETH_MIN_FRAME - fl));
                    frame = pad;
                    fl = ETH_MIN_FRAME;
                }
                g_st.rx++;
                net_pcap_frame(frame, fl);
                if (!rx_push(frame, fl)) g_st.rx_ringfull++;
                else host_net_rx_notify();          /* §net-rx-wake */
            }
        }

        if (++ticks % 4 == 0)
            debug_printf(DBG_CLS_NET, "[bridge] %a tx=%d(err %d) rx=%d(drop %d) "
                                      "delivered=%d own_tx_skipped=%d\n",
                         g_ifname, (UINT64)g_st.tx, (UINT64)g_st.tx_err, (UINT64)g_st.rx,
                         (UINT64)g_st.rx_ringfull, (UINT64)g_st.rx_deliver,
                         (UINT64)g_st.skipped_out);
    }
    return NULL;
}

/* -------------------------------- init -------------------------------- */

/* TRUE when the knob selects bridge mode.  The demux asks BEFORE bringing any
 * backend up, because bridge and NAT are exclusive and it must not start SLIRP
 * only to tear it down. */
/* network.nic_backend → the interface to bridge onto: NULL = not bridge mode,
 * "auto" = the first real NIC, else that interface name. */
static const char *bridge_want(void)
{
    const char *m = net_cfg_mode();
    if (!strcmp(m, "bridge")) return "auto";
    if (!strncmp(m, "bridge:", 7) && m[7]) return m + 7;
    if (strcmp(m, "nat"))
        fprintf(stderr, "[bridge] network.nic_backend=\"%s\" is not nat | bridge | "
                        "bridge:<ifname> — staying on NAT\n", m);
    return NULL;
}

BOOLEAN bridge_be_selected(void)
{
    return bridge_want() ? TRUE : FALSE;
}

void bridge_be_init(void)
{
    if (g_available) return;
    const char *want = bridge_want();
    if (!want) return;

    pthread_mutex_init(&g_rx.lk, NULL);
    rpt("OS Adapter — L2 bridge (network.nic_backend=%s)\n", net_cfg_mode());

    if (!strcmp(want, "auto")) {
        /* Only when there is no card AT ALL do we wait: a built-in driver can
         * probe after we start, and "driver still binding" must not read as
         * "this machine has no NIC".  A card that exists but has no carrier is
         * NOT worth waiting for — we bind it and the link arrives on its own. */
        int how = pick_iface(g_ifname, sizeof g_ifname);
        for (int w = 0; !how && w < 5; w++) {
            struct timespec ts = { 1, 0 };
            nanosleep(&ts, NULL);
            how = pick_iface(g_ifname, sizeof g_ifname);
        }
        if (!how) {
            fprintf(stderr, "[bridge] network.nic_backend=bridge found no real NIC "
                            "(a card with a /sys/class/net/*/device node) — bridge "
                            "disabled, the guest has NO network\n");
            rpt("FAIL  no real NIC found after 5s (pseudo-interfaces like sit0 do\n"
                "      not count — no driver bound to a card?)\n"
                "      the guest has NO network — the bridge does not fall back to NAT\n");
            rpt_flush();
            return;
        }
        fprintf(stderr, "[bridge] auto-selected %s%s\n", g_ifname,
                how == 2 ? " (link still down — the PHY is probably negotiating)" : "");
        rpt("iface %s (auto, real NIC%s)\n", g_ifname,
            how == 2 ? ", link still DOWN — normal if the PHY is still negotiating"
                     : ", carrier up");
    } else {
        snprintf(g_ifname, sizeof g_ifname, "%s", want);
        rpt("iface %s (named explicitly)%s\n", g_ifname,
            is_real_nic(g_ifname) ? ""
            : "  ★NOT a real card (no /sys/class/net/*/device) — a pseudo-interface"
              " like sit0 carries nothing");
    }
    {
        char c[32], o[32], a[64], drv[32];
        sysnet(g_ifname, "carrier",   c, sizeof c);
        sysnet(g_ifname, "operstate", o, sizeof o);
        sysnet(g_ifname, "address",   a, sizeof a);
        nic_driver(g_ifname, drv, sizeof drv);
        rpt("      driver=%s carrier=%s operstate=%s host_mac=%s\n",
            drv, c[0] ? c : "-", o, a);
    }

    /* SOCK_CLOEXEC: a guest reset re-execs the VMM in place (src/host/reset.c),
     * and an fd without it survives that exec.  The tunnel lost its port to
     * exactly this; a packet socket would leak an fd per reset. */
    g_fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
    if (g_fd < 0) {
        if (errno == EPERM || errno == EACCES)
            fprintf(stderr, "[bridge] AF_PACKET needs CAP_NET_RAW — this is the "
                            "dev-box (prun) axis, where the bridge CANNOT run.  Use "
                            "qrun/real hardware, or network.ipx_tunnel for the UDP tunnel.  "
                            "Bridge disabled; the guest has NO network.\n");
        else
            fprintf(stderr, "[bridge] socket(AF_PACKET): %s\n", strerror(errno));
        rpt("FAIL  socket(AF_PACKET): %s\n", strerror(errno));
        if (errno == EPERM || errno == EACCES)
            rpt("      needs CAP_NET_RAW.  On the appliance the VMM is PID 1 and has it;\n"
                "      on a dev-box: sudo setcap cap_net_raw+ep build/kvm-vmm\n");
        rpt("      the guest has NO network — the bridge does not fall back to NAT\n");
        rpt_flush();
        return;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", g_ifname);
    if (ioctl(g_fd, SIOCGIFINDEX, &ifr) < 0) {
        fprintf(stderr, "[bridge] no such interface '%s': %s — bridge disabled\n",
                g_ifname, strerror(errno));
        rpt("FAIL  no such interface '%s': %s\n", g_ifname, strerror(errno));
        rpt("      the guest has NO network — the bridge does not fall back to NAT\n");
        rpt_flush();
        close(g_fd); g_fd = -1; return;
    }
    g_ifindex = ifr.ifr_ifindex;

    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof sll);
    sll.sll_family   = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex  = g_ifindex;
    if (bind(g_fd, (struct sockaddr *)&sll, sizeof sll) < 0) {
        fprintf(stderr, "[bridge] bind %s: %s — bridge disabled\n",
                g_ifname, strerror(errno));
        rpt("FAIL  bind %s: %s\n", g_ifname, strerror(errno));
        rpt("      the guest has NO network — the bridge does not fall back to NAT\n");
        rpt_flush();
        close(g_fd); g_fd = -1; return;
    }

    /* Promiscuous — without it the kernel drops everything addressed to the
     * guest's MAC, which is not the host NIC's.  PACKET_ADD_MEMBERSHIP is
     * refcounted and undone when the socket closes, so we never leave the
     * interface promiscuous behind us. */
    struct packet_mreq mr;
    memset(&mr, 0, sizeof mr);
    mr.mr_ifindex = g_ifindex;
    mr.mr_type    = PACKET_MR_PROMISC;
    if (setsockopt(g_fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr) < 0) {
        fprintf(stderr, "[bridge] promisc on %s failed: %s — the guest would only "
                        "see broadcasts; bridge disabled\n", g_ifname, strerror(errno));
        rpt("FAIL  promiscuous on %s: %s\n", g_ifname, strerror(errno));
        rpt("      without it the kernel drops every frame addressed to the guest\n");
        rpt_flush();
        close(g_fd); g_fd = -1; return;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, bridge_main, NULL) != 0) {
        fprintf(stderr, "[bridge] thread create failed\n");
        rpt("FAIL  rx thread create failed\n");
        rpt_flush();
        close(g_fd); g_fd = -1; g_running = 0; return;
    }
    g_available = 1;
    {
        UINT8 m[6];
        host_net_get_mac(m);
        rpt("OK    bridged on %s (ifindex %d, promiscuous)\n", g_ifname, g_ifindex);
        const char *src = host_net_mac_source();
        rpt("      guest MAC %02x:%02x:%02x:%02x:%02x:%02x [%s] — it takes its OWN DHCP\n",
            m[0], m[1], m[2], m[3], m[4], m[5],
            src ? src : "built-in default — SHARED by every installation");
        rpt("      lease from the real router, so its address is on the host's\n"
            "      subnet but is NOT the host's address.  NAT is OFF in this mode.\n");
        rpt_flush();
    }
    printf("[bridge] L2 bridge on %s (ifindex %d, promisc) — the guest is a "
           "station on the real LAN\n", g_ifname, g_ifindex);
}

/* ---------------------------- backend seam ---------------------------- */

BOOLEAN bridge_be_available(void) { return g_available ? TRUE : FALSE; }

BOOLEAN bridge_be_tx(const void *frame, UINTN len)
{
    if (!g_available) return FALSE;
    struct sockaddr_ll to;
    memset(&to, 0, sizeof to);
    to.sll_family  = AF_PACKET;
    to.sll_ifindex = g_ifindex;
    to.sll_halen   = 6;
    memcpy(to.sll_addr, frame, 6);          /* destination MAC, from the frame */
    g_st.tx++;
    if (sendto(g_fd, frame, (size_t)len, 0, (struct sockaddr *)&to, sizeof to) < 0) {
        g_st.tx_err++;
        return FALSE;
    }
    return TRUE;
}

BOOLEAN bridge_be_poll(void *buf, UINTN *len)
{
    if (!g_available) { if (len) *len = 0; return FALSE; }
    bframe_t f;
    if (!rx_pop(&f)) { if (len) *len = 0; return FALSE; }
    UINTN cap = len ? *len : 0;
    UINTN n = (UINTN)f.len;
    if (n > cap) n = cap;
    memcpy(buf, f.data, n);
    if (len) *len = n;
    g_st.rx_deliver++;
    return TRUE;
}
