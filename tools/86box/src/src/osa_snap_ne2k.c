/*
 * osa_snap_ne2k — NE2000/RTL8029AS(DP8390) 를 «OS Adapter 페이로드 레이아웃» 으로
 *
 * 정본 레이아웃 = OS-Adapter/src/guest/net/ne2k.c 의 ne2k_snap_save_stream().
 * 그쪽은 구조체를 raw 로 흘려보내므로 이 파일이 **필드 하나씩** 같은 순서로 읽고
 * 쓴다.  memcpy 로 맞추면 안 된다 — 두 축의 레지스터 구조체는 이름이 같고 크기가
 * 다르다(아래 ★).
 *
 * 총 32,890 B:
 *   CR 5 · ISR 8 · IMR 7 · DCR 6 · TCR 4 · TSR 7 · RCR 6 · RSR 8            (51)
 *   local_dma2 page_start1 page_stop1 bound_ptr1 tx_page_start1 num_coll1
 *   tx_bytes2 fifo1 remote_dma2 remote_start2 remote_bytes2 tally0/1/2 3    (19)
 *   physaddr6 curr_page1 mchash8 rempkt_ptr1 localpkt_ptr1 address_cnt2     (19)
 *   macaddr32 mem32768 tx_pending1                                      (32801)
 *
 * ★크기가 다른 자리 — 여기가 이 파일이 존재하는 이유다:
 *   · IMR : 저쪽 7 필드, 우리 8(끝에 reserved).  로드 때 reserved = 0.
 *   · TCR : 저쪽 4 필드, 우리 5(끝에 reserved u8).
 *   · TSR : 저쪽 7 필드, 우리 8 — 게다가 **순서가 다르다**.  우리 TSR 은
 *           index 1 이 reserved 인데 저쪽엔 그 자리가 없다.  즉 저쪽의 두 번째
 *           바이트는 collided 다.  raw 로 옮기면 여기서부터 전부 한 칸 밀린다.
 *   · RCR : 저쪽 6 필드, 우리 7(끝에 reserved u8).
 *
 * ★tx_pending 은 «전송이 진행 중» 이라는 저쪽의 불리언이다.  우리는 그것을 타이머
 *   (tx_timer_active/index)로 모델링하므로 그 비트만 받아서는 재개할 수 없다 —
 *   그래서 값을 로그로 보고하고 타이머는 **건드리지 않는다**.  없는 상태를 지어내는
 *   것보다 «안 옮겼다» 를 보이게 두는 편이 낫다(빈 자리는 조용히 썩는다).
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <86box/86box.h>
#include <86box/device.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/network.h>
#include <86box/net_dp8390.h>
#include <86box/osa_snap.h>

/* net_ne2000.c 가 채운다 (nic_init).  NIC 이 없는 구성이면 NULL. */
dp8390_t *osa_ne2k_dp = NULL;

#define OSA_NE2K_MEMSIZ   (32 * 1024)
#define OSA_NE2K_SIZE     32890u

static uint32_t
osa_ne2k_size(void)
{
    return OSA_NE2K_SIZE;
}

/* ── 커서 기반 직렬화 헬퍼 ─────────────────────────────────────────────── */
typedef struct {
    uint8_t *p;
} cur_t;

static void put8(cur_t *c, uint8_t v)   { *c->p++ = v; }
static void put16(cur_t *c, uint16_t v) { *c->p++ = (uint8_t) v; *c->p++ = (uint8_t) (v >> 8); }
static void putb(cur_t *c, bool v)      { *c->p++ = v ? 1 : 0; }
static void putn(cur_t *c, const void *s, size_t n) { memcpy(c->p, s, n); c->p += n; }

static uint8_t  get8(cur_t *c)  { return *c->p++; }
static uint16_t get16(cur_t *c) { uint16_t v = c->p[0] | ((uint16_t) c->p[1] << 8); c->p += 2; return v; }
static bool     getb(cur_t *c)  { return *c->p++ != 0; }
static void     getn(cur_t *c, void *d, size_t n) { memcpy(d, c->p, n); c->p += n; }

