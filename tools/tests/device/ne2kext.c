/*
 * tools/tests/ne2kext.c
 *
 * OS Adapter Layer 2 scenario S43 — NE2000 extended surface beyond S11.
 * Covers six NE2000 behaviours:
 *
 *   Page 2 (diagnostic)        — CR.PS=10b read-only mirror
 *   MAC ROM (32 byte doubled)  — remote DMA read of addresses 0..31
 *   Broadcast 수신              — RCR.AB + dst=FF:FF:FF:FF:FF:FF
 *   Promiscuous                — RCR.PRO + non-match dst MAC
 *   Multicast filter (hash)    — MAR=0xFF catch-all + RCR.AM + multicast dst
 *   IRQ PCI INTx (PIIX4 라우팅) — IMR + IRQ ISR install + TX trigger
 *
 * Reuses S11 ne2ktest.c init pattern (PCI find, BAR0, reset, DCR/RCR/
 * TCR setup, page 1 PAR/CURR).  Each loopback variant phase resets
 * state via a full reinit, then runs one TX-loopback-RX cycle with
 * the phase-specific RCR/MAR/dst-MAC and verifies PRX + body match.
 *
 * IRQ phase reads NE2K PCI config 0x3C (interrupt_line) to discover
 * its assigned ISA IRQ, installs an ISR on the matching vector,
 * unmasks at the appropriate PIC, sets IMR=ISR_PRX, triggers TX-
 * loopback, and verifies the IRQ counter increment.
 *
 * 3-way comparison: PCI bus/devfn + BAR0 + assigned IRQ may vary by
 * PCI placement and are normalized.  Page 2 mirror values, MAC ROM
 * contents, and packet match flags should be byte-identical across
 * ours / Bochs / native QEMU.
 *
 * CRC disable and the host bridge are NOT
 * exercised here (CRC engine differs across axes; iPXE is host-side
 * only, not guest-observable).
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * PCI BIOS helpers (same as S11)
 * =====================================================================
 */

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
 * NE2000 register layout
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
#define R_MAR0      0x08    /* page 1: multicast hash table */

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

#define RCR_AR      0x10    /* PRO — promiscuous (accept all) */
#define RCR_AB      0x04    /* broadcast accept */
#define RCR_AM      0x08    /* multicast accept (hash filter) */
#define RCR_PROMISC 0x10
#define RCR_ACCEPT_ALL  0x1F

#define TCR_LB_INT      0x02

#define DCR_INIT        0x49

#define TX_PAGE         0x40
#define RX_START        0x46
#define RX_STOP         0x80

#define PIC1_DATA   0x21
#define PIC2_DATA   0xA1
#define PIC1_CMD    0x20
#define PIC2_CMD    0xA0
#define PIC_EOI     0x20

#define BDA_SEG          0x0040u
#define IRQ_COUNT_OFF    0x00F4u  /* 2 bytes — disjoint from S10/S12/S14/S16/S17/S41 */
#define BASE_CACHE_OFF   0x00F6u  /* 2 bytes — g_base cached for ISR access (DS=0 inside __interrupt) */
#define IRQ_CACHE_OFF    0x00F8u  /* 2 bytes — g_irq cached for ISR */

static const unsigned char our_mac[6] = {
    0x52, 0x54, 0x00, 0x12, 0x34, 0x56
};

unsigned int g_base;
unsigned char g_irq;

/* =====================================================================
 * Port I/O
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern void out_byte_word(unsigned int port, unsigned int val);
#pragma aux out_byte_word = "out dx, ax" parm [dx] [ax] modify exact [];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

static void nic_out(unsigned char reg, unsigned char val)
{
    out_byte(g_base + reg, val);
}

static unsigned char nic_in(unsigned char reg)
{
    return in_byte(g_base + reg);
}

static void nic_select_page(unsigned char page)
{
    unsigned char cr = nic_in(R_CR) & 0x07;
    cr |= CR_RD_ABORT;
    cr &= ~(CR_PS0 | CR_PS1);
    cr |= (page & 3) << 6;
    nic_out(R_CR, cr);
}

/* =====================================================================
 * IVT install (S10/S16 pattern — wlink segment-relocation workaround)
 * =====================================================================
 */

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

