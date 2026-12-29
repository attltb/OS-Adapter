/*
 * tools/tests/device/ne2klive.c
 *
 * OS Adapter Layer 2 scenario S61 — NE2000 (RTL8029AS) **SUSTAINED** host-bridged
 * traffic.
 *
 * What was already covered, and why it was not enough:
 *   S11 / S43  — register surface + INTERNAL loopback.  One frame, and the
 *                frame never left ne2k.c.
 *   ne2karp    — ONE frame out to the host backend and one ARP reply back.
 * Everything above is a single frame at a time, so the paths that only a
 * *stream* touches were never executed even once:
 * the RX ring wrapping past PSTOP, BNRY/CURR chasing each other around it,
 * remote-DMA reads that fold at the ring end, ring-full behaviour, and IRQ
 * coalescing under a burst.
 *
 * Sequence
 *   A  PCI find + BAR0                    (RTL8029AS, 10EC:8029)
 *   B  Reset + init in NORMAL transmit mode.  RCR = AB only — deliberately
 *      NOT promiscuous, so the unicast/broadcast filter is really in the path
 *      (S43 got past it with a catch-all).
 *   C  ARP the SLIRP gateway 10.0.2.2 and learn its MAC.
 *   D  DHCP DISCOVER/REQUEST against SLIRP's BOOTP server — the first
 *      host-originated BROADCAST the card has ever had to accept, and the
 *      rung-1 judgment of the R9 ladder.
 *   E  Steady stream: `E_ROUNDS` windows of `E_WIN` UDP echo packets against
 *      the host echo server at 10.0.2.2:UDP_PORT, payload length cycling so
 *      the ring wraps at every offset.  Every reply is verified byte for byte.
 *   F  Deliberate overrun: one burst of `F_BURST` full-size packets with no
 *      draining in between, sized past the 58-page ring on purpose.  This is
 *      an OBSERVATION, not a pass/fail — the question it asks is what the card
 *      does when it cannot keep up (does ISR.OVW rise, DP8390-style?).
 *   G  Recovery: a small window again.  MUST be 100% — a ring that never
 *      recovers from F is a defect even though F itself is allowed to lose.
 *   H  IRQ phase: IMR = PRX, an ISR on the PCI-routed line, one window.
 *      Reports frames vs interrupts (coalescing shows up as irq < frames).
 *
 * Host side (dev-box, prun axis): an echo server must be listening, because
 * SLIRP maps the virtual gateway 10.0.2.2 onto the host's loopback:
 *     python3 tools/net-echo.py 8099
 * Without it, E/F/G report zero replies — which is a MISSING HARNESS, not a
 * device defect ([[feedback_a_missing_medium_looks_like_a_device_defect]]),
 * so phase E prints the distinction explicitly.
 *
 * Builds as a DOS .COM via OpenWatcom (-0, system com); log via port 0xE9.
 */

#include <i86.h>
#include "test_lib.h"

/* ===== PCI BIOS — INT 1Ah AH=B1h ====================================== */

extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find =      \
    "xor si, si"            \
    "mov ax, 0B102h"        \
    "int 1Ah"               \
    "jc nf"                 \
    "mov ax, bx"            \
    "jmp pd"                \
"nf:"                       \
    "mov ax, 0FFFFh"        \
"pd:"                       \
    parm [dx] [cx]          \
    value [ax]              \
    modify [bx cx si];

extern unsigned int pci_read16(unsigned int bdf, unsigned int reg);
#pragma aux pci_read16 =    \
    "mov ax, 0B109h"        \
    "int 1Ah"               \
    "mov ax, cx"            \
    parm [bx] [di]          \
    value [ax]              \
    modify [bx cx];

/* ===== NE2000 register layout ========================================= */

#define R_CR        0x00
#define R_PSTART    0x01
#define R_PSTOP     0x02
#define R_BNRY      0x03
#define R_TPSR      0x04
#define R_TBCR0     0x05
#define R_TBCR1     0x06
#define R_ISR       0x07
#define R_RSAR0     0x08
#define R_RSAR1     0x09
#define R_RBCR0     0x0A
#define R_RBCR1     0x0B
#define R_RCR       0x0C
#define R_TCR       0x0D
#define R_DCR       0x0E
#define R_IMR       0x0F

#define R_PAR0      0x01    /* page 1 */
#define R_CURR      0x07    /* page 1 */

#define R_DATA      0x10
#define R_RESET     0x1F

#define CR_STP      0x01
#define CR_STA      0x02
#define CR_TXP      0x04
#define CR_RD_READ  0x08
#define CR_RD_WRITE 0x10
#define CR_RD_ABORT 0x20
#define CR_PS0      0x40
#define CR_PS1      0x80

#define ISR_PRX     0x01
#define ISR_PTX     0x02
#define ISR_RXE     0x04
#define ISR_TXE     0x08
#define ISR_OVW     0x10
#define ISR_CNT     0x20
#define ISR_RDC     0x40
#define ISR_RST     0x80

