/*
 * dma.c — Virtual 8237A DMA controller (dual cascaded).
 *
 * Emulates two cascaded Intel 8237A DMA controllers as found in
 * the IBM AT and all subsequent PCs:
 *
 *   DMA-1 (8-bit):  channels 0-3, ports 0x00-0x0F, page 0x80-0x8F
 *   DMA-2 (16-bit): channels 4-7, ports 0xC0-0xDE
 *   Channel 4 = cascade (DMA-2 ch0 → DMA-1)
 *
 * Data transfers are immediate: when a device asserts DRQ and the
 * channel is unmasked, the controller calls the device callback and
 * copies data to/from guest physical memory in one shot.
 *
 * Bochs reference:   iodev/dma.cc
 * SeaBIOS reference:  src/hw/dma.c
 */

#include "guest/dma/dma.h"
#include "guest/dma_spec.h"
#include "guest/ioport.h"
#include "guest/command.h"
#include "lock.h"
#include "tools/serial.h"
#include "guest/debug/devlog.h"   /* devlog_rec — audio-diag event ring */
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include "guest/debug/jitrr.h"
#include <pthread.h>

/* Cluster B per-device locking (docs/device/DESIGN-DEVICE-LOCKING.md).  The 8237 is
 * cross-thread: BSP (guest port I/O programs all channels; FDC DREQ) + the audio
 * worker (SB16 channel consume via sb16_render→dma_set_drq).  RECURSIVE mutex —
 * dma_set_drq→dma_service→dma_set_drq(ch4 cascade) re-enters the lock (this is
 * why the old global lock was recursive).  Ordering: SB16 callers hold sb16_lock
 * before reaching dma_lock; dma→pic via write_cb→dsp_dma_done→pic_spark (pic is
 * the leaf).  The lock_t arg is vestigial. */
static pthread_mutex_t dma_mtx;   /* recursive — initialized below */
static UINT64 dma_lk_acq;   /* §lock-cycles — 뮤텍스 안에서만 증가 */
#if DEBUG_FREEZE
pthread_mutex_t *dma_watchdog_mutex(void) { return &dma_mtx; }
/* §lock-cycles — 획득 «횟수».  워치독이 «지금 잡혀 있다»(trylock 실패)와
 * «계속 잡혔다 풀렸다»(정상 부하)를 가르는 유일한 신호다.  이 값이 틱 사이에
 * 늘었으면 그 락은 돌고 있는 것이지 물린 것이 아니다 (freeze.c §lock-deadlock). */
UINT64 dma_watchdog_acq(void) { return dma_lk_acq; }  /* freeze.c lock-deadlock probe */
#endif

__attribute__((constructor))
static void dma_mtx_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&dma_mtx, &a);
    pthread_mutexattr_destroy(&a);
}
#undef lock_acquire
#undef lock_release
#define lock_acquire(lkp) do { (void)(lkp); pthread_mutex_lock(&dma_mtx); dma_lk_acq++; } while (0)
#define lock_release(lkp) do { (void)(lkp); pthread_mutex_unlock(&dma_mtx); } while (0)

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t dma_snap_ops;

/* ================================================================== */
/* Internal buffer for DMA transfers                                   */
/* ================================================================== */

#define DMA_BUF_SIZE  65536

static UINT8 dma_buf[DMA_BUF_SIZE];

/* ================================================================== */
/* Per-channel state                                                   */
/* ================================================================== */

typedef struct {
    UINT16  base_address;
    UINT16  current_address;
    UINT16  base_count;
    UINT16  current_count;
    UINT8   page_reg;

    /* Mode register (port 0x0B / 0xD6) held as the raw byte the guest wrote,
     * decoded on use by the chan_mode_* accessors below.  Raw rather than
     * pre-decoded because bits 0-1 (the channel select) are part of the
     * value: a chipset can hand the byte straight back to the guest (86Box's
     * wd76c10 reads dma[c].mode), and decoding into separate fields loses
     * them.  One ledger, one writer — the 0x0B handler. */
    UINT8   mode_reg;

    BOOLEAN used;               /* device registered on this channel */
} dma_channel_t;

/* Mode register field accessors — 8237A mode byte layout. */
static inline UINT8 chan_mode_type(const dma_channel_t *c)
{
    return (UINT8)((c->mode_reg >> 6) & 0x03);  /* 0=demand 1=single 2=block 3=cascade */
}
static inline BOOLEAN chan_addr_decrement(const dma_channel_t *c)
{
    return (c->mode_reg & 0x20) ? TRUE : FALSE;
}
static inline BOOLEAN chan_autoinit(const dma_channel_t *c)
{
    return (c->mode_reg & 0x10) ? TRUE : FALSE;
}
static inline UINT8 chan_transfer_type(const dma_channel_t *c)
{
    return (UINT8)((c->mode_reg >> 2) & 0x03);  /* 0=verify 1=write(I/O→mem) 2=read(mem→I/O) */
}

typedef struct {
    BOOLEAN     drq[4];
    BOOLEAN     dack[4];
    BOOLEAN     mask[4];
    /* The 4-bit Request register (port 0x09 / 0xD2) — a software-initiated
     * DMA request, kept separate from the hardware DREQ because the two
     * differ in how the mask applies.  See dma_chan_eligible(). */
    BOOLEAN     soft_req[4];
    BOOLEAN     flip_flop;
    UINT8       status_reg;
    UINT8       command_reg;
    BOOLEAN     ctrl_disabled;
    dma_channel_t chan[4];
} dma_controller_t;

static dma_controller_t s[2];  /* [0]=DMA-1, [1]=DMA-2 */

static BOOLEAN hlda;
static BOOLEAN tc;