/* =====================================================================
 * IRQ ISR — clear ISR bits, EOI master + slave, bump counter.
 *
 * DS is zero on entry under tiny .COM (wlink's `system com` drops the
 * segment relocation in Watcom's __interrupt prologue) — see
 * [[watcom-isr-in-tiny-com]].  We can't touch DGROUP globals like
 * g_base / g_irq here.  Cache them in BDA scratch (BASE_CACHE_OFF /
 * IRQ_CACHE_OFF) before installing the ISR, then read via __far
 * pointer (ES override, sidesteps the broken DS).
 *
 * Without this trick, reading g_base returns garbage from segment 0,
 * the `in al, dx` reads an undefined I/O port, ISR W1C never lands,
 * NE2K IRQ line stays high → IRQ re-fires forever (observed on Bochs
 * as an unending stream of "[PIC] master OCW2 EOI_nonspecific").
 * =====================================================================
 */

void __interrupt __far ne2k_irq_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ_COUNT_OFF);
    unsigned int __far *base_p  = MK_FP(BDA_SEG, BASE_CACHE_OFF);
    unsigned int __far *irq_p   = MK_FP(BDA_SEG, IRQ_CACHE_OFF);
    unsigned int base = *base_p;
    unsigned char irq = (unsigned char)*irq_p;
    unsigned char isr_val;

    /* Read and W1C the NE2K ISR via the cached base. */
    isr_val = in_byte(base + R_ISR);
    out_byte(base + R_ISR, isr_val);

    /* PCI IRQ may be on master (< 8) or slave (>= 8) PIC. */
    if (irq >= 8)
        out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);

    (*counter)++;
}

static unsigned int irq_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ_COUNT_OFF);
    return *p;
}

static void irq_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * Remote DMA helpers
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
            nic_out(R_ISR, ISR_RDC);
            return 1;
        }
    }
    return 0;
}

/* =====================================================================
 * Frame TX + loopback RX helpers
 * =====================================================================
 */

#define FRAME_LEN  60

static unsigned char tx_frame[FRAME_LEN];
static unsigned char rx_header[4];
static unsigned char rx_body[FRAME_LEN];

/* Build an Ethernet frame: dst (6) + src=our_mac (6) + type 0x0800 (2)
 * + body of `0xA5 ^ idx`. */
static void build_frame(const unsigned char *dst)
{
    unsigned int i;
    for (i = 0; i < 6; i++) tx_frame[i]     = dst[i];
    for (i = 0; i < 6; i++) tx_frame[6 + i] = our_mac[i];
    tx_frame[12] = 0x08;
    tx_frame[13] = 0x00;
    for (i = 14; i < FRAME_LEN; i++)
        tx_frame[i] = (unsigned char)(0xA5 ^ i);
}

/* Load TX into NIC RAM at TX_PAGE, issue TXP. */
static int send_frame(void)
{
    unsigned int i;

    rdma_setup((unsigned int)TX_PAGE << 8, FRAME_LEN, CR_RD_WRITE);
    for (i = 0; i < FRAME_LEN; i += 2) {
        unsigned int w = tx_frame[i] | ((unsigned int)tx_frame[i + 1] << 8);
        out_byte_word(g_base + R_DATA, w);
    }
    if (!rdma_wait_complete()) return 0;

    nic_out(R_TPSR,  TX_PAGE);
    nic_out(R_TBCR0, (unsigned char)(FRAME_LEN & 0xFF));
    nic_out(R_TBCR1, (unsigned char)((FRAME_LEN >> 8) & 0xFF));
    nic_out(R_CR,    CR_TXP | CR_STA | CR_RD_ABORT);
    return 1;
}