#define RCR_AB      0x04    /* accept broadcast — NOT promiscuous */
#define TCR_NORMAL  0x00
#define DCR_INIT    0x49    /* 16-bit word mode, FIFO threshold 8 */

#define TX_PAGE     0x40
#define RX_START    0x46
#define RX_STOP     0x80

#define PIC1_DATA   0x21
#define PIC2_DATA   0xA1
#define PIC1_CMD    0x20
#define PIC2_CMD    0xA0
#define PIC_EOI     0x20

#define BDA_SEG          0x0040u
#define IRQ_COUNT_OFF    0x00F4u
#define BASE_CACHE_OFF   0x00F6u
#define IRQ_CACHE_OFF    0x00F8u

/* ===== Scenario parameters ============================================ */

#define UDP_PORT    8099        /* host echo server (see tools/net-echo.py) */
#define CLIENT_PORT 4444

#define E_WIN       4           /* packets in flight per window */
#define E_ROUNDS    96          /* windows -> 384 packets */
#define F_BURST     48          /* deliberate overrun burst */
#define G_ROUNDS    8
#define H_ROUNDS    8

#define MAX_FRAME   1514

static const unsigned char our_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const unsigned char our_ip[4]  = { 10, 0, 2, 15 };
static const unsigned char gw_ip[4]   = { 10, 0, 2, 2 };
static const unsigned char bcast[6]   = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };

unsigned int  g_base;
unsigned char g_irq;

static unsigned char gw_mac[6];
static unsigned char txb[MAX_FRAME + 4];
static unsigned char rxb[MAX_FRAME + 8];

/* observation counters */
static unsigned int  st_tx, st_rx, st_bad, st_wrap, st_resync;
static unsigned char st_isr_seen;       /* OR of every ISR value we sampled */

#define TAG "[NE2KLIVE] "
static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }

/* ===== Port helpers =================================================== */

static void nic_out(unsigned char reg, unsigned char val) { out_byte(g_base + reg, val); }
static unsigned char nic_in(unsigned char reg) { return in_byte(g_base + reg); }

static void nic_select_page(unsigned char page)
{
    unsigned char cr = nic_in(R_CR) & 0x07;
    cr |= CR_RD_ABORT;
    cr &= (unsigned char)~(CR_PS0 | CR_PS1);
    cr |= (unsigned char)((page & 3) << 6);
    nic_out(R_CR, cr);
}

static unsigned char read_curr(void)
{
    unsigned char c;
    nic_select_page(1);
    c = nic_in(R_CURR);
    nic_select_page(0);
    return c;
}

/* BIOS tick (18.2 Hz) — real time, so a wait cannot be fooled by how fast the
 * host happens to execute our spin.  The host RX poll runs at ~18 Hz too, so
 * anything shorter than a couple of ticks is not a timeout, it is a race. */
static unsigned long ticks(void)
{
    unsigned long __far *t = MK_FP(0x0040, 0x006C);
    return *t;
}

/* ===== Remote DMA ===================================================== */

static void rdma_setup(unsigned int addr, unsigned int len, unsigned char dir_cmd)
{
    nic_out(R_RSAR0, (unsigned char)(addr & 0xFF));
    nic_out(R_RSAR1, (unsigned char)((addr >> 8) & 0xFF));
    nic_out(R_RBCR0, (unsigned char)(len & 0xFF));
    nic_out(R_RBCR1, (unsigned char)((len >> 8) & 0xFF));
    nic_out(R_CR, dir_cmd | CR_STA);
}

static int rdma_wait(void)
{
    unsigned long spin = 0x20000UL;
    while (spin--) {
        if (nic_in(R_ISR) & ISR_RDC) { nic_out(R_ISR, ISR_RDC); return 1; }
    }
    return 0;
}

/* ===== IVT install (S10/S16/S43 pattern) ============================== */

extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs =       \
    "xor bh, bh"                    \
    "shl bx, 1"                     \
    "shl bx, 1"                     \
    "cli"                           \
    "push ds"                       \
    "xor cx, cx"                    \
    "mov ds, cx"                    \
    "mov si, [bx]"                  \
    "mov di, [bx+2]"                \
    "mov [bx], ax"                  \
    "mov [bx+2], cs"                \
    "pop ds"                        \
    "sti"                           \
    parm [bl] [ax]                  \
    value [di si]                   \
    modify [bx cx si di];

extern void restore_ivt(unsigned char vec, unsigned long saved);
#pragma aux restore_ivt =          \
    "xor bh, bh"                    \
    "shl bx, 1"                     \
    "shl bx, 1"                     \
    "cli"                           \
    "push ds"                       \
    "xor cx, cx"                    \
    "mov ds, cx"                    \
    "mov [bx], si"                  \
    "mov [bx+2], di"                \
    "pop ds"                        \
    "sti"                           \
    parm [bl] [di si]               \
    modify [bx cx];