/* Port readback shadow — the last byte the guest wrote to each port,
 * indexed exactly as 86Box's dmaregs[3][16]:
 *   [0] ports 0x00-0x0F        index = port & 0x0F
 *   [1] ports 0xC0-0xDF        index = (port >> 1) & 0x0F
 *   [2] page block 0x80-0x8F   index = port & 0x0F
 *
 * Block [2] is what actually serves reads of the extra page registers
 * (0x80, 0x84-0x86, 0x88, 0x8C-0x8E), which have no channel behind them —
 * those were a separate ext_page_reg[] array until it turned out to be a
 * subset of this shadow.  Blocks [0] and [1] are recorded but not yet read
 * back: 86Box answers reads of write-only 8237 registers from its shadow,
 * we return 0xFF (a floating bus).  The datasheet specifies neither, so
 * that stays a deliberate difference rather than a fix; keeping the bytes
 * means the choice is one line away and the state survives a round trip. */
static UINT8 dmaregs[3][16];

/* Device callbacks indexed by [controller][channel] */
static struct {
    dma_callback_fn   read_cb;     /* memory → I/O (8-bit) */
    dma_callback_fn   write_cb;    /* I/O → memory (8-bit) */
    dma_callback_fn16 read_cb16;   /* memory → I/O (16-bit) */
    dma_callback_fn16 write_cb16;  /* I/O → memory (16-bit) */
    UINT32 (*read_want)(void);     /* §dma-want — memory → I/O: most bytes the device takes this service (NULL = all) */
} handlers[2][4];

/* §dma-want (dma.h) */
void dma_set_read_want(UINT8 channel, UINT32 (*fn)(void))
{
    if (channel > 7 || channel == 4)
        return;
    lock_t lk;
    lock_acquire(&lk);
    handlers[channel > 3][channel & 3].read_want = fn;
    lock_release(&lk);
}

/* ================================================================== */
/* Page register → channel index mapping                               */
/*                                                                     */
/* Page register addresses 0x81-0x87 and 0x89-0x8F map to channels    */
/* in a non-sequential order:                                          */
/*   offset 0 (0x81/0x89) → ch 2/6                                   */
/*   offset 1 (0x82/0x8A) → ch 3/7                                   */
/*   offset 2 (0x83/0x8B) → ch 1/5                                   */
/*   offset 6 (0x87/0x8F) → ch 0/4                                   */
/* ================================================================== */

static const UINT8 page_to_chan[7] = { 2, 3, 1, 0, 0, 0, 0 };

/* ================================================================== */
/* Physical address composition                                        */
/*                                                                     */
/* DMA-1 (8-bit): the channel address register drives A0-A15 and the   */
/* page register drives A16-A23.  Straight concatenation.              */
/*                                                                     */
/* DMA-2 (16-bit): the address register counts *words*, so it drives   */
/* A1-A16 (address << 1) and A0 is always 0.  A16 therefore comes from */
/* the address register, not from the page register — the page latch   */
/* only supplies A17-A23, and its bit 0 is not wired to anything.      */
/* ORing an unmasked page in would let a guest that leaves page bit 0  */
/* set corrupt A16.  Mask it off, matching real silicon (and 86Box,    */
/* which does `page & 0xfe` in dma_page_write).                        */
/*                                                                     */
/* Channel 4 is the cascade and never transfers, so whether its page   */
/* bit 0 is masked is unobservable; we mask the whole controller for   */
/* uniformity.                                                         */
/* ================================================================== */

static inline UINT32 dma_phys_addr(UINT8 ma_sl, UINT16 addr, UINT8 page)
{
    if (ma_sl)
        return ((UINT32)(page & 0xFE) << 16) | ((UINT32)addr << 1);
    return ((UINT32)page << 16) | (UINT32)addr;
}

/* ================================================================== */
/* Controller reset                                                    */
/* ================================================================== */

/* Diagnostic: copy out an 8237 channel's transfer state.  channel 0-3 →
 * controller 0 (8-bit), 4-7 → controller 1 (16-bit, indexed -4). */
void dma_channel_snapshot(UINT8 channel, dma_chan_snapshot_t *out)
{
    if (!out) return;
    UINT8 ma_sl = (channel >> 2) & 1;
    UINT8 ch    = channel & 3;
    const dma_channel_t *c = &s[ma_sl].chan[ch];
    out->base_address    = c->base_address;
    out->current_address = c->current_address;
    out->base_count      = c->base_count;
    out->current_count   = c->current_count;
    out->masked          = s[ma_sl].mask[ch];
    out->autoinit        = chan_autoinit(c);
    out->used            = c->used;
}

static void reset_controller(UINT8 num)
{
    s[num].mask[0] = TRUE;
    s[num].mask[1] = TRUE;
    s[num].mask[2] = TRUE;
    s[num].mask[3] = TRUE;
    /* "The entire register is cleared by a Reset or Master Clear
     * instruction" — 82C37A datasheet, Request register. */
    s[num].soft_req[0] = FALSE;
    s[num].soft_req[1] = FALSE;
    s[num].soft_req[2] = FALSE;
    s[num].soft_req[3] = FALSE;
    s[num].ctrl_disabled = FALSE;
    s[num].command_reg = 0;
    s[num].status_reg = 0;
    s[num].flip_flop = FALSE;
}

/* ================================================================== */
/* DRQ servicing — transfer data between device and guest memory       */
/* ================================================================== */

static void dma_service(BOOLEAN ma_sl);

/*
 * Is this channel eligible for service right now?
 *
 * Status bits 4-7 mean "channel is requesting service", and per the 82C37A
 * datasheet they are set "regardless of the mask bit state" — so they alone
 * do not decide eligibility.  What the mask gates is specifically the
 * *hardware* DREQ line:
 *
 *   Mask register    "Each channel has associated with it a mask bit which
 *                     can be set to disable an incoming DREQ. ... This
 *                     disables all hardware DMA requests until a Clear Mask
 *                     Register instruction allows them to occur."
 *   Request register "The 82C37A can respond to requests for DMA service
 *                     which are initiated by software as well as by a DREQ.
 *                     ... These are non-maskable and subject to
 *                     prioritization by the Priority Encoder network."
 *
 * ∴ a software request (port 0x09 / 0xD2) is serviced even on a masked
 * channel; only the hardware DREQ is gated.  Intersil/Renesas 82C37A
 * FN2967 rev 4.00, "Mask Register" / "Request Register".
 *
 * We had this wrong — the mask was applied to both sources, so a masked
 * channel's software request was silently dropped.  86Box models it
 * correctly (dma_req_is_soft); QEMU's i8257 has the same bug we did.
 */
