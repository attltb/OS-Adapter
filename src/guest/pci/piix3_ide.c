/*
 * Intel 82371SB (PIIX3) PCI IDE Controller — Device 0:1.1
 *
 * ISA-compatibility mode only.  ATA command/control I/O ports are at
 * fixed ISA addresses handled by ata.c.  This module controls:
 *   - Channel decode enable via IDE timing registers (config 0x40-0x44)
 *   - Bus Master DMA I/O via PCI BAR4 (16 bytes)
 *
 * The guest writes the start bit and the BMDMA transfer runs inline on
 * the guest vCPU thread; completion raises IRQ 14/15.
 *
 * References:
 *   Intel 82371SB (PIIX3) datasheet, Section 4.2
 *   Bochs iodev/pci_ide.cc
 *   Intel Bus Master IDE Controller Specification (SFF-8038i)
 */

#include "tools/gtime.h"   /* g_turbo — DESIGN-PACER §10 */
#include "guest/pci/piix3_ide.h"
#include "config/setup_cfg.h"   /* §stor-ctl — setup_ide_channel_on */
#include "guest/machine.h"   /* machine_get — BMIBA decode width is a machine property */
#include "guest/pci/pci_emu.h"
#include "guest/ioport.h"
#include "guest/ata_spec.h"
#include "guest/disk/ata.h"
#include "guest/disk/disk_internal.h"
#include "guest/pic/pic.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include "tools/timer.h"
#include "guest/debug/jitrr.h"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t piix3_ide_snap_ops;

static pci_device_t *ide_dev;

/* ================================================================== */
/* Channel decode enable/disable                                       */
/*                                                                     */
/* IDE Timing Register (IDETIM):                                       */
/*   config 0x40-0x41: Primary IDE Timing                              */
/*   config 0x42-0x43: Secondary IDE Timing                            */
/*   Bit 15 (byte 0x41/0x43 bit 7): IDE Decode Enable                 */
/*                                                                     */
/* When decode is disabled, the ISA-fixed ATA ports for that channel   */
/* return 0xFF on reads and ignore writes — handled by ioport.c's      */
/* decode flag mechanism.                                               */
/* ================================================================== */

/* §stor-ctl — Machine ▶ Storage Controllers ▶ Onboard IDE: a channel the board has off keeps its IDETIM decode
 * enable clear (the BIOS disabled it, and an OS reading the bit — Windows' pciide — sees the channel off). */
static BOOLEAN channel_fitted(int ch)
{
    const setup_cfg_t *sc = setup_cfg_get();
    return !sc || setup_ide_channel_on(sc, ch);
}

static void update_channel_decode(void)
{
    if (!channel_fitted(0)) ide_dev->config[0x41] &= 0x7F;
    if (!channel_fitted(1)) ide_dev->config[0x43] &= 0x7F;
    BOOLEAN pri_en = (ide_dev->config[0x41] & 0x80) ? TRUE : FALSE;
    BOOLEAN sec_en = (ide_dev->config[0x43] & 0x80) ? TRUE : FALSE;

    /* Primary: command block 0x1F0-0x1F7, control 0x3F6 */
    ioport_set_decode_range(PORT_ATA1_CMD_BASE, 8, pri_en);
    ioport_set_decode(PORT_ATA1_CTRL_BASE, pri_en);

    /* Secondary: command block 0x170-0x177, control 0x376 */
    ioport_set_decode_range(PORT_ATA2_CMD_BASE, 8, sec_en);
    ioport_set_decode(PORT_ATA2_CTRL_BASE, sec_en);
}

/* ================================================================== */
/* BMDMA state (per channel)                                           */
/*                                                                     */
/* Register layout per channel (8 bytes):                              */
/*   +0x00  Command   (R/W)                                            */
/*   +0x01  reserved                                                   */
/*   +0x02  Status    (R/W-clear for bits 1,2; R/W for bits 5,6)      */
/*   +0x03  reserved                                                   */
/*   +0x04  PRD Table Address (32-bit, R/W, bits [1:0] = 0)           */
/*                                                                     */
/* Channel 0 (primary):   BAR4 + 0x00-0x07                            */
/* Channel 1 (secondary): BAR4 + 0x08-0x0F                            */
/* ================================================================== */

/* Command register bits */
#define BMDMA_CMD_SSBM   0x01   /* Start/Stop Bus Master */
#define BMDMA_CMD_RWCON   0x08   /* 0 = write (mem→disk), 1 = read (disk→mem) */

/* Status register bits */
#define BMDMA_STAT_ACTIVE 0x01   /* Bus Master Active (read-only) */
#define BMDMA_STAT_ERROR  0x02   /* Error (write-1-to-clear) */
#define BMDMA_STAT_IRQ    0x04   /* Interrupt (write-1-to-clear) */
#define BMDMA_STAT_DMA0   0x20   /* Drive 0 DMA Capable (R/W) */
#define BMDMA_STAT_DMA1   0x40   /* Drive 1 DMA Capable (R/W) */