/* DS is zero inside a tiny-.COM __interrupt prologue, so the ISR may not touch
 * DGROUP globals — g_base / g_irq live in BDA scratch instead
 * ([[watcom-isr-in-tiny-com]], S43 §test 인프라 발견 2). */
void __interrupt __far ne2k_irq_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ_COUNT_OFF);
    unsigned int __far *base_p  = MK_FP(BDA_SEG, BASE_CACHE_OFF);
    unsigned int __far *irq_p   = MK_FP(BDA_SEG, IRQ_CACHE_OFF);
    unsigned int base = *base_p;
    unsigned char irq = (unsigned char)*irq_p;
    unsigned char isr_val;

    isr_val = in_byte(base + R_ISR);
    out_byte(base + R_ISR, isr_val);

    if (irq >= 8)
        out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);

    (*counter)++;
}

static unsigned int irq_count_read(void)  { unsigned int __far *p = MK_FP(BDA_SEG, IRQ_COUNT_OFF); return *p; }
static void         irq_count_reset(void) { unsigned int __far *p = MK_FP(BDA_SEG, IRQ_COUNT_OFF); *p = 0; }

/* ===== TX ============================================================= */

static int tx_send(unsigned int len)
{
    unsigned int i, wlen;
    unsigned long spin;
    unsigned char isr;

    if (len < 60) { for (i = len; i < 60; i++) txb[i] = 0; len = 60; }
    wlen = (len + 1) & ~1u;
    txb[wlen - 1] = txb[wlen - 1];      /* wlen may be len+1: pad byte is 0 */
    if (wlen > len) txb[len] = 0;

    rdma_setup((unsigned int)TX_PAGE << 8, wlen, CR_RD_WRITE);
    for (i = 0; i < wlen; i += 2)
        out_word(g_base + R_DATA, txb[i] | ((unsigned int)txb[i + 1] << 8));
    if (!rdma_wait()) return 0;

    nic_out(R_TPSR,  TX_PAGE);
    nic_out(R_TBCR0, (unsigned char)(len & 0xFF));
    nic_out(R_TBCR1, (unsigned char)((len >> 8) & 0xFF));
    nic_out(R_CR,    CR_TXP | CR_STA | CR_RD_ABORT);

    spin = 0x40000UL;
    while (spin--) {
        isr = nic_in(R_ISR);
        st_isr_seen |= isr;
        if (isr & (ISR_PTX | ISR_TXE)) { nic_out(R_ISR, (unsigned char)(isr & (ISR_PTX | ISR_TXE))); break; }
    }
    st_tx++;
    return 1;
}

/* ===== RX ring service ================================================
 *
 * The real walk: BNRY chases CURR around [PSTART,PSTOP).  A single-frame test
 * can cheat by reading a fixed page; this cannot, and that is the point.
 * ===================================================================== */

static int rx_pull(unsigned int *out_len)
{
    unsigned char curr, bnry, next, nb, hdr[4];
    unsigned int  addr, tot, body, i, w;

    curr = read_curr();
    bnry = nic_in(R_BNRY);
    next = (unsigned char)(bnry + 1);
    if (next >= RX_STOP) next = RX_START;
    if (next == curr) return 0;                 /* ring empty */

    addr = (unsigned int)next << 8;
    rdma_setup(addr, 4, CR_RD_READ);
    w = in_word(g_base + R_DATA); hdr[0] = (unsigned char)w; hdr[1] = (unsigned char)(w >> 8);
    w = in_word(g_base + R_DATA); hdr[2] = (unsigned char)w; hdr[3] = (unsigned char)(w >> 8);
    rdma_wait();

    tot = hdr[2] | ((unsigned int)hdr[3] << 8);   /* header included */
    if (tot < 8 || tot > MAX_FRAME + 4 ||
        hdr[1] < RX_START || hdr[1] >= RX_STOP) {
        /* Corrupt ring header: resynchronise on CURR rather than walking off. */
        st_resync++;
        nb = (unsigned char)(curr - 1);
        if (nb < RX_START) nb = RX_STOP - 1;
        nic_out(R_BNRY, nb);
        return -1;
    }
    body = tot - 4;
    if (hdr[1] < next) st_wrap++;                 /* this frame folded at PSTOP */

    rdma_setup(addr + 4, (body + 1) & ~1u, CR_RD_READ);
    for (i = 0; i < body; i += 2) {
        w = in_word(g_base + R_DATA);
        rxb[i] = (unsigned char)w;
        rxb[i + 1] = (unsigned char)(w >> 8);
    }
    rdma_wait();

    nb = (unsigned char)(hdr[1] - 1);
    if (nb < RX_START) nb = RX_STOP - 1;
    nic_out(R_BNRY, nb);

    st_rx++;
    *out_len = body;
    return 1;
}

/* Drain whatever is already in the ring; returns how many frames came out. */
static unsigned int rx_drain(void)
{
    unsigned int n = 0, len;
    int r;
    for (;;) {
        r = rx_pull(&len);
        if (r <= 0) break;
        n++;
        if (n > 200) break;
    }
    return n;
}