static inline BOOLEAN dma_chan_eligible(BOOLEAN ma_sl, UINT8 ch)
{
    if (!(s[ma_sl].status_reg & (1 << (ch + 4))))
        return FALSE;
    return s[ma_sl].soft_req[ch] || !s[ma_sl].mask[ch];
}

/* §cascade-drop — DMA-2's DREQ0 IS DMA-1's HRQ: it is up exactly while some
 * DMA-1 channel has a request it may service.  It used to be dropped only at a
 * DMA-1 terminal count, so a DMA-1 transfer that stopped short of TC (a device
 * that took fewer bytes than offered, a channel masked mid-request) left it
 * standing — and DMA-2 priority 0 then won every DMA-2 service, found nothing
 * on DMA-1 and returned: channels 5-7 were never serviced again.  Win98
 * SB16.VXD tests DMA 1 and then DMA 5 back to back on the first wave open; the
 * 16-bit count never moved and the card was given up (Koei 공명전 Win95,
 * first 640x480 movie silent and still). */
static void cascade_drop_if_idle(void)
{
    for (UINT8 ch = 0; ch < 4; ch++)
        if (dma_chan_eligible(FALSE, ch))
            return;
    if (s[1].drq[0] || (s[1].status_reg & 0x10)) {
        dma_set_drq(4, FALSE);
        s[1].dack[0] = FALSE;
    }
}

static void control_hrq(BOOLEAN ma_sl)
{
    if (s[ma_sl].ctrl_disabled)
        return;

    /* Find the highest-priority channel whose request can be serviced */
    for (UINT8 ch = 0; ch < 4; ch++) {
        if (dma_chan_eligible(ma_sl, ch)) {
            if (ma_sl) {
                /* DMA-2: service immediately (no real HRQ/HLDA handshake in our model) */
                dma_service(ma_sl);
            } else {
                /* DMA-1: cascade through DMA-2 channel 0 (channel 4 overall) */
                dma_set_drq(4, TRUE);
            }
            return;
        }
    }
    if (!ma_sl)
        cascade_drop_if_idle();              /* §cascade-drop — nothing left on DMA-1 */
}