typedef struct {
    volatile UINT8  command;
    volatile UINT8  status;
    UINT32          prd_addr;   /* PRD table base (guest physical) */
} bmdma_ch_t;

static bmdma_ch_t bmdma[2];

/* ================================================================== */
/* Async transfer descriptors (one per channel, read by AP)            */
/* ================================================================== */

typedef struct {
    UINT8       channel;
    emu_disk_t *disk;
    UINT64      lba;
    UINT16      sector_count;
    BOOLEAN     is_write;    /* write = guest mem → disk */
    UINT32      prd_addr;    /* guest physical address of PRD table */
} bmdma_xfer_t;

static bmdma_xfer_t xfer[2];
static UINT8 bm_buf_atapi[16384];   /* §atapi-dma staging (vCPU thread only) */

/* Sector buffer per channel — used by AP during transfer.
 * Separate buffers so both channels can run concurrently. */
static UINT8 xfer_buf[2][512] __attribute__((aligned(512)));

/* ================================================================== */
/* AP transfer function                                                */
/*                                                                     */
/* Walks the PRD table, reads/writes sectors between disk and guest    */
/* memory.  On completion, sets BMDMA status and raises IRQ.           */
/*                                                                     */
/* PRD entry format (8 bytes):                                         */
/*   [31:1] Physical Address (word-aligned)                            */
/*   [31:1] Byte Count (0 = 64K)                                      */
/*   [31]   EOT — End Of Table flag                                    */
/* ================================================================== */

/* ================================================================== */
/* Public: set BMDMA status IRQ bit                                    */
/* Called by ata.c when the controller raises an IRQ (PIO or DMA).     */
/* Matches Bochs DEV_ide_bmdma_set_irq.                                */
/* ================================================================== */
void piix3_ide_set_bmdma_irq(UINT8 channel)
{
    if (channel < 2)
        bmdma[channel].status |= BMDMA_STAT_IRQ;
}

/* ★§prd-bytes (2026-11-21) — PRD 표는 «바이트 흐름» 이다.  PRD 항목 하나의 길이는 512 의 배수가 아니어도 된다 (짝수면 된다) —
 *   실기 PIIX 와 86Box (`ide_sff_bus_master_dma` — 항목 경계를 바이트로 잇는다) 가 그렇다.  예전에는 항목마다 섹터 단위로 걸어서
 *   «512 의 배수가 아닌 항목» 에 섹터를 통째로 써 항목 끝을 넘어 남의 메모리를 덮고, 다음 항목부터 데이터가 밀렸다.
 *   Win98 ESDI_506 (DMA 켬) 은 버퍼를 물리 페이지 경계에서 잘라 `cnt=b60` · `cnt=4a0` 같은 항목을 만든다 → 첫 몇 초 안에
 *   삼중 폴트 (JIT) · 멈춤 (HV).  커서가 항목을 넘나들며 바이트로 옮긴다. */
typedef struct { UINT32 prd, addr, left; BOOLEAN eot; } prd_cur_t;
static void prd_cur_init(prd_cur_t *c, UINT32 prd) { c->prd = prd; c->addr = 0; c->left = 0; c->eot = FALSE; }
static BOOLEAN prd_cur_load(prd_cur_t *c)
{
    if (c->eot) return FALSE;                                 /* 표 끝 — 더 옮길 자리가 없다 */
    UINT32 a = mem_read32(c->prd), f = mem_read32(c->prd + 4);
    c->addr = a & ~1u;
    c->left = f & 0x0000FFFEu;
    if (c->left == 0) c->left = 0x10000u;                     /* 0 = 64 KB */
    c->eot  = (f & 0x80000000u) != 0;
    c->prd += 8;
    return TRUE;
}
/* n 바이트를 옮긴다 (to_guest: buf → 게스트 · 아니면 게스트 → buf, buf 가 NULL 이면 세기만).  반환 = 옮긴 바이트 (표가 모자라면 < n). */
static UINT32 prd_cur_copy(prd_cur_t *c, UINT8 *buf, UINT32 n, BOOLEAN to_guest)
{
    UINT32 done = 0;
    while (done < n) {
        if (c->left == 0 && !prd_cur_load(c)) break;
        UINT32 k = c->left < n - done ? c->left : n - done;
        if (buf) {
            if (to_guest) mem_write_block(c->addr, buf + done, k);     /* §dma-bulk */
            else          mem_read_block(c->addr, buf + done, k);
        }
        c->addr += k; c->left -= k; done += k;
    }
    return done;
}

