/*
 * tools/tests/ne2ktest.c
 *
 * OS Adapter Layer 2 scenario S11 — NE2000 (RTL8029AS) internal loopback.
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Same FDAUTO.BAT-
 * injection fixture pattern as S8/S9/S10.
 *
 * Test sequence:
 *
 *   A. PCI BIOS find  — INT 1Ah AX=B102h for vendor 0x10EC + device
 *      0x8029 (Realtek RTL8029AS, NE2000-compatible).  Read BAR0 to
 *      get the I/O base.
 *
 *   B. Reset + init  — DP8390 standard sequence: STP, DCR=word mode,
 *      RCR=accept-all, TCR=internal-loopback (LB=01), MAC = canned
 *      52:54:00:12:34:56, PSTART/PSTOP/BNRY for RX ring, CURR =
 *      PSTART+1.
 *
 *   C. TX a 60-byte Ethernet frame  — dst MAC = our own MAC (so it
 *      passes the receiver address filter on the loopback path),
 *      src MAC = canned, EtherType = 0x0800, payload = `0xA5 ^ idx`.
 *      Remote DMA write to NIC memory at TX page, then issue TXP.
 *
 *   D. Poll ISR for PRX + PTX  — TX completion and loopback RX both
 *      land in the same ISR cycle.
 *
 *   E. RX  — remote DMA read from page BNRY+1.  Read the 4-byte
 *      header (rx_status / next-pkt-ptr / byte-count-lo/hi), then
 *      the packet body.  Compare body byte-by-byte against the TX
 *      payload to verify the loopback path preserved the data.
 *
 * For 3-way comparison the variable fields are PCI bus/devfn and
 * BAR0 (PCI placement); the diff script normalizes those.  Packet
 * contents and the success flags should match byte-for-byte across
 * ours / Bochs / native QEMU.
 */

#include <i86.h>            /* MK_FP, FP_SEG, FP_OFF */
#include "test_lib.h"

/* =====================================================================
 * PCI BIOS — INT 1Ah AH=B1h
 *   AX=B102h Find PCI Device: DX=vendor, CX=device, SI=index
 *                              → CF=0 + BX=bus:devfn on found
 *   AX=B109h Read config word:  BX=bus:devfn, DI=reg → CX=value
 * =====================================================================
 */

/* Returns bus:devfn in low 16 bits, or 0xFFFF if not found. */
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

/* =====================================================================
 * NE2000 port offsets and register bits (DP8390 + RTL8029AS).
 * =====================================================================
 */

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

#define R_DATA      0x10    /* remote DMA data port */
#define R_RESET     0x1F

/* CR (page select bits + STA/STP/TXP/RD) */
#define CR_STP      0x01
#define CR_STA      0x02
#define CR_TXP      0x04
#define CR_RD_READ  0x08    /* RD0 — remote read */
#define CR_RD_WRITE 0x10    /* RD1 — remote write */
#define CR_RD_ABORT 0x20    /* RD2 — abort/idle */
#define CR_PS0      0x40
#define CR_PS1      0x80

/* ISR bits */
#define ISR_PRX     0x01
#define ISR_PTX     0x02
#define ISR_RXE     0x04
#define ISR_TXE     0x08
#define ISR_OVW     0x10
#define ISR_CNT     0x20
#define ISR_RDC     0x40    /* remote DMA complete */
#define ISR_RST     0x80

/* RCR — accept everything for loopback test */
#define RCR_ACCEPT_ALL  0x1F   /* SEP+AR+AB+AM+PRO */

/* TCR */
#define TCR_LB_INT      0x02   /* LB[1:0] = 01 = internal loopback mode 1 */

/* DCR — 16-bit word mode + normal byte order + 8-byte FIFO threshold */
#define DCR_INIT        0x49

/* RX ring pages.  TX uses page 0x40; RX ring runs from 0x46 to 0x80. */
#define TX_PAGE         0x40
#define RX_START        0x46
#define RX_STOP         0x80