static void dma_service(BOOLEAN ma_sl)
{
    UINT8 channel;
    UINT32 phy_addr;
    UINT32 maxlen, len = 1;
    BOOLEAN found_dma2 = FALSE;

    /* Find highest-priority channel on DMA-2 */
    for (channel = 0; channel < 4; channel++) {
        if (dma_chan_eligible(TRUE, channel)) {
            found_dma2 = TRUE;
            break;
        }
    }

    if (!found_dma2)
        return;

    if (channel == 0) {
        /* Channel 4 = cascade: service DMA-1 instead */
        s[1].dack[0] = TRUE;
        ma_sl = FALSE;
        for (channel = 0; channel < 4; channel++) {
            if (dma_chan_eligible(FALSE, channel))
                break;
        }
        if (channel >= 4)
            return;
    } else {
        ma_sl = TRUE;
    }

    phy_addr = dma_phys_addr(ma_sl,
                             s[ma_sl].chan[channel].current_address,
                             s[ma_sl].chan[channel].page_reg);

    /* Compute max transfer length */
    if (!chan_addr_decrement(&s[ma_sl].chan[channel])) {
        maxlen = (s[ma_sl].chan[channel].current_count + 1) << ma_sl;
        tc = (maxlen <= DMA_BUF_SIZE);
        if (maxlen > DMA_BUF_SIZE)
            maxlen = DMA_BUF_SIZE;
    } else {
        tc = (s[ma_sl].chan[channel].current_count == 0);
        maxlen = 1 << ma_sl;
    }

    if (chan_transfer_type(&s[ma_sl].chan[channel]) == 1) {
        /* Write: I/O → memory */
        if (!ma_sl) {
            if (handlers[0][channel].write_cb)
                len = handlers[0][channel].write_cb(dma_buf, maxlen);
            else
                len = 0;
        } else {
            if (handlers[1][channel].write_cb16)
                len = handlers[1][channel].write_cb16((UINT16 *)dma_buf, maxlen / 2);
            else
                len = 0;
        }
        /* Copy to guest memory — 시각이 비결정인 RAM 쓰기라 JIT_RECORD 가 적고,
         * 재생은 이 쓰기를 버리고 기록된 바이트를 그 gcount 에 쓴다 (jitrr.h). */
        if (jrr_dma_write(phy_addr, dma_buf, len))
            for (UINT16 i = 0; i < len; i++)
                mem_write8(phy_addr + i, dma_buf[i]);

    } else if (chan_transfer_type(&s[ma_sl].chan[channel]) == 2) {
        /* Read: memory → I/O */
        if (maxlen > DMA_BUF_SIZE)
            maxlen = DMA_BUF_SIZE;
        /* §dma-want — copy only what the device can take.  The callback consumes a prefix; a device that
         * pulls a few samples per guest read of the count (SB16 §dma-pace) used to have the whole rest of
         * the block (auto-init: up to the buffer, 32 KB) copied byte by byte on every read — ~30 µs per
         * poll, most of the vCPU's time in a game that polls the count thousands of times a second
         * (Pandemonium's opening movie, 2026-12-02). */
        if (handlers[ma_sl][channel].read_want) {
            UINT32 w = handlers[ma_sl][channel].read_want();
            w = (w + (1u << ma_sl) - 1u) & ~((1u << ma_sl) - 1u);   /* whole words on DMA-2 */
            if (w < maxlen) { maxlen = w; tc = FALSE; }
        }
        for (UINT16 i = 0; i < maxlen; i++)
            dma_buf[i] = mem_read8(phy_addr + i);

        if (!ma_sl) {
            if (handlers[0][channel].read_cb)
                len = handlers[0][channel].read_cb(dma_buf, maxlen);
            else
                len = 0;
        } else {
            if (handlers[1][channel].read_cb16)
                len = handlers[1][channel].read_cb16((UINT16 *)dma_buf, maxlen / 2);
            else
                len = 0;
        }

    } else if (chan_transfer_type(&s[ma_sl].chan[channel]) == 0) {
        /* Verify: device produces data, but nothing is written to memory */
        if (!ma_sl) {
            if (handlers[0][channel].write_cb)
                len = handlers[0][channel].write_cb(dma_buf, 1);
            else
                len = 0;
        } else {
            if (handlers[1][channel].write_cb16)
                len = handlers[1][channel].write_cb16((UINT16 *)dma_buf, 1);
            else
                len = 0;
        }
    }

    s[ma_sl].dack[channel] = TRUE;

    /* Clear DRQ after servicing — device must re-assert for next transfer.
     * Without HRQ/HLDA handshake, this prevents spurious re-service when
     * control_hrq() is called from unrelated DMA port writes.
     *
     * The software request is a one-shot for the same reason and then some:
     * the original 8237A clears the request bit on TC, and unlike a DREQ
     * line there is no device to drop it.  Clearing it here (rather than
     * only in the TC branch below) keeps soft_req and the status bit from
     * drifting apart when a transfer stops short of terminal count. */
    s[ma_sl].drq[channel] = FALSE;
    s[ma_sl].soft_req[channel] = FALSE;
    s[ma_sl].status_reg &= ~(1 << (channel + 4));

    /* Update address and count.  len is byte-count from the callback;
     * DMA-2 (16-bit, ma_sl=1) tracks address/count in word units, so
     * shift right by ma_sl to convert.  ma_sl=0 (DMA-1) leaves it
     * unchanged. */
    UINT16 word_step = len >> ma_sl;
    if (!chan_addr_decrement(&s[ma_sl].chan[channel]))
        s[ma_sl].chan[channel].current_address += word_step;
    else
        s[ma_sl].chan[channel].current_address -= word_step;

    s[ma_sl].chan[channel].current_count -= word_step;

    if (s[ma_sl].chan[channel].current_count == 0xFFFF) {
        /* Terminal count reached */
        s[ma_sl].status_reg |= (1 << channel);  /* TC flag in status */
        devlog_rec(DEVLOG_DMA, 0, (UINT16)(ma_sl * 4 + channel),
                   s[ma_sl].chan[channel].base_count);

        if (!chan_autoinit(&s[ma_sl].chan[channel])) {
            s[ma_sl].mask[channel] = TRUE;
        } else {
            /* Autoinit: reload from base registers */
            s[ma_sl].chan[channel].current_address = s[ma_sl].chan[channel].base_address;
            s[ma_sl].chan[channel].current_count   = s[ma_sl].chan[channel].base_count;
        }

        tc = FALSE;
        hlda = FALSE;
        s[ma_sl].dack[channel] = FALSE;

        if (!ma_sl) {
            /* Clear cascade DRQ/DACK */
            dma_set_drq(4, FALSE);
            s[1].dack[0] = FALSE;
        }
    }
    if (!ma_sl)
        cascade_drop_if_idle();              /* §cascade-drop — served short of TC */
}

/* ================================================================== */
/* I/O port read handler                                               */
/* ================================================================== */

static UINT8 dma_io_read_unlocked(UINT16 port)
{
    UINT8 retval;
    UINT8 channel;
    BOOLEAN ma_sl = (port >= 0xC0);

    switch (port) {
    /* ---- Current address registers ---- */
    case 0x00: case 0x02: case 0x04: case 0x06:
    case 0xC0: case 0xC4: case 0xC8: case 0xCC:
        channel = (port >> (1 + ma_sl)) & 0x03;
        if (!s[ma_sl].flip_flop) {
            s[ma_sl].flip_flop = TRUE;
            return (UINT8)(s[ma_sl].chan[channel].current_address & 0xFF);
        } else {
            s[ma_sl].flip_flop = FALSE;
            return (UINT8)(s[ma_sl].chan[channel].current_address >> 8);
        }

    /* ---- Current count registers ---- */
    case 0x01: case 0x03: case 0x05: case 0x07:
    case 0xC2: case 0xC6: case 0xCA: case 0xCE:
        channel = (port >> (1 + ma_sl)) & 0x03;
        if (!s[ma_sl].flip_flop) {
            s[ma_sl].flip_flop = TRUE;
            return (UINT8)(s[ma_sl].chan[channel].current_count & 0xFF);
        } else {
            s[ma_sl].flip_flop = FALSE;
            return (UINT8)(s[ma_sl].chan[channel].current_count >> 8);
        }

    /* ---- Status register ---- */
    case 0x08:
    case 0xD0:
        retval = s[ma_sl].status_reg;
        s[ma_sl].status_reg &= 0xF0;  /* Clear TC bits on read */
        return retval;

    /* ---- Temporary register (unused, always 0) ---- */
    case 0x0D:
    case 0xDA:
        return 0;

    /* ---- DMA-1 page registers ---- */
    case 0x81: case 0x82: case 0x83: case 0x87:
        channel = page_to_chan[port - 0x81];
        return s[0].chan[channel].page_reg;

    /* ---- DMA-2 page registers ---- */
    case 0x89: case 0x8A: case 0x8B: case 0x8F:
        channel = page_to_chan[port - 0x89];
        return s[1].chan[channel].page_reg;

    /* ---- Extra page registers (unused but R/W) ---- */
    case 0x80: case 0x84: case 0x85: case 0x86:
    case 0x88: case 0x8C: case 0x8D: case 0x8E:
        return dmaregs[2][port & 0x0F];

    /* ---- All mask bits (undocumented read) ---- */
    case 0x0F:
    case 0xDE:
        retval = (s[ma_sl].mask[0] ? 1 : 0) |
                 (s[ma_sl].mask[1] ? 2 : 0) |
                 (s[ma_sl].mask[2] ? 4 : 0) |
                 (s[ma_sl].mask[3] ? 8 : 0);
        return (UINT8)(0xF0 | retval);

    default:
        return 0xFF;
    }
}