static void bmdma_do_transfer(UINT8 ch)
{
    bmdma_xfer_t *x = &xfer[ch];
    bmdma_ch_t   *b = &bmdma[ch];
    UINT8        *buf = xfer_buf[ch];

    UINT64 disk_lba = x->lba;
    UINT16 sects_left = x->sector_count;
    BOOLEAN error = FALSE;
    prd_cur_t cur;
    prd_cur_init(&cur, x->prd_addr);

    /* 섹터 하나씩 — 게스트 쪽은 PRD 커서가 바이트로 잇는다 (§prd-bytes).  표가 섹터 중간에서 끝나면 거기서 멈춘다. */
    while (sects_left > 0 && (b->command & BMDMA_CMD_SSBM)) {
        if (x->is_write) {
            /* WRITE DMA: guest memory → sector buffer → disk */
            if (prd_cur_copy(&cur, buf, 512, FALSE) < 512) break;
            EFI_STATUS s = disk_write_sectors(x->disk, disk_lba, 1, buf);
            if (EFI_ERROR(s)) { error = TRUE; break; }
        } else {
            /* READ DMA: disk → sector buffer → guest memory */
            EFI_STATUS s = disk_read_sectors(x->disk, disk_lba, 1, buf);
            if (EFI_ERROR(s)) { error = TRUE; break; }
            UINT32 got = prd_cur_copy(&cur, buf, 512, TRUE);
            /* 게스트 쓰기(OUT)에 동기라 시각은 결정적이지만 내용은 디스크 이미지다 —
             * 기록/재생은 체크섬만 대조한다 (이미지가 기록 때와 다르면 DESYNC). */
            if (jrr_active_here()) jrr_blob(JRR_BLOB_BMDMA, buf, 512);
            if (got < 512) break;
        }
        disk_lba++;
        sects_left--;
    }

    /* ---- Completion ---- */
    /* Memory fence before updating visible state */
    __asm__ volatile ("mfence" ::: "memory");

    /* Update BMDMA status (must precede ata_dma_complete — the IRQ it
     * raises causes guest ISRs to read bmdma status, which must already
     * show IRQ + !ACTIVE). BMDMA_STAT_IRQ is set by ata_raise_irq via
     * piix3_ide_set_bmdma_irq. */
    b->command &= (UINT8)~BMDMA_CMD_SSBM;  /* clear active */
    b->status &= (UINT8)~BMDMA_STAT_ACTIVE;
    if (error)
        b->status |= BMDMA_STAT_ERROR;

    /* ata_dma_complete updates drive status and raises the IRQ (via
     * ata_raise_irq, which respects DEVCTL nIEN). */
    ata_dma_complete(ch, !error);
}

/* ================================================================== */
/* §disk-async — 버스마스터 DMA 의 호스트 I/O 를 vCPU 밖으로             */
/*                                                                     */
/* 시작: PRD 표가 덮는 섹터 수를 세고(쓰기면 게스트 메모리를 스테이징에  */
/* 모은다) 연속 LBA 를 한 요청으로 작업자에게 넘긴다.  그동안 BM 은      */
/* ACTIVE, 드라이브는 BSY.  완료는 게스트 시간으로 BM_POLL_US 마다 본다  */
/* — 끝났으면 (읽기는 PRD 대로 뿌리고) 위 동기 판과 같은 순서로 상태·IRQ. */
/* 기록·재생(jrr) 판은 동기 판 그대로: 완료 시각이 호스트 I/O 를 타면    */
/* 재생이 같은 자리에 IRQ 를 못 놓는다.                                  */
/* ================================================================== */
#define BM_POLL_US 20ull
#define BM_MAX_SECTS 256u
static UINT8         bm_buf[2][BM_MAX_SECTS * 512u] __attribute__((aligned(512)));
static disk_io_req_t bm_req[2];
static BOOLEAN       bm_on[2];
static int           bm_tmr[2] = { -1, -1 };

/* PRD 표를 동기 판과 같은 규칙으로 걷는다 — 바이트 흐름 (§prd-bytes).  `gather` 면 게스트 → buf, `scatter` 면 buf → 게스트,
 * 둘 다 아니면 세기만.  반환 = 표가 «온전히» 덮는 섹터 수 (동기 판도 표가 섹터 중간에서 끝나면 그 섹터 앞에서 멈춘다). */
static UINT16 bm_walk(UINT8 ch, BOOLEAN gather, BOOLEAN scatter)
{
    bmdma_xfer_t *x = &xfer[ch];
    prd_cur_t cur;
    prd_cur_init(&cur, x->prd_addr);
    UINT32 want = (UINT32)x->sector_count * 512u;
    UINT32 got  = prd_cur_copy(&cur, (gather || scatter) ? bm_buf[ch] : NULL, want, scatter);
    return (UINT16)(got / 512u);
}

static void bm_finish(UINT8 ch)
{
    bmdma_ch_t *b = &bmdma[ch];
    BOOLEAN error = EFI_ERROR(bm_req[ch].st);
    bm_on[ch] = FALSE;
    if (!error && !xfer[ch].is_write) bm_walk(ch, FALSE, TRUE);
    __asm__ volatile ("mfence" ::: "memory");
    b->command &= (UINT8)~BMDMA_CMD_SSBM;
    b->status &= (UINT8)~BMDMA_STAT_ACTIVE;
    if (error) b->status |= BMDMA_STAT_ERROR;
    ata_dma_complete(ch, !error);
}

