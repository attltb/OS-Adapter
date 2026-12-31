/*
 * host/net_demux.c — the host-net seam (host/net.h), split across two backends.
 *
 * There are two backends and they run AT THE SAME TIME.  That is possible
 * precisely because the two do
 * different things: SLIRP is a protocol-aware NAT that terminates IP and
 * re-originates it, and it drops every other ethertype on the floor; the tunnel
 * is protocol-blind and just wraps whatever it is handed.  Their frame sets are
 * disjoint, so this file is a fan-out, not a blend — no frame is ever handled
 * by both, and neither backend has to know the other exists.
 *
 *      guest NE2000 ── host_net_tx ──┬─ IP/ARP/IPv6 ─→ slirp_be_tx  ─→ internet
 *                                    └─ everything ──→ tunnel_be_tx ─→ friend
 *                     host_net_poll ←── both backends' rx rings
 *
 * ── the classification rule, and why it is this way round ──────────────────
 * The obvious rule ("recognize IPX and send it to the tunnel") needs all FOUR
 * of Novell's framings — Ethernet II 0x8137, 802.3 raw, 802.2 LLC, SNAP — and
 * gets a silent failure mode: a framing we fail to recognize goes to SLIRP,
 * which drops it without a word.
 *
 * So the rule is inverted: enumerate what the NAT can actually carry
 * (0x0800 / 0x0806 / 0x86DD) and give EVERYTHING ELSE to the tunnel, which
 * does not care what it is.  All four IPX framings then fall out for free,
 * NetBEUI (802.2 LLC — Win95 file sharing between two of our machines) comes
 * along for free too, and there is no "unrecognized" bucket to leak into.
 * The only frames that die here are the ones with no tunnel to go to, and they
 * are counted (`nolink`), not dropped in silence.
 */
#include "net.h"
#include "net_backend.h"
#include "host/runreg.h"
#include "config/setup_cfg.h"   /* [network] mode / ipx / mac */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_NET / DBG_CLS_IPX */

#include "tools/crc32.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#ifdef _WIN32
#include <windows.h>
#endif


static struct {
    unsigned long nat_tx, tun_tx, br_tx, tun_nolink, short_tx;
    unsigned      last_nolink_type;
} g_st;

/* The ethertype/length field.  >= 0x0600 means Ethernet II and the value is a
 * protocol id; below that it is an 802.3 length and the protocol is named by
 * whatever follows (LLC, or Novell's raw 0xFFFF).  We never need to look that
 * far: everything that is not one of the three IP-family types is the tunnel's. */
static unsigned eth_type(const UINT8 *f, UINTN len)
{
    return (len >= 14) ? (unsigned)((f[12] << 8) | f[13]) : 0u;
}

static int is_ip_family(const UINT8 *f, UINTN len)
{
    switch (eth_type(f, len)) {
    case 0x0800:   /* IPv4 */
    case 0x0806:   /* ARP  */
    case 0x86DD:   /* IPv6 */
        return 1;
    default:
        return 0;
    }
}

/* SETUP.INI [network] — or the defaults when there is no SETUP.INI. */
/* The NIC's host-connection options (tools/devspec.py ne2000: backend · ipx_tunnel · mac). */
static const char *or_dflt(const char *v, const char *d) { return (v && v[0]) ? v : d; }
const char *net_cfg_mode(void) { const setup_cfg_t *c = setup_cfg_get(); return c ? or_dflt(devcfg_nic_backend(&c->devs), "nat")  : "nat";  }
const char *net_cfg_ipx(void)  { const setup_cfg_t *c = setup_cfg_get(); return c ? or_dflt(devcfg_nic_ipx(&c->devs), "off")      : "off";  }
const char *net_cfg_mac(void)  { const setup_cfg_t *c = setup_cfg_get(); return c ? or_dflt(devcfg_nic_mac(&c->devs), "auto")     : "auto"; }