/* ================================================================== */
/* I/O port write handler                                              */
/* ================================================================== */

/* §dma-pace — a device whose transfers we batch (the SB16 pulls per audio
 * tick) brings its channel up to «now» before the guest reads where the
 * channel is.  Called outside dma_mtx: the device takes its own lock and then
 * dma_set_drq, the same order as its worker. */
static void (*g_progress_hook)(UINT8 channel);
void dma_set_progress_hook(void (*fn)(UINT8 channel)) { g_progress_hook = fn; }

static UINT8 dma_io_read(UINT16 port)
{
    lock_t lk;
    if (g_progress_hook && (port <= 0x07 || (port >= 0xC0 && port <= 0xCE && !(port & 1))))
        g_progress_hook(port <= 0x07 ? (UINT8)(port >> 1) : (UINT8)(4u + ((port - 0xC0u) >> 2)));
    lock_acquire(&lk);
    UINT8 val = dma_io_read_unlocked(port);
    lock_release(&lk);
    return val;
}

static void dma_io_write_unlocked(UINT16 port, UINT8 val)
{
    UINT8 channel;
    BOOLEAN ma_sl = (port >= 0xC0);

    /* Record into the port readback shadow before decoding.  Pure state —
     * nothing reads blocks [0]/[1] back yet (see the dmaregs[] comment). */
    if (port <= 0x0F)
        dmaregs[0][port & 0x0F] = val;
    else if (port >= 0xC0)
        dmaregs[1][(port >> 1) & 0x0F] = val;
    else
        dmaregs[2][port & 0x0F] = val;

    switch (port) {
    /* ---- Base/current address registers ---- */
    case 0x00: case 0x02: case 0x04: case 0x06:
    case 0xC0: case 0xC4: case 0xC8: case 0xCC:
        channel = (port >> (1 + ma_sl)) & 0x03;
        if (!s[ma_sl].flip_flop) {
            s[ma_sl].chan[channel].base_address = val;
            s[ma_sl].chan[channel].current_address = val;
        } else {
            s[ma_sl].chan[channel].base_address |= ((UINT16)val << 8);
            s[ma_sl].chan[channel].current_address |= ((UINT16)val << 8);
        }
        s[ma_sl].flip_flop = !s[ma_sl].flip_flop;
        break;

    /* ---- Base/current count registers ---- */
    case 0x01: case 0x03: case 0x05: case 0x07:
    case 0xC2: case 0xC6: case 0xCA: case 0xCE:
        channel = (port >> (1 + ma_sl)) & 0x03;
        if (!s[ma_sl].flip_flop) {
            s[ma_sl].chan[channel].base_count = val;
            s[ma_sl].chan[channel].current_count = val;
        } else {
            s[ma_sl].chan[channel].base_count |= ((UINT16)val << 8);
            s[ma_sl].chan[channel].current_count |= ((UINT16)val << 8);
        }
        s[ma_sl].flip_flop = !s[ma_sl].flip_flop;
        break;

    /* ---- Command register ---- */
    case 0x08:
    case 0xD0:
        s[ma_sl].command_reg = val;
        s[ma_sl].ctrl_disabled = (val >> 2) & 0x01;
        control_hrq(ma_sl);
        break;

    /* ---- Request register ---- */
    case 0x09:
    case 0xD2:
        channel = val & 0x03;
        /* Track the software request separately from the hardware DREQ —
         * the two differ under the mask (see dma_chan_eligible()).  Status
         * bits 4-7 reflect "requesting service" from either source. */
        s[ma_sl].soft_req[channel] = (val & 0x04) ? TRUE : FALSE;
        if (val & 0x04)
            s[ma_sl].status_reg |= (1 << (channel + 4));
        else if (!s[ma_sl].drq[channel])
            s[ma_sl].status_reg &= ~(1 << (channel + 4));
        control_hrq(ma_sl);
        break;

    /* ---- Single mask register ---- */
    case 0x0A:
    case 0xD4:
        channel = val & 0x03;
        s[ma_sl].mask[channel] = (val & 0x04) ? TRUE : FALSE;
        control_hrq(ma_sl);
        break;

    /* ---- Mode register ---- */
    case 0x0B:
    case 0xD6:
        channel = val & 0x03;
        s[ma_sl].chan[channel].mode_reg = val;
        break;

    /* ---- Clear flip-flop ---- */
    case 0x0C:
    case 0xD8:
        s[ma_sl].flip_flop = FALSE;
        break;

    /* ---- Master clear ---- */
    case 0x0D:
    case 0xDA:
        reset_controller(ma_sl);
        break;

    /* ---- Clear all mask bits ---- */
    case 0x0E:
    case 0xDC:
        s[ma_sl].mask[0] = FALSE;
        s[ma_sl].mask[1] = FALSE;
        s[ma_sl].mask[2] = FALSE;
        s[ma_sl].mask[3] = FALSE;
        control_hrq(ma_sl);
        break;

    /* ---- Write all mask bits ---- */
    case 0x0F:
    case 0xDE:
        s[ma_sl].mask[0] = (val >> 0) & 0x01;
        s[ma_sl].mask[1] = (val >> 1) & 0x01;
        s[ma_sl].mask[2] = (val >> 2) & 0x01;
        s[ma_sl].mask[3] = (val >> 3) & 0x01;
        control_hrq(ma_sl);
        break;

    /* ---- DMA-1 page registers ---- */
    case 0x81: case 0x82: case 0x83: case 0x87:
        channel = page_to_chan[port - 0x81];
        s[0].chan[channel].page_reg = val;
        break;

    /* ---- DMA-2 page registers ---- */
    case 0x89: case 0x8A: case 0x8B: case 0x8F:
        channel = page_to_chan[port - 0x89];
        s[1].chan[channel].page_reg = val;
        break;

    /* ---- Extra page registers ---- */
    case 0x80:  /* Also: POST diagnostic port / I/O delay */
        debug_printf(DBG_CLS_DMA, "[POST] 0x%x\n", (UINT64)val);
        break;
    case 0x84: case 0x85: case 0x86:
    case 0x88: case 0x8C: case 0x8D: case 0x8E:
        break;

    default:
        break;
    }
}