static void bm_poll_fire(void *arg, UINT64 sched)
{
    (void)sched;
    UINT8 ch = (UINT8)(UINTN)arg;
    if (bm_tmr[ch] >= 0) { timer_unregister(bm_tmr[ch]); bm_tmr[ch] = -1; }
    if (!bm_on[ch]) return;
    if (!disk_io_done(&bm_req[ch])) {
        if (!g_turbo) {                                /* §turbo — G 를 세우고 기다린다 (ata.c 와 같다) */
            bm_tmr[ch] = timer_register_bsp(bm_poll_fire, arg, BM_POLL_US);
            if (bm_tmr[ch] >= 0) return;
        }
        disk_io_wait(&bm_req[ch]);                     /* 휠이 찼다 — 여기서 */
    }
    bm_finish(ch);
}

/* 걸린 전송을 끝까지 (스냅샷 저장 앞) — 완료 상태까지 낸다. */
void piix3_ide_settle(void)
{
    for (UINT8 ch = 0; ch < 2; ch++) {
        if (!bm_on[ch]) continue;
        if (bm_tmr[ch] >= 0) { timer_unregister(bm_tmr[ch]); bm_tmr[ch] = -1; }
        disk_io_wait(&bm_req[ch]);
        bm_finish(ch);
    }
}

static BOOLEAN bm_async_start(UINT8 ch)
{
    bmdma_xfer_t *x = &xfer[ch];
    if (x->sector_count == 0 || x->sector_count > BM_MAX_SECTS) return FALSE;
    UINT16 n = bm_walk(ch, x->is_write, FALSE);
    if (n == 0) return FALSE;
    bm_req[ch].disk = x->disk; bm_req[ch].lba = x->lba; bm_req[ch].count = n;
    bm_req[ch].buf = bm_buf[ch]; bm_req[ch].is_write = x->is_write;
    disk_io_submit(&bm_req[ch]);
    bm_on[ch] = TRUE;
    { static BOOLEAN noted;   /* 경로가 실제로 쓰였다는 한 줄 (최초 1회) */
      if (!noted) { noted = TRUE;
          serial_printf("[disk-async] BM DMA 비동기 첫 전송 ch%u %a lba=%lu n=%u\n", (UINT64)ch,
                        (UINT64)(UINTN)(x->is_write ? "쓰기" : "읽기"), x->lba, (UINT64)n); } }
    bm_tmr[ch] = timer_register_bsp(bm_poll_fire, (void *)(UINTN)ch, BM_POLL_US);
    if (bm_tmr[ch] < 0) { disk_io_wait(&bm_req[ch]); bm_finish(ch); }
    return TRUE;
}

/* §atapi-dma — move a DMA PACKET's data (ata.c ata_atapi_dma_*) through the PRD table.  86Box sff_bus_master_dma
 * ends: data shorter than the table → ACTIVE stays (the guest stops the engine) · exactly the table → ACTIVE off ·
 * table shorter than the data → ERROR.  The drive raises INTRQ itself with the last word (status phase). */
static void bmdma_atapi_transfer(UINT8 ch)
{
    bmdma_ch_t *b = &bmdma[ch];
    UINT8      *buf = bm_buf_atapi;
    prd_cur_t cap, cur;
    prd_cur_init(&cap, b->prd_addr);
    UINT32 room = prd_cur_copy(&cap, NULL, 16u << 20, TRUE);        /* the table's whole length (16 MB bound) */
    prd_cur_init(&cur, b->prd_addr);
    b->status |= BMDMA_STAT_ACTIVE;
    for (UINT32 want = ata_atapi_dma_pending(ch) ? ata_atapi_dma_out_len(ch, room) : 0; want && room; ) {   /* data-out */
        UINT32 k = want < sizeof bm_buf_atapi ? want : (UINT32)sizeof bm_buf_atapi;
        if (k > room) k = room;
        prd_cur_copy(&cur, buf, k, FALSE);
        want -= k; room -= k;
        ata_atapi_dma_write(ch, buf, k);
        if (!want) {
            if (!room || ata_atapi_dma_error(ch)) b->status &= (UINT8)~BMDMA_STAT_ACTIVE;
            return;
        }
    }
    while (ata_atapi_dma_pending(ch) && room > 0) {
        UINT32 k = room < sizeof bm_buf_atapi ? room : (UINT32)sizeof bm_buf_atapi;
        UINT32 n = ata_atapi_dma_read(ch, buf, k);
        if (n == 0) break;
        prd_cur_copy(&cur, buf, n, TRUE);
        if (jrr_active_here()) jrr_blob(JRR_BLOB_BMDMA, buf, n);
        room -= n;
    }
    { static BOOLEAN noted;   /* 경로가 실제로 쓰였다는 한 줄 (최초 1회) */
      if (!noted) { noted = TRUE; serial_printf("[atapi-dma] 첫 전송 ch%u (표 남음 %u B)\n", (UINT64)ch, (UINT64)room); } }
    __asm__ volatile ("mfence" ::: "memory");
    if (ata_atapi_dma_pending(ch))       b->status |= BMDMA_STAT_ERROR;          /* data left, table ended */
    else if (room == 0 || ata_atapi_dma_error(ch)) b->status &= (UINT8)~BMDMA_STAT_ACTIVE;
}
void piix3_ide_atapi_kick(UINT8 channel)
{
    if (channel < 2 && (bmdma[channel].command & BMDMA_CMD_SSBM) && ata_atapi_dma_pending(channel))
        bmdma_atapi_transfer(channel);
}

