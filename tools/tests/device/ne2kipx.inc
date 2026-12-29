/*
 * tools/tests/device/ne2kipx.inc — shared body of the two-node IPX tunnel test.
 *
 * Included by ne2kipxa.c / ne2kipxb.c, which differ only in IPX_NODE/IPX_PEER.
 * Two builds rather than one runtime-parameterised .COM because the guest has
 * no channel to be told which node it is, and two nodes that cannot be told
 * apart cannot prove a frame CROSSED anything.
 *
 * What it proves (device+backend layer, NOT the R9 rung — the rung is a real
 * IPX application on two guests):
 *   the guest NE2000 emits a non-IP ethertype -> host_net_tx classifies it away
 *   from SLIRP -> net_tunnel.c wraps it in UDP -> the relay floods it -> the
 *   far VMM hands it to ITS NE2000 -> the far guest reads it out of the RX ring.
 * Every hop is the product path; nothing here is a stand-in.
 *
 * The frame is 802.3-raw IPX (length field + 0xFFFF checksum), deliberately NOT
 * ethertype 0x8137: the demux enumerates what the NAT takes and gives all the
 * rest to the tunnel, so a framing nobody enumerated must still cross.
 *
 * Verdict: a frame whose SOURCE MAC is the PEER's.  The relay does not echo a
 * sender its own frame, so receiving the peer's MAC cannot be a loopback.
 */
#include <i86.h>
#include "test_lib.h"

/* ===== PCI BIOS — INT 1Ah AH=B1h ===================================== */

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

/* ===== NE2000 register layout ======================================== */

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
#define ISR_OVW     0x10
#define ISR_RDC     0x40
#define ISR_RST     0x80

#define RCR_ACCEPT_ALL  0x1F
#define TCR_NORMAL      0x00
#define DCR_INIT        0x49

#define TX_PAGE         0x40
#define RX_START        0x46
#define RX_STOP         0x80

#define FRAME_LEN       60
#define TAG             "[NE2KIPX] "

/* How long to keep beaconing, in seconds.  MUST be a WALL-CLOCK window, not an
 * iteration count: the two nodes are separate VMM processes that boot
 * independently, so the only thing that makes their windows overlap is real
 * time.  An iteration budget made the first run fail for a reason that had
 * nothing to do with the tunnel — node A had already finished by the time node
 * B booted, and B's frames arrived at an A that was no longer looking
 * (backend said delivered=30, guest said rx_any=0). */
#define RUN_SECS        90
#define TICKS_PER_SEC   18UL       /* BIOS 40:6C ticks — 18.2 Hz, rounded down */
#define TX_INTERVAL     9UL        /* ~0.5 s between beacons */

static unsigned char our_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, IPX_NODE };

unsigned int g_base;

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

static void nic_out(unsigned char reg, unsigned char val) { out_byte(g_base + reg, val); }
static unsigned char nic_in(unsigned char reg) { return in_byte(g_base + reg); }

static void nic_select_page(unsigned char page)
{
    unsigned char cr = nic_in(R_CR) & 0x07;
    cr |= CR_RD_ABORT;
    cr &= ~(CR_PS0 | CR_PS1);
    cr |= (page & 3) << 6;
    nic_out(R_CR, cr);
}

static void rdma_setup(unsigned int addr, unsigned int len, unsigned char dir_cmd)
{
    nic_out(R_RSAR0, (unsigned char)(addr & 0xFF));
    nic_out(R_RSAR1, (unsigned char)((addr >> 8) & 0xFF));
    nic_out(R_RBCR0, (unsigned char)(len & 0xFF));
    nic_out(R_RBCR1, (unsigned char)((len >> 8) & 0xFF));
    nic_out(R_CR, dir_cmd | CR_STA);
}

static int rdma_wait_complete(void)
{
    unsigned long spin = 0x40000UL;
    while (spin--) {
        if (nic_in(R_ISR) & ISR_RDC) { nic_out(R_ISR, ISR_RDC); return 1; }
    }
    return 0;
}

/* BIOS tick count at 0040:006C (18.2 Hz).  Read twice and retry on change so a
 * carry between the low and high word cannot be sampled mid-update. */
