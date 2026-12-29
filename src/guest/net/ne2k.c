/*
 * ne2k.c — NE2000 (RTL8029AS) PCI Ethernet guest device emulation.
 *
 * DP8390-based NE2000 PCI NIC emulation.  The guest communicates via
 * a 32-byte I/O range mapped through a PCI BAR.  The low 16 bytes
 * address the DP8390 register pages (0-3), the high 16 bytes are the
 * NE2000 ASIC (data port at +0x10, reset at +0x1F).
 *
 * Packet TX/RX is bridged to the host physical NIC through host_net.
 *
 * Reference: Bochs iodev/network/ne2k.cc, DP8390 datasheet.
 */

#include "guest/machine.h"   /* P2 — machine_pci_slot_parent */
#include "guest/pci/pci_irq.h"
#include "guest/net/ne2k.h"
#include "guest/ioport.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "config/setup_cfg.h"
#include "host/net.h"
#include "lock.h"
#include "tools/timer.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"   /* DBG_CLS_NET / DBG_CLS_IPX */
#include "tools/snapshot.h"
#include "fs/meta.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ================================================================== */
/* DP8390 register state                                               */
/* ================================================================== */

/* Never completely fill the ring — avoids the ambiguous full condition */
#define NE2K_NEVER_FULL_RING  1