static void bmdma_xfer_ch0(void) { bmdma_do_transfer(0); }
static void bmdma_xfer_ch1(void) { bmdma_do_transfer(1); }

/* ================================================================== */
/* BMDMA start                                                         */
/* ================================================================== */

static void bmdma_start(UINT8 ch)
{
    bmdma_ch_t *b = &bmdma[ch];

    if (ata_atapi_dma_pending(ch)) { bmdma_atapi_transfer(ch); return; }   /* §atapi-dma */
    /* Get ATA DMA request */
    ata_dma_request_t req;
    if (!ata_dma_get_request(ch, &req)) {
        if (ata_atapi_dma_armed(ch)) return;   /* §atapi-dma — the drive is still reading; ready_to_send_atapi kicks */
        serial_print("[PIIX3-IDE] BMDMA start ch=");
        serial_print_dec(ch);
        serial_print(" — no ATA DMA pending\n");
        return;
    }

    /* Fill transfer descriptor */
    bmdma_xfer_t *x = &xfer[ch];
    x->channel      = ch;
    x->disk         = req.disk;
    x->lba          = req.lba;
    x->sector_count = req.sector_count;
    x->is_write     = req.is_write;
    x->prd_addr     = b->prd_addr;

    /* Mark active */
    b->status |= BMDMA_STAT_ACTIVE;

    /* Memory fence before dispatching to AP */
    __asm__ volatile ("mfence" ::: "memory");

    /* Run the DMA transfer inline on the guest vCPU thread.  (Bare metal
     * could offload this to an AP via ap_run(); the Linux/KVM pivot has a
     * single guest vCPU, so it executes synchronously here.) */
    if (bm_on[ch]) piix3_ide_settle();                      /* §disk-async — 앞 전송이 (멈춘 채) 남아 있었다 */
    if (!jrr_active_here() && bm_async_start(ch)) return;   /* §disk-async */
    void (*func)(void) = (ch == 0) ? bmdma_xfer_ch0 : bmdma_xfer_ch1;
    func();
}

/* ================================================================== */
/* BMDMA I/O handlers (BAR4, 16 bytes)                                 */
/* ================================================================== */

static UINT8 bmdma_read(UINT16 port)
{
    UINT32 bar4 = pci_cfg_read32(ide_dev->config, PCI_BAR4);
    UINT16 base = (UINT16)(bar4 & 0xFFFC);
    UINT8 offset = (UINT8)(port - base);
    UINT8 ch = offset >> 3;
    UINT8 reg = offset & 0x07;

    if (ch > 1) return 0xFF;

    switch (reg) {
    case 0x00: return bmdma[ch].command;
    case 0x02: return bmdma[ch].status;
    case 0x04: return (UINT8)(bmdma[ch].prd_addr);
    case 0x05: return (UINT8)(bmdma[ch].prd_addr >> 8);
    case 0x06: return (UINT8)(bmdma[ch].prd_addr >> 16);
    case 0x07: return (UINT8)(bmdma[ch].prd_addr >> 24);
    default:   return 0x00;
    }
}