static void dma_io_write(UINT16 port, UINT8 val)
{
    lock_t lk;
    lock_acquire(&lk);
    dma_io_write_unlocked(port, val);
    lock_release(&lk);
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

BOOLEAN dma_register_channel(UINT8 channel,
                             dma_callback_fn read_cb,
                             dma_callback_fn write_cb)
{
    if (channel > 7 || channel == 4)
        return FALSE;

    BOOLEAN ma_sl = (channel > 3);
    UINT8 ch = channel & 0x03;

    lock_t lk;
    lock_acquire(&lk);
    if (s[ma_sl].chan[ch].used) {
        lock_release(&lk);
        return FALSE;
    }
    handlers[ma_sl][ch].read_cb  = read_cb;
    handlers[ma_sl][ch].write_cb = write_cb;
    s[ma_sl].chan[ch].used = TRUE;
    lock_release(&lk);

    serial_print("[DMA-DEV] channel ");
    serial_print_dec(channel);
    serial_print(" registered (8-bit)\n");
    return TRUE;
}

BOOLEAN dma_register_channel16(UINT8 channel,
                               dma_callback_fn16 read_cb,
                               dma_callback_fn16 write_cb)
{
    if (channel < 5 || channel > 7)
        return FALSE;

    UINT8 ch = channel & 0x03;

    lock_t lk;
    lock_acquire(&lk);
    if (s[1].chan[ch].used) {
        lock_release(&lk);
        return FALSE;
    }
    handlers[1][ch].read_cb16  = read_cb;
    handlers[1][ch].write_cb16 = write_cb;
    s[1].chan[ch].used = TRUE;
    lock_release(&lk);

    serial_print("[DMA-DEV] channel ");
    serial_print_dec(channel);
    serial_print(" registered (16-bit)\n");
    return TRUE;
}

/* Detach whatever device is on `channel` (8- or 16-bit).  For devices whose
 * channel is guest-programmable (SB16 mixer 0x81) and so moves at run time. */
void dma_unregister_channel(UINT8 channel)
{
    if (channel > 7 || channel == 4)
        return;
    BOOLEAN ma_sl = (channel > 3);
    UINT8 ch = channel & 0x03;

    lock_t lk;
    lock_acquire(&lk);
    handlers[ma_sl][ch].read_cb    = NULL;
    handlers[ma_sl][ch].write_cb   = NULL;
    handlers[ma_sl][ch].read_cb16  = NULL;
    handlers[ma_sl][ch].write_cb16 = NULL;
    handlers[ma_sl][ch].read_want  = NULL;
    s[ma_sl].chan[ch].used = FALSE;
    lock_release(&lk);
}

void dma_set_drq(UINT8 channel, BOOLEAN val)
{
    if (channel > 7)
        return;

    lock_t lk;
    lock_acquire(&lk);

    BOOLEAN ma_sl = (channel > 3);
    UINT8 ch = channel & 0x03;

    s[ma_sl].drq[ch] = val;

    if (!val) {
        /* Dropping the hardware DREQ only clears "requesting service" if a
         * software request isn't also outstanding on this channel. */
        if (!s[ma_sl].soft_req[ch])
            s[ma_sl].status_reg &= ~(1 << (ch + 4));
        lock_release(&lk);
        return;
    }

    /* Validate mode (Bochs only supports single/demand/cascade) */
    UINT8 mt = chan_mode_type(&s[ma_sl].chan[ch]);
    if (mt != 0 /* demand */ && mt != 1 /* single */ && mt != 3 /* cascade */) {
        serial_print("[DMA-DEV] WARNING: set_DRQ ch ");
        serial_print_dec(channel);
        serial_print(" mode_type=");
        serial_print_dec(mt);
        serial_print(" not handled\n");
    }

    s[ma_sl].status_reg |= (1 << (ch + 4));
    control_hrq(ma_sl);

    lock_release(&lk);
}

BOOLEAN dma_get_tc(void)
{
    return tc;
}

/* ================================================================== */
/* Initialization                                                      */
/* ================================================================== */

/* Reset all per-channel state and both controllers.  Handler
 * callbacks (populated by fdc_dev_init / sb16_init / ...) are left
 * intact because those modules register once at boot; clearing them
 * on hard reset would leave DMA detached from real devices. */
static void dma_reset_state(void)
{
    for (UINT8 i = 0; i < 2; i++) {
        for (UINT8 j = 0; j < 4; j++) {
            s[i].drq[j]  = FALSE;
            s[i].dack[j] = FALSE;
            s[i].chan[j].mode_reg          = 0;
            s[i].chan[j].base_address       = 0;
            s[i].chan[j].current_address    = 0;
            s[i].chan[j].base_count         = 0;
            s[i].chan[j].current_count      = 0;
            s[i].chan[j].page_reg           = 0;
            s[i].chan[j].used               = FALSE;
        }
        reset_controller(i);
    }

    hlda = FALSE;
    tc = FALSE;

    for (UINT8 b = 0; b < 3; b++)
        for (UINT8 i = 0; i < 16; i++)
            dmaregs[b][i] = 0;

    /* Channel 4 = cascade (always in use) */
    s[1].chan[0].used = TRUE;
}

void dma_dev_init(void)
{
    dma_reset_state();

    for (UINT8 i = 0; i < 2; i++) {
        for (UINT8 j = 0; j < 4; j++) {
            handlers[i][j].read_cb    = NULL;
            handlers[i][j].write_cb   = NULL;
            handlers[i][j].read_cb16  = NULL;
            handlers[i][j].write_cb16 = NULL;
        }
    }

    /* 8237A DMA: byte-only access per datasheet.  Many sub-registers
     * are write-only (mode, single-mask, clear-flipflop, master-clear,
     * clear-mask) but we register read8 across the whole range anyway;
     * the handler itself returns 0xFF for write-only ports, matching
     * the bus-pull-up convention and avoiding per-port mask bookkeeping
     * here.  No 16/32-bit handlers — DMA registers are not dword-
     * addressable on real hardware. */
    for (UINT16 p = 0x00; p <= 0x0F; p++) {
        ioport_set_read8 (p, dma_io_read);
        ioport_set_write8(p, dma_io_write);
    }
    for (UINT16 p = 0x80; p <= 0x8F; p++) {
        ioport_set_read8 (p, dma_io_read);
        ioport_set_write8(p, dma_io_write);
    }
    for (UINT16 p = 0xC0; p <= 0xDF; p++) {
        ioport_set_read8 (p, dma_io_read);
        ioport_set_write8(p, dma_io_write);
    }

    snapshot_register(&dma_snap_ops);

    serial_print("[DMA-DEV] Virtual 8237A initialized (dual cascaded)\n");
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* Pure register-level state; no host timer or backing pointer to      */
/* re-resolve.  handlers[][] are registered by each device's init at   */
/* startup so they're already valid at load time without being saved.  */
/* dma_buf[] is a per-transfer scratch — no need to preserve.          */
/*                                                                     */
/* v2 is the layout shared with the 86Box oracle — see                 */
/* docs/oracle/INVESTIGATION-86box-dma-mapping.md for the field-by-field      */
/* derivation and docs/platform/DESIGN-86BOX-SNAPSHOT.md D1 for why the         */
/* exchange schema is ours.  Changes from v1:                          */
/*   - mode byte is stored raw instead of pre-decoded (bits 0-1 are    */
/*     part of the value and were being dropped)                       */
/*   - soft_req[] — the 4-bit Request register, now real state         */
/*   - page_high[] — 0x480-0x487 A24-A31 latch; 86Box has it, we do    */
/*     not implement it yet (PIIX3 never wires it up), so it round-    */
/*     trips as a slot and reads back 0 on our side                    */
/*   - adv_pend — 86Box's deferred count-decrement bitmask.  It has no */
/*     counterpart in our block-at-a-time transfer model; carried so   */
/*     an 86Box→86Box round trip is lossless.  ★A cross-load from us   */
/*     into 86Box writes 0 here, which cannot express "mid-byte" —     */
/*     a known limit of snapshotting during an active transfer.        */
/*   - dmaregs[][] replaces ext_page_reg[]: the port readback shadow,  */
/*     of which our extra page registers were always a subset          */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT16 base_address;
    UINT16 current_address;
    UINT16 base_count;
    UINT16 current_count;
    UINT8  page_reg;
    UINT8  page_high;            /* A24-A31 latch (0x480-0x487) — see above */
    UINT8  mode_reg;             /* raw 8237A mode byte */
    UINT8  used;                 /* BOOLEAN — host registry, ignored on load */
} dma_chan_snap_t;

typedef struct __attribute__((packed)) {
    UINT8           drq[4];        /* BOOLEAN — hardware DREQ */
    UINT8           dack[4];       /* BOOLEAN */
    UINT8           mask[4];       /* BOOLEAN */
    UINT8           soft_req[4];   /* BOOLEAN — Request register (port 0x09) */
    UINT8           flip_flop;     /* BOOLEAN */
    UINT8           status_reg;
    UINT8           command_reg;
    UINT8           ctrl_disabled; /* BOOLEAN */
    dma_chan_snap_t chan[4];
} dma_ctrl_snap_t;

typedef struct __attribute__((packed)) {
    dma_ctrl_snap_t ctrl[2];     /* [0]=DMA-1, [1]=DMA-2 */
    UINT8           hlda;        /* BOOLEAN */
    UINT8           tc;          /* BOOLEAN */
    UINT8           adv_pend;    /* 86Box deferred-decrement bitmask, 8 channels */
    UINT8           reserved;
    /* Port readback shadow, indexed as 86Box's dmaregs[3][16]:
     *   [0] ports 0x00-0x0F        index = port & 0x0F
     *   [1] ports 0xC0-0xDF        index = (port >> 1) & 0x0F
     *   [2] page block 0x80-0x8F   index = port & 0x0F           */
    UINT8           dmaregs[3][16];
} dma_snap_v2_t;

/* ★The 86Box side asserts the same three sizes (tools/86box/src/src/dma.c,
 * osa_dma_t).  If either side changes, both asserts must move together —
 * that is the whole point of the shared exchange layout. */
_Static_assert(sizeof(dma_chan_snap_t) == 12, "DMA channel record must be 12 bytes");
_Static_assert(sizeof(dma_ctrl_snap_t) == 68, "DMA controller record must be 68 bytes");
_Static_assert(sizeof(dma_snap_v2_t)   == 188, "DMA payload must be 188 bytes");

static UINT32 dma_snap_size_fn(void) { return (UINT32)sizeof(dma_snap_v2_t); }

static void dma_snap_save(void *buf)
{
    dma_snap_v2_t *out = (dma_snap_v2_t *)buf;
    for (UINT8 i = 0; i < 2; i++) {
        dma_ctrl_snap_t *c = &out->ctrl[i];
        for (UINT8 k = 0; k < 4; k++) {
            c->drq[k]      = s[i].drq[k]      ? 1 : 0;
            c->dack[k]     = s[i].dack[k]     ? 1 : 0;
            c->mask[k]     = s[i].mask[k]     ? 1 : 0;
            c->soft_req[k] = s[i].soft_req[k] ? 1 : 0;
        }
        c->flip_flop     = s[i].flip_flop     ? 1 : 0;
        c->status_reg    = s[i].status_reg;
        c->command_reg   = s[i].command_reg;
        c->ctrl_disabled = s[i].ctrl_disabled ? 1 : 0;
        for (UINT8 k = 0; k < 4; k++) {
            const dma_channel_t *src = &s[i].chan[k];
            dma_chan_snap_t *dst = &c->chan[k];
            dst->base_address      = src->base_address;
            dst->current_address   = src->current_address;
            dst->base_count        = src->base_count;
            dst->current_count     = src->current_count;
            dst->page_reg          = src->page_reg;
            dst->page_high         = 0;   /* not implemented — see header */
            dst->mode_reg          = src->mode_reg;
            dst->used              = src->used ? 1 : 0;
        }
    }
    out->hlda     = hlda ? 1 : 0;
    out->tc       = tc   ? 1 : 0;
    out->adv_pend = 0;    /* no counterpart in our transfer model */
    out->reserved = 0;
    for (UINT8 b = 0; b < 3; b++)
        for (UINT8 i = 0; i < 16; i++)
            out->dmaregs[b][i] = dmaregs[b][i];
}

static EFI_STATUS dma_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(dma_snap_v2_t)) return EFI_COMPROMISED_DATA;
    const dma_snap_v2_t *in = (const dma_snap_v2_t *)buf;

    for (UINT8 i = 0; i < 2; i++) {
        const dma_ctrl_snap_t *c = &in->ctrl[i];
        for (UINT8 k = 0; k < 4; k++) {
            s[i].drq[k]      = c->drq[k]      ? TRUE : FALSE;
            s[i].dack[k]     = c->dack[k]     ? TRUE : FALSE;
            s[i].mask[k]     = c->mask[k]     ? TRUE : FALSE;
            s[i].soft_req[k] = c->soft_req[k] ? TRUE : FALSE;
        }
        s[i].flip_flop     = c->flip_flop     ? TRUE : FALSE;
        s[i].status_reg    = c->status_reg;
        s[i].command_reg   = c->command_reg;
        s[i].ctrl_disabled = c->ctrl_disabled ? TRUE : FALSE;
        for (UINT8 k = 0; k < 4; k++) {
            const dma_chan_snap_t *src = &c->chan[k];
            dma_channel_t *dst = &s[i].chan[k];
            dst->base_address      = src->base_address;
            dst->current_address   = src->current_address;
            dst->base_count        = src->base_count;
            dst->current_count     = src->current_count;
            dst->page_reg          = src->page_reg;
            dst->mode_reg          = src->mode_reg;
            /* src->used is deliberately NOT restored: it records which host
             * device registered a callback on this channel, not guest state.
             * We load onto an already-booted machine (design D2), so the
             * live value is already correct and restoring would clobber it
             * with whatever the saving side happened to have registered. */
        }
    }
    hlda = in->hlda ? TRUE : FALSE;
    tc   = in->tc   ? TRUE : FALSE;
    /* in->page_high / in->adv_pend intentionally dropped — nothing on our
     * side consumes them (see header). */
    for (UINT8 b = 0; b < 3; b++)
        for (UINT8 i = 0; i < 16; i++)
            dmaregs[b][i] = in->dmaregs[b][i];
    return EFI_SUCCESS;
}