void host_net_init(void)
{
    const setup_cfg_t *cfg = setup_cfg_get();
    if (cfg && !devcfg_nic_present(&cfg->devs)) {   /* §absent-dev — no NIC in the machine: no backend, no thread */
        fprintf(stderr, "[netmux] no network card in this machine - the host network stays down\n");
        return;
    }
    net_pcap_open_if_armed();   /* before any backend, so nothing is missed */

    /* ── the mode axis: NAT or bridge, never both ──────────────────────────
     * They are exclusive because they want the SAME frames — the guest's IP.
     * Run both and the guest gets a DHCP answer from the real router AND from
     * libslirp, two default gateways, and a machine that half-works in a way
     * that looks like a device bug.  Ask first, start one. */
    /* §box-baremetal — the box runner (OSA_REMOTE: a window on a desktop OS, run as the user) has no raw access to
     * the LAN: Bridge is a bare-metal option there, and the NIC goes out through NAT (2026-11-26 user: options the
     * box runner cannot give are void in it — the machine keeps its setting for bare metal). */
    const char *box = getenv("OSA_REMOTE");
    BOOLEAN boxed = box && atoi(box) > 0;
    if (boxed && bridge_be_selected())
        fprintf(stderr, "[netmux] Bridge is bare metal only - the box runner uses NAT\n");
    if (!boxed && bridge_be_selected()) {
        bridge_be_init();

        /* ── the overlay axis: the tunnel rides on NAT mode only ───────────
         * A bridge already carries every ethertype onto the real LAN, so with
         * one up the tunnel and the bridge both want the non-IP frames.  Worse,
         * two of our machines on one LAN AND one tunnel would form a loop with
         * no spanning tree to break it.  Refuse rather than pick silently:
         * a wrong topology looks exactly like a working one until a game fails
         * to list a player. */
        if (strcmp(net_cfg_ipx(), "off"))
            fprintf(stderr, "[netmux] network.nic_backend is bridge, so network.ipx_tunnel is refused "
                            "— the bridge already carries IPX onto the real LAN, and "
                            "running both can loop.  Pick one.\n");
    } else {
        slirp_be_init();
        tunnel_be_init();
    }
}

BOOLEAN host_net_available(void)
{
    return (bridge_be_available() || slirp_be_available() ||
            tunnel_be_available()) ? TRUE : FALSE;
}

/* The NIC's own MAC — what ne2k_init() burns into the card's PROM, i.e. what a
 * real driver reads and what NWLINK turns into an IPX node address.  It lives
 * here rather than in a backend because it is a property of the emulated card,
 * not of whatever carries its frames.
 *
 * ★network.nic_mac exists because the tunnel puts two machines in ONE broadcast
 * domain (SLIRP alone is a point-to-point NAT that learns the guest MAC from its
 * frames, so it never needed one).  Join two machines and identical MACs mean
 * identical IPX node addresses: the two guests
 * cannot tell each other apart.  (The device-layer ne2kipx test does not catch
 * this — it writes its own PAR0-5 instead of reading the PROM, which is exactly
 * what a hand-written test does and a real driver does not.)
 *
 * The default is unchanged, so a single machine behaves as before.  A stable
 * per-INSTALLATION address (the honest model: a card gets its PROM once) is a
 * product question, not this setting's job. */
static int parse_mac(const char *s, UINT8 out[6])
{
    int n = 0;
    unsigned v;
    while (*s && n < 6) {
        if (*s == ':' || *s == '-') { s++; continue; }
        if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') ||
              (*s >= 'A' && *s <= 'F')))
            return 0;
        if (sscanf(s, "%2x", &v) != 1) return 0;
        out[n++] = (UINT8)v;
        s++;
        if (*s && *s != ':' && *s != '-') s++;
    }
    return (n == 6 && *s == 0);
}

/* First non-lo interface's MAC, as a string.  Only a SEED ingredient — we never
 * present the host's address to the guest, we hash it. */
#ifdef _WIN32
/* No /sys here: the id Windows gave itself when it was installed — it stays when a network card is changed. */
static int host_nic_mac(char *out, size_t n)
{
    DWORD len = (DWORD)n;
    out[0] = 0;
    return RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Cryptography", "MachineGuid",
                        RRF_RT_REG_SZ, NULL, out, &len) == ERROR_SUCCESS && out[0];
}
#else
static int host_nic_mac(char *out, size_t n)
{
    DIR *d = opendir("/sys/class/net");
    struct dirent *e;
    int got = 0;
    out[0] = 0;
    if (!d) return 0;
    while (!got && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
        if (strlen(e->d_name) >= 16) continue;   /* cannot be an ifname */
        char path[64];
        FILE *f;
        snprintf(path, sizeof path, "/sys/class/net/%s/address", e->d_name);
        if ((f = fopen(path, "r"))) {
            if (fgets(out, (int)n, f) && out[0]) {
                out[strcspn(out, "\r\n")] = 0;
                got = 1;
            }
            fclose(f);
        }
    }
    closedir(d);
    return got;
}
#endif