static void bmdma_write(UINT16 port, UINT8 val)
{
    UINT32 bar4 = pci_cfg_read32(ide_dev->config, PCI_BAR4);
    UINT16 base = (UINT16)(bar4 & 0xFFFC);
    UINT8 offset = (UINT8)(port - base);
    UINT8 ch = offset >> 3;
    UINT8 reg = offset & 0x07;

    debug_printf(DBG_CLS_DMA, "bmdma write port=%x ch=%d reg=%x val=%x\n",
                 (UINT64)port, (UINT64)ch, (UINT64)reg, (UINT64)val);

    if (ch > 1) return;

    switch (reg) {
    case 0x00: /* Command */
        bmdma[ch].command = (val & (BMDMA_CMD_SSBM | BMDMA_CMD_RWCON));
        /* Start? */
        if ((val & BMDMA_CMD_SSBM) &&
            !(bmdma[ch].status & BMDMA_STAT_ACTIVE)) {
            bmdma_start(ch);
        }
        /* Stop? */
        if (!(val & BMDMA_CMD_SSBM)) {
            bmdma[ch].status &= (UINT8)~BMDMA_STAT_ACTIVE;
        }
        break;

    case 0x02: /* Status — write-1-to-clear for bits 1,2; R/W for bits 5,6 */
        bmdma[ch].status = (UINT8)(
            (val & 0x60)                                  /* bits 5,6: written */
          | (bmdma[ch].status & BMDMA_STAT_ACTIVE)        /* bit 0: preserved */
          | (bmdma[ch].status & (~val & 0x06))            /* bits 1,2: w1c */
        );
        break;

    case 0x04: /* PRD Table Address bytes */
    case 0x05:
    case 0x06:
    case 0x07: {
        UINT8 shift = (reg - 4) * 8;
        UINT32 mask = ~(0xFFU << shift);
        bmdma[ch].prd_addr = (bmdma[ch].prd_addr & mask)
                            | ((UINT32)val << shift);
        bmdma[ch].prd_addr &= 0xFFFFFFFC;  /* bits [1:0] = 0 */
        break;
    }

    default:
        break;
    }
}

/* Wide-access wrappers — sequence byte-level bmdma_read/write so
 * OSes that program the PRD pointer via outl (or status via outw)
 * hit the same state paths without relying on dispatch-layer
 * decomposition. */
static UINT16 bmdma_read16(UINT16 port)
{
    return (UINT16)bmdma_read(port)
         | ((UINT16)bmdma_read((UINT16)(port + 1)) << 8);
}

static void bmdma_write16(UINT16 port, UINT16 val)
{
    bmdma_write(port,              (UINT8)val);
    bmdma_write((UINT16)(port + 1),(UINT8)(val >> 8));
}

static UINT32 bmdma_read32(UINT16 port)
{
    return (UINT32)bmdma_read16(port)
         | ((UINT32)bmdma_read16((UINT16)(port + 2)) << 16);
}

static void bmdma_write32(UINT16 port, UINT32 val)
{
    bmdma_write16(port,              (UINT16)val);
    bmdma_write16((UINT16)(port + 2),(UINT16)(val >> 16));
}

/* ================================================================== */
/* Config write callback                                               */
/* ================================================================== */