static unsigned long bios_ticks(void)
{
    unsigned long a, b;
    unsigned long far *t = (unsigned long far *)MK_FP(0x0040, 0x006C);
    do { a = *t; b = *t; } while (a != b);
    return a;
}

static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }
static void log_mac(const unsigned char *m)
{
    int i;
    for (i = 0; i < 6; i++) { log_hex8(m[i]); if (i < 5) log_char(':'); }
}

/* ===== the frame ===================================================== */

static unsigned char tx_frame[FRAME_LEN];
static unsigned char rx_body[FRAME_LEN + 8];

/* 802.3-raw IPX: 802.3 length field (<=1500), then Novell's 0xFFFF checksum.
 * Byte 20 carries our node tag so a capture can be read by eye. */
static void build_frame(void)
{
    unsigned int i;
    for (i = 0; i < FRAME_LEN; i++) tx_frame[i] = 0;
    for (i = 0; i < 6; i++) tx_frame[i] = 0xFF;             /* dst = broadcast */
    for (i = 0; i < 6; i++) tx_frame[6 + i] = our_mac[i];   /* src */
    tx_frame[12] = 0x00; tx_frame[13] = FRAME_LEN - 14;     /* 802.3 length = 46 */
    tx_frame[14] = 0xFF; tx_frame[15] = 0xFF;               /* IPX checksum */
    tx_frame[16] = 0x00; tx_frame[17] = 0x1E;               /* IPX length 30 */
    tx_frame[18] = 0x00;                                    /* transport control */
    tx_frame[19] = 0x14;                                    /* packet type (IPX) */
    tx_frame[20] = IPX_NODE;                                /* our tag */
}

static void tx_send(void)
{
    unsigned int i;
    rdma_setup((unsigned int)TX_PAGE << 8, FRAME_LEN, CR_RD_WRITE);
    for (i = 0; i < FRAME_LEN; i += 2) {
        unsigned int w = tx_frame[i] | ((unsigned int)tx_frame[i + 1] << 8);
        out_word(g_base + R_DATA, w);
    }
    if (!rdma_wait_complete()) return;
    nic_out(R_TPSR,  TX_PAGE);
    nic_out(R_TBCR0, (unsigned char)(FRAME_LEN & 0xFF));
    nic_out(R_TBCR1, (unsigned char)((FRAME_LEN >> 8) & 0xFF));
    nic_out(R_CR,    CR_TXP | CR_STA | CR_RD_ABORT);
}

/* Walk the RX ring properly (BNRY/CURR), not a fixed address: this test wants
 * MANY frames over time, and the second one lands where the first is not. */
static int rx_take(unsigned int *out_len)
{
    unsigned char curr, bnry, probe, next, status;
    unsigned int addr, len, n, i;

    nic_select_page(1); curr = nic_in(R_CURR); nic_select_page(0);
    bnry = nic_in(R_BNRY);
    probe = bnry + 1;
    if (probe >= RX_STOP) probe = RX_START;
    if (probe == curr) return 0;                  /* ring empty */

    addr = ((unsigned int)probe) << 8;
    rdma_setup(addr, 4, CR_RD_READ);
    {
        unsigned int w0 = in_word(g_base + R_DATA);
        unsigned int w1 = in_word(g_base + R_DATA);
        status = (unsigned char)(w0 & 0xFF);
        next   = (unsigned char)((w0 >> 8) & 0xFF);
        len    = w1;
    }
    (void)status;
    if (!rdma_wait_complete()) return 0;

    if (len < 8 || len > 1600 || next < RX_START || next >= RX_STOP) {
        /* Ring desync — resynchronise on CURR rather than walking garbage. */
        nic_out(R_BNRY, (unsigned char)((curr == RX_START) ? (RX_STOP - 1) : (curr - 1)));
        return 0;
    }
    len -= 4;                                     /* the 4-byte header is counted */
    n = (len > sizeof rx_body) ? sizeof rx_body : len;
    if (n & 1) n++;

    rdma_setup(addr + 4, n, CR_RD_READ);
    for (i = 0; i < n; i += 2) {
        unsigned int w = in_word(g_base + R_DATA);
        rx_body[i]     = (unsigned char)(w & 0xFF);
        rx_body[i + 1] = (unsigned char)((w >> 8) & 0xFF);
    }
    if (!rdma_wait_complete()) return 0;

    nic_out(R_BNRY, (unsigned char)((next == RX_START) ? (RX_STOP - 1) : (next - 1)));
    *out_len = len;
    return 1;
}