static void
osa_ne2k_save(void *buf)
{
    dp8390_t *dp = osa_ne2k_dp;
    cur_t     c  = { (uint8_t *) buf };

    memset(buf, 0, OSA_NE2K_SIZE);
    if (dp == NULL) {
        pclog("[osa_snap] ★ ne2k: 이 구성엔 NIC 이 없다 — 0 으로 채운다\n");
        return;
    }

    putb(&c, dp->CR.stop);  putb(&c, dp->CR.start); putb(&c, dp->CR.tx_packet);
    put8(&c, dp->CR.rdma_cmd); put8(&c, dp->CR.pgsel);

    putb(&c, dp->ISR.pkt_rx);    putb(&c, dp->ISR.pkt_tx);    putb(&c, dp->ISR.rx_err);
    putb(&c, dp->ISR.tx_err);    putb(&c, dp->ISR.overwrite); putb(&c, dp->ISR.cnt_oflow);
    putb(&c, dp->ISR.rdma_done); putb(&c, dp->ISR.reset);

    putb(&c, dp->IMR.rx_inte);     putb(&c, dp->IMR.tx_inte);   putb(&c, dp->IMR.rxerr_inte);
    putb(&c, dp->IMR.txerr_inte);  putb(&c, dp->IMR.overw_inte);putb(&c, dp->IMR.cofl_inte);
    putb(&c, dp->IMR.rdma_inte);   /* 우리 IMR.reserved 는 저쪽에 없다 */

    putb(&c, dp->DCR.wdsize); putb(&c, dp->DCR.endian);  putb(&c, dp->DCR.longaddr);
    putb(&c, dp->DCR.loop);   putb(&c, dp->DCR.auto_rx); put8(&c, dp->DCR.fifo_size);

    putb(&c, dp->TCR.crc_disable); put8(&c, dp->TCR.loop_cntl);
    putb(&c, dp->TCR.ext_stoptx);  putb(&c, dp->TCR.coll_prio);

    /* ★TSR — 저쪽엔 reserved 자리가 없다(위 주석). */
    putb(&c, dp->TSR.tx_ok);      putb(&c, dp->TSR.collided); putb(&c, dp->TSR.aborted);
    putb(&c, dp->TSR.no_carrier); putb(&c, dp->TSR.fifo_ur);  putb(&c, dp->TSR.cd_hbeat);
    putb(&c, dp->TSR.ow_coll);

    putb(&c, dp->RCR.errors_ok); putb(&c, dp->RCR.runts_ok);  putb(&c, dp->RCR.broadcast);
    putb(&c, dp->RCR.multicast); putb(&c, dp->RCR.promisc);   putb(&c, dp->RCR.monitor);

    putb(&c, dp->RSR.rx_ok);      putb(&c, dp->RSR.bad_crc);    putb(&c, dp->RSR.bad_falign);
    putb(&c, dp->RSR.fifo_or);    putb(&c, dp->RSR.rx_missed);  putb(&c, dp->RSR.rx_mbit);
    putb(&c, dp->RSR.rx_disabled);putb(&c, dp->RSR.deferred);

    put16(&c, dp->local_dma);   put8(&c, dp->page_start);  put8(&c, dp->page_stop);
    put8(&c, dp->bound_ptr);    put8(&c, dp->tx_page_start); put8(&c, dp->num_coll);
    put16(&c, dp->tx_bytes);    put8(&c, dp->fifo);
    put16(&c, dp->remote_dma);  put16(&c, dp->remote_start); put16(&c, dp->remote_bytes);
    put8(&c, dp->tallycnt_0);   put8(&c, dp->tallycnt_1);    put8(&c, dp->tallycnt_2);

    putn(&c, dp->physaddr, 6);
    put8(&c, dp->curr_page);
    putn(&c, dp->mchash, 8);
    put8(&c, dp->rempkt_ptr); put8(&c, dp->localpkt_ptr); put16(&c, dp->address_cnt);
    putn(&c, dp->macaddr, 32);

    if (dp->mem != NULL)
        putn(&c, dp->mem, OSA_NE2K_MEMSIZ);
    else
        c.p += OSA_NE2K_MEMSIZ;

    /* tx_pending: 저쪽 모델의 «전송 중» 을 우리 타이머 상태로 근사해 내보낸다. */
    put8(&c, dp->tx_timer_active ? 1 : 0);
}