/* ── §mac-derive ───────────────────────────────────────────────────────────
 * With network.nic_mac = auto, DERIVE the card's address instead of shipping one
 * constant to every installation.  The tunnel and the bridge both put machines
 * into ONE broadcast domain, where identical MACs mean identical IPX node
 * addresses and two guests that cannot tell each other apart.
 *
 * Deterministic, not random: a MAC that changes per boot churns the router's
 * DHCP lease and moves the guest's IPX node address under it.  What we want is
 * the honest model — a card gets its PROM once and keeps it — so we hash a seed
 * that is stable for the LIFE OF THE INSTALLATION:
 *
 *   1. OS_ADAPTER_BOOT_GUID  — the installation's boot disk GUID.  Real hardware
 *      (appliance-init exports it).  Survives a NIC swap, which is why it comes
 *      first: a DHCP reservation or an IPX peer list should not break because
 *      someone changed an Ethernet card.
 *   2. OS_ADAPTER_DISK + host NIC MAC — the dev-box fallback.  Including the disk
 *      path means two prun nodes on ONE machine get different MACs for free,
 *      which is exactly the two-node case that needed the knob before.
 *      On Windows (the box runner): Windows' own MachineGuid in the NIC's place.
 *   3. neither → the historical constant, and we SAY it is the constant.
 *
 * 52:54 keeps the QEMU-convention look and, more importantly, has the
 * locally-administered bit (0x02) set and the multicast bit (0x01) clear, so we
 * are not borrowing anyone's OUI.  The remaining four bytes come from the hash:
 * 2^32 spread, so collisions are not a practical concern the way 3 bytes would
 * have been. */
static void derive_mac(UINT8 out[6], const char **how)
{
    char seed[512];
    const char *bg   = getenv("OS_ADAPTER_BOOT_GUID");
    const char *disk = getenv("OS_ADAPTER_DISK");
    char nic[64] = "";

    if (bg && *bg) {
        snprintf(seed, sizeof seed, "osa-nic|guid|%s", bg);
        *how = "boot-guid";
    } else if ((disk && *disk) | host_nic_mac(nic, sizeof nic)) {
        snprintf(seed, sizeof seed, "osa-nic|dev|%s|%s",
                 (disk && *disk) ? disk : "", nic);
#ifdef _WIN32
        *how = "windows-id";
#else
        *how = "disk+nic";
#endif
    } else {
        *how = NULL;
        return;
    }

    UINT32 h = crc32_compute(seed, (UINTN)strlen(seed));
    out[0] = 0x52; out[1] = 0x54;
    out[2] = (UINT8)(h >> 24); out[3] = (UINT8)(h >> 16);
    out[4] = (UINT8)(h >> 8);  out[5] = (UINT8)h;
}

static const char *g_mac_how;

const char *host_net_mac_source(void) { return g_mac_how; }