static void piix3_ide_config_write(pci_device_t *dev, UINT8 reg,
                                   UINT8 old_val, UINT8 new_val)
{
    (void)dev;
    (void)old_val;
    (void)new_val;

    /* Timing registers: IDE Decode Enable bits */
    if (reg == 0x41 || reg == 0x43)
        update_channel_decode();
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

static void ide_init_at(UINT8 devno, UINT8 func, UINT16 devid);
void piix3_ide_init(void) { ide_init_at(1, 1, 0x7010); }
/* P2 (DESIGN-P4-CLASS §7) — the ICH2 IDE function 00:1F.1 (82801BA 2443h-family 244Bh): the PIIX register
 * set plus SDMA_CNT 48h · SDMA_TIM 4Ah · IDE_CONFIG 54h (Ultra DMA/100 · cable reporting) as storage. */
void ich2_ide_init(void)
{
    ide_init_at(0x1F, 1, 0x244B);
    if (!ide_dev) return;
    ide_dev->config[PCI_REVISION_ID] = 0x05;
    pci_set_writable(ide_dev, 0x48, 0x0F);
    pci_set_writable_range(ide_dev, 0x4A, 2, 0x33);
    pci_set_writable_range(ide_dev, 0x54, 2, 0xFF);
}
static void ide_init_at(UINT8 devno, UINT8 func, UINT16 devid)
{
    pci_device_t *d = pci_add_device(0, devno, func);
    if (!d) return;
    ide_dev = d;

    UINT8 *c = d->config;

    /* ---- Identity ---- */
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);       /* Intel */
    pci_cfg_write16(c, PCI_DEVICE_ID, devid);        /* 82371SB PIIX3 IDE 7010h · ICH2 244Bh */
    c[PCI_REVISION_ID] = 0x00;
    c[PCI_CLASS_PROG]  = 0x80;                        /* Bus master capable, compatibility */
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0101);     /* IDE controller */
    c[PCI_HEADER_TYPE] = 0x00;

    /* ---- Command / Status ---- */
    /* ★MEM (bit 1) is hardwired SET on a PIIX3 IDE function — the reference
     * forces it on every write (intel_piix.c: `fregs[0x04] = (val & 5); if
     * (type <= 3) fregs[0x04] |= 0x02;`), so it can never read back clear.
     * Ours reset without it and left it unwritable, so the register read 0x05
     * where the oracle read 0x07. */
    /* I/O + bus master on top of it are the MACHINE's answer, not the part's —
     * see machine.h ide_enabled_at_por.  The silicon resets PCICMD to 0 (plus
     * the hardwired MEM bit) and waits for firmware; our own firmware never
     * writes the enables, and DOS UltraDMA drivers read bit 2 back, so the
     * product machine boots the function already enabled.
     * status=0x0280 (fast b2b + DEVSEL medium). */
    UINT16 cmd_por = PCI_CMD_MEMORY;
    if (machine_get()->ide_enabled_at_por)
        cmd_por |= PCI_CMD_IO | PCI_CMD_BUS_MASTER;
    pci_cfg_write16(c, PCI_COMMAND, cmd_por);
    pci_cfg_write16(c, PCI_STATUS, 0x0280);

    /* ---- BARs ---- */
    /* BARs 0-3: compatibility mode — ALL ZEROS.
     *
     * PIIX3 datasheet §8.1: in IDE compatibility mode (Progif bits
     * [3:0] = 0), the primary/secondary command + control registers
     * are decoded as fixed legacy ISA ports (0x1F0-0x1F7 / 0x3F6 /
     * 0x170-0x177 / 0x376), NOT via PCI BARs.  BAR0-3 read as zero
     * and reject writes.  Bochs iodev/pci_ide.cc follows this.
     *
     * Writing a nonzero legacy address here (e.g. 0x1F1) causes
     * SeaBIOS pci_bios_get_bar to observe bit 0 = 1, classify the
     * BAR as I/O, probe its size with a writel of ~0 masked by our
     * writable mask (= 0 → no change), read back 0x1F1 unchanged,
     * and compute size = ~(0x1F0)+1 ≈ 4 GB per BAR — exhausting the
     * PCI I/O region and panicking with "out of I/O address space".
     * With zeros here SeaBIOS sees bit 0 = 0 and size = 0, skipping
     * the BAR entirely. */
    pci_cfg_write32(c, PCI_BAR0, 0x00000000);
    pci_cfg_write32(c, PCI_BAR1, 0x00000000);
    pci_cfg_write32(c, PCI_BAR2, 0x00000000);
    pci_cfg_write32(c, PCI_BAR3, 0x00000000);
    /* BAR4: BMDMA base — initially unassigned, BIOS programs during POST.
     * Bit 0 = 1 (I/O space indicator). */
    pci_cfg_write32(c, PCI_BAR4, 0x00000001);

    /* ---- Interrupt ---- */
    /* IDE uses legacy IRQ 14/15 directly, NOT PCI INTA#-INTD# routing.  With
     * INTERRUPT_PIN = 0 the line register describes nothing, and the part
     * hardwires it: the reference only lets 0x3C through on PIIX4 (intel_piix.c
     * `case 0x3c: if (dev->type == 5) fregs[0x3c] = val;`).  Ours took the
     * BIOS's 0xFF and read it back, so the axis diverged on a byte that no
     * interrupt on this machine is routed by (measured 2026-08-12). */
    c[PCI_INTERRUPT_LINE] = 0x00;
    c[PCI_INTERRUPT_PIN]  = PCI_PIN_NONE;

    /* ---- IDE Timing Registers ---- */
    /* IDETIM resets to 0 on the part — bit 15 of each (0x41/0x43 bit 7) is the
     * per-channel decode enable that firmware turns on.  Whether we boot with
     * them already set is the machine's answer (machine.h ide_enabled_at_por),
     * because SeaBIOS never writes them. */
    UINT8 idetim_hi = machine_get()->ide_enabled_at_por ? 0x80 : 0x00;
    c[0x40] = 0x00;
    c[0x41] = channel_fitted(0) ? idetim_hi : 0;  /* Primary: IDE Decode Enable (§stor-ctl — off: never) */
    c[0x42] = 0x00;
    c[0x43] = channel_fitted(1) ? idetim_hi : 0;  /* Secondary: IDE Decode Enable */
    c[0x44] = 0x00;  /* Slave IDE Timing (SIDETIM) */

    /* ---- Writable masks ---- */
    /* Command: only IO Space (bit 0) and Bus Master (bit 2) — Bochs masks 0x05 */
    pci_set_writable(d, PCI_COMMAND, 0x05);
    /* Latency timer — R/W upper nibble on this function (reference:
     * fregs[0x0d] = val & 0xf0).  It was not writable, so the BIOS's 0x20 read
     * back 0 while the oracle reported 0x20. */
    pci_set_writable(d, 0x0D, 0xF0);
    /* Interrupt line: read-only 0 on this function — see the POR block above. */
    /* BARs 0-3 (0x10-0x1F): NOT writable — compatibility mode, fixed addresses. */
    /* BAR4 (0x20-0x23): 16-byte I/O BAR.
     *
     * Per PCI 2.3 §6.2.5.1, BIOS sizes a BAR by writing 0xFFFFFFFF
     * and reading back: bits belonging to the size mask read as 0
     * (low log2(size) bits) and the rest read as 1.  For a 16-byte
     * I/O BAR the expected readback is 0xFFFFFFF1 (low 4 bits fixed
     * by size + indicator, upper 28 bits all 1s).
     *
     * Even though the I/O address space is only 16 bits wide, the
     * BAR register itself is 32 bits and the upper half must return
     * 1s during size probe — otherwise SeaBIOS computes size =
     * ~(readback & mask)+1 ≈ 4 GB and panics with "PCI: out of I/O
     * address space".  So bytes 0x22/0x23 are also writable. */
    pci_set_writable(d, 0x20, 0xF0);
    pci_set_writable(d, 0x21, 0xFF);
    /* ★Which of the two answers we give is a MACHINE property — see
     * machine.h ide_bmiba_decodes_16bit.  The period part reserves the upper
     * half (oracle: 0xFFF1); SeaBIOS needs all-ones there or it sizes the BAR
     * at ~4 GB and panics, which is what the paragraph above records. */
    {
        UINT8 hi = machine_get()->ide_bmiba_decodes_16bit ? 0x00 : 0xFF;
        pci_set_writable(d, 0x22, hi);
        pci_set_writable(d, 0x23, hi);
    }
    /* IDE Timing (0x40-0x44) */
    pci_set_writable_range(d, 0x40, 5, 0xFF);

    /* ---- Config write callback ---- */
    d->write_cb = piix3_ide_config_write;

    /* ---- BMDMA state init ---- */
    for (int i = 0; i < 2; i++) {
        bmdma[i].command  = 0;
        bmdma[i].status   = 0;
        bmdma[i].prd_addr = 0;
    }

    /* ---- BMDMA I/O BAR (BAR4, 16 bytes) ----
     *
     * PIIX3 BMDMA register map (per channel, 8 bytes):
     *   +0  Bus Master Command    (byte rw)
     *   +2  Bus Master Status     (byte rw, w1c on some bits)
     *   +4  PRD Table Address     (dword rw)
     * Primary channel at offsets 0x00-0x07, secondary at 0x08-0x0F.
     *
     * Byte access is always valid (OSes sometimes do byte writes to
     * PRD address).  Add word + dword wrappers that sequence byte
     * accesses internally so outw/outl on the PRD register work
     * without silent decomposition at the dispatch layer. */
    pci_register_io_bar(d, 4, 16);
    pci_bar_set_read8 (d, 4, bmdma_read);
    pci_bar_set_write8(d, 4, bmdma_write);
    pci_bar_set_read16 (d, 4, bmdma_read16);
    pci_bar_set_write16(d, 4, bmdma_write16);
    pci_bar_set_read32 (d, 4, bmdma_read32);
    pci_bar_set_write32(d, 4, bmdma_write32);

    snapshot_register(&piix3_ide_snap_ops);
}