/* ===== Frame builders ================================================= */

static unsigned int ip_csum(const unsigned char *p, unsigned int n)
{
    unsigned long sum = 0;
    unsigned int i;
    for (i = 0; i + 1 < n; i += 2)
        sum += ((unsigned long)p[i] << 8) | p[i + 1];
    if (i < n) sum += (unsigned long)p[i] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFUL) + (sum >> 16);
    return (unsigned int)(~sum & 0xFFFFUL);
}

static void eth_hdr(const unsigned char *dst, unsigned int ethertype)
{
    int i;
    for (i = 0; i < 6; i++) txb[i] = dst[i];
    for (i = 0; i < 6; i++) txb[6 + i] = our_mac[i];
    txb[12] = (unsigned char)(ethertype >> 8);
    txb[13] = (unsigned char)ethertype;
}

/* UDP datagram to 10.0.2.2:UDP_PORT.  Returns total frame length.
 * UDP checksum is left 0 — legal and ignored for IPv4, and it keeps the
 * payload the only thing the reply has to preserve. */
static unsigned int build_udp(unsigned int payload_len, unsigned int seq)
{
    unsigned int iplen = 20 + 8 + payload_len, i;
    unsigned int c;

    eth_hdr(gw_mac, 0x0800);
    txb[14] = 0x45; txb[15] = 0x00;
    txb[16] = (unsigned char)(iplen >> 8); txb[17] = (unsigned char)iplen;
    txb[18] = (unsigned char)(seq >> 8);   txb[19] = (unsigned char)seq;  /* id */
    txb[20] = 0x00; txb[21] = 0x00;
    txb[22] = 64;   txb[23] = 17;                    /* ttl / UDP */
    txb[24] = 0x00; txb[25] = 0x00;                  /* csum placeholder */
    for (i = 0; i < 4; i++) txb[26 + i] = our_ip[i];
    for (i = 0; i < 4; i++) txb[30 + i] = gw_ip[i];
    c = ip_csum(&txb[14], 20);
    txb[24] = (unsigned char)(c >> 8); txb[25] = (unsigned char)c;

    txb[34] = (unsigned char)(CLIENT_PORT >> 8); txb[35] = (unsigned char)CLIENT_PORT;
    txb[36] = (unsigned char)(UDP_PORT >> 8);    txb[37] = (unsigned char)UDP_PORT;
    txb[38] = (unsigned char)((8 + payload_len) >> 8); txb[39] = (unsigned char)(8 + payload_len);
    txb[40] = 0x00; txb[41] = 0x00;

    /* payload: seq in the first two bytes, then a seq-keyed ramp so a swapped
     * or truncated reply cannot pass ([[feedback_test_values_must_fill_the_width]]). */
    txb[42] = (unsigned char)(seq >> 8);
    txb[43] = (unsigned char)seq;
    for (i = 2; i < payload_len; i++)
        txb[42 + i] = (unsigned char)((seq * 7u + i * 31u) & 0xFF);
    return 14 + iplen;
}

/* Is rxb[] the echo of `seq` with `payload_len` bytes, byte for byte? */
static int check_echo(unsigned int len, unsigned int payload_len, unsigned int seq)
{
    unsigned int i, want = 14 + 20 + 8 + payload_len;
    if (len < want) return 0;
    if (rxb[12] != 0x08 || rxb[13] != 0x00) return 0;      /* IPv4 */
    if (rxb[23] != 17) return 0;                            /* UDP */
    if (rxb[34] != (unsigned char)(UDP_PORT >> 8) ||
        rxb[35] != (unsigned char)UDP_PORT) return 0;       /* from the echo port */
    if (rxb[42] != (unsigned char)(seq >> 8) ||
        rxb[43] != (unsigned char)seq) return 0;
    for (i = 2; i < payload_len; i++)
        if (rxb[42 + i] != (unsigned char)((seq * 7u + i * 31u) & 0xFF)) return 0;
    return 1;
}

/* ===== DHCP =========================================================== */