/* MAC we set in PAR0..PAR5 and use as both src and dst for the loopback
 * frame.  Any value works; this matches QEMU's default ne2k_pci MAC. */
static const unsigned char our_mac[6] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56
};

/* =====================================================================
 * NE2K register access helpers — base in g_base, computed at runtime
 * from PCI BAR0.
 * =====================================================================
 */

unsigned int g_base;

static void nic_out(unsigned char reg, unsigned char val)
{
    out_byte(g_base + reg, val);
}

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern void out_byte_word(unsigned int port, unsigned int val);
#pragma aux out_byte_word = "out dx, ax" parm [dx] [ax] modify exact [];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

/* REP string ops on the data port — exercises the device's str_fn
 * dispatch path.  DS:SI for OUTS (default), ES:DI for INS.  Watcom
 * 16-bit tiny model: DS = ES = CS for in-segment buffers (.COM).
 *
 * outsw/insw are 80186+ instructions.  Our build target is -0 (8086)
 * so wcc rejects the mnemonics in inline asm — encode the opcodes
 * directly: 0xF3 0x6F = rep outsw, 0xF3 0x6D = rep insw. */
extern void rep_outsw_ds_si(unsigned int port,
                            unsigned int count,
                            unsigned char *src);
#pragma aux rep_outsw_ds_si =                 \
    "cld"                                     \
    "db 0F3h, 6Fh"                            \
    parm [dx] [cx] [si] modify exact [cx si];

extern void rep_insw_es_di(unsigned int port,
                           unsigned int count,
                           unsigned char *dst);
#pragma aux rep_insw_es_di =                  \
    "push es"                                 \
    "push ds"                                 \
    "pop  es"                                 \
    "cld"                                     \
    "db 0F3h, 6Dh"                            \
    "pop  es"                                 \
    parm [dx] [cx] [di] modify exact [cx di];

static unsigned char nic_in(unsigned char reg)
{
    return in_byte(g_base + reg);
}

static void nic_select_page(unsigned char page)
{
    /* Preserve STA bit if set, abort any pending remote DMA. */
    unsigned char cr = nic_in(R_CR) & 0x07;       /* keep STP/STA/TXP */
    cr |= CR_RD_ABORT;
    cr &= ~(CR_PS0 | CR_PS1);
    cr |= (page & 3) << 6;
    nic_out(R_CR, cr);
}

/* =====================================================================
 * Remote DMA helpers — used to push TX data into NIC memory and pull
 * RX data out.  DCR.WTS=1 means 16-bit data port accesses.
 * =====================================================================
 */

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
        if (nic_in(R_ISR) & ISR_RDC) {
            nic_out(R_ISR, ISR_RDC);   /* W1C */
            return 1;
        }
    }
    return 0;
}

/* =====================================================================
 * Test buffers.
 * =====================================================================
 */

#define FRAME_LEN  60   /* minimum Ethernet frame, no FCS */