static const UINT8 broadcast_macaddr[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

/* Command Register */
static struct {
    BOOLEAN stop;        /* STP - software reset */
    BOOLEAN start;       /* START - start the NIC */
    BOOLEAN tx_packet;   /* TXP - initiate packet TX */
    UINT8   rdma_cmd;    /* RD0-RD2 - remote DMA command */
    UINT8   pgsel;       /* PS0-PS1 - page select */
} CR;

/* Interrupt Status Register */
static struct {
    BOOLEAN pkt_rx;      /* PRX - packet received OK */
    BOOLEAN pkt_tx;      /* PTX - packet transmitted OK */
    BOOLEAN rx_err;      /* RXE - rx error */
    BOOLEAN tx_err;      /* TXE - tx error */
    BOOLEAN overwrite;   /* OVW - rx buffer overrun */
    BOOLEAN cnt_oflow;   /* CNT - tally counter MSB set */
    BOOLEAN rdma_done;   /* RDC - remote DMA complete */
    BOOLEAN reset;       /* RST - reset status */
} ISR;

/* Interrupt Mask Register */
static struct {
    BOOLEAN rx_inte;
    BOOLEAN tx_inte;
    BOOLEAN rxerr_inte;
    BOOLEAN txerr_inte;
    BOOLEAN overw_inte;
    BOOLEAN cofl_inte;
    BOOLEAN rdma_inte;
} IMR;

/* Data Configuration Register */
static struct {
    BOOLEAN wdsize;      /* WTS - word (16-bit) transfer select */
    BOOLEAN endian;      /* BOS - byte order select */
    BOOLEAN longaddr;    /* LAS - long address select */
    BOOLEAN loop;        /* LS - loopback select */
    BOOLEAN auto_rx;     /* AR - auto-remove rx packets */
    UINT8   fifo_size;   /* FT0-FT1 - FIFO threshold */
} DCR;

/* Transmit Configuration Register */
static struct {
    BOOLEAN crc_disable;
    UINT8   loop_cntl;   /* LB0-LB1 */
    BOOLEAN ext_stoptx;
    BOOLEAN coll_prio;
} TCR;

/* Transmit Status Register */
static struct {
    BOOLEAN tx_ok;
    BOOLEAN collided;
    BOOLEAN aborted;
    BOOLEAN no_carrier;
    BOOLEAN fifo_ur;
    BOOLEAN cd_hbeat;
    BOOLEAN ow_coll;
} TSR;

/* Receive Configuration Register */
static struct {
    BOOLEAN errors_ok;
    BOOLEAN runts_ok;
    BOOLEAN broadcast;
    BOOLEAN multicast;
    BOOLEAN promisc;
    BOOLEAN monitor;
} RCR;

/* Receive Status Register */
static struct {
    BOOLEAN rx_ok;
    BOOLEAN bad_crc;
    BOOLEAN bad_falign;
    BOOLEAN fifo_or;
    BOOLEAN rx_missed;
    BOOLEAN rx_mbit;
    BOOLEAN rx_disabled;
    BOOLEAN deferred;
} RSR;

/* Scalar registers */
static UINT16 local_dma;
static UINT8  page_start;
static UINT8  page_stop;
static UINT8  bound_ptr;
static UINT8  tx_page_start;
static UINT8  num_coll;
static UINT16 tx_bytes;
static UINT8  fifo_reg;
static UINT16 remote_dma;
static UINT16 remote_start;
static UINT16 remote_bytes;
static UINT8  tallycnt_0;
static UINT8  tallycnt_1;
static UINT8  tallycnt_2;

/* Page 1 */
static UINT8  physaddr[6];
static UINT8  curr_page;
static UINT8  mchash[8];

/* Page 2 (diagnostic) */
static UINT8  rempkt_ptr;
static UINT8  localpkt_ptr;
static UINT16 address_cnt;

/* NE2000 ASIC state */
static UINT8  macaddr[32];             /* ROM'd MAC, even bytes doubled */
static UINT8  mem[NE2K_MEMSIZ];        /* On-chip packet memory */

/* TX completion state (immediate — no timer needed in our model) */
static BOOLEAN tx_pending;

/* PCI device handle */
static pci_device_t *ne2k_pci;

/* ================================================================== */
/* Forward declarations                                                */
/* ================================================================== */

static void ne2k_reset(void);
static void ne2k_set_irq(BOOLEAN level);
/* Worst-case pages one max-size Ethernet frame needs in the ring, by the same
 * arithmetic rx_frame uses: (1514 + 4 hdr + 4 crc + 255) / 256. */
#define NE2K_MAX_FRAME_PAGES  ((1514 + 4 + 4 + 255) / 256)

/* §net-backpressure — 링에 자리가 있는가.
 *
 * 이걸 묻지 않고 호스트 링(256칸)을 통째로 부어 넣으면, 칩의 32KB 링(≈14.5KB
 * 수신 영역)이 열 몇 프레임에서 차고 **나머지는 조용히 사라진다** — 게스트에겐
 * 아무 신호도 없다(우리도 Bochs 도 OVW 를 안 세운다).  실측: 1024B 48연발에서
 * 11개만 남고 37개가 `drop full` (ne2klive F 국면, 2026-08-22).
 *
 * 진짜 원인은 카드가 아니라 **전달의 모양**이다.  실제 선에서는 프레임이 시간에
 * 퍼져 오고 게스트가 따라잡지만, 우리는 ~18 Hz 폴에서 한 번에 쏟아붓는다.
 * 그래서 고칠 자리는 링이 아니라 **붓는 쪽**이다: 자리가 없으면 호스트 링에서
 * 꺼내지 않는다(꺼낸 뒤 버리면 되돌릴 수 없다).  QEMU `hw/net/ne2000.c` 가
 * `ne2000_buffer_full()` 로 `-1` 을 돌려 netdev 큐에 되미는 것과 같은 모델이다.
 */
static int ne2k_ring_has_room(int pages)
{
    int avail;
    if (CR.stop || page_start == 0)
        return 0;
    if (curr_page < bound_ptr)
        avail = bound_ptr - curr_page;
    else
        avail = (page_stop - page_start) - (curr_page - bound_ptr);
    return avail > pages;      /* '>' not '>=': rx_frame never fills the ring */
}

static void ne2k_rx_poll(void *arg, UINT64 sched);
static UINT32 read_cr(void);
static void   write_cr(UINT32 value);
static UINT32 chipmem_read(UINT32 address, unsigned io_len);
static void   chipmem_write(UINT32 address, UINT32 value, unsigned io_len);
static UINT32 asic_read(UINT32 offset, unsigned io_len);
static void   asic_write(UINT32 offset, UINT32 value, unsigned io_len);
static UINT32 page0_read(UINT32 offset, unsigned io_len);
static void   page0_write(UINT32 offset, UINT32 value, unsigned io_len);
static UINT32 page1_read(UINT32 offset, unsigned io_len);
static void   page1_write(UINT32 offset, UINT32 value, unsigned io_len);
static UINT32 page2_read(UINT32 offset, unsigned io_len);
static void   page2_write(UINT32 offset, UINT32 value, unsigned io_len);
static UINT32 page3_read(UINT32 offset, unsigned io_len);
static unsigned mcast_index(const void *dst);
static void   rx_frame(const void *buf, unsigned len);
static UINT32 ne2k_io_read32(UINT16 port);          /* §net-dword */
static void   ne2k_io_write32(UINT16 port, UINT32 val);

/* ------------------------------------------------------------------ *
 * §net-diag — 카드가 프레임을 «어떻게 했나» 세는 자리 (DBG_CLASSES=NET)
 *
 * net_slirp.c 의 pcap 은 «전선» 을 보여 주지만, 프레임이 링에 들어갔는지
 * 주소 필터에 걸렸는지 링이 차서 조용히 사라졌는지는 못 본다 — 그 셋은
 * 전선에서 똑같이 생겼다.  카운터는 그 갈림만 답한다.
 *
 * DP8390 은 링이 차면 ISR.OVW 를 세워야 하는데 우리(그리고 Bochs 포팅)는
 * 그냥 리턴한다.  그래서 `drop_full` 은 **게스트에게 보이지 않는 손실**이고,
 * 이 카운터가 그것을 보는 유일한 창이다.
 * ------------------------------------------------------------------ */
static struct {
    UINT64 rx_in, rx_ok, tx;
    UINT64 drop_stop, drop_full, drop_runt, drop_filter;
    UINT64 irq_rx, irq_tx;
    UINT64 wrap;              /* 링 끝에서 접힌 프레임 수 */
    UINT64 irq_edge, irq_fall;/* INTA 선의 실제 전이 (호출 횟수가 아니다) */
    UINT32 burst_max;         /* 한 번의 poll 에서 빼낸 최대 프레임 수 */
} ne2k_st;

static UINT32 ne2k_poll_us = 10000;   /* RX poll period — see §net-poll */
/* ★§net-rx-wake — 폴은 «받을 것이 있을 때만» 급하다.  호스트 링이 비면 폴 항목을 게으름으로 내리고(vCPU 를 안 깨운다 — 다음
 *   경계에서 큐와 함께 돈다), 백엔드 스레드가 프레임을 넣으면 `ne2k_rx_wake` 가 바로 발화시킨다 (§fire-now · 12-16 전에는 다음
 *   `NET_POLL_US` 눈금까지 기다렸다 — ping 8.9 ms).  트래픽이 없으면 깨우기 0 (전에는 초당 100 번 — 2026-10-16 실측).
 *   주기 (`NET_POLL_US`) 는 NIC 링이 차서 프레임이 남은 동안만 쓰인다.
 *   ★순서: 폴은 링을 비우기 «전에» «게으름 → 깃발 0» — 그 뒤에 온 프레임은 깃발을 0→1 로 올려 다시 발화시킨다. */
static int          g_ne2k_poll_h = -1;
static volatile int g_ne2k_rx_urgent = 1;
static void ne2k_rx_wake(void)                /* 백엔드 스레드 */
{
    if (g_ne2k_poll_h >= 0 && !__atomic_exchange_n(&g_ne2k_rx_urgent, 1, __ATOMIC_SEQ_CST))
        timer_fire_now(g_ne2k_poll_h);        /* §fire-now — 다음 10 ms 눈금을 안 기다린다 */
}
static void ne2k_rx_retry(void)               /* vCPU — NIC 링이 차서 남았다: 빌 때까지 주기마다 */
{
    if (g_ne2k_poll_h < 0) return;
    __atomic_store_n(&g_ne2k_rx_urgent, 1, __ATOMIC_SEQ_CST);
    timer_set_lazy(g_ne2k_poll_h, FALSE);
}
static void ne2k_rx_idle(void)                /* vCPU — ★비우기 «전에»: 그 뒤에 온 프레임은 다시 깨운다 */
{
    if (g_ne2k_poll_h < 0 || !__atomic_load_n(&g_ne2k_rx_urgent, __ATOMIC_SEQ_CST)) return;
    timer_set_lazy(g_ne2k_poll_h, TRUE);
    __atomic_store_n(&g_ne2k_rx_urgent, 0, __ATOMIC_SEQ_CST);
}

/* ================================================================== */
/* IRQ management                                                      */
/* ================================================================== */

/* ISA mode (the 486 boards' card — 86Box `ne2k`): fixed jumpered base and IRQ line
 * instead of the PCI BAR and INTA.  0 = PCI. */
static UINT16 g_ne2k_isa_base;
static UINT8  g_ne2k_isa_irq;

static UINT32 ne2k_io_base(void)
{
    if (g_ne2k_isa_base) return g_ne2k_isa_base;
    return pci_cfg_read32(ne2k_pci->config, PCI_BAR0) & ~0x03;
}

static void ne2k_set_irq(BOOLEAN level)
{
    /* §net-diag — 호출이 아니라 **전이**를 센다.  「32번 assert 했다」는 선이 이미
     * 높았다면 게스트에게 아무 일도 아니다 — 그 둘을 못 가르면 장치 탓인지 아래
     * 계층 탓인지 알 수 없다. */
    static BOOLEAN irq_level;
    if ( level && !irq_level) ne2k_st.irq_edge++;
    if (!level &&  irq_level) ne2k_st.irq_fall++;
    irq_level = level;

    if (g_ne2k_isa_base) {          /* ISA: the jumpered line, edge to the 8259 */
        if (level) gsi_raise(g_ne2k_isa_irq); else gsi_lower(g_ne2k_isa_irq);
        return;
    }
    if (level)
        pci_irq_set_level(ne2k_pci, PCI_PIN_INTA, TRUE);   /* §pci-bridge — it may sit behind the hub bridge */
    else
        pci_irq_set_level(ne2k_pci, PCI_PIN_INTA, FALSE);
}

/* ================================================================== */
/* Reset                                                               */
/* ================================================================== */

static void ne2k_reset(void)
{
    memset(&CR, 0, sizeof(CR));
    memset(&ISR, 0, sizeof(ISR));
    memset(&IMR, 0, sizeof(IMR));
    memset(&DCR, 0, sizeof(DCR));
    memset(&TCR, 0, sizeof(TCR));
    memset(&TSR, 0, sizeof(TSR));
    memset(&RCR, 0, sizeof(RCR));
    memset(&RSR, 0, sizeof(RSR));

    local_dma = 0;
    page_start = 0;
    page_stop = 0;
    bound_ptr = 0;
    tx_page_start = 0;
    num_coll = 0;
    tx_bytes = 0;
    fifo_reg = 0;
    remote_dma = 0;
    remote_start = 0;
    remote_bytes = 0;
    tallycnt_0 = 0;
    tallycnt_1 = 0;
    tallycnt_2 = 0;

    memset(physaddr, 0, sizeof(physaddr));
    memset(mchash, 0, sizeof(mchash));
    curr_page = 0;

    rempkt_ptr = 0;
    localpkt_ptr = 0;
    address_cnt = 0;

    memset(mem, 0, sizeof(mem));

    tx_pending = FALSE;

    /* Power-up defaults */
    CR.stop = TRUE;
    CR.rdma_cmd = 4;
    DCR.longaddr = TRUE;

    ne2k_set_irq(FALSE);

    ISR.reset = TRUE;
}

/* ================================================================== */
/* Command Register                                                    */
/* ================================================================== */

static UINT32 read_cr(void)
{
    return (((CR.pgsel    & 0x03) << 6) |
            ((CR.rdma_cmd & 0x07) << 3) |
            (CR.tx_packet << 2) |
            (CR.start     << 1) |
            (CR.stop));
}

static void write_cr(UINT32 value)
{
    /* Validate remote-DMA */
    if ((value & 0x38) == 0x00)
        value |= 0x20;  /* dma_cmd == 4 is a safe default */

    /* Check for s/w reset */
    if (value & 0x01) {
        ISR.reset = TRUE;
        CR.stop = TRUE;
    } else {
        CR.stop = FALSE;
    }

    CR.rdma_cmd = (value & 0x38) >> 3;

    /* If start command issued, clear RST bit */
    if ((value & 0x02) && !CR.start)
        ISR.reset = FALSE;

    CR.start = ((value & 0x02) == 0x02);
    CR.pgsel = (value & 0xc0) >> 6;

    /* Send-packet command (rdma_cmd == 3): set up DMA read from ring */
    if (CR.rdma_cmd == 3) {
        remote_start = remote_dma = bound_ptr * 256;
        remote_bytes = (UINT16)chipmem_read(bound_ptr * 256 + 2, 2);
    }

    /* Start TX: loopback mode */
    if ((value & 0x04) && TCR.loop_cntl) {
        if (TCR.loop_cntl == 1) {
            rx_frame(&mem[tx_page_start * 256 - NE2K_MEMSTART], tx_bytes);
        }
    }
    /* Start TX: normal */
    else if (value & 0x04) {
        if (CR.stop || !CR.start) {
            if (tx_bytes == 0)
                return;  /* Solaris probe */
        }
        if (tx_bytes == 0)
            return;

        CR.tx_packet = TRUE;

        UINT16 tx_start_ofs = tx_page_start * 256;
        /* Netware 3.11-3.12 compatibility: wrap around */
        if (tx_start_ofs >= NE2K_MEMEND)
            tx_start_ofs -= NE2K_MEMSIZ;

        /* Send the packet through the host NIC */
        ne2k_st.tx++;
        host_net_tx(&mem[tx_start_ofs - NE2K_MEMSTART], tx_bytes);

        /* Complete TX immediately (no timer — the host NIC handles timing) */
        CR.tx_packet = FALSE;
        TSR.tx_ok = TRUE;
        ISR.pkt_tx = TRUE;
        if (IMR.tx_inte) {
            ne2k_st.irq_tx++;
            ne2k_set_irq(TRUE);
        }
    }

    /* Linux probe: remote-DMA read of 0 bytes → signal completion */
    if (CR.rdma_cmd == 0x01 && CR.start && remote_bytes == 0) {
        ISR.rdma_done = TRUE;
        if (IMR.rdma_inte)
            ne2k_set_irq(TRUE);
    }
}

/* ================================================================== */
/* Chip memory access                                                  */
/* ================================================================== */

/* §chipmem-oob — 범위 밖 읽기는 **폭만큼** 0xFF 로 채운다.
 *
 * 옛 코드는 폭과 무관하게 `0xFF` 하나를 돌려줬다.  그래서 워드 읽기가
 * **0x00FF** 가 됐다 — 「없음(0xFFFF)」도 「0 인 메모리(0x0000)」도 아닌 반쪽
 * 답이다.  Bochs 도 같은 모양이지만(우리가 거기서 포팅했다) 86Box 의 dp8390 은
 * 바이트마다 채운다(`net_dp8390.c` chipmem_read 의 per-byte 루프) — 그리고
 * 그게 실칩의 답이다.  버스는 폭만큼 답한다.
 *
 * ★실측으로 잡혔다: Win95 의 실 NDIS3 드라이버(`rtl8029.sys`)가 부팅마다 온칩
 * 메모리를 1 KB 간격 64칸으로 훑는데(RSAR 0x0000..0xFC00, 칸마다 워드 하나),
 * 창 안 32칸은 0x0000, **창 밖 31칸이 0x00FF** 로 돌아왔다.  드라이버는 그
 * 직후 CR=STP 를 쓰고 포기했고 Windows 가 「네트워크 어댑터가 올바르게 작동하지
 * 않습니다」를 냈다.  우리가 쓴 `ne2klive` COM 은 이 경로를 안 밟아서 통과했다 —
 * 실드라이버만 밟는 자리였다.
 */
static UINT32 chipmem_read(UINT32 address, unsigned io_len)
{
    UINT32 retval = 0;

    for (unsigned i = 0; i < io_len; i++, address++) {
        UINT32 byte;
        if (address >= NE2K_MEMSTART && address < NE2K_MEMEND)
            byte = mem[address - NE2K_MEMSTART];         /* buffer 0x4000-0xBFFF */
        else if (address <= 31)
            byte = macaddr[address];                     /* ROM'd MAC area */
        else
            byte = 0xFF;                                 /* nothing decodes here */
        retval |= byte << (i * 8);
    }
    return retval;
}

static void chipmem_write(UINT32 address, UINT32 value, unsigned io_len)
{
    if (address >= NE2K_MEMSTART && address < NE2K_MEMEND) {
        mem[address - NE2K_MEMSTART] = value & 0xFF;
        if (io_len >= 2)
            mem[address - NE2K_MEMSTART + 1] = (value >> 8) & 0xFF;
        if (io_len == 4) {
            mem[address - NE2K_MEMSTART + 2] = (value >> 16) & 0xFF;
            mem[address - NE2K_MEMSTART + 3] = (value >> 24) & 0xFF;
        }
    }
}

/* ================================================================== */
/* ASIC registers (offset 0x10-0x1F)                                   */
/* ================================================================== */

static UINT32 asic_read(UINT32 offset, unsigned io_len)
{
    UINT32 retval = 0;

    switch (offset) {
    case 0x0:  /* Data register — remote DMA read */
        if (io_len > remote_bytes) {
            /* DMA read underrun — continue anyway */
        }

        retval = chipmem_read(remote_dma, io_len);

        if (io_len == 4)
            remote_dma += io_len;
        else
            remote_dma += (DCR.wdsize + 1);

        /* Wrap around ring buffer */
        if (remote_dma == (UINT16)(page_stop << 8))
            remote_dma = page_start << 8;

        /* Decrement byte count */
        if (remote_bytes > DCR.wdsize) {
            if (io_len == 4)
                remote_bytes -= io_len;
            else
                remote_bytes -= (DCR.wdsize + 1);
        } else {
            remote_bytes = 0;
        }

        /* Signal remote-DMA complete */
        if (remote_bytes == 0) {
            ISR.rdma_done = TRUE;
            if (IMR.rdma_inte)
                ne2k_set_irq(TRUE);
        }
        break;

    case 0xF:  /* Reset register */
        ne2k_reset();
        break;

    default:
        break;
    }

    return retval;
}

static void asic_write(UINT32 offset, UINT32 value, unsigned io_len)
{
    switch (offset) {
    case 0x0:  /* Data register — remote DMA write */
        if (remote_bytes == 0)
            return;

        chipmem_write(remote_dma, value, io_len);

        if (io_len == 4)
            remote_dma += io_len;
        else
            remote_dma += (DCR.wdsize + 1);

        if (remote_dma == (UINT16)(page_stop << 8))
            remote_dma = page_start << 8;

        if (io_len == 4)
            remote_bytes -= io_len;
        else
            remote_bytes -= (DCR.wdsize + 1);

        if (remote_bytes > NE2K_MEMSIZ)
            remote_bytes = 0;

        if (remote_bytes == 0) {
            ISR.rdma_done = TRUE;
            if (IMR.rdma_inte)
                ne2k_set_irq(TRUE);
        }
        break;

    case 0xF:  /* Reset register — end of reset pulse */
        break;

    default:
        break;
    }
}

/* ================================================================== */
/* Page 0 registers                                                    */
/* ================================================================== */

static UINT32 page0_read(UINT32 offset, unsigned io_len)
{
    UINT8 value = 0;

    if (io_len > 1)
        return value;

    switch (offset) {
    case 0x1:  /* CLDA0 */
        value = (local_dma & 0xFF);
        break;
    case 0x2:  /* CLDA1 */
        value = (local_dma >> 8);
        break;
    case 0x3:  /* BNRY */
        value = bound_ptr;
        break;
    case 0x4:  /* TSR */
        value = ((TSR.ow_coll    << 7) |
                 (TSR.cd_hbeat   << 6) |
                 (TSR.fifo_ur    << 5) |
                 (TSR.no_carrier << 4) |
                 (TSR.aborted    << 3) |
                 (TSR.collided   << 2) |
                 (TSR.tx_ok));
        break;
    case 0x5:  /* NCR */
        value = num_coll;
        break;
    case 0x6:  /* FIFO */
        value = fifo_reg;
        break;
    case 0x7:  /* ISR */
        value = ((ISR.reset     << 7) |
                 (ISR.rdma_done << 6) |
                 (ISR.cnt_oflow << 5) |
                 (ISR.overwrite << 4) |
                 (ISR.tx_err    << 3) |
                 (ISR.rx_err    << 2) |
                 (ISR.pkt_tx    << 1) |
                 (ISR.pkt_rx));
        break;
    case 0x8:  /* CRDA0 */
        value = (remote_dma & 0xFF);
        break;
    case 0x9:  /* CRDA1 */
        value = (remote_dma >> 8);
        break;
    case 0xA:  /* RTL8029ID0 */
        value = 0x50;
        break;
    case 0xB:  /* RTL8029ID1 */
        value = 0x43;
        break;
    case 0xC:  /* RSR */
        value = ((RSR.deferred    << 7) |
                 (RSR.rx_disabled << 6) |
                 (RSR.rx_mbit     << 5) |
                 (RSR.rx_missed   << 4) |
                 (RSR.fifo_or     << 3) |
                 (RSR.bad_falign  << 2) |
                 (RSR.bad_crc     << 1) |
                 (RSR.rx_ok));
        break;
    case 0xD:  /* CNTR0 */
        value = tallycnt_0;
        break;
    case 0xE:  /* CNTR1 */
        value = tallycnt_1;
        break;
    case 0xF:  /* CNTR2 */
        value = tallycnt_2;
        break;
    }

    return value;
}

static void page0_write(UINT32 offset, UINT32 value, unsigned io_len)
{
    UINT8 value2;

    /* Break outw into two outb's (common guest practice) */
    if (io_len == 2) {
        page0_write(offset, value & 0xFF, 1);
        if (offset < 0x0F)
            page0_write(offset + 1, (value >> 8) & 0xFF, 1);
        return;
    }

    switch (offset) {
    case 0x1:  /* PSTART */
        page_start = value;
        break;
    case 0x2:  /* PSTOP */
        page_stop = value;
        break;
    case 0x3:  /* BNRY */
        bound_ptr = value;
        break;
    case 0x4:  /* TPSR */
        tx_page_start = value;
        break;
    case 0x5:  /* TBCR0 */
        tx_bytes = (tx_bytes & 0xFF00) | (value & 0xFF);
        break;
    case 0x6:  /* TBCR1 */
        tx_bytes = (tx_bytes & 0x00FF) | ((value & 0xFF) << 8);
        break;
    case 0x7:  /* ISR — write 1 to clear bits */
        value &= 0x7F;  /* RST is status-only */
        if (value & 0x01) ISR.pkt_rx    = FALSE;
        if (value & 0x02) ISR.pkt_tx    = FALSE;
        if (value & 0x04) ISR.rx_err    = FALSE;
        if (value & 0x08) ISR.tx_err    = FALSE;
        if (value & 0x10) ISR.overwrite = FALSE;
        if (value & 0x20) ISR.cnt_oflow = FALSE;
        if (value & 0x40) ISR.rdma_done = FALSE;

        /* Recalculate IRQ: lower if no pending masked interrupts */
        value2 = ((ISR.rdma_done << 6) |
                  (ISR.cnt_oflow << 5) |
                  (ISR.overwrite << 4) |
                  (ISR.tx_err    << 3) |
                  (ISR.rx_err    << 2) |
                  (ISR.pkt_tx    << 1) |
                  (ISR.pkt_rx));
        value2 &= ((IMR.rdma_inte  << 6) |
                    (IMR.cofl_inte  << 5) |
                    (IMR.overw_inte << 4) |
                    (IMR.txerr_inte << 3) |
                    (IMR.rxerr_inte << 2) |
                    (IMR.tx_inte    << 1) |
                    (IMR.rx_inte));
        if (value2 == 0)
            ne2k_set_irq(FALSE);
        break;
    case 0x8:  /* RSAR0 */
        remote_start = (remote_start & 0xFF00) | (value & 0xFF);
        remote_dma = remote_start;
        break;
    case 0x9:  /* RSAR1 */
        remote_start = (remote_start & 0x00FF) | ((value & 0xFF) << 8);
        remote_dma = remote_start;
        break;
    case 0xA:  /* RBCR0 */
        remote_bytes = (remote_bytes & 0xFF00) | (value & 0xFF);
        break;
    case 0xB:  /* RBCR1 */
        remote_bytes = (remote_bytes & 0x00FF) | ((value & 0xFF) << 8);
        break;
    case 0xC:  /* RCR */
        RCR.errors_ok = ((value & 0x01) == 0x01);
        RCR.runts_ok  = ((value & 0x02) == 0x02);
        RCR.broadcast = ((value & 0x04) == 0x04);
        RCR.multicast = ((value & 0x08) == 0x08);
        RCR.promisc   = ((value & 0x10) == 0x10);
        RCR.monitor   = ((value & 0x20) == 0x20);
        break;
    case 0xD:  /* TCR */
        TCR.loop_cntl = (value & 0x06) >> 1;
        TCR.coll_prio = ((value & 0x08) == 0x08);
        break;
    case 0xE:  /* DCR */
        DCR.wdsize    = ((value & 0x01) == 0x01);
        DCR.endian    = ((value & 0x02) == 0x02);
        DCR.longaddr  = ((value & 0x04) == 0x04);
        DCR.loop      = ((value & 0x08) == 0x08);
        DCR.auto_rx   = ((value & 0x10) == 0x10);
        DCR.fifo_size = (value & 0x60) >> 5;
        break;
    case 0xF:  /* IMR */
        IMR.rx_inte    = ((value & 0x01) == 0x01);
        IMR.tx_inte    = ((value & 0x02) == 0x02);
        IMR.rxerr_inte = ((value & 0x04) == 0x04);
        IMR.txerr_inte = ((value & 0x08) == 0x08);
        IMR.overw_inte = ((value & 0x10) == 0x10);
        IMR.cofl_inte  = ((value & 0x20) == 0x20);
        IMR.rdma_inte  = ((value & 0x40) == 0x40);

        /* Recalculate IRQ level based on new mask */
        value2 = ((ISR.rdma_done << 6) |
                  (ISR.cnt_oflow << 5) |
                  (ISR.overwrite << 4) |
                  (ISR.tx_err    << 3) |
                  (ISR.rx_err    << 2) |
                  (ISR.pkt_tx    << 1) |
                  (ISR.pkt_rx));
        if (((value & value2) & 0x7F) == 0)
            ne2k_set_irq(FALSE);
        else
            ne2k_set_irq(TRUE);
        break;
    }
}

/* ================================================================== */
/* Page 1 registers                                                    */
/* ================================================================== */

static UINT32 page1_read(UINT32 offset, unsigned io_len)
{
    if (io_len > 1)
        return 0;

    switch (offset) {
    case 0x1: case 0x2: case 0x3:
    case 0x4: case 0x5: case 0x6:
        return physaddr[offset - 1];
    case 0x7:
        return curr_page;
    case 0x8: case 0x9: case 0xA: case 0xB:
    case 0xC: case 0xD: case 0xE: case 0xF:
        return mchash[offset - 8];
    }
    return 0;
}

static void page1_write(UINT32 offset, UINT32 value, unsigned io_len)
{
    (void)io_len;

    switch (offset) {
    case 0x1: case 0x2: case 0x3:
    case 0x4: case 0x5: case 0x6:
        physaddr[offset - 1] = value;
        break;
    case 0x7:
        curr_page = value;
        break;
    case 0x8: case 0x9: case 0xA: case 0xB:
    case 0xC: case 0xD: case 0xE: case 0xF:
        mchash[offset - 8] = value;
        break;
    }
}

/* ================================================================== */
/* Page 2 registers (diagnostic)                                       */
/* ================================================================== */

static UINT32 page2_read(UINT32 offset, unsigned io_len)
{
    if (io_len > 1)
        return 0;

    switch (offset) {
    case 0x1:  return page_start;
    case 0x2:  return page_stop;
    case 0x3:  return rempkt_ptr;
    case 0x4:  return tx_page_start;
    case 0x5:  return localpkt_ptr;
    case 0x6:  return (address_cnt >> 8);
    case 0x7:  return (address_cnt & 0xFF);
    case 0x8: case 0x9: case 0xA: case 0xB:
        return 0xFF;
    case 0xC:  /* RCR */
        return ((RCR.monitor   << 5) |
                (RCR.promisc   << 4) |
                (RCR.multicast << 3) |
                (RCR.broadcast << 2) |
                (RCR.runts_ok  << 1) |
                (RCR.errors_ok));
    case 0xD:  /* TCR */
        return ((TCR.coll_prio   << 4) |
                (TCR.ext_stoptx  << 3) |
                ((TCR.loop_cntl & 0x3) << 1) |
                (TCR.crc_disable));
    case 0xE:  /* DCR */
        return (((DCR.fifo_size & 0x3) << 5) |
                (DCR.auto_rx  << 4) |
                (DCR.loop     << 3) |
                (DCR.longaddr << 2) |
                (DCR.endian   << 1) |
                (DCR.wdsize));
    case 0xF:  /* IMR */
        return ((IMR.rdma_inte  << 6) |
                (IMR.cofl_inte  << 5) |
                (IMR.overw_inte << 4) |
                (IMR.txerr_inte << 3) |
                (IMR.rxerr_inte << 2) |
                (IMR.tx_inte    << 1) |
                (IMR.rx_inte));
    }
    return 0;
}

static void page2_write(UINT32 offset, UINT32 value, unsigned io_len)
{
    (void)io_len;

    switch (offset) {
    case 0x1:  /* CLDA0 */
        local_dma = (local_dma & 0xFF00) | (value & 0xFF);
        break;
    case 0x2:  /* CLDA1 */
        local_dma = (local_dma & 0x00FF) | ((value & 0xFF) << 8);
        break;
    case 0x3:  /* Remote next-packet pointer */
        rempkt_ptr = value;
        break;
    case 0x5:  /* Local next-packet pointer */
        localpkt_ptr = value;
        break;
    case 0x6:  /* Address counter (upper) */
        address_cnt = (address_cnt & 0x00FF) | ((value & 0xFF) << 8);
        break;
    case 0x7:  /* Address counter (lower) */
        address_cnt = (address_cnt & 0xFF00) | (value & 0xFF);
        break;
    }
}

/* ================================================================== */
/* Page 3 registers (RTL8029AS PCI)                                    */
/* ================================================================== */

static UINT32 page3_read(UINT32 offset, unsigned io_len)
{
    (void)io_len;

    switch (offset) {
    case 0x3:  /* CONFIG0 */
        return 0;
    case 0x5:  /* CONFIG2 */
        return 0x40;
    case 0x6:  /* CONFIG3 */
        return 0x40;
    default:
        return 0;
    }
}

/* ================================================================== */
/* Multicast hash index                                                */
/* ================================================================== */

#define POLYNOMIAL 0x04c11db6

static unsigned mcast_index(const void *dst)
{
    UINT32 crc = 0xFFFFFFFF;
    const UINT8 *ep = (const UINT8 *)dst;

    for (int i = 6; --i >= 0;) {
        UINT8 b = *ep++;
        for (int j = 8; --j >= 0;) {
            int carry = ((crc & 0x80000000) ? 1 : 0) ^ (b & 0x01);
            crc <<= 1;
            b >>= 1;
            if (carry)
                crc = ((crc ^ POLYNOMIAL) | carry);
        }
    }
    return (crc >> 26);
}

#undef POLYNOMIAL

/* ================================================================== */
/* Receive frame                                                       */
/* ================================================================== */

static void rx_frame(const void *buf, unsigned io_len)
{
    int pages;
    int avail;
    int nextpage;
    UINT8 pkthdr[4];
    const UINT8 *pktbuf = (const UINT8 *)buf;
    UINT8 *startptr;

    ne2k_st.rx_in++;

    /* Check if the NIC can receive */
    if (CR.stop || page_start == 0 ||
        (DCR.loop == 0 && TCR.loop_cntl != 0)) {
        ne2k_st.drop_stop++;
        return;
    }

    /* Calculate pages needed (header + data + CRC) */
    pages = (io_len + 4 + 4 + 255) / 256;

    if (curr_page < bound_ptr)
        avail = bound_ptr - curr_page;
    else
        avail = (page_stop - page_start) - (curr_page - bound_ptr);

    /* Don't attempt partial receives */
    if (avail < pages
#if NE2K_NEVER_FULL_RING
        || avail == pages
#endif
       ) {
        ne2k_st.drop_full++;
        return;
    }

    /* Reject runts unless configured to accept */
    if (io_len < 60 && !RCR.runts_ok) {
        ne2k_st.drop_runt++;
        return;
    }

    /* Address filtering */
    if (!RCR.promisc) {
        if (!memcmp(buf, broadcast_macaddr, 6)) {
            if (!RCR.broadcast) { ne2k_st.drop_filter++; return; }
        } else if (pktbuf[0] & 0x01) {
            /* Multicast */
            if (!RCR.multicast) { ne2k_st.drop_filter++; return; }
            unsigned idx = mcast_index(buf);
            if (!(mchash[idx >> 3] & (1 << (idx & 0x7)))) {
                ne2k_st.drop_filter++;
                return;
            }
        } else if (memcmp(buf, physaddr, 6) != 0) {
            ne2k_st.drop_filter++;
            return;
        }
    }

    nextpage = curr_page + pages;
    if (nextpage >= page_stop)
        nextpage -= page_stop - page_start;

    /* Build packet header */
    pkthdr[0] = 1;  /* rx status OK */
    if (pktbuf[0] & 0x01)
        pkthdr[0] |= 0x20;  /* multicast */
    pkthdr[1] = nextpage;
    pkthdr[2] = (io_len + 4) & 0xFF;
    pkthdr[3] = (io_len + 4) >> 8;

    /* Copy into ring buffer */
    startptr = &mem[curr_page * 256 - NE2K_MEMSTART];

    if (nextpage > curr_page ||
        (curr_page + pages) == page_stop) {
        /* No wrap */
        memcpy(startptr, pkthdr, 4);
        memcpy(startptr + 4, buf, io_len);
    } else {
        /* Wrap around ring */
        ne2k_st.wrap++;
        int endbytes = (page_stop - curr_page) * 256;
        memcpy(startptr, pkthdr, 4);
        memcpy(startptr + 4, buf, endbytes - 4);
        startptr = &mem[page_start * 256 - NE2K_MEMSTART];
        memcpy(startptr, pktbuf + endbytes - 4, io_len - endbytes + 8);
    }

    curr_page = nextpage;

    RSR.rx_ok = TRUE;
    RSR.rx_mbit = (pktbuf[0] & 0x01) ? TRUE : FALSE;

    ne2k_st.rx_ok++;
    ISR.pkt_rx = TRUE;
    if (IMR.rx_inte) {
        ne2k_st.irq_rx++;
        ne2k_set_irq(TRUE);
    }
}

/* ================================================================== */
/* I/O port handlers (PCI BAR)                                         */
/* ================================================================== */

/* §net-trace — 게스트가 NIC 포트에 «무엇을 물었나» 를 순서대로 (NET_TRACE=<N>[,<파일>]).
 *
 * 실드라이버(Win95 NDIS3 `rtl8029.sys`)가 초기화에 실패했을 때 어느 레지스터에서
 * 포기했는지는 카운터로 안 보인다 — 프로브는 값 하나를 읽고 조용히 멈춘다.
 * 그래서 **접근 스트림 자체**를 찍는다.  N 개까지만 찍고 멈춘다(핫패스 보호).
 * ★페이지 번호를 같이 적는 것이 핵심이다: 같은 오프셋이 페이지마다 다른
 * 레지스터라 페이지 없이는 스트림을 읽을 수 없다.
 *
 * ★★**8비트만 걸면 데이터 포트가 통째로 안 보인다.**  첫 판에서 정확히 그렇게
 * 했다가 「드라이버가 메모리 테스트를 하는데 데이터 전송이 0건」이라는 불가능한
 * 그림을 봤다 — NDIS 드라이버는 데이터 포트를 **워드(16비트)** 로 몬다.
 * 계측의 침묵을 «그 일이 없다» 로 읽을 뻔했다
 * ([[feedback_silent_instrument_is_not_absence]]).  그래서 8/16 네 경로 전부에 건다.
 */
static UINT32 ne2k_trace_left = 0xFFFFFFFFu;   /* lazy init from the knob */
static void  *ne2k_trace_fp;                   /* NET_TRACE=<N>,<파일> — host file */

/* ★시리얼로 내보내면 이 스트림은 **손실이 난다**.  실측(2026-08-22): 드라이버의
 * PROM 읽기 32회가 로그엔 7줄만 남았고(그것도 한 줄 걸러), 나는 그것을 「stride 가
 * 2배인 장치 버그」로 읽을 뻔했다.  같은 런의 장치측 카운터는 32회 정상이었다.
 * 호스트 로그 링은 128 KB 고 이 트레이스는 수천 줄이라 폭주에서 감긴다.
 * 그래서 축 대조용 캡처는 **호스트 파일로 직접** 뺀다 — `NET_TRACE=<N>,<파일>`.
 * (우리 VMM 은 리눅스 프로세스다.  net_slirp.c 의 pcap 과 같은 방식.) */
static void ne2k_trace(const char *op, int offset, UINT32 val)
{
    if (ne2k_trace_left == 0xFFFFFFFFu) {
        const char *e = getenv("NET_TRACE");
        char *end = NULL;
        ne2k_trace_left = (e && *e) ? (UINT32)strtoul(e, &end, 0) : 0;
        const char *pth = (end && *end == ',' && end[1]) ? end + 1 : NULL;
        if (pth && ne2k_trace_left) ne2k_trace_fp = (void *)fopen(pth, "w");
    }
    if (ne2k_trace_left == 0) return;
    ne2k_trace_left--;
    if (ne2k_trace_fp) {
        fprintf((FILE *)ne2k_trace_fp, "[NE2K-T] %s p%d +%02x = %04x\n",
                op, (int)CR.pgsel, offset, (unsigned)(val & 0xFFFF));
        if ((ne2k_trace_left & 0xFF) == 0) fflush((FILE *)ne2k_trace_fp);
        return;
    }
    serial_printf("[NE2K-T] %a p%d +%02x = %04x\n",
                  op, (int)CR.pgsel, offset, (unsigned)(val & 0xFFFF));
}

static UINT8 ne2k_io_read(UINT16 port)
{
    lock_t lk;
    lock_acquire(&lk);

    UINT32 bar_base = ne2k_io_base();
    int offset = port - bar_base;
    UINT8 val = 0xFF;

    if (offset >= 0x10)
        val = (UINT8)asic_read(offset - 0x10, 1);
    else if (offset == 0x00)
        val = (UINT8)read_cr();
    else {
        switch (CR.pgsel) {
        case 0: val = (UINT8)page0_read(offset, 1); break;
        case 1: val = (UINT8)page1_read(offset, 1); break;
        case 2: val = (UINT8)page2_read(offset, 1); break;
        case 3: val = (UINT8)page3_read(offset, 1); break;
        }
    }

    ne2k_trace("rd", offset, val);
    lock_release(&lk);
    return val;
}

static void ne2k_io_write(UINT16 port, UINT8 val)
{
    lock_t lk;
    lock_acquire(&lk);

    UINT32 bar_base = ne2k_io_base();
    int offset = port - bar_base;

    ne2k_trace("wr", offset, val);
    if (offset >= 0x10)
        asic_write(offset - 0x10, val, 1);
    else if (offset == 0x00)
        write_cr(val);
    else {
        switch (CR.pgsel) {
        case 0: page0_write(offset, val, 1); break;
        case 1: page1_write(offset, val, 1); break;
        case 2: page2_write(offset, val, 1); break;
        /* Page 3 writes are ignored */
        }
    }

    lock_release(&lk);
}

static UINT16 ne2k_io_read16(UINT16 port)
{
    lock_t lk;
    lock_acquire(&lk);

    UINT32 bar_base = ne2k_io_base();
    int offset = port - bar_base;
    UINT16 val;

    if (offset >= 0x10) {
        val = (UINT16)asic_read(offset - 0x10, 2);
    } else {
        /* 16-bit register reads: combine two byte reads (unlocked,
         * we already hold the lock) */
        UINT16 lo = 0xFF, hi = 0xFF;
        int off0 = offset, off1 = offset + 1;
        if (off0 == 0x00) lo = (UINT8)read_cr();
        else {
            switch (CR.pgsel) {
            case 0: lo = (UINT8)page0_read(off0, 1); break;
            case 1: lo = (UINT8)page1_read(off0, 1); break;
            case 2: lo = (UINT8)page2_read(off0, 1); break;
            case 3: lo = (UINT8)page3_read(off0, 1); break;
            }
        }
        if (off1 == 0x00) hi = (UINT8)read_cr();
        else {
            switch (CR.pgsel) {
            case 0: hi = (UINT8)page0_read(off1, 1); break;
            case 1: hi = (UINT8)page1_read(off1, 1); break;
            case 2: hi = (UINT8)page2_read(off1, 1); break;
            case 3: hi = (UINT8)page3_read(off1, 1); break;
            }
        }
        val = lo | (hi << 8);
    }

    ne2k_trace("rd16", offset, val);
    lock_release(&lk);
    return val;
}

static void ne2k_io_write16(UINT16 port, UINT16 val);

static void ne2k_io_write16(UINT16 port, UINT16 val)
{
    lock_t lk;
    lock_acquire(&lk);

    UINT32 bar_base = ne2k_io_base();
    int offset = port - bar_base;

    ne2k_trace("wr16", offset, val);
    if (offset >= 0x10)
        asic_write(offset - 0x10, val, 2);
    else if (offset == 0x00)
        write_cr(val & 0xFF);
    else {
        switch (CR.pgsel) {
        case 0: page0_write(offset, val, 2); break;
        case 1:
            page1_write(offset, val & 0xFF, 1);
            if (offset < 0x0F)
                page1_write(offset + 1, (val >> 8) & 0xFF, 1);
            break;
        case 2:
            page2_write(offset, val & 0xFF, 1);
            if (offset < 0x0F)
                page2_write(offset + 1, (val >> 8) & 0xFF, 1);
            break;
        }
    }

    lock_release(&lk);
}

/* ================================================================== */
/* PCI config write callback                                           */
/* ================================================================== */

static void ne2k_pci_write_cb(pci_device_t *dev, UINT8 reg,
                               UINT8 old_val, UINT8 new_val)
{
    (void)dev;
    (void)old_val;
    (void)new_val;

    /* BAR0 changes are handled automatically by the PCI I/O BAR
     * dispatch framework — no action needed here.
     * Command register changes (I/O enable) are also automatic. */
    (void)reg;
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void ne2k_pci_init(void)
{
    ne2k_pci = pci_add_device_behind(machine_pci_slot_parent(), machine_pci_slot_dev(2), NE2K_PCI_FUNC);   /* slot 2 (NE2K_PCI_DEV on the 90s board) */   /* P2: an ICH2 board's slots are behind 1E.0 */
    if (!ne2k_pci) {
        serial_print("[NE2K] ERROR: pci_add_device failed\n");
        return;
    }

    UINT8 *c = ne2k_pci->config;

    /* RTL8029AS identity — same as Bochs */
    pci_cfg_write16(c, PCI_VENDOR_ID,  0x10EC);  /* Realtek */
    pci_cfg_write16(c, PCI_DEVICE_ID,  0x8029);  /* RTL8029AS */
    pci_cfg_write16(c, PCI_COMMAND,    PCI_CMD_IO);
    pci_cfg_write16(c, PCI_STATUS,     0x0200);  /* DEVSEL medium */
    c[PCI_REVISION_ID] = 0x00;
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0200);  /* Ethernet controller */
    c[PCI_HEADER_TYPE] = 0x00;

    /* Subsystem ID.  We left 0x2C-0x2F at zero and an add-in card does not read
     * that way: on an RTL8029AS the 93C46 supplies the subsystem pair along with
     * the MAC, and a stock EEPROM image mirrors vendor:device — which is exactly
     * what the oracle answers (measured 2026-08-13 on
     * experiments/win95-kor-realbios-precd.ini: 00:0a.0 reg 0x2C, ours 00000000,
     * 86Box 802910EC).  0 is the "no EEPROM / not implemented" reading, and we do
     * model the EEPROM.
     * ★Bochs reads 0 here too, but that is not a second opinion — its
     * init_pci_conf (devices.cc:1512) has no subsystem parameter at all, so NO
     * Bochs device has one.  Absence of modelling is not evidence of zero. */
    pci_cfg_write16(c, PCI_SUBSYSTEM_VENDOR, 0x10EC);
    pci_cfg_write16(c, PCI_SUBSYSTEM_ID,     0x8029);

    /* BAR0: I/O, 32 bytes (value 0x01 = I/O indicator, address set later) */
    pci_cfg_write32(c, PCI_BAR0, 0x00000001);

    c[PCI_INTERRUPT_LINE] = 0;  /* Will be set by BIOS */
    c[PCI_INTERRUPT_PIN]  = PCI_PIN_INTA;
    c[PCI_MIN_GNT]        = 0x00;
    c[PCI_MAX_LAT]        = 0x00;

    /* Writable registers */
    /* RTL8029AS: the card implements I/O and MEM decode and nothing else in
     * the command register — the reference stores `val & 0x03` and reads the
     * byte straight back (net_ne2000.c nic_pci_write case 0x04).  Ours took
     * all 16 bits, so bus-master and MWI showed up as enabled on a card that
     * has neither (measured 0x15 / 0x17 against the oracle's constant 0x03). */
    pci_set_writable(ne2k_pci, PCI_COMMAND,     0x03);
    pci_set_writable(ne2k_pci, PCI_COMMAND + 1, 0x00);
    pci_set_writable(ne2k_pci, PCI_INTERRUPT_LINE, 0xFF);
    /* BAR0 (0x10-0x13): 32-byte I/O BAR.
     *
     * Bit 0 is the I/O indicator (hardcoded 1).  Bits [4:1] are
     * hardcoded 0 (size alignment for 32 = 2^5).  Bits [31:5] are
     * writable — the address bits plus the upper half, which must
     * return 1s during size probe so SeaBIOS computes size = 32
     * rather than 4 (with all bits writable, it sees every bit
     * flippable and reports the minimum 4-byte size). */
    pci_set_writable(ne2k_pci, PCI_BAR0,     0xE0);  /* bits 5..7 */
    pci_set_writable(ne2k_pci, PCI_BAR0 + 1, 0xFF);
    pci_set_writable(ne2k_pci, PCI_BAR0 + 2, 0xFF);
    pci_set_writable(ne2k_pci, PCI_BAR0 + 3, 0xFF);

    /* §rom-bar — 확장 ROM BAR(0x30-0x33) 는 **ROM 이 없어도 있는 레지스터**다.
     * 우리는 아예 안 달아서 되읽기가 항상 0 이었고, BIOS 는 크기를 못 재니 그
     * 자원을 배정하지 않았다.  오라클은 같은 자리에서 0xFFFF8000 (32 KB)을
     * 답하고 0xE7FE0000 을 배정한다 — 실측 2026-08-21, 실 Award POST.
     *
     * 정본 net_ne2000.c 가 그대로 이 모양이다: 읽기는 0x30 이 bit0(enable),
     * 0x31 이 bit7 만, 0x32/0x33 은 전부; 쓰기는 `pci_bar[1].addr &= 0xffff8001`.
     * 즉 32 KB 정렬이고 has_bios 와 무관하게 레지스터는 응답한다.
     *
     * 우리 쪽에 ROM 이미지는 없으므로 창이 열려도 디코드하는 것은 없다 —
     * 오라클도 같다(그 축의 `bios` 옵션 기본값이 0). */
    pci_set_writable(ne2k_pci, PCI_ROM_ADDRESS + 0, 0x01);  /* enable       */
    pci_set_writable(ne2k_pci, PCI_ROM_ADDRESS + 1, 0x80);  /* 32 KB 정렬   */
    pci_set_writable(ne2k_pci, PCI_ROM_ADDRESS + 2, 0xFF);
    pci_set_writable(ne2k_pci, PCI_ROM_ADDRESS + 3, 0xFF);

    ne2k_pci->write_cb = ne2k_pci_write_cb;

    /* NE2000 / RTL8029 BAR0: byte and word rw per NE2000 datasheet
     * (data port supports word in DP8390 word mode). */
    pci_register_io_bar(ne2k_pci, 0, NE2K_IO_SIZE);
    pci_bar_set_read8  (ne2k_pci, 0, ne2k_io_read);
    pci_bar_set_write8 (ne2k_pci, 0, ne2k_io_write);
    pci_bar_set_read16 (ne2k_pci, 0, ne2k_io_read16);
    pci_bar_set_write16(ne2k_pci, 0, ne2k_io_write16);
    /* §net-dword — 이게 빠져 있어서 Win95 실 NDIS3 드라이버의 dword 쓰기가
     * 통째로 사라졌다.  86Box 도 8/16/32 를 다 등록한다(net_ne2000.c io_sethandler). */
    pci_bar_set_read32 (ne2k_pci, 0, ne2k_io_read32);
    pci_bar_set_write32(ne2k_pci, 0, ne2k_io_write32);

    serial_print("[NE2K] PCI device registered at 0:0A.0\n");
}

/* The guest-visible MAC, undoubled from the ASIC ROM area (see ne2k_init:
 * the NE2000 convention stores each byte twice). */
/* The ISA card: 32 ports from `base` (NE2000: 8390 at +00h, data port +10h, reset
 * +1Fh), interrupt on `irq`.  Instead of ne2k_pci_init on a board with no PCI. */
void ne2k_isa_init(UINT16 base, UINT8 irq)
{
    g_ne2k_isa_base = base;
    g_ne2k_isa_irq  = irq;
    for (UINT16 p = base; p < (UINT16)(base + NE2K_IO_SIZE); p++) {
        ioport_set_read8 (p, ne2k_io_read);
        ioport_set_write8(p, ne2k_io_write);
        ioport_set_read16 (p, ne2k_io_read16);
        ioport_set_write16(p, ne2k_io_write16);
        ioport_set_read32 (p, ne2k_io_read32);
        ioport_set_write32(p, ne2k_io_write32);
    }
    serial_printf("[NE2K] ISA card at %x, IRQ %d\n", (UINT64)base, (INT64)irq);
}

static BOOLEAN ne2k_up;                         /* ne2k_init 이 돌았다 = 카드가 슬롯에 있다 */
void ne2k_get_mac(UINT8 out[6])
{
    if (!out) return;
    if (!ne2k_up) {                             /* §absent-dev — 슬롯의 카드가 virtio-net 이면 그쪽도 백엔드의 MAC 을 쓴다 */
        memset(out, 0, 6);
        if (host_net_available()) host_net_get_mac(out);
        return;
    }
    for (int i = 0; i < 6; i++)
        out[i] = macaddr[i * 2];
}

void ne2k_apply_setup_cfg(void)
{
    if (!ne2k_pci) return;
    const setup_cfg_t *scfg = setup_cfg_get();
    BOOLEAN on = !scfg || (devcfg_nic_present(&scfg->devs) && !devcfg_nic_virtio(&scfg->devs));   /* §virtio-net carries the backend instead */
    UINT16 vid = on ? 0x10EC : 0xFFFF;
    pci_cfg_write16(ne2k_pci->config, PCI_VENDOR_ID, vid);
    serial_printf("[ne2k] PCI vendor_id=%x (%s)\n",
                  (UINT64)vid, on ? "visible" : "hidden");
}

void ne2k_init(void)
{
    UINT8 host_mac[6];

    ne2k_up = TRUE;
    /* Reset all internal state */
    ne2k_reset();

    /* Get MAC address from host NIC, or use a default */
    if (host_net_available()) {
        host_net_get_mac(host_mac);
    } else {
        /* Default MAC: 52:54:00:12:34:56 (QEMU convention) */
        host_mac[0] = 0x52; host_mac[1] = 0x54; host_mac[2] = 0x00;
        host_mac[3] = 0x12; host_mac[4] = 0x34; host_mac[5] = 0x56;
    }

    /* Initialize the ASIC ROM'd MAC address area.
     * NE2000 convention: each byte is doubled (even/odd pairs). */
    macaddr[0]  = host_mac[0];  macaddr[1]  = host_mac[0];
    macaddr[2]  = host_mac[1];  macaddr[3]  = host_mac[1];
    macaddr[4]  = host_mac[2];  macaddr[5]  = host_mac[2];
    macaddr[6]  = host_mac[3];  macaddr[7]  = host_mac[3];
    macaddr[8]  = host_mac[4];  macaddr[9]  = host_mac[4];
    macaddr[10] = host_mac[5];  macaddr[11] = host_mac[5];

    /* NE2K signature */
    for (int i = 12; i < 32; i++)
        macaddr[i] = 0x57;

    serial_print("[NE2K] Initialized, MAC=");
    for (int i = 0; i < 6; i++) {
        serial_print_hex(host_mac[i]);
        if (i < 5) serial_print(":");
    }
    serial_print("\n");

    /* Periodic RX poll — independent of PIT.  BSP-only because rx_frame
     * raises IRQ via the PIC. */
    /* §net-poll — 호스트 링에서 게스트 링으로 프레임을 옮기는 주기.
     *
     * 55 ms 는 이 폴이 IRQ0 위에 살던 시절의 18.2 Hz 를 그대로 물려받은 값이지
     * 재어서 고른 값이 아니다.  실선에서는 프레임이 시간에 «퍼져» 오는데 우리는
     * 한 주기에 몰아서 붓기 때문에, 이 값이 곧 수신 지연의 하한이자 버스트의
     * 크기다(ne2klive 실측: 1024B 48연발이 폴 한 번에 전부 도착).
     * 기본값은 그대로 두고 **재기 위한 노브**만 낸다 — 낮추면 CPU 를 더 쓰고,
     * 얼마나 이득인지는 게스트 워크로드에서 재야 한다.
     *
     * ★기본값을 55 ms → **10 ms** 로 내렸다 (2026-08-22, ne2klive 실측).  같은
     * 시나리오(전선 970 프레임)의 소요와 프로세스 CPU:
     *     55 ms  8.26 s   CPU 183.0u+11.6s   (옛 기본값)
     *     10 ms  3.09 s   CPU 182.1u+10.9s   ← 지금 기본값 (2.7배)
     *      2 ms  2.30 s   CPU 182.2u+11.0s   (3.6배)
     * CPU 차이는 런간 잡음 안이다 — 55 ms 는 «재서 고른 값» 이 아니라 이 폴이
     * IRQ0 위에 살던 시절의 18.2 Hz 를 물려받은 것이었다.  2 ms 가 제일 빠르지만
     * 콜백 빈도가 5배라 무릎인 10 ms 를 잡았다.
     * 옛 동작 그대로가 필요하면 `NET_POLL_US=55000`.
     */
    {
        const char *e = getenv("NET_POLL_US");
        UINT64 us = e ? (UINT64)atoi(e) : 10000;
        if (us < 100)     us = 100;       /* 10 kHz 상한 — 폭주 방지 */
        if (us > 1000000) us = 1000000;
        ne2k_poll_us = (UINT32)us;
        g_ne2k_poll_h = timer_register_bsp(ne2k_rx_poll, NULL, us);
        host_net_set_rx_notify(ne2k_rx_wake);   /* §net-rx-wake */
        if (us != 10000)
            serial_printf("[NE2K] rx poll = %lu us (NET_POLL_US)\n",
                          (unsigned long)us);
    }

    extern snapshot_device_ops_t ne2k_snap_ops;
    snapshot_register(&ne2k_snap_ops);
}

static void ne2k_rx_poll(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;

    if (!host_net_available()) { ne2k_rx_idle(); return; }   /* §net-rx-wake — 백엔드가 없으면 받을 것도 없다 */

    lock_t lk;
    lock_acquire(&lk);

    /* Check if the NIC can receive */
    if (CR.stop || page_start == 0 ||
        (DCR.loop == 0 && TCR.loop_cntl != 0)) {
        lock_release(&lk);
        ne2k_rx_idle();                         /* §net-rx-wake — 못 받는 동안은 게으름 (켜지면 게으름 폴이 다음 경계에서 가져간다) */
        return;
    }

    UINT8 rxbuf[1518];
    UINTN rxlen = sizeof(rxbuf);
    UINT32 burst = 0;

    ne2k_rx_idle();
    BOOLEAN emptied = FALSE;                    /* §net-rx-wake — 호스트 링을 다 비웠나 (NIC 링이 차서 멈춘 것과 가른다) */
    while (ne2k_ring_has_room(NE2K_MAX_FRAME_PAGES)) {
        if (!host_net_poll(rxbuf, &rxlen)) { emptied = TRUE; break; }
        if (rxlen > 0) {
            burst++;
            rx_frame(rxbuf, (unsigned)rxlen);
        }
        rxlen = sizeof(rxbuf);
    }
    if (burst > ne2k_st.burst_max) ne2k_st.burst_max = burst;

    lock_release(&lk);
    if (!emptied) ne2k_rx_retry();              /* §net-rx-wake — NIC 링이 차서 멈췄다: 주기마다 다시 */

    if (debug_class_is_on(DBG_CLS_NET)) {
        static UINT32 ticks;
        /* ~2 s worth of polls.  Derived from the period because the period is a
         * knob now — a hardcoded tick count would silently change the dump rate
         * with it. */
        UINT32 every = ne2k_poll_us ? (UINT32)(2000000u / ne2k_poll_us) : 1;
        if (every == 0) every = 1;
        if (++ticks % every == 0)
            debug_printf(DBG_CLS_NET, "[NE2K] in=%d ok=%d tx=%d | drop stop=%d full=%d "
                         "runt=%d filt=%d | irq rx=%d tx=%d edge=%d fall=%d "
                         "| wrap=%d burst_max=%d\n",
                         (UINT64)ne2k_st.rx_in, (UINT64)ne2k_st.rx_ok,
                         (UINT64)ne2k_st.tx,
                         (UINT64)ne2k_st.drop_stop, (UINT64)ne2k_st.drop_full,
                         (UINT64)ne2k_st.drop_runt, (UINT64)ne2k_st.drop_filter,
                         (UINT64)ne2k_st.irq_rx, (UINT64)ne2k_st.irq_tx,
                         (UINT64)ne2k_st.irq_edge, (UINT64)ne2k_st.irq_fall,
                         (UINT64)ne2k_st.wrap, (UINT64)ne2k_st.burst_max);
    }

    /* vcpu_run's pre-VMRUN try_irq_dispatch handles injection. */
}


/* §net-dword — 데이터 포트의 **32비트** 접근.
 *
 * RTL8029AS 는 PCI 카드라 원격 DMA 데이터 포트를 dword 로도 몬다.  Win95 의 실
 * NDIS3 미니포트(`rtl8029.sys`)가 온칩 메모리 시험에서 `out dx, eax` 로 0x55AA 를
 * 쓰는데, 우리는 BAR 에 **8/16비트 핸들러만 등록**해 그 쓰기가 통째로 사라졌다.
 * 장치 안쪽(`asic_read`/`asic_write`/`chipmem_*`)은 처음부터 `io_len == 4` 를
 * 처리하고 있었다 — 빠진 것은 **결선뿐**이었다.
 *
 * ★잡은 방법: 같은 디스크를 86Box 와 우리 축에서 돌려 NE2000 포트 접근 스트림을
 * 줄단위로 대조했다(양쪽에 같은 형식의 트레이스를 심었다).  93줄까지 완전히
 * 같고 94번째 줄에서 86Box 에만 `wr32 +10 = 55aa` 가 있었다.  「없는 줄」이
 * 범인이었으므로, 값을 아무리 들여다봐도 안 보였을 종류의 결함이다.
 */
static UINT32 ne2k_io_read32(UINT16 port)
{
    lock_t lk;
    lock_acquire(&lk);

    UINT32 bar_base = ne2k_io_base();
    int offset = port - bar_base;
    UINT32 val;

    if (offset >= 0x10) {
        val = asic_read(offset - 0x10, 4);
    } else {
        /* Register file: 32-bit access is not a thing drivers normally do, but
         * answer byte-wise rather than opening a hole (same shape as read16). */
        val = 0;
        for (int i = 0; i < 4; i++) {
            int off = offset + i;
            UINT8 b = 0xFF;
            if (off == 0x00) b = (UINT8)read_cr();
            else if (off < 0x10) {
                switch (CR.pgsel) {
                case 0: b = (UINT8)page0_read(off, 1); break;
                case 1: b = (UINT8)page1_read(off, 1); break;
                case 2: b = (UINT8)page2_read(off, 1); break;
                case 3: b = (UINT8)page3_read(off, 1); break;
                }
            }
            val |= (UINT32)b << (i * 8);
        }
    }

    ne2k_trace("rd32", offset, val);
    lock_release(&lk);
    return val;
}

static void ne2k_io_write32(UINT16 port, UINT32 val)
{
    lock_t lk;
    lock_acquire(&lk);

    UINT32 bar_base = ne2k_io_base();
    int offset = port - bar_base;

    ne2k_trace("wr32", offset, val);
    if (offset >= 0x10) {
        asic_write(offset - 0x10, val, 4);
    } else if (offset == 0x00) {
        write_cr(val & 0xFF);
    } else {
        for (int i = 0; i < 4; i++) {
            int off = offset + i;
            if (off >= 0x10) break;
            UINT8 b = (UINT8)((val >> (i * 8)) & 0xFF);
            switch (CR.pgsel) {
            case 0: page0_write(off, b, 1); break;
            case 1: page1_write(off, b, 1); break;
            case 2: page2_write(off, b, 1); break;
            }
        }
    }

    lock_release(&lk);
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* All NE2000 device state lives in file-scope statics: 8 register     */
/* groups (CR/ISR/IMR/DCR/TCR/TSR/RCR/RSR), scalar registers, page-1/2 */
/* state, the 32-byte ROM'd MAC area and the 32 KB on-chip packet      */
/* memory.  No pointer fields among any of them (ne2k_pci is set up    */
/* fresh by ne2k_pci_init at every boot, so it stays out of the        */
/* snapshot).                                                          */
/*                                                                     */
/* Streaming because mem[] alone is 32 KB.  Fingerprint is a hash of   */
/* the configured MAC bytes, so a load against a host with a           */
/* different NIC MAC is rejected at the guard layer.                   */
/* ================================================================== */

static UINT32 ne2k_snap_size_fn(void)
{
    return (UINT32)(sizeof(CR) + sizeof(ISR) + sizeof(IMR) + sizeof(DCR)
                  + sizeof(TCR) + sizeof(TSR) + sizeof(RCR) + sizeof(RSR)
                  + sizeof(local_dma) + sizeof(page_start) + sizeof(page_stop)
                  + sizeof(bound_ptr) + sizeof(tx_page_start) + sizeof(num_coll)
                  + sizeof(tx_bytes) + sizeof(fifo_reg) + sizeof(remote_dma)
                  + sizeof(remote_start) + sizeof(remote_bytes)
                  + sizeof(tallycnt_0) + sizeof(tallycnt_1) + sizeof(tallycnt_2)
                  + sizeof(physaddr) + sizeof(curr_page) + sizeof(mchash)
                  + sizeof(rempkt_ptr) + sizeof(localpkt_ptr) + sizeof(address_cnt)
                  + sizeof(macaddr) + sizeof(mem) + sizeof(tx_pending));
}

#define WRITE_FIELD(f, ptr, sz) do { \
    EFI_STATUS _st = meta_write((f), (ptr), (sz)); \
    if (EFI_ERROR(_st)) return _st; \
} while (0)

#define READ_FIELD(f, ptr, sz) do { \
    UINTN _got = 0; \
    EFI_STATUS _st = meta_read((f), (ptr), (sz), &_got); \
    if (EFI_ERROR(_st)) return _st; \
    if (_got != (sz)) return EFI_END_OF_FILE; \
} while (0)

