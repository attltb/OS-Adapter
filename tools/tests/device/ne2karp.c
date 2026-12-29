/*
 * tools/tests/ne2karp.c
 *
 * OS Adapter Layer 2 scenario S60 — NE2000 (RTL8029AS) EXTERNAL host-network
 * round-trip.  Unlike S11/S43 (which use the chip's INTERNAL loopback and so
 * never leave ne2k.c), this drives the NIC in NORMAL mode so the transmit path
 * reaches the host network backend — the iPXE host bridge on bare metal, the
 * SLIRP user-mode NAT on the Linux/KVM pivot — and verifies a real reply comes
 * back.  This is the first guest-observable test of the host NIC path.
 *
 * Test sequence:
 *
 *   A. PCI BIOS find  — RTL8029AS (vendor 0x10EC, device 0x8029), BAR0.
 *   B. Reset + init   — DP8390 standard sequence, but TCR=0 (NORMAL transmit,
 *      NOT loopback), RCR accept-all (so the unicast reply is received), MAC
 *      52:54:00:12:34:56, RX ring.
 *   C. TX an ARP request — who-has 10.0.2.2 (the SLIRP gateway) tell 10.0.2.15.
 *      The NIC's normal-mode TX forwards the frame to the host (ipxe_net_tx).
 *   D. Poll ISR for PRX — the host backend's reply lands asynchronously in the
 *      RX ring (delivered by the host's ~18 Hz rx poll), so spin generously.
 *   E. RX — remote-DMA the packet out of the ring and verify it is an ARP REPLY
 *      (op=2) whose sender protocol address is 10.0.2.2 (the gateway answered).
 *
 * Builds as a DOS .COM via OpenWatcom (-0, system com), same fixture-injection
 * pattern as the S11/S43 NE2000 tests.  Log output goes to debug port 0xE9.
 */

#include <i86.h>
#include "test_lib.h"

/* ===== PCI BIOS — INT 1Ah AH=B1h (same helpers as S11) ================= */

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
#define ISR_RDC     0x40
#define ISR_RST     0x80

#define RCR_ACCEPT_ALL  0x1F   /* SEP+AR+AB+AM+PRO — make sure the reply is taken */
#define TCR_NORMAL      0x00   /* LB[1:0]=00 = normal transmit (host path) */
#define DCR_INIT        0x49   /* 16-bit word mode */

#define TX_PAGE         0x40
#define RX_START        0x46
#define RX_STOP         0x80

static const unsigned char our_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

/* ===== NE2K access helpers (same as S11) ============================== */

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

/* ===== Test buffers + frame ========================================== */

#define FRAME_LEN  60               /* min Ethernet frame (ARP is 42, zero-padded) */
static unsigned char tx_frame[FRAME_LEN];
static unsigned char rx_header[4];
static unsigned char rx_body[FRAME_LEN];

#define TAG "[NE2KARP] "
static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }
static void log_mac(const unsigned char *m)
{
    int i;
    for (i = 0; i < 6; i++) { log_hex8(m[i]); if (i < 5) log_char(':'); }
}