/* Poll ISR for PRX (and/or PTX).  Returns the ISR snapshot. */
static unsigned char poll_isr(void)
{
    unsigned long spin = 0x200000UL;
    unsigned char isr = 0;
    while (spin--) {
        isr = nic_in(R_ISR);
        if (isr & (ISR_PRX | ISR_PTX | ISR_RXE)) break;
    }
    return isr;
}

/* Read RX header + body from BNRY+1 page. */
static int read_rx_packet(void)
{
    unsigned int rx_addr = ((unsigned int)(RX_START + 1)) << 8;
    unsigned int w0, w1, w;
    unsigned int i;

    rdma_setup(rx_addr, 4, CR_RD_READ);
    w0 = in_word(g_base + R_DATA);
    w1 = in_word(g_base + R_DATA);
    rx_header[0] = (unsigned char)(w0 & 0xFF);
    rx_header[1] = (unsigned char)((w0 >> 8) & 0xFF);
    rx_header[2] = (unsigned char)(w1 & 0xFF);
    rx_header[3] = (unsigned char)((w1 >> 8) & 0xFF);
    if (!rdma_wait_complete()) return 0;

    rdma_setup(rx_addr + 4, FRAME_LEN, CR_RD_READ);
    for (i = 0; i < FRAME_LEN; i += 2) {
        w = in_word(g_base + R_DATA);
        rx_body[i]     = (unsigned char)(w & 0xFF);
        rx_body[i + 1] = (unsigned char)((w >> 8) & 0xFF);
    }
    if (!rdma_wait_complete()) return 0;
    return 1;
}

/* =====================================================================
 * NIC init — first-time only.  Phases that follow change just RCR /
 * MAR / RX-ring pointers without a fresh hardware reset.  Bochs's
 * NE2000 hangs after a second R_RESET write (the device gets stuck
 * in some half-reset state), so we keep the single initial reset and
 * use light reinit_for_phase() for the per-phase tweaks.
 * =====================================================================
 */

static void nic_initial_reset_and_init(void)
{
    unsigned long spin;
    unsigned int i;

    out_byte(g_base + R_RESET, in_byte(g_base + R_RESET));
    spin = 0x10000UL;
    while (spin-- && !(nic_in(R_ISR) & ISR_RST)) { /* spin */ }
    nic_out(R_ISR, 0xFF);

    nic_out(R_CR,     CR_STP | CR_RD_ABORT);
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
    nic_out(R_IMR,    0x00);

    nic_select_page(1);
    for (i = 0; i < 6; i++)
        nic_out(R_PAR0 + i, our_mac[i]);
    for (i = 0; i < 8; i++)
        nic_out(R_MAR0 + i, 0);
    nic_out(R_CURR,   RX_START + 1);
    nic_select_page(0);
    nic_out(R_CR,     CR_STA | CR_RD_ABORT);
    nic_out(R_TCR,    TCR_LB_INT);
}

/* Light reinit — rewinds the RX ring pointers and rewrites RCR + MAR.
 * No hardware reset.  Page 0 + Page 1 visits but no STP/STA cycle. */