static unsigned int build_dhcp(unsigned char msgtype, const unsigned char *reqip,
                               const unsigned char *srvid, unsigned long xid)
{
    unsigned int i, o, iplen, c;
    static const unsigned char bcip[4] = { 255,255,255,255 };
    static const unsigned char zero[4] = { 0,0,0,0 };

    for (i = 14; i < 400; i++) txb[i] = 0;
    eth_hdr(bcast, 0x0800);

    /* BOOTP fixed area starts at 42. */
    txb[42] = 1;            /* op = BOOTREQUEST */
    txb[43] = 1;            /* htype ethernet */
    txb[44] = 6;            /* hlen */
    txb[45] = 0;            /* hops */
    txb[46] = (unsigned char)(xid >> 24); txb[47] = (unsigned char)(xid >> 16);
    txb[48] = (unsigned char)(xid >> 8);  txb[49] = (unsigned char)xid;
    /* secs/flags/ciaddr/yiaddr/siaddr/giaddr all zero: a zero ciaddr makes
     * SLIRP answer to 255.255.255.255, which is exactly the broadcast RX we
     * are here to exercise (slirp bootp.c bootp_reply). */
    for (i = 0; i < 6; i++) txb[70 + i] = our_mac[i];       /* chaddr */
    /* 42+236 = 278 : magic cookie */
    txb[278] = 99; txb[279] = 130; txb[280] = 83; txb[281] = 99;
    o = 282;
    txb[o++] = 53; txb[o++] = 1; txb[o++] = msgtype;
    if (reqip) { txb[o++] = 50; txb[o++] = 4; for (i = 0; i < 4; i++) txb[o++] = reqip[i]; }
    if (srvid) { txb[o++] = 54; txb[o++] = 4; for (i = 0; i < 4; i++) txb[o++] = srvid[i]; }
    txb[o++] = 55; txb[o++] = 3; txb[o++] = 1; txb[o++] = 3; txb[o++] = 6;  /* mask/router/dns */
    txb[o++] = 255;
    while (o < 42 + 300) txb[o++] = 0;      /* pad to a plausible BOOTP size */

    iplen = 20 + 8 + (o - 42);
    txb[14] = 0x45; txb[15] = 0x00;
    txb[16] = (unsigned char)(iplen >> 8); txb[17] = (unsigned char)iplen;
    txb[18] = 0x00; txb[19] = 0x01;
    txb[20] = 0x00; txb[21] = 0x00;
    txb[22] = 64; txb[23] = 17;
    txb[24] = 0x00; txb[25] = 0x00;
    for (i = 0; i < 4; i++) txb[26 + i] = zero[i];         /* src 0.0.0.0 */
    for (i = 0; i < 4; i++) txb[30 + i] = bcip[i];         /* dst 255.255.255.255 */
    c = ip_csum(&txb[14], 20);
    txb[24] = (unsigned char)(c >> 8); txb[25] = (unsigned char)c;

    txb[34] = 0; txb[35] = 68;                             /* sport 68 */
    txb[36] = 0; txb[37] = 67;                             /* dport 67 */
    txb[38] = (unsigned char)((8 + (o - 42)) >> 8);
    txb[39] = (unsigned char)(8 + (o - 42));
    txb[40] = 0; txb[41] = 0;
    return 14 + iplen;
}

/* Find a DHCP option in rxb[].  Returns pointer offset or 0. */
static unsigned int dhcp_opt(unsigned int len, unsigned char want, unsigned char *olen)
{
    unsigned int o = 282;
    if (len < 284) return 0;
    if (rxb[278] != 99 || rxb[279] != 130 || rxb[280] != 83 || rxb[281] != 99) return 0;
    while (o + 1 < len) {
        unsigned char t = rxb[o];
        if (t == 255) return 0;
        if (t == 0) { o++; continue; }
        if (o + 2 > len) return 0;
        if (t == want) { *olen = rxb[o + 1]; return o + 2; }
        o += 2 + rxb[o + 1];
    }
    return 0;
}

/* Wait up to `tmo` BIOS ticks for a frame that dhcp-matches `want`. */
static int dhcp_wait(unsigned char want, unsigned int *out_len, unsigned int tmo)
{
    unsigned long t0 = ticks();
    unsigned int len;
    unsigned char ol;
    int r;
    while (ticks() - t0 < tmo) {
        r = rx_pull(&len);
        if (r <= 0) continue;
        if (len < 284) continue;
        if (rxb[12] != 0x08 || rxb[13] != 0x00) continue;
        if (rxb[23] != 17) continue;
        if (rxb[34] != 0 || rxb[35] != 67) continue;        /* from port 67 */
        if (rxb[42] != 2) continue;                          /* BOOTREPLY */
        {
            unsigned int p = dhcp_opt(len, 53, &ol);
            if (!p || rxb[p] != want) continue;
        }
        *out_len = len;
        return 1;
    }
    return 0;
}

static void log_ip(const unsigned char *p)
{
    log_dec(p[0]); log_char('.'); log_dec(p[1]); log_char('.');
    log_dec(p[2]); log_char('.'); log_dec(p[3]);
}

/* ===== main =========================================================== */