static unsigned char tx_frame[FRAME_LEN];
static unsigned char rx_header[4];
static unsigned char rx_body[FRAME_LEN];

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[NE2KTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static void log_mac(const unsigned char *m)
{
    int i;
    for (i = 0; i < 6; i++) {
        log_hex8(m[i]);
        if (i < 5) log_char(':');
    }
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    unsigned int  bdf;
    unsigned int  bar_lo, bar_hi;
    unsigned long bar;
    unsigned long spin;
    unsigned int  i;
    unsigned char isr;
    unsigned char curr;
    unsigned int  rx_addr;
    int           cmp_ok;

    log_str(TAG); log_str("begin\n");

    /* ===== A. PCI BIOS find ===== */

    bdf = pci_find(0x10EC, 0x8029);
    log_tag("pci_find"); log_str("bdf="); log_hex16(bdf);
    log_str(" "); log_pass(bdf != 0xFFFF); log_nl();
    if (bdf == 0xFFFF) goto done;

    /* BAR0 is at PCI config offset 0x10 — read two 16-bit words. */
    bar_lo = pci_read16(bdf, 0x10);
    bar_hi = pci_read16(bdf, 0x12);
    bar = ((unsigned long)bar_hi << 16) | bar_lo;
    /* Strip the bottom 2 bits: bit 0 = I/O indicator, bit 1 = reserved. */
    g_base = (unsigned int)(bar & 0xFFFCUL);
    log_tag("bar0"); log_str("raw="); log_hex32(bar);
    log_str(" base="); log_hex16(g_base);
    log_str(" "); log_pass(g_base != 0); log_nl();
    if (g_base == 0) goto done;

    /* ===== B. Reset + init ===== */

    /* Trigger reset by reading the reset port (writes also work; per
     * datasheet the reset port performs the action on any access). */
    out_byte(g_base + R_RESET, in_byte(g_base + R_RESET));
    spin = 0x10000UL;
    while (spin-- && !(nic_in(R_ISR) & ISR_RST)) { /* spin */ }
    log_tag("reset"); log_str("isr_rst=");
    log_pass(nic_in(R_ISR) & ISR_RST); log_nl();
    nic_out(R_ISR, 0xFF);   /* clear all */

    /* Page 0 setup. */
    nic_out(R_CR,     CR_STP | CR_RD_ABORT);   /* stop, page 0 */
    nic_out(R_DCR,    DCR_INIT);
    nic_out(R_RBCR0,  0);
    nic_out(R_RBCR1,  0);
    nic_out(R_RCR,    RCR_ACCEPT_ALL);
    nic_out(R_TCR,    TCR_LB_INT);
    nic_out(R_TPSR,   TX_PAGE);
    nic_out(R_PSTART, RX_START);
    nic_out(R_PSTOP,  RX_STOP);
    nic_out(R_BNRY,   RX_START);
    nic_out(R_ISR,    0xFF);
    nic_out(R_IMR,    0x00);            /* poll, don't interrupt */

    /* Page 1: program MAC + initial CURR. */
    nic_select_page(1);
    for (i = 0; i < 6; i++)
        nic_out(R_PAR0 + i, our_mac[i]);
    nic_out(R_CURR,   RX_START + 1);

    /* Back to page 0, start NIC. */
    nic_select_page(0);
    nic_out(R_CR,     CR_STA | CR_RD_ABORT);
    nic_out(R_TCR,    TCR_LB_INT);      /* re-arm loopback (sticky) */

    log_tag("init"); log_str("rcr="); log_hex8(nic_in(R_RCR));
    log_str(" tcr="); log_hex8(nic_in(R_TCR));
    log_str(" dcr="); log_hex8(nic_in(R_DCR)); log_nl();
    log_tag("our_mac"); log_str("=");
    log_mac(our_mac); log_nl();

    /* ===== C. Build + TX a 60-byte frame ===== */

    /* Ethernet header: dst = our MAC (so PAR filter accepts the loopback
     * frame), src = our MAC, EtherType = 0x0800 (IPv4).  Payload begins
     * at offset 14 with pattern 0xA5 ^ idx. */
    for (i = 0; i < 6; i++) tx_frame[i]     = our_mac[i];      /* dst */
    for (i = 0; i < 6; i++) tx_frame[6 + i] = our_mac[i];      /* src */
    tx_frame[12] = 0x08;                                       /* type hi */
    tx_frame[13] = 0x00;                                       /* type lo */
    for (i = 14; i < FRAME_LEN; i++)
        tx_frame[i] = (unsigned char)(0xA5 ^ i);

    /* Remote DMA write to NIC memory at TX_PAGE * 256. */
    rdma_setup((unsigned int)TX_PAGE << 8, FRAME_LEN, CR_RD_WRITE);
    /* DCR.WTS=1 means we write 16-bit words to the data port.  Even
     * byte counts only (FRAME_LEN=60, OK). */
    for (i = 0; i < FRAME_LEN; i += 2) {
        unsigned int w = tx_frame[i] | ((unsigned int)tx_frame[i + 1] << 8);
        out_byte_word(g_base + R_DATA, w);
    }
    if (!rdma_wait_complete()) {
        log_tag("rdma_write"); log_str(" FAIL_TIMEOUT\n");
        goto done;
    }
    log_tag("rdma_write"); log_str(" "); log_pass(1); log_nl();

    /* Issue TX. */
    nic_out(R_TPSR,  TX_PAGE);
    nic_out(R_TBCR0, (unsigned char)(FRAME_LEN & 0xFF));
    nic_out(R_TBCR1, (unsigned char)((FRAME_LEN >> 8) & 0xFF));
    nic_out(R_CR,    CR_TXP | CR_STA | CR_RD_ABORT);

    /* ===== D. Poll ISR for PRX ===== */
    /*
     * Per DP8390 datasheet TCR.LB[1:0]=01 (internal loopback mode 1):
     * the transmit bytes are looped back through the receive path
     * without ever leaving the chip.  No "transmit complete" event
     * is generated — only PRX (packet received).  Don't expect PTX.
     *
     * Native QEMU's ne2000.c, separately, doesn't implement internal
     * loopback at all (treats LB=01 like normal TX) — it sets PTX
     * and skips the loopback RX path.  S11 documents this as an
     * upstream QEMU limitation; ours and Bochs both follow the
     * datasheet and round-trip the frame.
     */
    spin = 0x200000UL;
    while (spin--) {
        isr = nic_in(R_ISR);
        if (isr & (ISR_PRX | ISR_PTX)) break;
    }
    log_tag("isr_after_tx"); log_str("isr="); log_hex8(isr);
    log_str(" ptx="); log_dec((isr & ISR_PTX) != 0);
    log_str(" prx="); log_dec((isr & ISR_PRX) != 0);
    log_str(" "); log_pass(isr & ISR_PRX);
    log_nl();
    nic_out(R_ISR, isr);    /* W1C — clear what we just observed */

    /* ===== E. Read RX packet via remote DMA ===== */

    /* CURR (page 1) tells where NIC will write next.  After 1 packet,
     * CURR has advanced past it.  Read header at (BNRY + 1) << 8.  */
    nic_select_page(1);
    curr = nic_in(R_CURR);
    nic_select_page(0);
    log_tag("curr_after_rx"); log_str("=");
    log_hex8(curr); log_str(" expect>="); log_hex8(RX_START + 1); log_nl();

    rx_addr = ((unsigned int)(RX_START + 1)) << 8;

    /* Header: 4 bytes (status / next / count lo / count hi). */
    rdma_setup(rx_addr, 4, CR_RD_READ);
    {
        unsigned int w0 = in_word(g_base + R_DATA);
        unsigned int w1 = in_word(g_base + R_DATA);
        rx_header[0] = (unsigned char)(w0 & 0xFF);
        rx_header[1] = (unsigned char)((w0 >> 8) & 0xFF);
        rx_header[2] = (unsigned char)(w1 & 0xFF);
        rx_header[3] = (unsigned char)((w1 >> 8) & 0xFF);
    }
    if (!rdma_wait_complete()) {
        log_tag("rdma_read_hdr"); log_str(" FAIL_TIMEOUT\n");
        goto done;
    }
    log_tag("rx_header"); log_str("status=");
    log_hex8(rx_header[0]);
    log_str(" next="); log_hex8(rx_header[1]);
    log_str(" len="); log_dec(rx_header[2] | ((unsigned int)rx_header[3] << 8));
    log_nl();

    /* Body: FRAME_LEN bytes starting at rx_addr + 4. */
    rdma_setup(rx_addr + 4, FRAME_LEN, CR_RD_READ);
    for (i = 0; i < FRAME_LEN; i += 2) {
        unsigned int w = in_word(g_base + R_DATA);
        rx_body[i]     = (unsigned char)(w & 0xFF);
        rx_body[i + 1] = (unsigned char)((w >> 8) & 0xFF);
    }
    if (!rdma_wait_complete()) {
        log_tag("rdma_read_body"); log_str(" FAIL_TIMEOUT\n");
        goto done;
    }

    /* Byte-by-byte compare. */
    cmp_ok = 1;
    for (i = 0; i < FRAME_LEN; i++) {
        if (rx_body[i] != tx_frame[i]) { cmp_ok = 0; break; }
    }
    log_tag("loopback_compare");
    log_str(" "); log_pass(cmp_ok);
    if (!cmp_ok) {
        log_str(" first_diff_idx="); log_dec(i);
        log_str(" tx="); log_hex8(tx_frame[i]);
        log_str(" rx="); log_hex8(rx_body[i]);
    }
    log_nl();

    /* ===== F. Same loopback via REP string ops ===== */
    /*
     * Re-runs C/D/E using `rep outsw` / `rep insw` on the data port.
     * Single OUTW/INW already lands on the device's byte/word handler;
     * this exercises the device's str_fn dispatch — a separate code
     * path that, when missing, causes the dispatcher to silently drop
     * the entire transfer.  R4 Second Reality landed on exactly that
     * gap for VGA DAC; this section guards against the same class of
     * regression for ne2k. */

    /* Bump payload pattern so a stale RX from phase C/E can't masquerade
     * as a pass. */
    for (i = 14; i < FRAME_LEN; i++)
        tx_frame[i] = (unsigned char)(0x5A ^ i);

    rdma_setup((unsigned int)TX_PAGE << 8, FRAME_LEN, CR_RD_WRITE);
    rep_outsw_ds_si(g_base + R_DATA, FRAME_LEN / 2, tx_frame);
    if (!rdma_wait_complete()) {
        log_tag("rep_rdma_write"); log_str(" FAIL_TIMEOUT\n");
        goto done;
    }
    log_tag("rep_rdma_write"); log_str(" "); log_pass(1); log_nl();

    nic_out(R_TPSR,  TX_PAGE);
    nic_out(R_TBCR0, (unsigned char)(FRAME_LEN & 0xFF));
    nic_out(R_TBCR1, (unsigned char)((FRAME_LEN >> 8) & 0xFF));
    nic_out(R_CR,    CR_TXP | CR_STA | CR_RD_ABORT);

    spin = 0x200000UL;
    while (spin--) {
        isr = nic_in(R_ISR);
        if (isr & (ISR_PRX | ISR_PTX)) break;
    }
    log_tag("rep_isr_after_tx"); log_str("isr="); log_hex8(isr);
    log_str(" "); log_pass(isr & ISR_PRX); log_nl();
    nic_out(R_ISR, isr);

    nic_select_page(1);
    curr = nic_in(R_CURR);
    nic_select_page(0);

    /* CURR advances modulo the ring [RX_START .. RX_STOP).  Header sits
     * at (CURR - 1) wrapped into the ring, since the chip's next-write
     * pointer is one page past the last packet. */
    {
        unsigned char prev_page = (unsigned char)(curr - 1);
        if (prev_page < RX_START) prev_page = RX_STOP - 1;
        rx_addr = ((unsigned int)prev_page) << 8;
    }

    rdma_setup(rx_addr, 4, CR_RD_READ);
    rep_insw_es_di(g_base + R_DATA, 2, rx_header);
    if (!rdma_wait_complete()) {
        log_tag("rep_rdma_read_hdr"); log_str(" FAIL_TIMEOUT\n");
        goto done;
    }

    rdma_setup(rx_addr + 4, FRAME_LEN, CR_RD_READ);
    rep_insw_es_di(g_base + R_DATA, FRAME_LEN / 2, rx_body);
    if (!rdma_wait_complete()) {
        log_tag("rep_rdma_read_body"); log_str(" FAIL_TIMEOUT\n");
        goto done;
    }

    cmp_ok = 1;
    for (i = 0; i < FRAME_LEN; i++) {
        if (rx_body[i] != tx_frame[i]) { cmp_ok = 0; break; }
    }
    log_tag("rep_loopback_compare");
    log_str(" "); log_pass(cmp_ok);
    if (!cmp_ok) {
        log_str(" first_diff_idx="); log_dec(i);
        log_str(" tx="); log_hex8(tx_frame[i]);
        log_str(" rx="); log_hex8(rx_body[i]);
    }
    log_nl();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