static void reinit_for_phase(unsigned char rcr, unsigned char mar_val)
{
    unsigned int i;

    /* W1C any pending ISR bits from the previous phase. */
    nic_out(R_ISR, 0xFF);

    /* Update RCR.  TCR stays at loop mode 1 (sticky across phases). */
    nic_out(R_RCR, rcr);

    /* Reset RX ring pointers. */
    nic_out(R_BNRY, RX_START);
    nic_select_page(1);
    nic_out(R_CURR, RX_START + 1);
    /* MAR for multicast filter. */
    for (i = 0; i < 8; i++)
        nic_out(R_MAR0 + i, mar_val);
    nic_select_page(0);
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[NE2KEXT] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static int body_matches_tx(void)
{
    unsigned int i;
    for (i = 0; i < FRAME_LEN; i++)
        if (rx_body[i] != tx_frame[i]) return 0;
    return 1;
}

/* Common loopback verifier: send tx_frame, poll for PRX, optionally
 * read RX + match body.  Logs phase_key + outcome. */
static void verify_loopback(const char *phase_key)
{
    unsigned char isr;
    int rx_ok, body_ok;

    if (!send_frame()) {
        log_tag(phase_key); log_str("send_frame=FAIL\n");
        return;
    }

    isr = poll_isr();
    if (!(isr & ISR_PRX)) {
        log_tag(phase_key);
        log_str("isr="); log_hex8(isr);
        log_str(" prx_seen=0 FAIL\n");
        nic_out(R_ISR, isr);
        return;
    }
    nic_out(R_ISR, isr);

    rx_ok   = read_rx_packet();
    body_ok = rx_ok && body_matches_tx();
    log_tag(phase_key);
    log_str("prx=1 rx_ok="); log_dec(rx_ok);
    log_str(" body_match="); log_dec(body_ok);
    log_str(" "); log_pass(body_ok);
    log_nl();
}

/* =====================================================================
 * Phase 1 — Page 2 read
 *
 * Page 2 mirrors a handful of page 0 r/w registers (read-only) plus
 * internal counters.  After nic_reset_and_init, the mirrors should
 * match the init values exactly.
 * =====================================================================
 */

static void phase_1_page2(void)
{
    unsigned char pstart_m, pstop_m, tpsr_m, rcr_m, tcr_m, dcr_m, imr_m;

    /* Page 2 read uses the initial-reset state directly.  RCR is
     * RCR_ACCEPT_ALL from nic_initial_reset_and_init. */

    nic_select_page(2);
    pstart_m = nic_in(0x01);
    pstop_m  = nic_in(0x02);
    tpsr_m   = nic_in(0x04);
    rcr_m    = nic_in(0x0C);
    tcr_m    = nic_in(0x0D);
    dcr_m    = nic_in(0x0E);
    imr_m    = nic_in(0x0F);
    nic_select_page(0);

    log_tag("p2_pstart"); log_str("="); log_hex8(pstart_m);
    log_str(" "); log_pass(pstart_m == RX_START); log_nl();
    log_tag("p2_pstop");  log_str("="); log_hex8(pstop_m);
    log_str(" "); log_pass(pstop_m == RX_STOP); log_nl();
    log_tag("p2_tpsr");   log_str("="); log_hex8(tpsr_m);
    log_str(" "); log_pass(tpsr_m == TX_PAGE); log_nl();
    log_tag("p2_rcr");    log_str("="); log_hex8(rcr_m);
    log_str(" "); log_pass(rcr_m == RCR_ACCEPT_ALL); log_nl();
    log_tag("p2_tcr");    log_str("="); log_hex8(tcr_m);
    log_str(" "); log_pass(tcr_m == TCR_LB_INT); log_nl();
    log_tag("p2_dcr");    log_str("="); log_hex8(dcr_m);
    log_str(" "); log_pass(dcr_m == DCR_INIT); log_nl();
    log_tag("p2_imr");    log_str("="); log_hex8(imr_m);
    log_str(" "); log_pass(imr_m == 0x00); log_nl();
}

/* =====================================================================
 * Phase 2 — MAC ROM remote DMA read
 *
 * NE2000 "PROM" lives at remote DMA addresses 0..31.  On RTL8029
 * convention the 6 MAC bytes appear at even positions (0,2,4,6,8,10),
 * each byte doubled so addresses 1,3,5,7,9,11 mirror the same value.
 * Positions 12..31 are typically signature bytes (0x57/0x57 for NE2000).
 *
 * Remote DMA read in byte mode (DCR.WTS=0).  We read 32 bytes as 16
 * 16-bit words and just split out the lo/hi halves.
 * =====================================================================
 */

static unsigned char rom_bytes[32];

static void phase_2_mac_rom(void)
{
    unsigned int i;
    unsigned int w;
    int doubled_ok, mac_match_ok;

    /* MAC ROM read.  State carried from Phase 1 (no reset). */

    rdma_setup(0, 32, CR_RD_READ);
    for (i = 0; i < 32; i += 2) {
        w = in_word(g_base + R_DATA);
        rom_bytes[i]     = (unsigned char)(w & 0xFF);
        rom_bytes[i + 1] = (unsigned char)((w >> 8) & 0xFF);
    }
    rdma_wait_complete();

    /* Log first 12 bytes (MAC area) */
    log_tag("rom_mac_area"); log_str("=");
    for (i = 0; i < 12; i++) {
        log_hex8(rom_bytes[i]);
        if (i < 11) log_char(' ');
    }
    log_nl();

    /* Verify even positions hold our MAC bytes */
    mac_match_ok = 1;
    for (i = 0; i < 6; i++) {
        if (rom_bytes[i * 2] != our_mac[i]) {
            mac_match_ok = 0;
            break;
        }
    }
    log_tag("rom_mac_even");
    log_str(" "); log_pass(mac_match_ok); log_nl();

    /* Verify odd positions duplicate even (RTL8029 convention) */
    doubled_ok = 1;
    for (i = 0; i < 6; i++) {
        if (rom_bytes[i * 2 + 1] != rom_bytes[i * 2]) {
            doubled_ok = 0;
            break;
        }
    }
    log_tag("rom_doubled");
    log_str(" "); log_pass(doubled_ok); log_nl();
}

/* =====================================================================
 * Phases 3-5 — Filter loopback tests (broadcast / promiscuous / multicast)
 *
 * Common pattern: reinit with phase-specific RCR (and MAR for multicast),
 * build TX frame with phase-specific dst MAC, call verify_loopback.
 * If RCR gate fails, PRX would not be set → FAIL.
 * =====================================================================
 */

static void phase_3_broadcast(void)
{
    static const unsigned char broadcast[6] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    };
    reinit_for_phase(RCR_AB, 0);
    build_frame(broadcast);
    verify_loopback("broadcast");
}