static int
osa_ne2k_load(const void *buf, uint32_t size)
{
    dp8390_t *dp = osa_ne2k_dp;
    cur_t     c  = { (uint8_t *) buf };

    if (size != OSA_NE2K_SIZE)
        return -1;
    if (dp == NULL) {
        pclog("[osa_snap] ★ ne2k: 페이로드는 있는데 이 구성엔 NIC 이 없다 — 버린다\n");
        return 0;
    }

    dp->CR.stop = getb(&c); dp->CR.start = getb(&c); dp->CR.tx_packet = getb(&c);
    dp->CR.rdma_cmd = get8(&c); dp->CR.pgsel = get8(&c);

    dp->ISR.pkt_rx = getb(&c);    dp->ISR.pkt_tx = getb(&c);    dp->ISR.rx_err = getb(&c);
    dp->ISR.tx_err = getb(&c);    dp->ISR.overwrite = getb(&c); dp->ISR.cnt_oflow = getb(&c);
    dp->ISR.rdma_done = getb(&c); dp->ISR.reset = getb(&c);

    dp->IMR.rx_inte = getb(&c);    dp->IMR.tx_inte = getb(&c);    dp->IMR.rxerr_inte = getb(&c);
    dp->IMR.txerr_inte = getb(&c); dp->IMR.overw_inte = getb(&c); dp->IMR.cofl_inte = getb(&c);
    dp->IMR.rdma_inte = getb(&c);
    dp->IMR.reserved = 0;          /* 상대에 없는 자리 — 지어내지 않는다 */

    dp->DCR.wdsize = getb(&c); dp->DCR.endian = getb(&c);  dp->DCR.longaddr = getb(&c);
    dp->DCR.loop = getb(&c);   dp->DCR.auto_rx = getb(&c); dp->DCR.fifo_size = get8(&c);

    dp->TCR.crc_disable = getb(&c); dp->TCR.loop_cntl = get8(&c);
    dp->TCR.ext_stoptx = getb(&c);  dp->TCR.coll_prio = getb(&c);
    dp->TCR.reserved = 0;

    dp->TSR.tx_ok = getb(&c);      dp->TSR.collided = getb(&c); dp->TSR.aborted = getb(&c);
    dp->TSR.no_carrier = getb(&c); dp->TSR.fifo_ur = getb(&c);  dp->TSR.cd_hbeat = getb(&c);
    dp->TSR.ow_coll = getb(&c);
    dp->TSR.reserved = 0;

    dp->RCR.errors_ok = getb(&c); dp->RCR.runts_ok = getb(&c);  dp->RCR.broadcast = getb(&c);
    dp->RCR.multicast = getb(&c); dp->RCR.promisc = getb(&c);   dp->RCR.monitor = getb(&c);
    dp->RCR.reserved = 0;

    dp->RSR.rx_ok = getb(&c);       dp->RSR.bad_crc = getb(&c);   dp->RSR.bad_falign = getb(&c);
    dp->RSR.fifo_or = getb(&c);     dp->RSR.rx_missed = getb(&c); dp->RSR.rx_mbit = getb(&c);
    dp->RSR.rx_disabled = getb(&c); dp->RSR.deferred = getb(&c);

    dp->local_dma = get16(&c);   dp->page_start = get8(&c);  dp->page_stop = get8(&c);
    dp->bound_ptr = get8(&c);    dp->tx_page_start = get8(&c); dp->num_coll = get8(&c);
    dp->tx_bytes = get16(&c);    dp->fifo = get8(&c);
    dp->remote_dma = get16(&c);  dp->remote_start = get16(&c); dp->remote_bytes = get16(&c);
    dp->tallycnt_0 = get8(&c);   dp->tallycnt_1 = get8(&c);    dp->tallycnt_2 = get8(&c);

    getn(&c, dp->physaddr, 6);
    dp->curr_page = get8(&c);
    getn(&c, dp->mchash, 8);
    dp->rempkt_ptr = get8(&c); dp->localpkt_ptr = get8(&c); dp->address_cnt = get16(&c);
    getn(&c, dp->macaddr, 32);

    if (dp->mem != NULL)
        getn(&c, dp->mem, OSA_NE2K_MEMSIZ);
    else
        c.p += OSA_NE2K_MEMSIZ;

    uint8_t tx_pending = get8(&c);

    /* ★타이머는 재무장하지 않는다 — 위 파일 머리 주석 참조.  «옮기지 않은 것» 을
     * 보이게 남긴다. */
    if (tx_pending)
        pclog("[osa_snap] ★ ne2k: 저장 시점에 TX 진행 중이었다 — 타이머는 재개하지 "
              "않는다(그 축은 타이머로 모델링하지 않는다)\n");

    pclog("[osa_snap] ne2k load: CR=%d/%d/%d pg=%d curr=%02x bound=%02x "
          "pstart=%02x pstop=%02x IMR.rx=%d ISR.rx=%d\n",
          dp->CR.stop, dp->CR.start, dp->CR.tx_packet, dp->CR.pgsel,
          dp->curr_page, dp->bound_ptr, dp->page_start, dp->page_stop,
          dp->IMR.rx_inte, dp->ISR.pkt_rx);
    return 0;
}

static osa_snap_ops_t osa_ne2k_ops = {
    .name    = "ne2k",
    .magic   = 0x4B32454Eu, /* 'NE2K' */
    .version = 1,
    .size    = osa_ne2k_size,
    .save    = osa_ne2k_save,
    .load    = osa_ne2k_load,
};

void
osa_snap_ne2k_register(void)
{
    osa_snap_register(&osa_ne2k_ops);
}