int main(void)
{
    unsigned int  bdf, bar_lo, bar_hi, i, len, seq = 1, plen;
    unsigned long bar, t0;
    unsigned char isr;
    unsigned int  got, lost, badpay;
    unsigned int  r, k;
    unsigned char ol;
    unsigned char yiaddr[4], srvid[4], router[4], dns[4];
    int           have_gw = 0, dhcp_ok = 0;

    log_str(TAG); log_str("begin\n");

    /* ===== A. PCI find ===== */
    bdf = pci_find(0x10EC, 0x8029);
    log_tag("pci_find"); log_str("bdf="); log_hex16(bdf);
    log_str(" "); log_pass(bdf != 0xFFFF); log_nl();
    if (bdf == 0xFFFF) goto done;

    bar_lo = pci_read16(bdf, 0x10);
    bar_hi = pci_read16(bdf, 0x12);
    bar = ((unsigned long)bar_hi << 16) | bar_lo;
    g_base = (unsigned int)(bar & 0xFFFCUL);
    g_irq = (unsigned char)(pci_read16(bdf, 0x3C) & 0xFF);
    log_tag("bar0"); log_str("base="); log_hex16(g_base);
    log_str(" irq="); log_hex8(g_irq);
    log_str(" "); log_pass(g_base != 0); log_nl();
    if (g_base == 0) goto done;

    /* ===== B. Reset + init, NORMAL transmit, AB-only filter ===== */
    out_byte(g_base + R_RESET, in_byte(g_base + R_RESET));
    { unsigned long spin = 0x10000UL;
      while (spin-- && !(nic_in(R_ISR) & ISR_RST)) { } }
    nic_out(R_ISR, 0xFF);

    nic_out(R_CR,     CR_STP | CR_RD_ABORT);
    nic_out(R_DCR,    DCR_INIT);
    nic_out(R_RBCR0,  0);
    nic_out(R_RBCR1,  0);
    nic_out(R_RCR,    RCR_AB);
    nic_out(R_TCR,    TCR_NORMAL);
    nic_out(R_TPSR,   TX_PAGE);
    nic_out(R_PSTART, RX_START);
    nic_out(R_PSTOP,  RX_STOP);
    nic_out(R_BNRY,   RX_START);
    nic_out(R_ISR,    0xFF);
    nic_out(R_IMR,    0x00);

    nic_select_page(1);
    for (i = 0; i < 6; i++) nic_out(R_PAR0 + i, our_mac[i]);
    nic_out(R_CURR,   RX_START + 1);
    nic_select_page(0);
    nic_out(R_CR,     CR_STA | CR_RD_ABORT);
    nic_out(R_TCR,    TCR_NORMAL);

    log_tag("init"); log_str("rcr="); log_hex8(nic_in(R_RCR));
    log_str(" tcr="); log_hex8(nic_in(R_TCR));
    log_str(" dcr(word)="); log_dec(1);
    log_str(" ring="); log_hex8(RX_START); log_char('-'); log_hex8(RX_STOP); log_nl();

    /* ===== C. ARP the gateway ===== */
    for (i = 0; i < 60; i++) txb[i] = 0;
    eth_hdr(bcast, 0x0806);
    txb[14] = 0x00; txb[15] = 0x01; txb[16] = 0x08; txb[17] = 0x00;
    txb[18] = 0x06; txb[19] = 0x04; txb[20] = 0x00; txb[21] = 0x01;
    for (i = 0; i < 6; i++) txb[22 + i] = our_mac[i];
    for (i = 0; i < 4; i++) txb[28 + i] = our_ip[i];
    for (i = 0; i < 4; i++) txb[38 + i] = gw_ip[i];
    tx_send(42);

    t0 = ticks();
    while (ticks() - t0 < 36UL) {
        if (rx_pull(&len) != 1) continue;
        if (len >= 42 && rxb[12] == 0x08 && rxb[13] == 0x06 &&
            rxb[20] == 0x00 && rxb[21] == 0x02 &&
            rxb[28] == gw_ip[0] && rxb[29] == gw_ip[1] &&
            rxb[30] == gw_ip[2] && rxb[31] == gw_ip[3]) {
            for (i = 0; i < 6; i++) gw_mac[i] = rxb[22 + i];
            have_gw = 1;
            break;
        }
    }
    log_tag("arp_gw"); log_str("mac=");
    for (i = 0; i < 6; i++) { log_hex8(gw_mac[i]); if (i < 5) log_char(':'); }
    log_str(" "); log_pass(have_gw); log_nl();
    if (!have_gw) { log_str(TAG); log_str("abort: no gateway ARP reply\n"); goto report; }

    /* ===== D. DHCP against SLIRP's BOOTP server ===== */
    len = build_dhcp(1, 0, 0, 0x0BADC0DEUL);        /* DISCOVER */
    tx_send(len);
    if (dhcp_wait(2, &len, 54UL)) {                  /* OFFER */
        for (i = 0; i < 4; i++) yiaddr[i] = rxb[58 + i];   /* 42+16 */
        { unsigned int p = dhcp_opt(len, 54, &ol);
          for (i = 0; i < 4; i++) srvid[i] = p ? rxb[p + i] : 0; }
        log_tag("dhcp_offer"); log_str("yiaddr="); log_ip(yiaddr);
        log_str(" server="); log_ip(srvid); log_nl();

        len = build_dhcp(3, yiaddr, srvid, 0x0BADC0DEUL);   /* REQUEST */
        tx_send(len);
        if (dhcp_wait(5, &len, 54UL)) {              /* ACK */
            unsigned int p;
            for (i = 0; i < 4; i++) yiaddr[i] = rxb[58 + i];
            p = dhcp_opt(len, 3, &ol);  for (i = 0; i < 4; i++) router[i] = p ? rxb[p + i] : 0;
            p = dhcp_opt(len, 6, &ol);  for (i = 0; i < 4; i++) dns[i]    = p ? rxb[p + i] : 0;
            dhcp_ok = (yiaddr[0] == 10 && yiaddr[1] == 0 && yiaddr[2] == 2 &&
                       router[0] == 10 && router[1] == 0 && router[2] == 2 && router[3] == 2);
            log_tag("dhcp_ack"); log_str("ip="); log_ip(yiaddr);
            log_str(" router="); log_ip(router);
            log_str(" dns="); log_ip(dns); log_nl();
        } else {
            log_tag("dhcp_ack"); log_str(" TIMEOUT\n");
        }
    } else {
        log_tag("dhcp_offer"); log_str(" TIMEOUT\n");
    }
    log_tag("RUNG1_DHCP"); log_str(" "); log_pass(dhcp_ok); log_nl();

    /* ===== E. Steady stream ===== */
    got = lost = badpay = 0;
    for (r = 0; r < E_ROUNDS; r++) {
        unsigned int base_seq = seq;
        plen = 64u + ((r * 53u) % 1200u);            /* cycle the length */
        for (k = 0; k < E_WIN; k++) {
            len = build_udp(plen, seq);
            tx_send(len);
            seq++;
        }
        /* Collect this window's replies.  Host RX poll is ~18 Hz, so allow a
         * few ticks — a shorter wait measures the poll period, not the NIC. */
        {
            unsigned int want = E_WIN, seen = 0;
            unsigned long te = ticks() + 9UL;
            while (seen < want && ticks() < te) {
                int rr = rx_pull(&len);
                if (rr != 1) continue;
                for (k = 0; k < E_WIN; k++) {
                    if (check_echo(len, plen, base_seq + k)) { seen++; break; }
                }
                if (k == E_WIN) badpay++;
            }
            got += seen;
            lost += (want - seen);
        }
    }
    log_tag("E_stream"); log_str("sent="); log_dec(E_ROUNDS * E_WIN);
    log_str(" echoed="); log_dec(got);
    log_str(" lost="); log_dec(lost);
    log_str(" unmatched_rx="); log_dec(badpay);
    log_str(" ringwrap="); log_dec(st_wrap);
    log_str(" "); log_pass(got == E_ROUNDS * E_WIN && badpay == 0); log_nl();
    if (got == 0) {
        log_str(TAG);
        log_str("note: 0 echoed — check the HOST echo server "
                "(python3 tools/net-echo.py 8099) before calling this a NIC defect\n");
    }

    /* ===== F. Deliberate overrun — observation, not a verdict ===== */
    nic_out(R_ISR, 0xFF);
    st_isr_seen = 0;
    {
        unsigned int base_seq = seq, seen = 0;
        unsigned long te;
        for (k = 0; k < F_BURST; k++) { len = build_udp(1024, seq); tx_send(len); seq++; }
        te = ticks() + 36UL;
        while (ticks() < te) {
            if (rx_pull(&len) == 1) {
                for (i = 0; i < F_BURST; i++)
                    if (check_echo(len, 1024, base_seq + i)) { seen++; break; }
            }
        }
        isr = nic_in(R_ISR);
        st_isr_seen |= isr;
        log_tag("F_overrun"); log_str("burst="); log_dec(F_BURST);
        log_str(" echoed="); log_dec(seen);
        log_str(" isr="); log_hex8(isr);
        log_str(" ovw="); log_dec((st_isr_seen & ISR_OVW) != 0);
        log_str(" rxe="); log_dec((st_isr_seen & ISR_RXE) != 0);
        log_nl();
    }
    nic_out(R_ISR, 0xFF);
    rx_drain();

    /* ===== G. Recovery — the ring must work again ===== */
    got = 0;
    for (r = 0; r < G_ROUNDS; r++) {
        unsigned int base_seq = seq;
        for (k = 0; k < 2; k++) { len = build_udp(256, seq); tx_send(len); seq++; }
        {
            unsigned long te = ticks() + 9UL;
            unsigned int seen = 0;
            while (seen < 2 && ticks() < te) {
                if (rx_pull(&len) != 1) continue;
                for (k = 0; k < 2; k++)
                    if (check_echo(len, 256, base_seq + k)) { seen++; break; }
            }
            got += seen;
        }
    }
    log_tag("G_recover"); log_str("sent="); log_dec(G_ROUNDS * 2);
    log_str(" echoed="); log_dec(got);
    log_str(" "); log_pass(got == G_ROUNDS * 2); log_nl();

    /* ===== H. IRQ phase — frames vs interrupts ===== */
    {
        unsigned char vec;
        unsigned long saved;
        unsigned int __far *bp = MK_FP(BDA_SEG, BASE_CACHE_OFF);
        unsigned int __far *ip = MK_FP(BDA_SEG, IRQ_CACHE_OFF);
        unsigned int frames = 0, irqs;
        unsigned char pic1_save, pic2_save;

        if (g_irq >= 16) {
            log_tag("H_irq"); log_str(" SKIP (no valid PCI interrupt_line)\n");
        } else {
            vec = (g_irq < 8) ? (unsigned char)(0x08 + g_irq)
                              : (unsigned char)(0x70 + (g_irq - 8));
            *bp = g_base;
            *ip = g_irq;
            irq_count_reset();
            saved = install_ivt_cs(vec, (unsigned int)ne2k_irq_isr);

            /* Unmask at the PIC.  Leaving this out is why the first run of this
             * phase read irqs=0 while the DEVICE counter said it had asserted
             * INTA 32 times — the line was raised and the mask ate it.  For a
             * slave-PIC line the master's cascade (line 2) must be open too. */
            pic1_save = in_byte(PIC1_DATA);
            pic2_save = in_byte(PIC2_DATA);
            if (g_irq < 8) {
                out_byte(PIC1_DATA, (unsigned char)(pic1_save & ~(1u << g_irq)));
            } else {
                out_byte(PIC1_DATA, (unsigned char)(pic1_save & ~(1u << 2)));
                out_byte(PIC2_DATA, (unsigned char)(pic2_save & ~(1u << (g_irq - 8))));
            }

            nic_out(R_ISR, 0xFF);
            nic_out(R_IMR, ISR_PRX);

            for (r = 0; r < H_ROUNDS; r++) {
                unsigned int base_seq = seq;
                for (k = 0; k < 4; k++) { len = build_udp(512, seq); tx_send(len); seq++; }
                {
                    unsigned long te = ticks() + 9UL;
                    unsigned int seen = 0;
                    while (seen < 4 && ticks() < te) {
                        if (rx_pull(&len) != 1) continue;
                        for (k = 0; k < 4; k++)
                            if (check_echo(len, 512, base_seq + k)) { seen++; break; }
                    }
                    frames += seen;
                }
            }
            irqs = irq_count_read();
            isr  = nic_in(R_ISR);        /* still latched? = the line stayed high */

            log_tag("H_irq"); log_str("vec="); log_hex8(vec);
            log_str(" frames="); log_dec(frames);
            log_str(" irqs="); log_dec(irqs);
            log_str(" isr_at_end="); log_hex8(isr);
            log_str(" "); log_pass(frames > 0 && irqs > 0); log_nl();

            /* ---- H2: coalesced, or WEDGED? --------------------------------
             * H alone cannot tell those apart.  «32 프레임에 인터럽트 2» 는
             * 부하에서의 정상적인 병합일 수도 있고, 선이 높은 채 굳어 다시는
             * 안 오르는 것일 수도 있다 — 실드라이버에겐 후자가 곧 죽은 네트워크다.
             * 그래서 여기서 **ISR 을 손으로 비워 선을 내리고**(그것이 유일한
             * 하강 경로다) 새 프레임을 두 장 보낸다.  인터럽트가 다시 오면 병합,
             * 안 오면 굳음.  게스트 상태만으로 판정되는 절대 기준이다. */
            nic_out(R_ISR, 0xFF);
            rx_drain();
            {
                unsigned char isr_after_ack = nic_in(R_ISR);
                unsigned int base_seq = seq, seen = 0, irqs2;
                unsigned long te;
                irq_count_reset();
                for (k = 0; k < 2; k++) { len = build_udp(128, seq); tx_send(len); seq++; }
                te = ticks() + 18UL;
                while (seen < 2 && ticks() < te) {
                    if (rx_pull(&len) != 1) continue;
                    for (k = 0; k < 2; k++)
                        if (check_echo(len, 128, base_seq + k)) { seen++; break; }
                }
                irqs2 = irq_count_read();
                log_tag("H2_reassert"); log_str("isr_after_ack="); log_hex8(isr_after_ack);
                log_str(" frames="); log_dec(seen);
                log_str(" irqs="); log_dec(irqs2);
                log_str(" "); log_pass(seen > 0 && irqs2 > 0); log_nl();
            }

            nic_out(R_IMR, 0x00);
            out_byte(PIC1_DATA, pic1_save);
            out_byte(PIC2_DATA, pic2_save);
            restore_ivt(vec, saved);
        }
    }

report:
    log_tag("counters"); log_str("tx="); log_dec(st_tx);
    log_str(" rx="); log_dec(st_rx);
    log_str(" ringwrap="); log_dec(st_wrap);
    log_str(" resync="); log_dec(st_resync);
    log_str(" isr_or="); log_hex8(st_isr_seen); log_nl();

    log_tag("RESULT"); log_str(" ");
    log_pass(have_gw && dhcp_ok && st_rx > 0);
    log_nl();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