static void phase_4_promiscuous(void)
{
    /* dst is a unicast MAC that does NOT match our PAR.  Without
     * promisc, NE2000 would drop this frame. */
    static const unsigned char foreign_mac[6] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66
    };
    reinit_for_phase(RCR_PROMISC, 0);
    build_frame(foreign_mac);
    verify_loopback("promiscuous");
}

static void phase_5_multicast(void)
{
    /* dst is a multicast MAC (bit 0 of first byte = 1).  Use IPv4
     * mDNS group address 01:00:5E:00:00:FB. */
    static const unsigned char mcast_mac[6] = {
        0x01, 0x00, 0x5E, 0x00, 0x00, 0xFB
    };
    /* MAR = 0xFF×8 → all hash buckets accepted, avoids computing the
     * NE2000 CRC32 hash function inside the .COM. */
    reinit_for_phase(RCR_AM, 0xFF);
    build_frame(mcast_mac);
    verify_loopback("multicast");
}

/* =====================================================================
 * Phase 6 — IRQ PCI INTx delivery
 *
 * Read NE2K's PCI config interrupt_line (offset 0x3C) to discover the
 * assigned ISA IRQ.  Install our ISR + unmask at the right PIC + set
 * IMR=ISR_PRX, trigger TX-loopback, verify IRQ counter incremented.
 * =====================================================================
 */