int main(void)
{
    unsigned int  bdf, bar_lo, bar_hi, i, rx_addr;
    unsigned long bar, spin;
    unsigned char isr, curr;
    int           is_arp, is_reply, spa_ok;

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
    log_tag("bar0"); log_str("base="); log_hex16(g_base);
    log_str(" "); log_pass(g_base != 0); log_nl();
    if (g_base == 0) goto done;

    /* ===== B. Reset + init (NORMAL transmit) ===== */
    out_byte(g_base + R_RESET, in_byte(g_base + R_RESET));
    spin = 0x10000UL;
    while (spin-- && !(nic_in(R_ISR) & ISR_RST)) { /* spin */ }
    nic_out(R_ISR, 0xFF);

    nic_out(R_CR,     CR_STP | CR_RD_ABORT);
    nic_out(R_DCR,    DCR_INIT);
    nic_out(R_RBCR0,  0);
    nic_out(R_RBCR1,  0);
    nic_out(R_RCR,    RCR_ACCEPT_ALL);
    nic_out(R_TCR,    TCR_NORMAL);            /* <-- normal mode: TX hits the host */
    nic_out(R_TPSR,   TX_PAGE);
    nic_out(R_PSTART, RX_START);
    nic_out(R_PSTOP,  RX_STOP);
    nic_out(R_BNRY,   RX_START);
    nic_out(R_ISR,    0xFF);
    nic_out(R_IMR,    0x00);                  /* poll, no IRQ */

    nic_select_page(1);
    for (i = 0; i < 6; i++) nic_out(R_PAR0 + i, our_mac[i]);
    nic_out(R_CURR,   RX_START + 1);

    nic_select_page(0);
    nic_out(R_CR,     CR_STA | CR_RD_ABORT);
    nic_out(R_TCR,    TCR_NORMAL);

    log_tag("init"); log_str("rcr="); log_hex8(nic_in(R_RCR));
    log_str(" tcr="); log_hex8(nic_in(R_TCR)); log_nl();
    log_tag("our_mac"); log_str("="); log_mac(our_mac); log_nl();

    /* ===== C. Build + TX an ARP request for the SLIRP gateway 10.0.2.2 ===== */
    for (i = 0; i < FRAME_LEN; i++) tx_frame[i] = 0;
    /* Ethernet header */
    for (i = 0; i < 6; i++) tx_frame[i] = 0xFF;       /* dst = broadcast */
    for (i = 0; i < 6; i++) tx_frame[6 + i] = our_mac[i]; /* src */
    tx_frame[12] = 0x08; tx_frame[13] = 0x06;         /* ethertype ARP */
    /* ARP payload */
    tx_frame[14] = 0x00; tx_frame[15] = 0x01;         /* htype Ethernet */
    tx_frame[16] = 0x08; tx_frame[17] = 0x00;         /* ptype IPv4 */
    tx_frame[18] = 0x06; tx_frame[19] = 0x04;         /* hlen / plen */
    tx_frame[20] = 0x00; tx_frame[21] = 0x01;         /* op = request */
    for (i = 0; i < 6; i++) tx_frame[22 + i] = our_mac[i]; /* SHA */
    tx_frame[28] = 0x0A; tx_frame[29] = 0x00;         /* SPA = 10.0.2.15 */
    tx_frame[30] = 0x02; tx_frame[31] = 0x0F;
    /* THA = 0 (already) */
    tx_frame[38] = 0x0A; tx_frame[39] = 0x00;         /* TPA = 10.0.2.2 */
    tx_frame[40] = 0x02; tx_frame[41] = 0x02;

    rdma_setup((unsigned int)TX_PAGE << 8, FRAME_LEN, CR_RD_WRITE);
    for (i = 0; i < FRAME_LEN; i += 2) {
        unsigned int w = tx_frame[i] | ((unsigned int)tx_frame[i + 1] << 8);
        out_word(g_base + R_DATA, w);
    }
    if (!rdma_wait_complete()) { log_tag("rdma_write"); log_str(" FAIL_TIMEOUT\n"); goto done; }

    nic_out(R_TPSR,  TX_PAGE);
    nic_out(R_TBCR0, (unsigned char)(FRAME_LEN & 0xFF));
    nic_out(R_TBCR1, (unsigned char)((FRAME_LEN >> 8) & 0xFF));
    nic_out(R_CR,    CR_TXP | CR_STA | CR_RD_ABORT);
    log_tag("tx_arp"); log_str(" who-has 10.0.2.2 sent\n");

    /* ===== D. Poll ISR for PRX (reply arrives asynchronously from the host) ===== */
    isr = 0;
    spin = 0x800000UL;
    while (spin--) {
        isr = nic_in(R_ISR);
        if (isr & ISR_PRX) break;
    }
    log_tag("isr_after_tx"); log_str("isr="); log_hex8(isr);
    log_str(" prx="); log_dec((isr & ISR_PRX) != 0);
    log_str(" "); log_pass(isr & ISR_PRX); log_nl();
    if (!(isr & ISR_PRX)) { log_tag("rx"); log_str(" FAIL_NO_REPLY\n"); goto done; }
    nic_out(R_ISR, isr);

    /* ===== E. Read the RX packet + verify it is an ARP reply from 10.0.2.2 ===== */
    nic_select_page(1);
    curr = nic_in(R_CURR);
    nic_select_page(0);
    log_tag("curr"); log_str("="); log_hex8(curr); log_nl();

    rx_addr = ((unsigned int)(RX_START + 1)) << 8;

    rdma_setup(rx_addr, 4, CR_RD_READ);
    {
        unsigned int w0 = in_word(g_base + R_DATA);
        unsigned int w1 = in_word(g_base + R_DATA);
        rx_header[0] = (unsigned char)(w0 & 0xFF);
        rx_header[1] = (unsigned char)((w0 >> 8) & 0xFF);
        rx_header[2] = (unsigned char)(w1 & 0xFF);
        rx_header[3] = (unsigned char)((w1 >> 8) & 0xFF);
    }
    if (!rdma_wait_complete()) { log_tag("rdma_read_hdr"); log_str(" FAIL_TIMEOUT\n"); goto done; }
    log_tag("rx_header"); log_str("status="); log_hex8(rx_header[0]);
    log_str(" len="); log_dec(rx_header[2] | ((unsigned int)rx_header[3] << 8)); log_nl();

    rdma_setup(rx_addr + 4, FRAME_LEN, CR_RD_READ);
    for (i = 0; i < FRAME_LEN; i += 2) {
        unsigned int w = in_word(g_base + R_DATA);
        rx_body[i]     = (unsigned char)(w & 0xFF);
        rx_body[i + 1] = (unsigned char)((w >> 8) & 0xFF);
    }
    if (!rdma_wait_complete()) { log_tag("rdma_read_body"); log_str(" FAIL_TIMEOUT\n"); goto done; }

    is_arp   = (rx_body[12] == 0x08 && rx_body[13] == 0x06);
    is_reply = (rx_body[20] == 0x00 && rx_body[21] == 0x02);
    spa_ok   = (rx_body[28] == 0x0A && rx_body[29] == 0x00 &&
                rx_body[30] == 0x02 && rx_body[31] == 0x02);

    log_tag("arp_reply"); log_str("is_arp="); log_dec(is_arp);
    log_str(" is_reply="); log_dec(is_reply);
    log_str(" spa=10.0.2.2:"); log_dec(spa_ok); log_nl();
    log_tag("gw_mac"); log_str("="); log_mac(&rx_body[22]); log_nl();
    log_tag("RESULT"); log_str(" "); log_pass(is_arp && is_reply && spa_ok); log_nl();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