int main(void)
{
    unsigned int  bdf, bar_lo, bar_hi, i, rxlen;
    unsigned long bar, spin, budget;
    unsigned int  sent = 0, got_any = 0, got_peer = 0, got_ipx = 0;

    log_str(TAG); log_str("begin node="); log_hex8(IPX_NODE);
    log_str(" peer="); log_hex8(IPX_PEER); log_nl();

    bdf = pci_find(0x10EC, 0x8029);
    log_tag("pci_find"); log_str("bdf="); log_hex16(bdf);
    log_str(" "); log_pass(bdf != 0xFFFF); log_nl();
    if (bdf == 0xFFFF) goto done;

    bar_lo = pci_read16(bdf, 0x10);
    bar_hi = pci_read16(bdf, 0x12);
    bar = ((unsigned long)bar_hi << 16) | bar_lo;
    g_base = (unsigned int)(bar & 0xFFFCUL);
    log_tag("bar0"); log_str("base="); log_hex16(g_base);
    log_str(" "); log_pass(g_base != 0); log_nl();
    if (g_base == 0) goto done;

    out_byte(g_base + R_RESET, in_byte(g_base + R_RESET));
    spin = 0x10000UL;
    while (spin-- && !(nic_in(R_ISR) & ISR_RST)) { /* spin */ }
    nic_out(R_ISR, 0xFF);

    nic_out(R_CR,     CR_STP | CR_RD_ABORT);
    nic_out(R_DCR,    DCR_INIT);
    nic_out(R_RBCR0,  0);
    nic_out(R_RBCR1,  0);
    nic_out(R_RCR,    RCR_ACCEPT_ALL);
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

    log_tag("our_mac"); log_str("="); log_mac(our_mac); log_nl();

    build_frame();

    /* Both nodes start independently, so beacon for a wall-clock window and
     * judge on ANY peer frame arriving inside it. */
    {
        unsigned long t0 = bios_ticks(), now, next_tx = 0;
        unsigned long deadline = t0 + TICKS_PER_SEC * RUN_SECS;

        log_tag("window"); log_str("secs="); log_dec(RUN_SECS);
        log_str(" t0="); log_hex16((unsigned int)(t0 & 0xFFFF)); log_nl();

        for (;;) {
            now = bios_ticks();
            if (now >= deadline) break;

            if (now >= next_tx) { tx_send(); sent++; next_tx = now + TX_INTERVAL; }

            while (rx_take(&rxlen)) {
                unsigned int l3 = ((unsigned int)rx_body[12] << 8) | rx_body[13];
                got_any++;
                if (l3 <= 1500 && rx_body[14] == 0xFF && rx_body[15] == 0xFF) {
                    got_ipx++;
                    if (rx_body[11] == IPX_PEER) {
                        if (!got_peer) {
                            log_tag("first_peer_frame"); log_str("len="); log_dec(rxlen);
                            log_str(" src="); log_mac(&rx_body[6]);
                            log_str(" tag="); log_hex8(rx_body[20]);
                            log_str(" at_tick="); log_dec((unsigned int)((now - t0) & 0xFFFF));
                            log_nl();
                        }
                        got_peer++;
                    }
                }
            }

            for (spin = 0; spin < 2000UL; spin++) { /* pace the poll */ }
            if (got_peer >= 3) break;
        }
    }

    log_tag("counts"); log_str("sent="); log_dec(sent);
    log_str(" rx_any="); log_dec(got_any);
    log_str(" rx_ipx="); log_dec(got_ipx);
    log_str(" rx_peer="); log_dec(got_peer); log_nl();
    log_tag("isr"); log_str("="); log_hex8(nic_in(R_ISR)); log_nl();
    log_tag("RESULT"); log_str(" "); log_pass(got_peer > 0); log_nl();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