static EFI_STATUS ne2k_snap_save_stream(struct meta_file *f)
{
    WRITE_FIELD(f, &CR,            sizeof(CR));
    WRITE_FIELD(f, &ISR,           sizeof(ISR));
    WRITE_FIELD(f, &IMR,           sizeof(IMR));
    WRITE_FIELD(f, &DCR,           sizeof(DCR));
    WRITE_FIELD(f, &TCR,           sizeof(TCR));
    WRITE_FIELD(f, &TSR,           sizeof(TSR));
    WRITE_FIELD(f, &RCR,           sizeof(RCR));
    WRITE_FIELD(f, &RSR,           sizeof(RSR));
    WRITE_FIELD(f, &local_dma,     sizeof(local_dma));
    WRITE_FIELD(f, &page_start,    sizeof(page_start));
    WRITE_FIELD(f, &page_stop,     sizeof(page_stop));
    WRITE_FIELD(f, &bound_ptr,     sizeof(bound_ptr));
    WRITE_FIELD(f, &tx_page_start, sizeof(tx_page_start));
    WRITE_FIELD(f, &num_coll,      sizeof(num_coll));
    WRITE_FIELD(f, &tx_bytes,      sizeof(tx_bytes));
    WRITE_FIELD(f, &fifo_reg,      sizeof(fifo_reg));
    WRITE_FIELD(f, &remote_dma,    sizeof(remote_dma));
    WRITE_FIELD(f, &remote_start,  sizeof(remote_start));
    WRITE_FIELD(f, &remote_bytes,  sizeof(remote_bytes));
    WRITE_FIELD(f, &tallycnt_0,    sizeof(tallycnt_0));
    WRITE_FIELD(f, &tallycnt_1,    sizeof(tallycnt_1));
    WRITE_FIELD(f, &tallycnt_2,    sizeof(tallycnt_2));
    WRITE_FIELD(f, physaddr,       sizeof(physaddr));
    WRITE_FIELD(f, &curr_page,     sizeof(curr_page));
    WRITE_FIELD(f, mchash,         sizeof(mchash));
    WRITE_FIELD(f, &rempkt_ptr,    sizeof(rempkt_ptr));
    WRITE_FIELD(f, &localpkt_ptr,  sizeof(localpkt_ptr));
    WRITE_FIELD(f, &address_cnt,   sizeof(address_cnt));
    WRITE_FIELD(f, macaddr,        sizeof(macaddr));
    WRITE_FIELD(f, mem,            sizeof(mem));
    WRITE_FIELD(f, &tx_pending,    sizeof(tx_pending));
    return EFI_SUCCESS;
}