/* ================================================================== */
/* Snapshot support — saves the BMDMA register state for both         */
/* channels.  Async transfer descriptors (xfer[]) and per-channel     */
/* sector scratch buffers (xfer_buf[]) are mid-transfer state owned   */
/* by an AP; assume the snapshot is taken between transfers and skip. */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT8  command;
    UINT8  status;
    UINT8  reserved[2];
    UINT32 prd_addr;
} piix3_ide_chan_snap_t;

typedef struct __attribute__((packed)) {
    piix3_ide_chan_snap_t bmdma[2];
} piix3_ide_snap_v1_t;

static UINT32 piix3_ide_snap_size_fn(void)
{
    return (UINT32)sizeof(piix3_ide_snap_v1_t);
}

static void piix3_ide_snap_save(void *buf)
{
    piix3_ide_snap_v1_t *s = (piix3_ide_snap_v1_t *)buf;
    piix3_ide_settle();   /* §disk-async — 걸린 전송은 저장 «전» 에 끝낸다 */
    for (UINT8 ch = 0; ch < 2; ch++) {
        s->bmdma[ch].command  = bmdma[ch].command;
        s->bmdma[ch].status   = bmdma[ch].status;
        s->bmdma[ch].prd_addr = bmdma[ch].prd_addr;
        s->bmdma[ch].reserved[0] = s->bmdma[ch].reserved[1] = 0;
    }
}

static EFI_STATUS piix3_ide_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(piix3_ide_snap_v1_t)) return EFI_COMPROMISED_DATA;
    const piix3_ide_snap_v1_t *s = (const piix3_ide_snap_v1_t *)buf;
    for (UINT8 ch = 0; ch < 2; ch++) {
        bmdma[ch].command  = s->bmdma[ch].command;
        bmdma[ch].status   = s->bmdma[ch].status;
        bmdma[ch].prd_addr = s->bmdma[ch].prd_addr;
    }
    return EFI_SUCCESS;
}

static snapshot_device_ops_t piix3_ide_snap_ops = {
    .name        = "piix3_ide",
    .magic       = 0x45444958U,    /* 'XIDE' */
    .version     = 1,
    .size        = piix3_ide_snap_size_fn,
    .fingerprint = NULL,
    .save        = piix3_ide_snap_save,
    .load        = piix3_ide_snap_load,
};
