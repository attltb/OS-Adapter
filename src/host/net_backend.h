#ifndef HOST_NET_BACKEND_H
#define HOST_NET_BACKEND_H

#include <efi.h>

/*
 * host/net_backend.h — the seam BELOW host/net.h.
 *
 * host/net.h is what the guest NE2000 model calls.  Since the IPX round there
 * is more than one thing behind it, so host/net_demux.c owns host_net_* and
 * splits the guest's frame stream by ethertype across the backends declared
 * here:
 *
 *   NAT mode     IP / ARP / IPv6 -> SLIRP  (net_slirp.c)  — terminates, re-originates
 *                everything else -> tunnel (net_tunnel.c) — raw L2 in a UDP datagram
 *   BRIDGE mode  everything      -> bridge (net_bridge.c) — raw L2 onto the wire
 *
 * The two never contend: SLIRP is a TCP/IP stack and drops every other
 * ethertype anyway, so running both at once is a fan-out, not a blend.
 */

/* ---- machine settings (SETUP.INI [network], net_demux.c) ----
 * The values as configured, or the defaults when no SETUP.INI is loaded.
 * See setup_cfg.h for the vocabulary. */
const char *net_cfg_mode(void);   /* "nat" | "bridge" | "bridge:<ifname>" */
const char *net_cfg_ipx(void);    /* "off" | "server[:<port>]" | "<host>[:<port>]" */
const char *net_cfg_mac(void);    /* "auto" | "xx:xx:xx:xx:xx:xx" */

/* ---- SLIRP backend (net_slirp.c) — IP NAT ---- */
void    slirp_be_init(void);
BOOLEAN slirp_be_available(void);
BOOLEAN slirp_be_tx(const void *frame, UINTN len);
BOOLEAN slirp_be_poll(void *buf, UINTN *len);

/* ---- L2 bridge backend (net_bridge.c) — raw L2 onto a host NIC ----
 * Selected by network.nic_backend = bridge[:<ifname>].  EXCLUSIVE with the NAT: both want the guest's IP
 * frames, and two of them on one guest means two DHCP servers and two default
 * gateways.  bridge_be_selected() is asked BEFORE any backend starts so the
 * demux never brings SLIRP up only to tear it down. */
BOOLEAN bridge_be_selected(void);
void    bridge_be_init(void);
BOOLEAN bridge_be_available(void);
BOOLEAN bridge_be_tx(const void *frame, UINTN len);
BOOLEAN bridge_be_poll(void *buf, UINTN *len);

/* ---- UDP tunnel backend (net_tunnel.c) — raw L2 ---- */
void    tunnel_be_init(void);
BOOLEAN tunnel_be_available(void);
BOOLEAN tunnel_be_tx(const void *frame, UINTN len);
BOOLEAN tunnel_be_poll(void *buf, UINTN *len);

/* Where the card's MAC came from: "network.nic_mac", "boot-guid", "disk+nic", or
 * NULL for the built-in default (which every installation would share).  The
 * bridge report names it — on real hardware a MAC collision's first clue is
 * which seed produced the address. */
const char *host_net_mac_source(void);

/* ---- demux counters (net_demux.c) ---- */
void net_demux_diag(void);   /* DBG_CLASSES=NET — one line: nat vs tunnel split */

/* ---- shared pcap tap (writer lives in net_slirp.c) ----
 * One savefile for the whole wire, whichever backend a frame belongs to —
 * the IPX round's verdict channel is the pcap, so a frame that goes out the
 * tunnel must appear in the same dump as the ones that go out SLIRP. */
void net_pcap_open_if_armed(void);   /* idempotent; NET_PCAP=<path> */
void net_pcap_frame(const void *d, int len);

/* The pad every real transmitting MAC applies.  A sub-60 frame on a real wire
 * is a collision fragment, so a backend that hands one up is the producer of a
 * malformed frame — see the net-minframe note in net_slirp.c. */
#define ETH_MIN_FRAME 60

#endif /* HOST_NET_BACKEND_H */