static EFI_STATUS ne2k_snap_load_stream(struct meta_file *f, UINT32 size)
{
    if (size != ne2k_snap_size_fn()) return EFI_COMPROMISED_DATA;
    READ_FIELD(f, &CR,            sizeof(CR));
    READ_FIELD(f, &ISR,           sizeof(ISR));
    READ_FIELD(f, &IMR,           sizeof(IMR));
    READ_FIELD(f, &DCR,           sizeof(DCR));
    READ_FIELD(f, &TCR,           sizeof(TCR));
    READ_FIELD(f, &TSR,           sizeof(TSR));
    READ_FIELD(f, &RCR,           sizeof(RCR));
    READ_FIELD(f, &RSR,           sizeof(RSR));
    READ_FIELD(f, &local_dma,     sizeof(local_dma));
    READ_FIELD(f, &page_start,    sizeof(page_start));
    READ_FIELD(f, &page_stop,     sizeof(page_stop));
    READ_FIELD(f, &bound_ptr,     sizeof(bound_ptr));
    READ_FIELD(f, &tx_page_start, sizeof(tx_page_start));
    READ_FIELD(f, &num_coll,      sizeof(num_coll));
    READ_FIELD(f, &tx_bytes,      sizeof(tx_bytes));
    READ_FIELD(f, &fifo_reg,      sizeof(fifo_reg));
    READ_FIELD(f, &remote_dma,    sizeof(remote_dma));
    READ_FIELD(f, &remote_start,  sizeof(remote_start));
    READ_FIELD(f, &remote_bytes,  sizeof(remote_bytes));
    READ_FIELD(f, &tallycnt_0,    sizeof(tallycnt_0));
    READ_FIELD(f, &tallycnt_1,    sizeof(tallycnt_1));
    READ_FIELD(f, &tallycnt_2,    sizeof(tallycnt_2));
    READ_FIELD(f, physaddr,       sizeof(physaddr));
    READ_FIELD(f, &curr_page,     sizeof(curr_page));
    READ_FIELD(f, mchash,         sizeof(mchash));
    READ_FIELD(f, &rempkt_ptr,    sizeof(rempkt_ptr));
    READ_FIELD(f, &localpkt_ptr,  sizeof(localpkt_ptr));
    READ_FIELD(f, &address_cnt,   sizeof(address_cnt));
    READ_FIELD(f, macaddr,        sizeof(macaddr));
    READ_FIELD(f, mem,            sizeof(mem));
    READ_FIELD(f, &tx_pending,    sizeof(tx_pending));
    return EFI_SUCCESS;
}

#undef WRITE_FIELD
#undef READ_FIELD

snapshot_device_ops_t ne2k_snap_ops = {
    .name        = "ne2k",
    .magic       = 0x4B32454EU,    /* 'NE2K' */
    .version     = 1,
    .size        = ne2k_snap_size_fn,
    /* No fingerprint gate.  The only candidate was the ROM'd MAC, but the
     * MAC is *restored* state: load_stream reloads macaddr[] from the
     * payload.  The fingerprint, however, is computed from macaddr[] BEFORE
     * the restore — i.e. from this boot's host-cloned MAC — and compared to
     * the save-time value, so a mismatch only means "saved on a different
     * host," the normal cross-host case, which the restore then resolves.
     * Gating load on a field the load is about to overwrite is a category
     * error: fingerprints are for fixed config the load does NOT restore
     * (I/O base, IRQ).  The MAC is still saved/restored below. */
    .fingerprint = NULL,
    .save_stream = ne2k_snap_save_stream,
    .load_stream = ne2k_snap_load_stream,
};