static snapshot_device_ops_t dma_snap_ops = {
    .name        = "dma",
    .magic       = 0x20414D44U,    /* 'DMA ' */
    .version     = 2,    /* 86Box exchange layout — see INVESTIGATION-86box-dma-mapping.md */
    .size        = dma_snap_size_fn,
    .fingerprint = NULL,
    .save        = dma_snap_save,
    .load        = dma_snap_load,
};

/* ★DEBUG_AUDIODBG 밖에 둔다 — 이건 순수 읽기 헬퍼이고, 「링이 어디서 어디까지인가」는
 * 진단 빌드에서만 물을 수 있는 것이 아니다.  기하를 못 물으면 추론하게 되고, 실제로
 * 그래서 «4096 B 링» 이라고 잘못 부른 적이 있다(§dma-geom).                        */

/* Guest-physical base + byte length of a channel's (base) transfer region —
 * used to dump the buffer the device is cycling.  channel 0-3 = DMA-1 (byte),
 * 4-7 = DMA-2 (word). */
void dma_channel_phys(UINT8 channel, UINT32 *out_phys, UINT32 *out_len)
{
    UINT8 ma_sl = channel > 3 ? 1 : 0;
    UINT8 ch    = channel & 3;
    const dma_channel_t *c = &s[ma_sl].chan[ch];
    if (out_phys) *out_phys = dma_phys_addr(ma_sl, c->base_address, c->page_reg);
    if (out_len)  *out_len  = ((UINT32)c->base_count + 1) << ma_sl;
}

#if DEBUG_AUDIODBG
/* Full 8237 state (both controllers, all channels) = the snapshot module's
 * dma_snap_v2_t layout. */
UINT32 dma_copy_state(void *dst, UINT32 cap)
{
    dma_snap_v2_t tmp;
    dma_snap_save(&tmp);
    UINT32 n = (UINT32)sizeof(tmp);
    if (n > cap) n = cap;
    for (UINT32 i = 0; i < n; i++) ((UINT8 *)dst)[i] = ((const UINT8 *)&tmp)[i];
    return n;
}
#endif /* DEBUG_AUDIODBG */