void host_net_get_mac(UINT8 mac[6])
{
    static const UINT8 dflt[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    static UINT8 cached[6];
    static int   resolved;

    if (!resolved) {
        const char *e = net_cfg_mac();
        const char *how = NULL;
        int knob_ok = 0;
        resolved = 1;
        memcpy(cached, dflt, 6);
        if (e && *e && strcmp(e, "auto")) {
            UINT8 m[6];
            if (!parse_mac(e, m)) {
                fprintf(stderr, "[netmux] network.nic_mac=\"%s\" is not a 6-byte MAC "
                                "— deriving one instead\n", e);
            } else if (m[0] & 0x01) {
                /* A multicast/broadcast bit in a SOURCE address is not a
                 * degraded mode — every frame we send would be malformed and
                 * some peers would drop them while others would not, which is
                 * the worst kind of failure to debug.  Refuse the value. */
                fprintf(stderr, "[netmux] network.nic_mac=\"%s\" has the multicast bit "
                                "set in the first byte — refusing; deriving instead\n", e);
            } else {
                memcpy(cached, m, 6);
                how = "network.nic_mac";
                knob_ok = 1;
            }
        }
        if (!knob_ok) {
            /* No usable setting — derive, so two installations never collide. */
            UINT8 d[6];
            derive_mac(d, &how);
            if (how) memcpy(cached, d, 6);
            /* §multi — the seed is this computer's, so two machines running at once would get the same address.  The first
             * one keeps the address it always had; the next one's comes from its name too (the same one every time). */
            const char *mn = getenv("OSA_MACHINE");
            if (how && mn && !runreg_claim_mac(cached)) {
                char seed[300];
                for (int k = 0; k < 32; k++) {               /* k > 0: a machine of the same name in another folder runs too */
                    snprintf(seed, sizeof seed, k ? "%s#%d" : "%s", mn, k);
                    UINT32 h = crc32_compute(seed, (UINTN)strlen(seed));
                    for (int i = 0; i < 4; i++) cached[2 + i] = d[2 + i] ^ (UINT8)(h >> (24 - 8 * i));
                    if (runreg_claim_mac(cached)) break;
                }
                how = "this computer + the machine's name: another running machine has the usual one";
            }
        }
        g_mac_how = how;
        fprintf(stderr, "[netmux] card MAC %02x:%02x:%02x:%02x:%02x:%02x [%s]\n",
                cached[0], cached[1], cached[2], cached[3], cached[4], cached[5],
                how ? how : "built-in default — NO seed available, so every "
                            "installation would share this");
    }
    memcpy(mac, cached, 6);
}

BOOLEAN host_net_tx(const void *frame, UINTN len)
{
    const UINT8 *f = frame;

    /* Tap before classifying: one savefile holds the whole wire, so a run can
     * be judged on "did the IPX session happen" without knowing in advance
     * which backend was supposed to carry it. */
    net_pcap_frame(frame, (int)len);

    if (len < 14) { g_st.short_tx++; return FALSE; }

    /* Bridge mode has nothing to classify: the wire takes every ethertype, which
     * is the whole point of it.  Classification exists only because the NAT is
     * protocol-aware and the tunnel is not. */
    if (bridge_be_available()) {
        g_st.br_tx++;
        return bridge_be_tx(frame, len);
    }

    if (is_ip_family(f, len)) {
        g_st.nat_tx++;
        return slirp_be_tx(frame, len);
    }

    if (tunnel_be_available()) {
        g_st.tun_tx++;
        return tunnel_be_tx(frame, len);
    }

    /* No tunnel configured.  This is the pre-IPX-round status quo (SLIRP would
     * have swallowed the frame anyway) — but now it is a number instead of a
     * silence, so "my IPX game sees nobody" has a first thing to look at. */
    g_st.tun_nolink++;
    g_st.last_nolink_type = eth_type(f, len);
    return FALSE;
}

/* §net-rx-wake (net.h) */
static void (*volatile g_rx_notify)(void);
void host_net_set_rx_notify(void (*fn)(void)) { g_rx_notify = fn; }
void host_net_rx_notify(void) { void (*fn)(void) = g_rx_notify; if (fn) fn(); }

BOOLEAN host_net_poll(void *buf, UINTN *len)
{
    UINTN cap = len ? *len : 0;
    static int turn;

    /* Alternate which backend is asked first.  ne2k_rx_poll drains in a loop
     * until a backend returns nothing, so always asking in a fixed order would
     * let a busy NAT stream starve the tunnel for as long as it lasts. */
    turn ^= 1;

    if (bridge_be_available())
        return bridge_be_poll(buf, len);      /* one backend; nothing to alternate */

    if (turn) {
        if (tunnel_be_poll(buf, len)) return TRUE;
        if (len) *len = cap;
        return slirp_be_poll(buf, len);
    }
    if (slirp_be_poll(buf, len)) return TRUE;
    if (len) *len = cap;
    return tunnel_be_poll(buf, len);
}

/* Counter summary, printed by whoever wants it (DBG_CLASSES=NET).  Kept callable
 * so the split is visible from one line: if a guest is "sending IPX" and
 * nat=N/tun=0, the classification — not the tunnel — is where to look. */
void net_demux_diag(void)
{
    debug_printf(DBG_CLS_NET, "[netmux] mode=%a nat=%d tun=%d bridge=%d "
                              "nolink=%d(last type 0x%04x) short=%d\n",
                 bridge_be_available() ? "bridge" : "nat",
                 (UINT64)g_st.nat_tx, (UINT64)g_st.tun_tx, (UINT64)g_st.br_tx,
                 (UINT64)g_st.tun_nolink, (UINT64)g_st.last_nolink_type,
                 (UINT64)g_st.short_tx);
}