static void phase_6_irq(unsigned int bdf)
{
    unsigned int  intr_word;
    unsigned char vec;
    unsigned long saved;
    unsigned char pic1_save, pic2_save;
    unsigned char pic1_new, pic2_new;
    unsigned int  count_before, count_after;
    unsigned long spin;

    /* PCI config offset 0x3C is { interrupt_line, interrupt_pin }
     * (interrupt_line is the low byte). */
    intr_word = pci_read16(bdf, 0x3C);
    g_irq = (unsigned char)(intr_word & 0xFF);

    log_tag("pci_irq"); log_str("line="); log_hex8(g_irq);
    log_str(" pin="); log_hex8((unsigned char)((intr_word >> 8) & 0xFF));
    log_nl();

    if (g_irq >= 16) {
        log_tag("irq_skip"); log_str("invalid irq line\n");
        return;
    }

    /* BIOS PIC remap: master base 0x08, slave base 0x70.  Vector =
     * master_base + irq (for irq 0..7) or slave_base + irq-8. */
    if (g_irq < 8)
        vec = (unsigned char)(0x08 + g_irq);
    else
        vec = (unsigned char)(0x70 + (g_irq - 8));

    log_tag("irq_vec"); log_str("="); log_hex8(vec); log_nl();

    /* Cache g_base + g_irq in BDA so the ISR can read them under DS=0.
     * Without this the ISR's `in al, dx` uses garbage (segment-0 alias
     * of g_base) → never clears NE2K ISR → IRQ re-fires forever. */
    {
        unsigned int __far *base_p = MK_FP(BDA_SEG, BASE_CACHE_OFF);
        unsigned int __far *irq_p  = MK_FP(BDA_SEG, IRQ_CACHE_OFF);
        *base_p = g_base;
        *irq_p  = (unsigned int)g_irq;
    }

    /* Save + install ISR */
    irq_count_reset();
    saved = install_ivt_cs(vec, (unsigned int)ne2k_irq_isr);

    /* Save PIC masks, unmask our IRQ.  For irq>=8 also unmask master
     * line 2 (cascade) so the slave's signal reaches the CPU. */
    pic1_save = in_byte(PIC1_DATA);
    pic2_save = in_byte(PIC2_DATA);
    if (g_irq < 8) {
        pic1_new = (unsigned char)(pic1_save & ~(1u << g_irq));
        out_byte(PIC1_DATA, pic1_new);
    } else {
        pic1_new = (unsigned char)(pic1_save & ~(1u << 2));
        pic2_new = (unsigned char)(pic2_save & ~(1u << (g_irq - 8)));
        out_byte(PIC1_DATA, pic1_new);
        out_byte(PIC2_DATA, pic2_new);
    }

    /* Reinit NIC with accept-all RCR + IMR=PRX */
    reinit_for_phase(RCR_ACCEPT_ALL, 0);
    nic_out(R_IMR, ISR_PRX);

    /* TX loopback to ourselves */
    build_frame(our_mac);
    count_before = irq_count_read();
    if (!send_frame()) {
        log_tag("irq_send"); log_str("FAIL\n");
        goto restore;
    }

    /* Wait for IRQ counter to bump.  ISR runs asynchronously when the
     * NIC asserts INTx → PIIX3 → PIC. */
    spin = 0x200000UL;
    while (spin-- && irq_count_read() == count_before) { /* spin */ }
    count_after = irq_count_read();

    log_tag("irq_count"); log_str("before=");
    log_dec(count_before);
    log_str(" after="); log_dec(count_after);
    log_str(" "); log_pass(count_after > count_before);
    log_nl();

restore:
    /* Restore PIC masks + IVT */
    if (g_irq < 8) {
        out_byte(PIC1_DATA, pic1_save);
    } else {
        out_byte(PIC1_DATA, pic1_save);
        out_byte(PIC2_DATA, pic2_save);
    }
    restore_ivt(vec, saved);
    nic_out(R_IMR, 0);
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    unsigned int bdf;
    unsigned int bar_lo, bar_hi;
    unsigned long bar;

    log_str(TAG); log_str("begin\n");

    /* PCI find + BAR0 (same as S11) */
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

    /* Single initial reset + full init.  Subsequent phases use
     * reinit_for_phase() (no hardware reset, just RCR/MAR/ring-ptr
     * tweaks).  Bochs's NE2000 hangs after a second R_RESET write,
     * so we never re-trigger it. */
    nic_initial_reset_and_init();

    /* Phase 1: Page 2 mirror reads */
    phase_1_page2();

    /* Phase 2: MAC ROM remote DMA read */
    phase_2_mac_rom();

    /* Phase 3: Broadcast filter loopback */
    phase_3_broadcast();

    /* Phase 4: Promiscuous filter loopback */
    phase_4_promiscuous();

    /* Phase 5: Multicast filter (MAR=0xFF catch-all) loopback */
    phase_5_multicast();

    /* Phase 6: PCI IRQ INTx delivery */
    phase_6_irq(bdf);

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
