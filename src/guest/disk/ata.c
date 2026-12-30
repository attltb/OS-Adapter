#include "tools/gtime.h"   /* g_turbo — DESIGN-PACER §10 */
#include "config/setup_cfg.h"
#include <stdlib.h>   /* getenv — ATA_READ_VERIFY */
#include "guest/disk/ata.h"
#include "guest/ioport.h"
#include "guest/disk/disk_internal.h"
#include "host/disk_optical.h"  /* §cd-tray — did the real tray open? */
#include "guest/disk/mmc.h"     /* §mmc-shared — TOC · GET CONFIGURATION · DVD structure */
#include "guest/disk/cd_pass.h" /* §cd-pass — the guest's own packets to the real drive */
#include <unistd.h>
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "guest/pic_spec.h"
#include "guest/pci/piix3_ide.h"
#include "guest/pci/piix3.h"      /* piix3_ide_irq — secondary channel line */
#include "guest/command.h"
#include "guest/sound/cdda.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include "tools/timer.h"     /* one-shot command-completion timer (see ata_arm_completion) */
#include "guest/disk/atapi_selftest.h"  /* ata_chs_selftest — no-op when DEBUG_MODE == 0 */

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t ata_snap_ops;

/* ================================================================== */
/* Virtual ATA Controller — 2 channels × 2 drives                    */
/*                                                                     */
/* Supports ATA (hard disk) and ATAPI (CD-ROM) devices.               */
/*                                                                     */
/* ATA commands: READ/WRITE SECTORS (0x20/0x30), IDENTIFY (0xEC),     */
/* RECALIBRATE (0x10), INIT DEV PARAMS (0x91), SET MULTIPLE (0xC6),   */
/* READ/WRITE MULTIPLE (0xC4/0xC5), CACHE FLUSH (0xE7),              */
/* SET FEATURES (0xEF).                                                */
/*                                                                     */
/* ATAPI commands: PACKET (0xA0), IDENTIFY PACKET DEVICE (0xA1).      */
/* ATAPI packet commands: TEST UNIT READY, REQUEST SENSE, INQUIRY,    */
/* START STOP UNIT, PREVENT/ALLOW, READ CAPACITY, READ(10/12),        */
/* READ TOC, MODE SENSE, SEEK, READ SUB-CHANNEL, MECHANISM STATUS,    */
/* READ CD.                                                            */
/*                                                                     */
/* Data transfer uses a shared buffer.  For ATA, 512-byte sectors.    */
/* For ATAPI, up to 2048-byte blocks from the CD backend.             */
/* String I/O (REP INSW/OUTSW) is handled in bulk by vm.c.           */
/* ================================================================== */

#define ATA_NUM_CHANNELS  2
#define ATA_DRIVES_PER_CH 2
#define SECTOR_WORDS      256   /* 512 bytes / 2 */

/* ================================================================== */
/* Shared sector buffer (large enough for one CD sector = 2048 bytes) */
/* ================================================================== */

/* 2352 covers raw audio frames (READ CD with transfer_req=0xF8); 2048
 * data sectors fit in the same buffer so we don't carry two. */
#define ATAPI_BUF_SIZE  2352
static UINT8  atapi_buf[ATAPI_BUF_SIZE] __attribute__((aligned(512)));
/* §cd-subq — the subchannel that follows the frame in a READ CD block.  Kept
 * apart from atapi_buf, whose size is pinned by the snapshot exchange format;
 * a snapshot taken inside it is rebuilt from the medium on load. */
static UINT8  atapi_sub[96];

/* ★§disk-async — ATAPI 읽기(READ(10)/(12)/READ CD)의 CD 백엔드 I/O 도 작업자가 한다.  명령 때 첫 덩어리를 넘기고
 *   (드라이브는 BSY — «ATAPI 준비» 완료 타이머가 끝을 본다), 받은 뒤 다음 덩어리를 다른 칸으로 미리 읽는다.  데이터
 *   포트는 받아 둔 섹터를 `atapi_buf` 로 옮겨 쓴다 (스냅샷이 보는 버퍼는 그대로).  미리 읽기가 안 맞으면 동기로 읽는다. */
#define ATAPI_STAGE_SECTS 32u

/* Multi-sector PIO batching: guest's READ SECTORS / WRITE SECTORS with    *
 * sector_count=N translates to a single backend call per batch instead of *
 * N per-sector calls.  Each backend call has a fixed round-trip cost, so  *
 * per-sector calls would dominate CHKDSK / file operations.               *
 * BATCH_SECTORS picked at 64 = 32 KB (good middle ground vs ~120-sector   *
 * READ MULTIPLE workloads).  IDENTIFY (256 words / 1 sector) uses only    *
 * the first sector slot.                                                  */
#define BATCH_SECTORS     64
/* ★§disk-async — 버퍼 둘.  `sector_buf` 는 «지금 데이터 포트가 보는» 쪽이고, 다른 쪽은 다음 묶음의 미리 읽기
 *   (READ) 또는 앞 묶음의 호스트 쓰기(WRITE)가 쓰는 중일 수 있다.  호스트 I/O 는 작업자 스레드가 한다 — vCPU 는
 *   명령 시작에서 BSY 를 세우고 끝나기를 «게스트 시간으로» 기다리며(완료 타이머 폴링), 그동안 게스트는 계속 돈다. */
/* 쓰기는 PIO 버퍼를 안 붙잡는다 — 묶음을 스테이징 칸에 복사해 넘긴다.  칸이 다 차야(게스트가 호스트보다 오래 빨리
 *   쓴다) 기다린다.  호스트 쓰기는 32 KB 에 수 ms (0.5~5.9 ms) 걸릴 때가 있다. */
#define PIO_WR_SLOTS 16u
static UINT16 pio_wr_buf[PIO_WR_SLOTS][BATCH_SECTORS * SECTOR_WORDS] __attribute__((aligned(512)));
static disk_io_req_t pio_wr[PIO_WR_SLOTS];
static BOOLEAN pio_wr_on[PIO_WR_SLOTS];
static UINT8   pio_wr_next;
#define ATA_POLL_US 50ull                 /* 첫 묶음이 아직이면 이만큼 뒤 다시 본다 (BSY 유지) */

/* ================================================================== */
/* Per-drive state                                                     */
/* ================================================================== */

typedef struct {
    emu_disk_t *disk;           /* NULL = no drive present */
    UINT8  status;
    UINT8  error;
    UINT8  nsect;
    UINT8  lbal;
    UINT8  lbam;
    UINT8  lbah;
    UINT8  last_cmd;
    UINT8  features;            /* Features register (written to REG_ERROR port) */

    /* PIO transfer tracking */
    UINT16 pio_sects_left;      /* sectors remaining in transfer */
    UINT16 pio_words_left;      /* words remaining in current sector */
    UINT64 pio_lba;             /* next LBA to read/write */

    /* INITIALIZE DEVICE PARAMETERS (0x91) */
    UINT8  cur_heads;           /* current logical heads (for IDENTIFY words 54-56) */
    UINT8  cur_spt;             /* current logical sectors/track */

    /* SET MULTIPLE MODE (0xC6) */
    UINT8  multi_count;         /* sectors per block (0 = not set) */

    /* READ/WRITE MULTIPLE multi-block IRQ tracking.
     * Spec: IRQ fires once per multi-block, not per sector.  At cmd
     * issue (initial DRQ) IRQ raises; thereafter, IRQ raises only at
     * the boundary where one full block has been transferred AND more
     * blocks remain.  pio_block_sects_left tracks sectors remaining
     * inside the current block.  When 0 != READ_MULTIPLE/WRITE_MULTIPLE
     * (single-sector R/W) signals "use legacy per-sector IRQ". */
    UINT8  pio_block_sects_left;

    /* DMA transfer (READ_DMA/WRITE_DMA) — consumed by BMDMA */
    BOOLEAN dma_pending;
    UINT64  dma_lba;
    UINT16  dma_count;          /* sector count */
    BOOLEAN dma_is_write;

    /* ATAPI state */
    UINT8   atapi_cmd;                          /* Current ATAPI command byte */
    UINT8   atapi_pkt[ATAPI_PACKET_SIZE];       /* Received ATAPI packet */
    UINTN   atapi_pkt_pos;                      /* Bytes written to packet so far */
    UINTN   atapi_buf_pos;                      /* Read position in atapi_buf */
    UINTN   atapi_buf_len;                      /* Valid bytes in atapi_buf */
    UINT32  atapi_total_remaining;              /* Total bytes remaining in transfer */
    UINT32  atapi_drq_bytes;                    /* Bytes per DRQ block */
    UINTN   atapi_drq_pos;                      /* Bytes read in current DRQ block */
    UINT32  atapi_remaining_blocks;             /* CD blocks remaining (for READ) */
    UINT32  atapi_next_lba;                     /* Next LBA to read from CD */
    BOOLEAN atapi_packet_dma;                   /* DMA mode for packet transfer */

    /* ATAPI sense data (persists across commands) */
    UINT8   sense_key;
    UINT8   asc;                                /* Additional Sense Code */
    UINT8   ascq;                               /* Additional Sense Code Qualifier */

    /* ATAPI media state */
    BOOLEAN cd_locked;

    /* §cd-ua — the disc-change state of 86Box scsi_cdrom, field for field.
     * cd_transition = CD_STATUS_TRANSITION: a disc replaced another and the
     * guest must first see the drive empty.  cd_ua = dev->unit_attention:
     * 0 none · 1 pending, the next command that cannot pass it fails with
     * UNIT ATTENTION · 2 that failure was reported, the next command other
     * than REQUEST SENSE drops it.  cd_present = cd_status != CD_STATUS_EMPTY
     * as of the last attach (atapi_insert). */
    BOOLEAN cd_transition;
    UINT64  cd_empty_until;                     /* §cd-swap-time — 0 = the guest has not seen the drive empty yet */
    BOOLEAN cd_out_unseen;                      /* §cd-swap-time — the disc was taken out and the guest has not looked since */
    UINT64  cd_out_until;                       /* … it has looked: the drive is to be empty until then */
    UINT8   cd_ua;
    BOOLEAN cd_present;

    /* §media-pull — the disc left the drive while a read on it was in flight
     * (ata_cd_media_pulled).  The read fails NOT READY / MEDIUM NOT PRESENT at
     * its next step, as a real drive aborts it when the tray opens. */
    BOOLEAN cd_media_pulled;

    /* §mode-pages — the drive's current ("saved", 86Box ms_pages_saved) mode
     * pages, what MODE SENSE PC=0/3 reports and MODE SELECT changes.  Set to
     * the defaults at power-on only: a live disc swap does not touch them, as
     * on 86Box where they belong to the drive, not the medium. */
    UINT8   ms_saved[0x40][0x40];

    /* MODE SELECT parameter list coming in through the data port (PIO data
     * out).  atapi_out_total = 0 means no data-out phase is open. */
    BOOLEAN atapi_pass;           /* §cd-pass — the data phase is the real drive's: the bytes are in its packet buffer */
    UINT32  atapi_out_total;
    UINT32  atapi_out_pos;
} ata_drive_state_t;

/* Helper: is this drive an ATAPI (CD-ROM) device? */
static inline BOOLEAN is_cdrom(ata_drive_state_t *drv)
{
    return drv->disk && disk_drive_is_cdrom(drv->disk);
}

/* ================================================================== */
/* Per-channel state                                                   */
/* ================================================================== */

typedef struct {
    UINT16 cmd_base;
    UINT16 ctrl_base;
    UINT8  device_reg;
    UINT8  devctl;
    ata_drive_state_t drive[ATA_DRIVES_PER_CH];
} ata_channel_t;

static ata_channel_t channels[ATA_NUM_CHANNELS];

/* ★PIO / ATAPI staging, ONE SET PER CHANNEL.  A real controller's two channels each have their own
 * and run at the same time, and Win98 does run them at once (a C: write on ch0 while an E: read on
 * ch1 still waits on its first batch) — one shared set would hand one drive the other's buffer.
 * `P` is the channel the device is serving right now: every entry point selects it —
 * channel_from_port() (all port handlers, REP INS/OUTS included), the completion timer
 * (ata_complete_now), snapshot save/load, init.  All of them run on the vCPU thread (timers are
 * timer_register_bsp; the snapshot is taken quiesced), so a plain pointer is enough.
 * atapi_buf stays one buffer — the snapshot carries one; two CD drives on two channels would
 * still share it. */
typedef struct {
    UINT16 pio_bufs[2][BATCH_SECTORS * SECTOR_WORDS] __attribute__((aligned(512)));
    UINT8   pio_cur;
    UINT16 *sector_buf;                  /* = pio_bufs[pio_cur] */
    disk_io_req_t pio_rd[2];
    BOOLEAN pio_rd_on[2];
    BOOLEAN pio_first;                   /* 지금 버퍼의 읽기가 명령의 첫 묶음 — 완료 타이머가 끝을 기다린다 */
    void   *pio_first_drv;
    UINTN   buf_pos;                     /* current word position in sector_buf    */
    UINT8   batch_cur_sect;              /* sector index within batch (0..batch_n) */
    UINT8   batch_n;                     /* READ: sectors prefetched; WRITE: 0     */
    UINT64  batch_lba;                   /* LBA of sector_buf[0] for WRITE flush   */
    ata_drive_state_t *pio_owner;        /* the drive whose transfer the staging belongs to */
    UINT8   atapi_stage[2][ATAPI_STAGE_SECTS * ATAPI_BUF_SIZE] __attribute__((aligned(512)));
    disk_io_req_t atapi_rd[2];
    BOOLEAN atapi_rd_on[2];
    UINT8   atapi_cur;                   /* 데이터 포트가 꺼내 쓰는 칸 */
    UINT32  atapi_cur_pos;               /* 그 칸에서 다음 섹터 (atapi_rd[atapi_cur].count 까지) */
    BOOLEAN atapi_cur_ok;                /* 그 칸에 받은 섹터가 있다 */
    BOOLEAN atapi_first;                 /* 첫 덩어리를 기다리는 중 — 완료 타이머가 본다 */
} pio_ctx_t;
static pio_ctx_t  g_pio[ATA_NUM_CHANNELS];
static pio_ctx_t *P = &g_pio[0];
static inline void pio_sel(UINT8 ch)
{
    P = &g_pio[ch < ATA_NUM_CHANNELS ? ch : 0];
    if (!P->sector_buf) P->sector_buf = P->pio_bufs[P->pio_cur];
}

/* Retire a pending command completion (see the completion-timer block below).
 * Forward-declared because the reset/init paths above it are its callers. */
static void ata_cancel_completion(UINT8 idx);

/* ================================================================== */
/* IRQ emission                                                        */
/*                                                                     */
/* Mirrors Bochs bx_hard_drive_c::raise_interrupt (iodev/harddrv.cc): */
/*   - DEVCTL nIEN (bit 1) suppresses the IRQ                         */
/*   - BMDMA status IRQ bit is propagated regardless                  */
/*   - PIC line 14 for primary, 15 for secondary                      */
/* ================================================================== */

static inline ata_drive_state_t *cur_drive(ata_channel_t *ch);

/* Negate INTRQ for this channel.
 *
 * ATA/ATAPI: the device negates INTRQ when the host reads the Status register,
 * and when the host writes the Command register.  Reading the ALTERNATE Status
 * register (3F6/376) must NOT negate it — that is the entire reason the
 * alternate register exists, so ata_ctrl_read deliberately does not call this.
 *
 * Both references do it:
 *     Bochs  harddrv.cc:1085  `if (port == 0x07) DEV_pic_lower_irq(...)`
 *            harddrv.cc:1979  "Writes to the command register clear the IRQ"
 *     86Box  hdc_ide.c:2216   `case 0x7: ide_irq(ide, 0, 0);`
 *            hdc_ide.c:1791   the same, in the command-register write
 *
 * It matters once completions take real time: a latch left from the previous
 * command would fire against a drive that is BSY on a NEW one.  Win95's CD
 * driver masks IRQ15 before draining PIO data, so the end-of-transfer IRQ sits
 * in IRR; when it unmasks at the next command a stale latch would make its ISR
 * read Status = D0 / reason 1 instead of 58/2 and give up on the CD. */
static void ata_lower_irq(ata_channel_t *ch)
{
    UINT8 idx = (UINT8)(ch - channels);
    int irq = piix3_ide_irq(idx);
    if (irq >= 0) gsi_revoke((UINT8)irq);
}

/* Lifetime activity counters (diagnostic) — see pic_debug_raise_counts.  A
 * census dump needs to distinguish "the guest stopped asking the CD for data"
 * from "the CD stopped answering", which per-channel command/IRQ/masked-IRQ
 * totals answer directly. */
static UINT32 ata_n_pkt, ata_n_read, ata_n_irq[2], ata_n_irq_masked[2];
static UINT8  ata_last_pkt;

void ata_debug_snap(UINT32 out[8])
{
    out[0] = ata_n_pkt;        out[1] = ata_n_read;
    out[2] = ata_n_irq[0];     out[3] = ata_n_irq[1];
    out[4] = ata_n_irq_masked[0]; out[5] = ata_n_irq_masked[1];
    out[6] = ata_last_pkt;     out[7] = 0;
}

static void ata_raise_irq(ata_channel_t *ch)
{
    UINT8 idx = (UINT8)(ch - channels);
    ata_drive_state_t *drv = cur_drive(ch);
    if (ch->devctl & ATA_DEVCTL_NIEN) {
        ata_n_irq_masked[idx & 1]++;
        debug_printf(DBG_CLS_DISK,
            "ata_irq ch=%d MASKED last_cmd=%x status=%x\n",
            (UINT64)idx, (UINT64)drv->last_cmd, (UINT64)drv->status);
        return;
    }
    debug_printf(DBG_CLS_DISK,
        "ata_irq ch=%d RAISE last_cmd=%x status=%x devctl=%x\n",
        (UINT64)idx, (UINT64)drv->last_cmd,
        (UINT64)drv->status, (UINT64)ch->devctl);
    ata_n_irq[idx & 1]++;
    piix3_ide_set_bmdma_irq(idx);
    int irq = piix3_ide_irq(idx);          /* secondary follows PIIX3 MBIRQ0 */
    if (irq >= 0) gsi_spark((UINT8)irq);
    /* vcpu_run's pre-VMRUN try_irq_dispatch picks up the raised IRR on
     * next entry — no in-line dispatch needed here (and not safe from
     * AP-dispatched callbacks anyway). */
}

/* ================================================================== */
/* Helpers                                                            */
/* ================================================================== */

static inline UINT8 selected_drive(ata_channel_t *ch)
{
    return (ch->device_reg >> 4) & 1;
}

static inline ata_drive_state_t *cur_drive(ata_channel_t *ch)
{
    return &ch->drive[selected_drive(ch)];
}

static inline ata_channel_t *channel_from_port(UINT16 port)
{
    UINT8 c = ((port >= ATA_SECONDARY_BASE && port < ATA_SECONDARY_BASE + 8) ||
               port == ATA_SECONDARY_CTRL) ? 1 : 0;
    pio_sel(c);                          /* every port handler serves this channel's staging */
    return &channels[c];
}

/* Effective CHS geometry: the INITIALIZE DEVICE PARAMETERS (0x91) values once
 * the guest has set them, else the backend's, with the classic fallback.
 *
 * ★Factored out because get_lba() and ata_tf_advance() are the FORWARD and
 * INVERSE of one mapping — if they ever computed the geometry differently the
 * registers would decode to a different sector than the one we advanced to,
 * and nothing would report it.  One helper makes that drift impossible. */
static void chs_geometry(const ata_drive_state_t *drv, UINT8 *spt, UINT8 *heads)
{
    UINT8 s = drv->cur_spt   ? drv->cur_spt   : disk_drive_spt(drv->disk);
    UINT8 h = drv->cur_heads ? drv->cur_heads : (UINT8)disk_drive_heads(drv->disk);
    if (s == 0) s = 63;
    if (h == 0) h = 16;
    *spt = s;
    *heads = h;
}

/* Extract LBA from registers. Handles both CHS and LBA modes. */
static UINT64 get_lba(ata_channel_t *ch, ata_drive_state_t *drv)
{
    if (ch->device_reg & 0x40) {
        /* LBA mode: device_reg bits 0-3 = LBA[24:27] */
        return (UINT64)drv->lbal
             | ((UINT64)drv->lbam << 8)
             | ((UINT64)drv->lbah << 16)
             | ((UINT64)(ch->device_reg & 0x0F) << 24);
    } else {
        /* CHS mode: cylinder = lbah:lbam, head = device_reg[0:3],
         * sector = lbal (1-based) */
        UINT16 cyl  = ((UINT16)drv->lbah << 8) | drv->lbam;
        UINT8  head = ch->device_reg & 0x0F;
        UINT8  sect = drv->lbal;  /* 1-based */
        UINT8  spt, heads;
        chs_geometry(drv, &spt, &heads);
        return ((UINT64)cyl * heads + head) * spt + (sect - 1);
    }
}

/* Step the command block registers to the next sector of a multi-sector PIO
 * transfer, so that at command completion they name the LAST sector actually
 * transferred (ATA-4 6.2, the same clause that governs Sector Count).
 *
 * Mirrors 86Box ide_next_sector() (hdc_ide.c:793) exactly, including the
 * split by addressing mode:
 *
 *   CHS — the task file IS the position ledger, so it must step here.
 *   LBA — 86Box leaves sector/cylinder/head parked at the command's start
 *         address and carries progress in its separate lba_addr ledger; ours
 *         is pio_lba.  Stepping the registers here would make us the odd axis
 *         out and break the cross-load correspondence established in §3.1.
 *
 * Called only when a further sector remains, which is what leaves the
 * registers on the last transferred sector rather than one past it. */
static void ata_tf_advance(ata_channel_t *ch, ata_drive_state_t *drv)
{
    if (ch->device_reg & 0x40)
        return;                        /* LBA: pio_lba is the ledger */

    UINT8 spt, heads;
    chs_geometry(drv, &spt, &heads);

    UINT8 sect = (UINT8)(drv->lbal + 1);
    UINT8 head = (UINT8)(ch->device_reg & 0x0F);

    /* Sector numbers are 1-based, so the track wraps at spt + 1.  The == 0
     * arm catches the byte wrapping first, which is reachable when spt is
     * 255 (then spt + 1 is 0 too) — 86Box tests both for the same reason. */
    if (sect == 0 || sect == (UINT8)(spt + 1)) {
        sect = 1;
        head++;
        if (head == heads) {
            head = 0;
            UINT16 cyl = (UINT16)((((UINT16)drv->lbah << 8) | drv->lbam) + 1);
            drv->lbam = (UINT8)(cyl & 0xFF);
            drv->lbah = (UINT8)(cyl >> 8);
        }
    }

    drv->lbal = sect;
    /* Head lives in the low nibble of the per-channel Device/Head register;
     * bits 4-7 (drive select, LBA, obsolete ones) must survive untouched. */
    ch->device_reg = (UINT8)((ch->device_reg & 0xF0) | (head & 0x0F));
}

/* One sector of a multi-sector PIO transfer just finished moving across the
 * data register — retire it from the Sector Count register.
 *
 * ATA-4 6.2: the Sector Count register holds the number of sectors NOT yet
 * transferred (0 on successful completion, the unfinished remainder on error),
 * so a guest's error-recovery path can tell where a transfer stopped.  We used
 * to leave it at the command's original count for the whole transfer, which
 * both violated that and gave the field a different MEANING from the 86Box
 * axis, whose `tf->secount` is the remaining count (hdc_ide.c:2057 read,
 * :2568/:2651 write).  See INVESTIGATION-86box-ata-mapping.md §3.1.
 *
 * ★No special case for a 256-sector transfer: 256 is encoded as 0 in this
 * register, so decrementing the byte 0 -> 255 already yields the right
 * encoding for "255 remaining".  86Box relies on the same wrap.
 *
 * Gated on the command because this register is not a sector count for every
 * transfer that drains through the data port: IDENTIFY / IDENTIFY PACKET move
 * 512 bytes without consuming sectors, and on the ATAPI path `nsect` carries
 * the interrupt-reason bits (C/D, I/O) instead.  86Box gates the same way.
 *
 * The DMA path is deliberately untouched — 86Box does not retire secount there
 * either (no decrement site in its DMA completion), so our axes already agree;
 * changing it would make us diverge from the oracle for no measured reason. */
static void ata_sect_count_retire(ata_drive_state_t *drv)
{
    switch (drv->last_cmd) {
    case ATA_CMD_READ_PIO:
    case ATA_CMD_READ_EXT:
    case ATA_CMD_READ_MULTIPLE:
    case ATA_CMD_WRITE_PIO:
    case ATA_CMD_WRITE_EXT:
    case ATA_CMD_WRITE_MULTIPLE:
        drv->nsect--;
        break;
    default:
        break;
    }
}

/* Invalidate the PIO batch state.  Called at command setup so the next  *
 * load_next_sector / flush_sector starts fresh instead of reusing stale  *
 * data from a previous transfer.                                          */
/* 버퍼 하나를 다시 쓰기 전에 — 그 버퍼에 걸린 미리 읽기가 끝나야 한다. */
static void pio_buf_quiesce(UINT8 b)
{
    if (P->pio_rd_on[b]) { disk_io_wait(&P->pio_rd[b]); P->pio_rd_on[b] = FALSE; }
}
static void pio_set_cur(UINT8 b) { P->pio_cur = b; P->sector_buf = P->pio_bufs[b]; }
static void pio_submit_read(UINT8 b, ata_drive_state_t *drv, UINT64 lba, UINT16 n)
{
    pio_buf_quiesce(b);
    P->pio_rd[b].disk = drv->disk; P->pio_rd[b].lba = lba; P->pio_rd[b].count = n;
    P->pio_rd[b].buf = P->pio_bufs[b]; P->pio_rd[b].is_write = FALSE;
    disk_io_submit(&P->pio_rd[b]);
    P->pio_rd_on[b] = TRUE;
}
/* ATA_READ_VERIFY=1 — a PIO batch the guest is about to read is re-read synchronously from the
 * backing disk and compared.  A mismatch names the drive, the LBA and the path that filled the
 * buffer (first batch / prefetch / synchronous).  Debug only: every batch costs one more host read. */
static void pio_verify(const ata_drive_state_t *drv, UINT64 lba, UINT16 n, const char *path)
{
    static int on = -1;
    static UINT16 ref[BATCH_SECTORS * SECTOR_WORDS] __attribute__((aligned(512)));
    static UINT32 bad;   /* mismatches */
    if (on < 0) { const char *e = getenv("ATA_READ_VERIFY"); on = (e && *e && *e != '0'); }
    static UINT32 checked;
    if (!on || n == 0 || n > BATCH_SECTORS) return;
    if (EFI_ERROR(disk_read_sectors(drv->disk, lba, n, ref))) return;
    static UINT32 per[ATA_NUM_CHANNELS * ATA_DRIVES_PER_CH];
    UINTN di = 0;                        /* the drives live inside the channel structs — find, don't subtract */
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
        for (UINT8 k = 0; k < ATA_DRIVES_PER_CH; k++)
            if (&channels[c].drive[k] == drv) di = (UINTN)c * ATA_DRIVES_PER_CH + k;
    per[di]++;
    if ((checked++ & 255u) == 0)       /* proof the check runs — silence alone says nothing */
        serial_printf("[ata-verify] %u batches checked (ch0/0 %u · ch0/1 %u · ch1/0 %u · ch1/1 %u), %u mismatched\n",
                      (UINT64)checked, (UINT64)per[0], (UINT64)per[1], (UINT64)per[2], (UINT64)per[3], (UINT64)bad);
    for (UINT16 i = 0; i < n; i++)
        if (__builtin_memcmp(ref + (UINTN)i * SECTOR_WORDS, P->sector_buf + (UINTN)i * SECTOR_WORDS, 512)) {
            if (bad++ < 64)
                serial_printf("[ata-verify] ★MISMATCH ch%u/%u lba=%lu (+%u of %u) path=%a\n",
                              (UINT64)(di / ATA_DRIVES_PER_CH), (UINT64)(di % ATA_DRIVES_PER_CH),
                              lba + i, (UINT64)i, (UINT64)n, path);
            return;
        }
}

/* 방금 실은 묶음(lba0 부터 n 섹터) 뒤가 남았으면 다른 버퍼로 미리 읽는다.  `left` = 이 묶음을 포함해 남은 섹터. */
static void pio_prefetch_next(ata_drive_state_t *drv, UINT64 lba0, UINT16 n, UINT32 left)
{
    if (left <= n) return;
    UINT32 rem = left - n;
    pio_submit_read((UINT8)(P->pio_cur ^ 1u), drv, lba0 + n, (UINT16)(rem > BATCH_SECTORS ? BATCH_SECTORS : rem));
}

/* pio_take() records which drive holds its channel's staging (pio_ctx_t) and says so — one line
 * each — when a drive takes it while the other drive ON THE SAME CHANNEL still has a transfer open
 * (BSY/DRQ, sectors left, or its first batch still with the worker).  A hit means the guest started
 * a command on a busy channel or we kept a stale owner.  Always on: a check on a command start is
 * not a hot path. */
static void pio_drv_slot(const ata_drive_state_t *d, UINT8 *ch, UINT8 *dv)
{
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
        for (UINT8 k = 0; k < ATA_DRIVES_PER_CH; k++)
            if (&channels[c].drive[k] == d) { *ch = c; *dv = k; return; }
    *ch = *dv = 0xFF;
}
static void pio_take(ata_drive_state_t *drv, const char *what)
{
    ata_drive_state_t *o = P->pio_owner;
    if (o && o != drv && o->disk &&
        ((o->status & (ATA_STAT_BSY | ATA_STAT_DRQ)) || o->pio_sects_left ||
         (P->pio_first && P->pio_first_drv == o))) {
        static UINT32 n;
        UINT8 oc, od, mc, md;
        pio_drv_slot(o, &oc, &od); pio_drv_slot(drv, &mc, &md);
        if (n++ < 32)
            serial_printf("[ata] ★cross-drive PIO take: ch%u/%u %a while ch%u/%u open (st=%x sects_left=%u first=%u)\n",
                          (UINT64)mc, (UINT64)md, what, (UINT64)oc, (UINT64)od, (UINT64)o->status,
                          (UINT64)o->pio_sects_left, (UINT64)(P->pio_first && P->pio_first_drv == o));
    }
    P->pio_owner = drv;
}

static void invalidate_pio_batch(void)
{
    /* §disk-async — 버릴 «읽기» 만 끝낸다 (작업자가 그 버퍼에 쓰는 중이면 안 된다).  쓰기는 스테이징 칸으로 나가
     *   PIO 버퍼를 안 붙잡고, 순서는 FIFO 가 지킨다. */
    for (UINT8 b = 0; b < 2u; b++)
        if (P->pio_rd_on[b]) { disk_io_wait(&P->pio_rd[b]); P->pio_rd_on[b] = FALSE; }
    P->pio_first = FALSE;
    P->batch_n = 0;
    P->batch_cur_sect = 0;
    P->buf_pos = 0;
}

/* Load next sector for a read transfer.  Returns data either from an     *
 * already-prefetched batch (no backend call) or by fetching a new batch  *
 * of up to BATCH_SECTORS sectors in a single disk_read_sectors call.     *
 * pio_sects_left at call time = sectors still wanted including this one. */
static BOOLEAN load_next_sector(ata_drive_state_t *drv)
{
    if (P->batch_cur_sect + 1 < P->batch_n) {
        /* Sector already in batch — advance position only */
        P->batch_cur_sect++;
        P->buf_pos = (UINTN)P->batch_cur_sect * SECTOR_WORDS;
    } else {
        /* Batch exhausted (or never filled) — fetch new batch */
        UINT16 want = drv->pio_sects_left;
        if (want > BATCH_SECTORS) want = BATCH_SECTORS;
        if (want == 0) want = 1;
        EFI_STATUS s;
        UINT8 o = (UINT8)(P->pio_cur ^ 1u);
        if (P->pio_rd_on[o] && P->pio_rd[o].lba == drv->pio_lba && P->pio_rd[o].count == want) {
            /* §disk-async — 미리 읽어 둔 묶음.  보통 이미 끝났다; 아니면 여기서 기다린다 (블록 중간이라 BSY 를 못 세운다) */
            disk_io_wait(&P->pio_rd[o]);
            P->pio_rd_on[o] = FALSE;
            s = P->pio_rd[o].st;
            pio_set_cur(o);
            if (!EFI_ERROR(s)) pio_verify(drv, drv->pio_lba, want, "prefetch");
        } else {
            pio_buf_quiesce(P->pio_cur);
            s = disk_read_sectors(drv->disk, drv->pio_lba, want, P->sector_buf);
            if (!EFI_ERROR(s)) pio_verify(drv, drv->pio_lba, want, "sync");
        }
        if (EFI_ERROR(s)) {
            drv->status = ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_ERR;
            drv->error  = 0x40;  /* UNC (uncorrectable) */
            return FALSE;
        }
        P->batch_lba = drv->pio_lba;
        P->batch_n = (UINT8)want;
        P->batch_cur_sect = 0;
        P->buf_pos = 0;
        pio_prefetch_next(drv, P->batch_lba, want, drv->pio_sects_left);
    }
    drv->pio_lba++;
    return TRUE;
}

/* §disk-async — 읽기 명령의 첫 묶음을 작업자에게 넘긴다.  드라이브는 BSY; 완료 타이머(`ATA_PEND_PIO_READ`)가
 *   `pio_first_finish` 로 끝을 확인한다.  `pio_sects_left` = 이 묶음을 포함한 수 (부른 쪽이 그 뒤에 하나 뺀다). */
static void pio_start_read(ata_drive_state_t *drv)
{
    pio_take(drv, "read");
    invalidate_pio_batch();
    UINT16 want = drv->pio_sects_left;
    if (want > BATCH_SECTORS) want = BATCH_SECTORS;
    if (want == 0) want = 1;
    pio_submit_read(P->pio_cur, drv, drv->pio_lba, want);
    P->pio_first = TRUE;
    P->pio_first_drv = drv;
}
/* 첫 묶음이 끝났으면 데이터 레지스터를 세운다.  아직이면 FALSE (BSY 유지 — 부른 쪽이 다시 본다).
 * 오류면 상태를 ERR 로 두고 TRUE (IRQ 는 부른 쪽이). */
static BOOLEAN pio_first_finish(BOOLEAN *err)
{
    *err = FALSE;
    if (!P->pio_first) return TRUE;
    if (!disk_io_done(&P->pio_rd[P->pio_cur])) return FALSE;
    ata_drive_state_t *drv = (ata_drive_state_t *)P->pio_first_drv;
    P->pio_first = FALSE;
    P->pio_rd_on[P->pio_cur] = FALSE;
    if (EFI_ERROR(P->pio_rd[P->pio_cur].st)) {
        drv->status = ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_ERR;
        drv->error  = 0x40;  /* UNC (uncorrectable) */
        drv->pio_words_left = 0;
        drv->pio_sects_left = 0;
        *err = TRUE;
        return TRUE;
    }
    UINT16 want = (UINT16)P->pio_rd[P->pio_cur].count;
    pio_verify(drv, drv->pio_lba, want, "first");
    P->batch_lba = drv->pio_lba;
    P->batch_n = (UINT8)want;
    P->batch_cur_sect = 0;
    P->buf_pos = 0;
    pio_prefetch_next(drv, P->batch_lba, want, (UINT32)drv->pio_sects_left + 1u);   /* 시작에서 하나 뺐다 */
    drv->pio_lba++;
    return TRUE;
}

/* Flush one filled sector for a write transfer.  Accumulates up to       *
 * BATCH_SECTORS in the buffer, then issues a single multi-sector backend *
 * write.  Always flushes when no more sectors expected (end of command). */
static BOOLEAN flush_sector(ata_drive_state_t *drv)
{
    P->batch_cur_sect++;  /* one more sector filled into batch */

    BOOLEAN flush_now = (P->batch_cur_sect >= BATCH_SECTORS) ||
                        (drv->pio_sects_left == 0);

    if (flush_now) {
        /* §disk-async — 스테이징 칸에 복사해 작업자에게 넘긴다 (드라이브 쓰기 캐시처럼 완료는 바로).  호스트 쓰기
         *   오류는 게스트에게 못 알린다 — 작업자가 로그에 남긴다. */
        UINT8 k = pio_wr_next;
        pio_wr_next = (UINT8)((k + 1u) % PIO_WR_SLOTS);
        if (pio_wr_on[k]) { disk_io_wait(&pio_wr[k]); pio_wr_on[k] = FALSE; }   /* 칸이 다 찼다 */
        __builtin_memcpy(pio_wr_buf[k], P->sector_buf, (UINTN)P->batch_cur_sect * SECTOR_WORDS * 2u);
        pio_wr[k].disk = drv->disk; pio_wr[k].lba = P->batch_lba; pio_wr[k].count = P->batch_cur_sect;
        pio_wr[k].buf = pio_wr_buf[k]; pio_wr[k].is_write = TRUE;
        disk_io_submit(&pio_wr[k]);
        pio_wr_on[k] = TRUE;
    }
    drv->pio_lba++;

    if (flush_now) {
        P->batch_lba = drv->pio_lba;   /* start of next batch */
        P->batch_cur_sect = 0;
        P->buf_pos = 0;
    } else {
        P->buf_pos = (UINTN)P->batch_cur_sect * SECTOR_WORDS;
    }
    return TRUE;
}

/* ================================================================== */
/* ATAPI mode pages (§mode-pages)                                     */
/* ================================================================== */
/* The page set, its contents and what MODE SELECT may change are a COPY of the
 * reference's ATAPI tables (86Box scsi/scsi_cdrom.c: scsi_cdrom_ms_page_flags,
 * scsi_cdrom_ms_pages_default, scsi_cdrom_ms_pages_changeable) — if the two
 * ever disagree, that file is the original.
 *
 * ★The full tables matter: after a live swap to an audio CD, Win98's mount
 * asks page 01 CHANGEABLE values (5A 41), then reads page 01 and the audio
 * control page 0E, and the CD Player sets page 0E with MODE SELECT(10) —
 * answering fewer pages makes it report "no CD to play". */
#define ATAPI_MS_PAGE_ROW 0x40   /* 86Box mode_sense_pages_t: pages[0x40][0x40] */

static const UINT8 atapi_ms_default[0x40][ATAPI_MS_PAGE_ROW] = {
    [0x01] = { 0x01, 0x06, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00 },
    [0x0d] = { 0x0d, 0x06, 0x00, 0x01, 0x00, 0x3c, 0x00, 0x4b },
    [0x0e] = { 0x0e | 0x80, 0x0e, 0x04, 0x00, 0x00, 0x00, 0x00, 0x4b,
               0x01,        0xff, 0x02, 0xff, 0x00, 0x00, 0x00, 0x00 },
    [0x0f] = { 0x0f,        0x14 },
    [0x2a] = { 0x2a,        0x12, 0x07, 0x00, 0x7f, 0x01, 0x0d, 0x03,
               0x02,        0xc2, 0x01, 0x00, 0x00, 0x00, 0x02, 0xc2,
               0x00,        0x00, 0x00, 0x00 },
};

static const UINT8 atapi_ms_changeable[0x40][ATAPI_MS_PAGE_ROW] = {
    [0x01] = { 0x01, 0x06, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00 },
    [0x02] = { 0x02, 0x0e, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00 },
    [0x0d] = { 0x0d, 0x06, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
    [0x0e] = { 0x0e | 0x80, 0x0e, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
               0xff,        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
    [0x0f] = { 0x0f,        0x14 },
    [0x2a] = { 0x2a,        0x12 },
};

/* scsi_cdrom_ms_page_flags (ATAPI): 01, 0D, 0E, 0F, 2A and "all pages". */
static BOOLEAN atapi_ms_page_supported(UINT8 page)
{
    return page == 0x01 || page == 0x0d || page == 0x0e || page == 0x0f ||
           page == 0x2a || page == 0x3f;
}

/* Drive read speed for page 2A's max/current speed fields, in units of
 * 176 KB/s.  The reference fills them from its drive model (real_speed /
 * cur_speed); ours is the 16x we have always reported there. */
#define ATAPI_MS_SPEED_X 16u

/* scsi_cdrom_mode_sense_read: PC 0 (current) and 3 (saved) both read the
 * saved table, 1 the changeable mask, 2 the defaults. */
static UINT8 atapi_ms_read(const ata_drive_state_t *drv, UINT8 pc, UINT8 page, UINT8 pos)
{
    switch (pc) {
    case 0: case 3: return drv->ms_saved[page][pos];
    case 1:         return atapi_ms_changeable[page][pos];
    default:        return atapi_ms_default[page][pos];
    }
}

/* §dvd-caps — page 2A byte 2 bit 3 (DVD-ROM read) for the DVD drive model.
 * ★Deliberate difference from the reference: 86Box answers 0x07 (CD reads
 * only) for its DVD drives too.  A real DVD-ROM drive sets the bit, and
 * Windows XP reads it: atapi.sys `IdePortDmaCdromDrive` allows DMA on a
 * packet device only when page 2A shows CD-R/RW write, DVD read or DVD write
 * — without the bit the DVD model stays PIO-only by default (C2 ·
 * DESIGN-WINDOWS-PORT).  The plain CD-ROM model keeps 0x07, and with it
 * XP's PIO default, as a read-only CD-ROM drive gets on real hardware.
 * The changeable mask stays zero, so MODE SELECT cannot clear it. */
static const cd_backend_t *drv_cd(const ata_drive_state_t *drv) { return drv->disk ? drv->disk->cd_backend : NULL; }

/* scsi_cdrom_mode_sense, ATAPI (no block descriptor).  Returns the end
 * position in `buf`.
 *
 * ★"All pages" (0x3F) reproduces the reference exactly, quirk included: its
 * loop tests the REQUESTED page's flag rather than each page's, so every one
 * of the 64 slots is emitted and the empty ones come out as a bare `00 00`
 * header.  Byte-identical answers are what the port-stream comparisons
 * against that axis rely on. */
static UINTN atapi_mode_sense_pages(const ata_drive_state_t *drv, UINT8 *buf,
                                    UINTN pos, UINT8 pc, UINT8 page)
{
    for (UINT8 i = 0; i < 0x40; i++) {
        if (page != 0x3f && page != i)
            continue;
        const UINT8 len = atapi_ms_read(drv, pc, i, 1);
        buf[pos++] = atapi_ms_read(drv, pc, i, 0);
        buf[pos++] = len;
        for (UINT8 j = 0; j < len; j++) {
            UINT8 v = atapi_ms_read(drv, pc, i, (UINT8)(2 + j));
            if (pc != 1 && i == 0x2a) {
                if (j < 2 && cd_drive_is_writer(drv_cd(drv)))  /* §cd-pass — reads and writes CD-R/RW · DVD-R/RW */
                    v = j ? 0x37 : 0x3F;
                else if (j == 0 && mmc_drive_is_dvd(drv_cd(drv)))  /* §dvd-caps — DVD-ROM read */
                    v |= 0x08;
                else if (j == 4)                    /* tray loader, not a caddy */
                    v = (UINT8)((v & 0x1f) | 0x20);
                else if (j == 6 || j == 12)         /* max / current speed, high */
                    v = (UINT8)((ATAPI_MS_SPEED_X * 176u) >> 8);
                else if (j == 7 || j == 13)         /*                     low */
                    v = (UINT8)((ATAPI_MS_SPEED_X * 176u) & 0xff);
            }
            buf[pos++] = v;
        }
    }
    return pos;
}

/* CD audio output ports from page 0E (port 0 = left, 1 = right): channel
 * select in bytes 8/10 (low nibble), volume in 9/11 — the reference's
 * scsi_cdrom_get_channel / scsi_cdrom_get_volume, which its CD audio mixer
 * applies.  Pushed to cdda on every change and before every play. */
static void atapi_cdda_output(const ata_drive_state_t *drv)
{
    cdda_set_output((UINT8)(drv->ms_saved[0x0e][8] & 0x0f), drv->ms_saved[0x0e][9],
                    (UINT8)(drv->ms_saved[0x0e][10] & 0x0f), drv->ms_saved[0x0e][11]);
}

/* ================================================================== */
/* Init                                                               */
/* ================================================================== */

static void init_drive(ata_drive_state_t *d)
{
    d->disk            = NULL;
    d->status          = 0;
    d->error           = 0;
    d->nsect           = 0;
    d->lbal            = 0;
    d->lbam            = 0;
    d->lbah            = 0;
    d->last_cmd        = 0;
    d->features        = 0;
    d->pio_sects_left  = 0;
    d->pio_words_left  = 0;
    d->pio_lba         = 0;
    d->cur_heads       = 0;
    d->cur_spt         = 0;
    d->multi_count     = 0;
    d->pio_block_sects_left = 0;
    d->dma_pending     = FALSE;
    d->dma_lba         = 0;
    d->dma_count       = 0;
    d->dma_is_write    = FALSE;

    /* ATAPI */
    d->atapi_cmd       = 0;
    d->atapi_pkt_pos   = 0;
    d->atapi_buf_pos   = 0;
    d->atapi_buf_len   = 0;
    d->atapi_total_remaining  = 0;
    d->atapi_drq_bytes = 0;
    d->atapi_drq_pos   = 0;
    d->atapi_remaining_blocks = 0;
    d->atapi_next_lba  = 0;
    d->atapi_packet_dma = FALSE;
    d->sense_key       = ATAPI_SENSE_NONE;
    d->asc             = 0;
    d->ascq            = 0;
    d->cd_locked       = FALSE;
    d->cd_transition   = FALSE;
    d->cd_out_unseen   = FALSE;
    d->cd_out_until    = 0;
    d->cd_ua           = 0;
    d->cd_present      = FALSE;
    d->cd_media_pulled = FALSE;
    __builtin_memcpy(d->ms_saved, atapi_ms_default, sizeof d->ms_saved);  /* scsi_cdrom_mode_sense_load */
    d->atapi_out_total = 0;
    d->atapi_out_pos   = 0;
}

void ata_dev_init(void)
{
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)       /* per-channel staging (pio_ctx_t) */
        g_pio[c].sector_buf = g_pio[c].pio_bufs[g_pio[c].pio_cur];
    P = &g_pio[0];
    disk_io_start();   /* §disk-async */
    channels[0].cmd_base  = ATA_PRIMARY_BASE;
    channels[0].ctrl_base = ATA_PRIMARY_CTRL;
    channels[1].cmd_base  = ATA_SECONDARY_BASE;
    channels[1].ctrl_base = ATA_SECONDARY_CTRL;

    for (UINT8 ch = 0; ch < ATA_NUM_CHANNELS; ch++) {
        ata_cancel_completion(ch);
        channels[ch].device_reg = 0;
        channels[ch].devctl     = 0;
        for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++)
            init_drive(&channels[ch].drive[d]);
    }

    snapshot_register(&ata_snap_ops);

    /* ★Driven from here, NOT from the cd_backend_selftest battery the other
     * device selftests hang off: the pivot build links fs_disk_stubs.c, which
     * stubs that battery to an empty function, so anything hosted there never
     * runs on the dev box.  This check needs no disk, no backend and no VM
     * entry — only the two register helpers — so init is a fine home, and it
     * is the only home where it actually executes. */
    ata_chs_selftest();
    ata_ms_selftest();
    atapi_selftest();   /* §cd-ua — the UA / sense-clear cases live here; same stub problem */
}

/* ================================================================== */
/* Attach / query                                                     */
/* ================================================================== */

/* Set ATAPI signature in registers (Bochs: set_signature for CDROM) */
static void set_atapi_signature(ata_drive_state_t *d)
{
    d->nsect = 0x01;
    d->lbal  = 0x01;
    d->lbam  = 0x14;    /* ATAPI signature: cylinder = 0xEB14 */
    d->lbah  = 0xEB;
}

/* ATA (non-packet) signature — the counterpart of the 0xEB14 ATAPI one.
 * ATA-4 §9.1: cylinder registers read 0x0000 on a non-packet device. */
/* §atapi-log */
static UINT32 g_atapi_log_n = 0xFFFFFFFFu, g_atapi_log_left;
/* §atapi-log timing — one PIO data command: packet → ready (our delay) → DRQ blocks → status phase */
static UINT64 g_al_t0, g_al_tready; static UINT32 g_al_blk, g_al_limit, g_al_sync; static UINT64 g_al_rdus; static BOOLEAN g_al_on;
void atapi_log_arm(void)
{
    if (g_atapi_log_n == 0xFFFFFFFFu) { const char *e = getenv("ATAPI_LOG"); g_atapi_log_n = (e && *e) ? (UINT32)strtoul(e, NULL, 0) : 0; }
    g_atapi_log_left = g_atapi_log_n;
}

static void set_ata_signature(ata_drive_state_t *d)
{
    d->nsect = 0x01;
    d->lbal  = 0x01;
    d->lbam  = 0x00;
    d->lbah  = 0x00;
}

void ata_dev_detach_all(void)
{
    for (UINT8 ch = 0; ch < ATA_NUM_CHANNELS; ch++) {
        for (UINT8 di = 0; di < ATA_DRIVES_PER_CH; di++) {
            channels[ch].drive[di].disk = NULL;
        }
    }
}

/* §cd-ua — 86Box scsi_cdrom_insert: the drive is told its medium changed.
 * cd_present must already describe the disc now in. */
static void atapi_insert(ata_drive_state_t *d)
{
    d->cd_empty_until = 0;
    if (!d->cd_present) {
        d->cd_ua         = 0;
        d->cd_transition = FALSE;        /* cd_status = CD_STATUS_EMPTY */
    } else if (d->cd_transition) {
        d->cd_ua         = 1;
        d->cd_transition = FALSE;
    } else {
        d->cd_ua         = 0;
        d->cd_transition = TRUE;
    }
}

/* §cd-swap-time (2026-12-30 user — XP ran the OLD disc's autorun in a CD/DVD Writer) — a disc replaced in one step on the
 * host is two events for the guest, «empty» and «new disc», and changing one by hand takes seconds.  Said in two successive
 * commands they run into each other: XP's CD driver polls once a second, sees the drive empty, tells everyone — and what
 * watches a writer asks the drive about it 36 ms later.  That asker was given the one UNIT ATTENTION; the driver's own next
 * poll found a ready drive, so the old disc's volume stayed mounted.  So once the guest has seen the drive empty it stays
 * empty for CD_SWAP_MS (1.5 s: between two of the one-second polls), and the poll after that gets the news.  A guest that
 * goes straight for the disc (a read, the TOC — DOS) does not wait: that command ends it, as before. */
#define CD_SWAP_MS_DEFAULT 1500u
static UINT64 cd_swap_us(void)
{
    static UINT64 us = (UINT64)-1;
    if (us == (UINT64)-1) { const char *e = getenv("CD_SWAP_MS"); us = ((e && *e) ? strtoul(e, NULL, 0) : CD_SWAP_MS_DEFAULT) * 1000ull; }
    return us;
}
/* What is in the drive now, said by the host.  A disc out and another in are one step for the guest when it had no time to
 * see the drive empty in between: an image taken out with a disc in this computer's own drive — that one is in at once, and
 * XP kept the image's volume, so its CD wizard refused a good CD-RW (2026-12-30). */
static void atapi_media_now(ata_drive_state_t *d, BOOLEAN present)
{
    const BOOLEAN was = d->cd_present, unseen = d->cd_out_unseen;
    const UINT64  until = d->cd_out_until;
    d->cd_present    = present;
    d->cd_out_unseen = was && !present;
    d->cd_out_until  = 0;
    if (!was && !present) { d->cd_out_unseen = unseen; d->cd_out_until = until; }
    atapi_insert(d);
    if (!present || was || unseen) return;
    if (until && tsc_now() < until) d->cd_empty_until = until;      /* seen empty a moment ago: it stays so for the rest */
    else                            atapi_insert(d);
}
/* Asked of an empty drive too — it answers, or fails NOT READY; none of these is after the disc itself. */
static BOOLEAN atapi_empty_drive_op(UINT8 op)
{
    switch (op) {
    case ATAPI_CMD_TEST_UNIT_READY: case ATAPI_CMD_REQUEST_SENSE: case ATAPI_CMD_INQUIRY: case 0x46:   /* GET CONFIGURATION */
    case 0x4A:   /* GESN */ case ATAPI_CMD_START_STOP_UNIT: case ATAPI_CMD_PREVENT_ALLOW:
    case 0x1A: case 0x5A: case 0x15: case 0x55:          /* MODE SENSE · MODE SELECT */
    case 0x51: case 0x52: case 0x5C: case 0xAC:          /* disc · track information, buffer capacity, performance */
        return TRUE;
    }
    return FALSE;
}
static BOOLEAN atapi_media_in(const ata_drive_state_t *drv, cd_backend_t *cd) { return cd && cd->is_media_present(cd) && !drv->cd_transition; }

void ata_dev_attach(UINT8 channel, UINT8 drive, emu_disk_t *disk)
{
    if (channel >= ATA_NUM_CHANNELS || drive >= ATA_DRIVES_PER_CH)
        return;
    ata_drive_state_t *d = &channels[channel].drive[drive];
    d->disk   = disk;
    d->status = ATA_STAT_DRDY | ATA_STAT_SKC;

    if (disk_drive_is_cdrom(disk)) {
        set_atapi_signature(d);
        /* §cd-ua — what 86Box cdrom_load / cdrom_exit signal to the drive.
         * A disc into an empty drive (power-on included: 86Box loads the image
         * into an EMPTY drive after the hard reset) = two inserts, straight to
         * a pending UNIT ATTENTION.  A disc replacing a disc in one host-side
         * step = one insert, CD_STATUS_TRANSITION: the guest first sees an
         * empty drive — without it a guest polling TEST UNIT READY never
         * learns of the swap, keeps the old disc's cached volume and Win95
         * blue-screens.  An eject = one insert into nothing: no UA. */
        cd_backend_t *cd = disk->cd_backend;
        BOOLEAN was_present = d->cd_present;
        atapi_media_now(d, cd && cd->is_media_present(cd));
        {   extern void atapi_log_arm(void);
            atapi_log_arm();              /* §atapi-log — 붙인 직후부터 다시 센다 */
            serial_printf("  [ATAPI-LOG] attach present=%d (was %d) transition=%d ua=%d\n",
                          (INT64)d->cd_present, (INT64)was_present, (INT64)d->cd_transition, (INT64)d->cd_ua); }
    }

    serial_print("  [ATA-EMU] attach ch=");
    serial_print_dec(channel);
    serial_print(drive == 0 ? " master" : " slave");
    serial_print(disk_drive_is_cdrom(disk) ? " CD" : " HDD");
    serial_print(" bios=");
    serial_print_hex(disk_drive_bios_id(disk));
    serial_print("\n");
}

BOOLEAN ata_dev_occupied(UINT8 channel, UINT8 drive)
{
    if (channel >= ATA_NUM_CHANNELS || drive >= ATA_DRIVES_PER_CH)
        return FALSE;
    return channels[channel].drive[drive].disk != NULL;
}

/* What a BIOS's drive summary reads off a position (POST System Configurations
 * table): the IDENTIFY default geometry, and the best PIO mode word 64 offers
 * — the same constants the IDENTIFY builders below put there. */
static UINT8 pio_mode_of_w64(UINT16 w64)
{
    if (w64 & 0x0002) return 4;
    if (w64 & 0x0001) return 3;
    return 2;                    /* word 51's 0x0200 */
}

BOOLEAN ata_drive_summary(UINT8 channel, UINT8 drive, ata_drive_summary_t *s)
{
    if (channel >= ATA_NUM_CHANNELS || drive >= ATA_DRIVES_PER_CH) return FALSE;
    ata_drive_state_t *drv = &channels[channel].drive[drive];
    if (!drv->disk) return FALSE;
    s->is_cd = is_cdrom(drv) ? TRUE : FALSE;
    s->pio_mode = pio_mode_of_w64(s->is_cd ? ATAPI_PIO_W64 : ATA_HDD_PIO_W64);
    s->cylinders = s->heads = s->spt = 0;
    s->total_sectors = 0;
    if (!s->is_cd) {
        s->total_sectors = disk_drive_total_sectors(drv->disk);
        s->cylinders = disk_drive_cylinders(drv->disk);
        s->heads     = disk_drive_heads(drv->disk);
        s->spt       = disk_drive_spt(drv->disk);
    }
    return TRUE;
}

/* ================================================================== */
/* IDENTIFY data builder                                              */
/* ================================================================== */

static BOOLEAN ata_drive_is_slave(const ata_drive_state_t *drv);
static char ata_drive_serial_digit(const ata_drive_state_t *drv);   /* §ata-serial (below) */

static void build_identify(ata_drive_state_t *drv)
{
    pio_take(drv, "identify");
    invalidate_pio_batch();   /* §disk-async — 지금 버퍼에 걸린 I/O 가 없게 */
    for (UINTN i = 0; i < 256; i++)
        P->sector_buf[i] = 0;

    if (!drv->disk)
        return;

    UINT16 cyls  = disk_drive_cylinders(drv->disk);
    UINT16 heads = disk_drive_heads(drv->disk);
    UINT16 spt   = disk_drive_spt(drv->disk);
    UINT64 total = disk_drive_total_sectors(drv->disk);

    /* Word 0: general config — fixed disk */
    P->sector_buf[0] = 0x0040;
    /* Words 1, 3, 6: default CHS */
    P->sector_buf[1] = cyls;
    P->sector_buf[3] = heads;
    P->sector_buf[6] = spt;
    /* Words 10-19: serial number */
    P->sector_buf[10] = ('U' << 8) | 'E';
    P->sector_buf[11] = ('F' << 8) | 'I';
    P->sector_buf[12] = ('-' << 8) | 'D';
    P->sector_buf[13] = ('O' << 8) | 'S';
    P->sector_buf[14] = ('0' << 8) | '0';
    P->sector_buf[15] = ('0' << 8) | '0';
    P->sector_buf[16] = ('0' << 8) | '0';
    P->sector_buf[17] = ('0' << 8) | (UINT8)ata_drive_serial_digit(drv);   /* §ata-serial */
    P->sector_buf[18] = (' ' << 8) | ' ';
    P->sector_buf[19] = (' ' << 8) | ' ';
    /* Words 23-26: firmware revision */
    P->sector_buf[23] = ('0' << 8) | '.';
    P->sector_buf[24] = ('3' << 8) | ' ';
    P->sector_buf[25] = (' ' << 8) | ' ';
    P->sector_buf[26] = (' ' << 8) | ' ';
    /* Words 27-46: model string */
    static const char model[] = "OS Adapter Virtual Disk                 ";
    for (int i = 0; i < 20; i++)
        P->sector_buf[27 + i] = ((UINT16)(UINT8)model[i * 2] << 8)
                            | (UINT8)model[i * 2 + 1];
    /* Word 47: max sectors per R/W MULTIPLE */
    P->sector_buf[47] = 0x8010;  /* max 16 sectors */
    /* Word 49: capabilities — LBA (bit 9) + DMA (bit 8) supported.
     * BMDMA path is wired (see READ_DMA / WRITE_DMA cases below);
     * advertising DMA in
     * IDENTIFY matches Bochs harddrv.cc:2160 and QEMU. */
    /* Bits 11:10 = IORDY supported / may be disabled — ATA-4 requires both to
     * be set by any device that supports PIO mode 3 or above (word 64). */
    P->sector_buf[49] = (1 << 11) | (1 << 10) | (1 << 9) | (1 << 8);
    /* Word 51: obsolete PIO transfer mode, capped at 2 by the spec — a device
     * that goes faster says so in word 64, not here. */
    P->sector_buf[51] = 0x0200;
    /* Word 53: bit 0 = words 54-58 valid, bit 1 = words 64-70 valid.
     * ★Without bit 1 the advanced-PIO block reads as "not present" and a real
     * Award BIOS falls back to PIO mode 0 + CHS. */
    P->sector_buf[53] = 0x0003;
    /* Words 54-56: current CHS (may be changed by 0x91) */
    P->sector_buf[54] = cyls;
    P->sector_buf[55] = drv->cur_heads ? drv->cur_heads : heads;
    P->sector_buf[56] = drv->cur_spt   ? drv->cur_spt   : spt;
    /* Words 57-58: current capacity */
    {
        UINT32 cap = (UINT32)P->sector_buf[54] * P->sector_buf[55] * P->sector_buf[56];
        P->sector_buf[57] = (UINT16)(cap);
        P->sector_buf[58] = (UINT16)(cap >> 16);
    }
    /* Word 64: advanced PIO modes — bit 0 = mode 3, bit 1 = mode 4.  PIIX3 is
     * an ATA-4 (PIO 4) controller, so both.
     * Words 67/68: minimum PIO cycle time without / with IORDY flow control,
     * 120 ns for an ATA-4 part (86Box hdc_ide.c ide_get_timings: the ata_4 row
     * of its timings table is {120,120,120}). */
    P->sector_buf[64] = ATA_HDD_PIO_W64;
    P->sector_buf[67] = 120;
    P->sector_buf[68] = 120;
    /* Word 63: multiword DMA modes 0/1/2 supported (bits 2:0).  Bits 10:8 name
     * the mode CURRENTLY SELECTED and stay clear until a SET FEATURES 0x03
     * picks one — 86Box reports the same 0x0007 on this chassis.
     * Words 65/66: minimum and manufacturer-recommended multiword DMA cycle
     * time, 120 ns for an ATA-4 part (the same timings row words 67/68 use).
     *
     * ★Word 49 bit 8 claims "DMA supported", so these must name the modes:
     * ATA-2 §7.1.16 requires it, and the BIOS believes word 63, not word 49 —
     * with zeros here the real Award ROM sets up bus-master IDE for the
     * secondary channel only and leaves the hard disk alone.
     * Our BMDMA read path is the one S20 bmdmatst exercises (PRDT walk +
     * READ_DMA 0xC8 + IRQ14). */
    P->sector_buf[63] = 0x0007;
    P->sector_buf[65] = 120;
    P->sector_buf[66] = 120;
    /* Word 80: major version.  Bits 1-4 = ATA-1 through ATA/ATAPI-4, the same
     * value our ATAPI identify reports.  Zero here means "version not
     * reported", which makes an OS fall back to the oldest behaviour it
     * knows. */
    P->sector_buf[80] = 0x001E;
    /* Word 59: multiple sector setting */
    if (drv->multi_count)
        P->sector_buf[59] = 0x0100 | drv->multi_count;  /* valid + count */
    /* Words 60-61: total LBA28 */
    {
        UINT32 lba28 = (total > 0x0FFFFFFF) ? 0x0FFFFFFF : (UINT32)total;
        P->sector_buf[60] = (UINT16)(lba28);
        P->sector_buf[61] = (UINT16)(lba28 >> 16);
    }
    /* Words 100-103: total LBA48 */
    P->sector_buf[100] = (UINT16)(total);
    P->sector_buf[101] = (UINT16)(total >> 16);
    P->sector_buf[102] = (UINT16)(total >> 32);
    P->sector_buf[103] = (UINT16)(total >> 48);

    P->buf_pos = 0;
}

/* ================================================================== */
/* IDENTIFY PACKET DEVICE data builder (ATAPI / CD-ROM)               */
/* ================================================================== */

/* §ata-serial — the serial numbers' last digit = the drive's place: ch0 master …1 · ch0 slave …2 (both as before) · ch1 master
 * …3 · ch1 slave …4.  Identical IDENTIFY data on both devices of a channel reads as a «ghost slave» (a drive that answers for
 * both selects) and Windows NT's atapi.sys drops the slave: XP SP3 with two CDs on the secondary channel saw only the master
 * (12-07 · ATAPI_LOG: the slave got IDENTIFY · INQUIRY at boot, then nothing).  Numbering only master/slave was not enough:
 * XP's PnP names an IDE disk by its serial, so two disks with one serial on DIFFERENT channels (xp-hd: doskit ch0 slave ·
 * winkit ch1 slave, both …2) became one device instance — after the next boot only one of them had a drive letter (12-15
 * · setupapi.log: the first «IDE\DISK…\5&…&0&<serial>» (parent-prefixed = duplicate), the second «IDE\DISK…\<serial>»).
 * QEMU · Bochs number per drive. */
static BOOLEAN ata_drive_is_slave(const ata_drive_state_t *drv)
{
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
        if (&channels[c].drive[1] == drv) return TRUE;
    return FALSE;
}

static char ata_drive_serial_digit(const ata_drive_state_t *drv)
{
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
        for (UINT8 d = 0; d < 2; d++)
            if (&channels[c].drive[d] == drv) return (char)('1' + c * 2 + d);
    return '1';
}

static void build_identify_packet(ata_drive_state_t *drv)
{
    pio_take(drv, "identify-packet");
    invalidate_pio_batch();   /* §disk-async */
    for (UINTN i = 0; i < 256; i++)
        P->sector_buf[i] = 0;

    if (!drv->disk)
        return;

    /* Word 0: general config —
     * bit 15-14 = 10 (ATAPI), bits 12-8 = 00101 (CD-ROM),
     * bit 7 = 1 (removable), bits 6-5 = 01 (50us DRQ), bits 1-0 = 00 (12-byte packet) */
    P->sector_buf[0] = (2 << 14) | (5 << 8) | (1 << 7) | (2 << 5) | (0 << 0);

    /* Words 10-19: serial number (ATA byte-swapped pairs) */
    {
        char serial[] = "UDCD00000001        ";   /* §ata-serial */
        serial[11] = ata_drive_serial_digit(drv);
        for (int i = 0; i < 10; i++)
            P->sector_buf[10 + i] = ((UINT16)(UINT8)serial[i * 2] << 8)
                                | (UINT8)serial[i * 2 + 1];
    }

    /* Words 23-26: firmware revision */
    P->sector_buf[23] = ('0' << 8) | '.';
    P->sector_buf[24] = ('1' << 8) | ' ';
    P->sector_buf[25] = (' ' << 8) | ' ';
    P->sector_buf[26] = (' ' << 8) | ' ';

    /* Words 27-46: model string */
    {
        /* No «Virtual» in the drive's name — see the INQUIRY product string. */
        const char *model = cd_drive_is_writer(drv_cd(drv)) ? "OS Adapter DVD-RW                       "
                          : mmc_drive_is_dvd(drv_cd(drv))   ? "OS Adapter DVD-ROM                      "
                                                         : "OS Adapter CD-ROM                       ";
        for (int i = 0; i < 20; i++)
            P->sector_buf[27 + i] = ((UINT16)(UINT8)model[i * 2] << 8)
                                | (UINT8)model[i * 2 + 1];
    }

    /* ★§atapi-modes (12-07) — the transfer-mode words are 86Box's default drive (cdrom_drive_types[0] «86B_CD»:
     *   PIO 4 · MDMA 2 · UDMA 5 — hdc_ide.c ide_identify's mode block + scsi_cdrom_get_timings).  Before, word 49 had no
     *   IORDY bits and word 51 was 0, and XP SP3 (intelide · ICH2) took PIO mode 0 for both secondary CDs (registry
     *   TimingMode 0x1); with these words it takes PIO 4 (0x10 · SET FEATURES 03/0C).  ★It still does not take DMA —
     *   why is not found (not: these words · BM status drive-DMA bits · SDMA_CNT — tried 12-07).  The «selected mode»
     *   bits (62/63/88 high bytes) stay clear, as on the hard disk: SET FEATURES is not recorded (the snapshot exchange
     *   record has no field for it). */

    /* Word 48: 32-bit access */
    P->sector_buf[48] = 1;

    /* Word 49: LBA · DMA · IORDY supported + may be disabled (ATA-4: required for PIO 3 and up) */
    P->sector_buf[49] = (1 << 11) | (1 << 10) | (1 << 9) | (1 << 8);

    /* Word 51: obsolete PIO timing mode, capped at 2 (86Box: max_pio > 2 ? 2) */
    P->sector_buf[51] = 0x0200;
    /* Word 52: obsolete single-word DMA timing (86Box puts the DMA cycle time here when DMA is offered) */
    P->sector_buf[52] = 120;

    /* Word 53: words 64-70 valid (bit 1) · word 88 valid (bit 2) — no 54-58 (no CHS on a packet device) */
    P->sector_buf[53] = 0x0006;

    /* Word 63: MDMA 0-2 supported · Word 64: PIO 3 + 4 */
    P->sector_buf[63] = 0x0007;
    P->sector_buf[64] = ATAPI_PIO_W64;

    /* Words 65-68: MDMA min/recommended cycle · PIO cycle without/with IORDY — 120 ns (PIO 4 · MDMA 2) */
    P->sector_buf[65] = 120;
    P->sector_buf[66] = 120;
    P->sector_buf[67] = 120;
    P->sector_buf[68] = 120;

    /* Word 71-72: packet timing */
    P->sector_buf[71] = 30;
    P->sector_buf[72] = 30;

    /* Word 80-81: ATA/ATAPI-1..6 · ATA-6 rev 3a (86Box — UDMA 5 is an ATA/ATAPI-5+ mode) */
    P->sector_buf[80] = 0x7e;
    P->sector_buf[81] = 0x19;

    /* Word 88: UDMA 0-5 supported.  Word 93: hardware reset result + 80-conductor cable detected (86Box: max_udma
     * >= 4 → 0x6000 · device 1 0x0b00 · device 0 0x000b, | 0x10 when a device 1 is there) */
    P->sector_buf[88] = 0x003f;
    {
        BOOLEAN slave_ = ata_drive_is_slave(drv);
        UINT16 w93 = 0x6000 | (slave_ ? 0x0b00 : 0x000b);
        if (!slave_) {
            for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
                if (&channels[c].drive[0] == drv && channels[c].drive[1].disk) w93 |= 0x0010;
        }
        P->sector_buf[93] = w93;
    }

    /* Word 126: a zero byte count limit means the largest (86Box) */
    P->sector_buf[126] = 0xfffe;

    P->buf_pos = 0;
}

/* ================================================================== */
/* ATAPI helpers                                                      */
/* ================================================================== */

static inline cd_backend_t *get_cd_backend(ata_drive_state_t *drv)
{
    return drv->disk ? drv->disk->cd_backend : NULL;
}

/* §cdda-snap — the first attached ATAPI drive's backend (ata.h).  Walks the
 * live drive table, not any snapshot state: the media a machine has attached is
 * a configuration property that a load must NOT change (D2 — load onto the same
 * disk topology the save ran on). */
cd_backend_t *ata_first_cd_backend(void)
{
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
        for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++) {
            cd_backend_t *cd = get_cd_backend(&channels[c].drive[d]);
            if (cd) return cd;
        }
    return NULL;
}

/* Fill a MODE SENSE parameter header.  The two command lengths do NOT share a
 * layout: MODE SENSE(6) has a 4-byte header whose mode data length is a single
 * byte holding len-1, with the medium type at byte 1; MODE SENSE(10) has an
 * 8-byte header with a 2-byte len-2 and the medium type at byte 2.  Both
 * report zero block descriptors.  `data_len` is the already-clamped transfer
 * size.  Mirrors 86Box scsi_cdrom_command's MODE SENSE 6/10 split. */
static void mode_sense_header(UINT8 *buf, BOOLEAN ms10, UINTN data_len,
                              UINT8 medium_type)
{
    if (ms10) {
        buf[0] = (UINT8)((data_len - 2) >> 8);
        buf[1] = (UINT8)((data_len - 2) & 0xFF);
        buf[2] = medium_type;
        for (UINTN i = 3; i < 8; i++)
            buf[i] = 0;
    } else {
        buf[0] = (UINT8)(data_len - 1);
        buf[1] = medium_type;
        buf[2] = 0;
        buf[3] = 0;
    }
}

/* ATAPI status outside BSY.  DSC (bit 4) is NOT an ATA-only bit — all three
 * references set it on the CD path: 86Box reports 0x50/0x58, QEMU
 * `hw/ide/atapi.c` writes READY_STAT|SEEK_STAT on every completion, and Bochs
 * sets seek_complete at reset and never clears it on the CD path
 * (`atapi_cmd_nop`, harddrv.cc:3470, touches it in the HD branch only).
 * Guest drivers that classify a drive by reading 0x50 depend on it, the same
 * reason the HDD path below sets it.
 *
 * EXECUTE DEVICE DIAGNOSTIC is the one exception and keeps status 0 (the
 * spec's normal output for a packet device); see that case below. */
#define ATAPI_STAT_IDLE  (ATA_STAT_DRDY | ATA_STAT_SKC)
#define ATAPI_STAT_DRQ   (ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_DRQ)

/* Set ATAPI error state and clear busy/drq */
static void atapi_cmd_error(ata_drive_state_t *drv, UINT8 sense_key, UINT8 asc)
{

    drv->error  = (sense_key << 4) | ATA_ERR_ABRT;   /* 86Box scsi_cdrom_cmd_error */
    drv->status = ATAPI_STAT_IDLE | ATA_STAT_ERR;
    /* Set interrupt reason: I/O=1, C/D=1 (status) */
    drv->nsect  = (drv->nsect & ~0x03) | 0x03;  /* bits 0(C/D)=1, 1(I/O)=1 */

    drv->sense_key = sense_key;
    drv->asc       = asc;
    drv->ascq      = 0;
}

/* §cd-ua — 86Box scsi_cdrom_unit_attention: the command fails UNIT ATTENTION,
 * but the sense bytes are left alone.  REQUEST SENSE builds 06/28 from cd_ua
 * (atapi_request_sense), as 86Box does. */
static void atapi_unit_attention(ata_drive_state_t *drv)
{
    drv->error  = (ATAPI_SENSE_UNIT_ATTENTION << 4) | ATA_ERR_ABRT;
    drv->status = ATAPI_STAT_IDLE | ATA_STAT_ERR;
    drv->nsect  = (drv->nsect & ~0x03) | 0x03;
}

/* §media-pull — end the read whose disc was pulled, as a real drive does when
 * its tray opens mid-command: NOT READY / MEDIUM NOT PRESENT, status phase, IRQ. */
static void atapi_read_pulled(ata_channel_t *ch, ata_drive_state_t *drv)
{
    drv->cd_media_pulled        = FALSE;
    drv->atapi_remaining_blocks = 0;
    drv->atapi_total_remaining  = 0;
    drv->atapi_buf_pos = drv->atapi_buf_len = 0;
    atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
    ata_raise_irq(ch);
}

/* §cd-subq — READ CD's block per frame: main part (0 · 2048 user data · 2352 whole
 * frame) then sub-channel (0 · 16 formatted Q · 96 raw P-W). */
static void read_cd_layout(const UINT8 *pkt, UINT32 *main_b, UINT32 *sub_b)
{
    UINT8 m = pkt[9] & 0xF8, s = pkt[10] & 0x07;
    *main_b = m == 0xF8 ? 2352u : m == 0x10 ? (UINT32)CD_SECTOR_SIZE : 0u;
    *sub_b  = s == 1 ? 96u : s == 2 ? 16u : 0u;
}
/* Where in the data-in stream the frame ends and atapi_sub begins. */
static UINT32 atapi_buf_main_len(const ata_drive_state_t *drv)
{
    if (drv->atapi_cmd != ATAPI_CMD_READ_CD || !(drv->atapi_pkt[10] & 0x07)) return ATAPI_BUF_SIZE;
    UINT32 m, s;
    read_cd_layout(drv->atapi_pkt, &m, &s);
    return m;
}
/* The subchannel of `lba` into atapi_sub, in the form READ CD asked for:
 * raw P-W as is; formatted Q = the 12 Q bytes (CTRL|ADR … AFRAME · CRC) + 4 zero. */
static void atapi_fill_sub(cd_backend_t *cd, UINT32 lba, UINT8 sel)
{
    UINT8 raw[96];
    cd_backend_read_sub(cd, lba, raw);
    if (sel == 1) { for (UINTN k = 0; k < 96; k++) atapi_sub[k] = raw[k]; return; }
    for (UINTN k = 0; k < 96; k++) atapi_sub[k] = 0;
    cd_sub_extract_q(raw, atapi_sub);
}

/* ATAPI command completed with no data transfer */
static void atapi_cmd_nop(ata_drive_state_t *drv)
{
    drv->status = ATAPI_STAT_IDLE;
    drv->error  = 0;
    /* Interrupt reason: I/O=1, C/D=1 (status phase) */
    drv->nsect  = (drv->nsect & ~0x03) | 0x03;
}

/* Prepare ATAPI data transfer.
 * req_length: total bytes the command wants to send.
 * alloc_length: bytes the guest allocated (from command parameters).
 * lazy: if TRUE, buffer data isn't in atapi_buf yet (will be loaded on read). */
static void atapi_stage_reset(void)
{
    for (UINT8 b = 0; b < 2u; b++)
        if (P->atapi_rd_on[b]) { disk_io_wait(&P->atapi_rd[b]); P->atapi_rd_on[b] = FALSE; }
    P->atapi_cur_ok = FALSE; P->atapi_cur_pos = 0; P->atapi_first = FALSE;
}
static void atapi_submit(UINT8 b, cd_backend_t *cd, UINT32 lba, UINT32 n, BOOLEAN raw)
{
    if (P->atapi_rd_on[b]) { disk_io_wait(&P->atapi_rd[b]); P->atapi_rd_on[b] = FALSE; }
    if (n > ATAPI_STAGE_SECTS) n = ATAPI_STAGE_SECTS;
    P->atapi_rd[b].cd = cd; P->atapi_rd[b].cd_raw = raw; P->atapi_rd[b].disk = NULL;
    P->atapi_rd[b].lba = lba; P->atapi_rd[b].count = n; P->atapi_rd[b].buf = P->atapi_stage[b]; P->atapi_rd[b].is_write = FALSE;
    disk_io_submit(&P->atapi_rd[b]);
    P->atapi_rd_on[b] = TRUE;
    { static BOOLEAN noted;   /* 경로가 실제로 쓰였다는 한 줄 (최초 1회) */
      if (!noted) { noted = TRUE;
          serial_printf("[disk-async] ATAPI 비동기 첫 읽기 lba=%lu n=%u%a\n", (UINT64)lba, (UINT64)n,
                        (UINT64)(UINTN)(raw ? " (원 프레임)" : "")); } }
}
/* 읽기 명령 시작 — 첫 덩어리를 넘긴다 (remaining/next_lba 를 세운 뒤에 부른다). */
static void atapi_start_read(ata_drive_state_t *drv, cd_backend_t *cd, BOOLEAN raw)
{
    drv->cd_media_pulled = FALSE;   /* §media-pull — 새 읽기는 지금 든 디스크에 대한 것이다 */
    atapi_stage_reset();
    P->atapi_cur = 0;
    atapi_submit(0, cd, drv->atapi_next_lba, drv->atapi_remaining_blocks, raw);
    P->atapi_first = TRUE;
}
/* 지금 칸이 다 쓰였으면 다음 덩어리를 미리 읽는다. */
static void atapi_prefetch(ata_drive_state_t *drv, cd_backend_t *cd, BOOLEAN raw)
{
    UINT8 o = (UINT8)(P->atapi_cur ^ 1u);
    UINT32 have = P->atapi_rd[P->atapi_cur].count - P->atapi_cur_pos;     /* 지금 칸에 남은 섹터 */
    if (drv->atapi_remaining_blocks <= have || P->atapi_rd_on[o]) return;
    atapi_submit(o, cd, drv->atapi_next_lba + have, drv->atapi_remaining_blocks - have, raw);
}
/* 첫 덩어리가 왔나.  안 왔으면 FALSE.  오류면 *err. */
static BOOLEAN atapi_first_finish(ata_drive_state_t *drv, BOOLEAN *err)
{
    *err = FALSE;
    if (!P->atapi_first) return TRUE;
    if (!disk_io_done(&P->atapi_rd[P->atapi_cur])) return FALSE;
    P->atapi_first = FALSE;
    P->atapi_rd_on[P->atapi_cur] = FALSE;
    /* §cd-edc — an unreadable sector somewhere in the first chunk: do not fail
     * the command here.  Leave the chunk unused; the data phase reads sector by
     * sector, hands over the good ones and stops at the bad one. */
    if (P->atapi_rd[P->atapi_cur].st == EFI_CRC_ERROR) return TRUE;
    if (EFI_ERROR(P->atapi_rd[P->atapi_cur].st)) { *err = TRUE; return TRUE; }
    P->atapi_cur_ok = TRUE; P->atapi_cur_pos = 0;
    atapi_prefetch(drv, (cd_backend_t *)P->atapi_rd[P->atapi_cur].cd, P->atapi_rd[P->atapi_cur].cd_raw);
    return TRUE;
}
/* 다음 섹터를 atapi_buf 로.  받아 둔 게 있으면 그것, 아니면 FALSE (부른 쪽이 동기로). */
static BOOLEAN atapi_take(ata_drive_state_t *drv, BOOLEAN raw)
{
    UINT32 sz = raw ? 2352u : CD_SECTOR_SIZE;
    for (int pass = 0; pass < 2; pass++) {
        if (P->atapi_cur_ok && P->atapi_rd[P->atapi_cur].cd_raw == raw &&
            P->atapi_cur_pos < P->atapi_rd[P->atapi_cur].count &&
            P->atapi_rd[P->atapi_cur].lba + P->atapi_cur_pos == drv->atapi_next_lba) {
            __builtin_memcpy(atapi_buf, P->atapi_stage[P->atapi_cur] + (UINTN)P->atapi_cur_pos * sz, sz);
            P->atapi_cur_pos++;
            return TRUE;
        }
        UINT8 o = (UINT8)(P->atapi_cur ^ 1u);
        if (!P->atapi_rd_on[o] || P->atapi_rd[o].lba != drv->atapi_next_lba || P->atapi_rd[o].cd_raw != raw) return FALSE;
        disk_io_wait(&P->atapi_rd[o]);                     /* 미리 읽기 — 보통 이미 끝났다 (DRQ 블록 중간이라 BSY 를 못 세운다) */
        P->atapi_rd_on[o] = FALSE;
        if (EFI_ERROR(P->atapi_rd[o].st)) return FALSE;
        P->atapi_cur = o; P->atapi_cur_pos = 0; P->atapi_cur_ok = TRUE;
        if (pass == 0) {   /* 옮겨 탄 칸 다음을 미리 */
            UINT32 have = P->atapi_rd[o].count;
            if (drv->atapi_remaining_blocks > have)
                atapi_submit((UINT8)(o ^ 1u), (cd_backend_t *)P->atapi_rd[o].cd, drv->atapi_next_lba + have,
                             drv->atapi_remaining_blocks - have, raw);
        }
    }
    return FALSE;
}

static void init_send_atapi_command(ata_drive_state_t *drv,
                                    UINT8 command, UINT32 req_length,
                                    UINT32 alloc_length, BOOLEAN lazy)
{
    /* byte_count is lbah:lbam (the guest's transfer size limit) */
    UINT16 byte_count = ((UINT16)drv->lbah << 8) | drv->lbam;
    if (byte_count == 0xFFFF)
        byte_count = 0xFFFE;
    if ((byte_count & 1) && !(alloc_length <= byte_count))
        byte_count--;
    if (!drv->atapi_packet_dma && byte_count == 0)
        byte_count = 0xFFFE;  /* Default to max if zero */

    if (alloc_length == 0)
        alloc_length = byte_count;

    drv->status = ATA_STAT_BSY | ATAPI_STAT_IDLE;

    if (lazy)
        drv->atapi_buf_pos = drv->atapi_buf_len = 0;  /* Force load on first read (§cd-subq: a
                                                       * READ CD block can be longer than atapi_buf) */
    else
        drv->atapi_buf_pos = 0;
    drv->atapi_drq_pos = 0;

    UINT32 xfer = (req_length < alloc_length) ? req_length : alloc_length;
    if (byte_count > xfer)
        byte_count = (UINT16)xfer;

    drv->atapi_cmd              = command;
    drv->atapi_drq_bytes        = byte_count;
    drv->atapi_total_remaining  = xfer;
    /* §atapi-dma — the bus master moves the whole transfer as one stream (the byte count limit is a PIO notion: a
     * DMA PACKET leaves lbah:lbam 0, and no DRQ-block interrupt falls between) — Bochs init_send_atapi_command. */
    if (drv->atapi_packet_dma)
        drv->atapi_drq_bytes = xfer;

}

/* Transition to data-ready state (DRQ=1, BSY=0).
 * Matches Bochs ready_to_send_atapi (harddrv.cc:3158). */
static void ready_to_send_atapi(ata_channel_t *ch, ata_drive_state_t *drv)
{

    /* Interrupt reason: I/O=1 (device→host), C/D=0 (data phase) */
    drv->nsect  = (drv->nsect & ~0x03) | 0x02;  /* bit 0(C/D)=0, bit 1(I/O)=1 */
    drv->status = ATAPI_STAT_DRQ;
    drv->error  = 0;

    /* Update byte count registers */
    drv->lbam = (UINT8)(drv->atapi_drq_bytes);
    drv->lbah = (UINT8)(drv->atapi_drq_bytes >> 8);
    if (__builtin_expect(g_al_on, 0)) { g_al_tready = tsc_to_us(tsc_now()); g_al_blk = 1; }

    /* Bochs: packet_dma path kicks BMDMA; PIO path raises IRQ here. */
    if (!drv->atapi_packet_dma)
        ata_raise_irq(ch);
    else
        piix3_ide_atapi_kick((UINT8)(ch - channels));   /* §atapi-dma — moves now if the guest already started the BM */
}

/* §cd-pass — the packet under way to this computer's own drive (cd_pass.h). */
static UINT8          *g_pass_buf;
static cd_pass_shape_t g_pass_shape;
static UINT8           g_pass_sense[32];           /* what it said to the last one that failed, whole */
static BOOLEAN         g_pass_sense_on;
static void atapi_pass_go(ata_channel_t *ch, ata_drive_state_t *drv);

/* §mode-pages — open the next PIO data-out block of a MODE SELECT parameter
 * list: DRQ with interrupt reason C/D=0, I/O=0 (host→device) and INTRQ, the
 * shape of 86Box hdc_ide.c ide_atapi_callback PHASE_DATA_OUT.  The block is
 * what is left, capped by the byte count limit the host put in lbah:lbam for
 * the packet (kept as atapi_drq_bytes for the blocks after the first). */
static void atapi_data_out_block(ata_channel_t *ch, ata_drive_state_t *drv)
{
    UINT32 limit = drv->atapi_out_pos == 0
                 ? (((UINT32)drv->lbah << 8) | drv->lbam) : drv->atapi_drq_bytes;
    if (limit == 0 || limit == 0xFFFF)
        limit = 0xFFFE;
    UINT32 left = drv->atapi_out_total - drv->atapi_out_pos;

    drv->atapi_drq_bytes = (left < limit) ? left : limit;
    drv->atapi_drq_pos   = 0;
    drv->nsect  = (UINT8)(drv->nsect & ~0x03);     /* C/D=0, I/O=0 */
    drv->status = ATAPI_STAT_DRQ;
    drv->error  = 0;
    drv->lbam   = (UINT8)(drv->atapi_drq_bytes);
    drv->lbah   = (UINT8)(drv->atapi_drq_bytes >> 8);
    if (drv->atapi_packet_dma) {                   /* the bus master brings it all, as one stream */
        drv->atapi_drq_bytes = left;
        piix3_ide_atapi_kick((UINT8)(ch - channels));
        return;
    }
    ata_raise_irq(ch);
}

/* §mode-pages — apply a received MODE SELECT parameter list: 86Box
 * scsi_cdrom_phase_data_out GPCMD_MODE_SELECT_*, ATAPI branch (no block
 * descriptor).  A byte may change only where the changeable mask is non-zero,
 * and then the whole byte is taken, as there; a differing byte the mask
 * forbids, or a page outside the set, fails the command with INVALID FIELD IN
 * PARAMETER LIST.  Pages before the failing one stay applied (the reference
 * writes as it goes).  SP (save to non-volatile) is not modelled: the
 * reference writes page 0E to an NVR file then, and Win98's CD Player sends
 * SP=0. */
static void atapi_mode_select_done(ata_channel_t *ch, ata_drive_state_t *drv)
{
    const UINT32 total = drv->atapi_out_total;
    #define MSEL_B(i) ((UINT32)(i) < ATAPI_BUF_SIZE ? atapi_buf[(i)] : 0)
    UINT32 pos = (drv->atapi_cmd == ATAPI_CMD_MODE_SELECT_10) ? 8u : 4u;
    BOOLEAN error = FALSE;

    drv->atapi_out_total = 0;
    drv->atapi_out_pos   = 0;

    while (pos < total) {
        UINT8 page     = (UINT8)(MSEL_B(pos) & 0x3F);
        UINT8 page_len = (UINT8)MSEL_B(pos + 1);
        pos += 2;
        if (page_len == 0)
            continue;
        if (!atapi_ms_page_supported(page)) {
            error = TRUE;
            break;
        }
        for (UINT32 i = 0; i < page_len; i++) {
            UINT32 at  = i + 2;
            UINT8  chg = at < ATAPI_MS_PAGE_ROW ? atapi_ms_changeable[page][at] : 0;
            UINT8  old = at < ATAPI_MS_PAGE_ROW ? drv->ms_saved[page][at] : 0;
            UINT8  val = (UINT8)MSEL_B(pos + i);
            if (val == old)
                continue;
            if (!chg) {
                error = TRUE;
                break;
            }
            drv->ms_saved[page][at] = val;
        }
        if (error)
            break;
        pos += page_len;
    }
    #undef MSEL_B

    if (error)
        atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_PARAM_LIST);
    else
        atapi_cmd_nop(drv);
    atapi_cdda_output(drv);
    ata_raise_irq(ch);
}

/* One data-port word of a MODE SELECT parameter list. */
static void atapi_data_out16(ata_channel_t *ch, ata_drive_state_t *drv, UINT16 val)
{
    UINT32 p = drv->atapi_out_pos;
    UINT8 *to = drv->atapi_pass ? g_pass_buf : atapi_buf;
    const UINT32 cap = drv->atapi_pass ? CD_PASS_BUF : ATAPI_BUF_SIZE;
    if (p < cap)     to[p]     = (UINT8)val;
    if (p + 1 < cap) to[p + 1] = (UINT8)(val >> 8);
    drv->atapi_out_pos += 2;
    drv->atapi_drq_pos += 2;

    if (drv->atapi_out_pos >= drv->atapi_out_total) {
        if (drv->atapi_pass) atapi_pass_go(ch, drv);
        else                 atapi_mode_select_done(ch, drv);
    }
    else if (drv->atapi_drq_pos >= drv->atapi_drq_bytes)
        atapi_data_out_block(ch, drv);
}

/* ================================================================== */
/* One-shot command-completion timer                                   */
/*                                                                     */
/* A real drive cannot assert INTRQ before the OUT that wrote the      */
/* command register has retired: the media access has not started, let */
/* alone finished.  Raising it inside the write means the interrupt    */
/* lands before the driver has armed its wait state — the class of bug */
/* where an IRQ is lost or an ISR re-enters, and it reproduces as a    */
/* hang far from its cause.  Both references model the delay:          */
/* Bochs start_seek()/seek_timer() (harddrv.cc:3628/653), 86Box        */
/* ide_set_callback()/ide_callback() (hdc_ide.c:1009/2437).            */
/*                                                                     */
/* WHICH commands: the READs that hand the host a first buffer (READ  */
/* SECTOR(S), READ MULTIPLE, ATAPI READ(10)/(12)/CD), plus the non-data */
/* commands 86Box times even with no drive model (§nondata-bsy below: */
/* SEEK, RECALIBRATE, VERIFY, INIT DEV PARAMS, DIAGNOSTIC).  IDENTIFY, */
/* errors/aborts and every sector-boundary IRQ inside a transfer       */
/* already in progress complete immediately on the canon too.          */
/*                                                                     */
/* The image read itself stays where it was, at the command write:     */
/* that is Bochs's shape too (ide_read_sector runs right after         */
/* start_seek; only the status/IRQ transition waits).  Deferring the   */
/* read as well is 86Box's shape and buys nothing the guest can see.   */
/* ================================================================== */

/* Delays taken from 86Box's own arithmetic for the configuration our oracle
 * axis runs (`hdd_01_speed = ramdisk`, i.e. speed_preset == 0 — the branch a
 * drive with no timing model takes).  hdc_ide.c, IDE_TIME = 10.0 µs:
 *
 *   READ SECTOR(S)   HDD_OVERHEAD_TIME (hdd.c:33, 50 µs)
 *                    + ide_get_xfer_time(512) at its default PIO period
 *                      (10/3 MB/s → 153.6 µs)              ≈ 200 µs
 *   READ MULTIPLE    200 × IDE_TIME                         = 2000 µs
 *   ATAPI reads      200 × IDE_TIME (the `type != IDE_HDD` branch) = 2000 µs
 *
 * ★Not 50 µs alone (86Box's RAM-disk overhead constant): that is shorter than
 * the path from the command write to the driver arming its wait state, so the
 * drive would beat the driver and the Award BIOS wait loop would rarely run.
 * A period-accurate seek/rotation model (86Box's preset table) is a separate
 * step; these are its no-model floor. */
#define ATA_DELAY_READ_US           200ull
#define ATA_DELAY_READ_MULTIPLE_US  2000ull

/* §write-bsy (2026-12-11) — PIO WRITE SECTOR(S) 의 섹터마다: 마지막 워드가 들어오면 BSY, 그 뒤에 IRQ.
 *   86Box ide_write_data (hdc_ide.c): pos >= 512 → atastat = BSY, 콜백 = hdd_timing_write (ramdisk 프리셋
 *   = HDD_OVERHEAD_TIME 50 µs) + ide_get_xfer_time(512) (153.6 µs) ≈ 200 µs — 읽기와 같은 산술.  WRITE MULTIPLE 은
 *   그 프리셋에서 인라인이다 (그대로 둔다).  QEMU 도 섹터마다 AIO 완료 뒤에야 IRQ 를 낸다.
 *   ★즉답이면 Win98 ESDI_506 의 IRQ14 처리기가 다음 섹터의 rep outsw 를 «처리기 안에서» 곧장 다시 받아,
 *   쓰기 몰림 (64 섹터 명령이 잇달아 · 1.6 s) 동안 게스트가 인터럽트 문맥 밖으로 못 나온다 → 지연 처리
 *   (SB16 DMA 버퍼 다시 채우기) 가 안 돌아 부팅음의 한 버퍼가 되풀이 (§sb16-loop · HV 에서 쓰기 한 워드 = exit 하나라
 *   섹터당 ≈2.4 ms).  `ATA_WRITE_BSY=0` = 예전 (즉답) · `=<µs>` = 길이 (시험용). */
#define ATA_DELAY_WRITE_US          200ull
#define ATA_DELAY_ATAPI_READ_US     2000ull

/* §nondata-bsy — 데이터 없는 명령도 «즉답» 이면 안 되는 것이 둘 있다.
 *
 * 실 Award BIOS 는 0x91 INIT DEV PARAMS · 0x90 DEVICE DIAGNOSTIC 을 낸 뒤 상태가
 * BSY 인 동안 포트 0x61(리프레시 토글)로 지연 루프를 돈다 (정본의 다음 상태 읽기 =
 * 80).  즉시 DRDY(50)로 답하면 그 루프를 안 타고 BIOS 체크포인트가 갈린다.
 *
 * ★값은 정본의 산술을 그대로 가져온다 (86Box hdc_ide.c, IDE_TIME = 10 µs):
 *   WIN_SPECIFY            = 30 × IDE_TIME
 *   WIN_DRIVE_DIAGNOSTICS  = 200 × IDE_TIME (보드 콜백)
 *
 * ★반대로 **0xE3 IDLE / 0xEF SET FEATURES 는 여기 넣지 않는다** — 정본도 BSY 를
 * 세운 뒤 콜백을 «인라인» 으로 부르고, 다음 상태 읽기가 곧바로 50 이다. */
#define ATA_DELAY_SPECIFY_US        300ull
#define ATA_DELAY_DIAGNOSTIC_US     2000ull

/* ★SEEK · RECALIBRATE · VERIFY 도 같은 부류다 — 정본(ramdisk 프리셋)도 시간을 준다:
 *   WIN_SEEK ... 0x7f · WIN_RECAL ... 0x1f   = 100 × IDE_TIME
 *   WIN_VERIFY                               = hdd_timing_read (프리셋 0 → HDD_OVERHEAD_TIME 50 µs)
 *                                              + ide_get_xfer_time(2) (≈ 0.6 µs)
 * 즉답이면 이 시간을 재는 게스트(디스크 벤치의 탐색·접근 시간)가 0 을 얻는다. */
#define ATA_DELAY_SEEK_US           1000ull
#define ATA_DELAY_VERIFY_US         51ull

typedef enum {
    ATA_PEND_NONE = 0,
    ATA_PEND_PIO_READ,      /* publish `status_done` (DRQ set), then IRQ      */
    ATA_PEND_PIO_ERR,       /* load_next_sector already set the error status  */
    ATA_PEND_ATAPI_READY,   /* hand off to ready_to_send_atapi()              */
    ATA_PEND_NONDATA,       /* §nondata-bsy: publish status_done, then IRQ    */
    ATA_PEND_DIAGNOSTIC,    /* §nondata-bsy: 0x90 — BOTH drives come out BSY  */
    ATA_PEND_PIO_WRITE,     /* §write-bsy: sector written — publish status_done, then IRQ */
    ATA_PEND_ATAPI_TRAY,    /* §cd-tray: BSY until this computer's own drive opened or refused */
    ATA_PEND_ATAPI_PASS,    /* §cd-pass: BSY until it has done the guest's packet */
} ata_pending_t;

/* Host-side state, deliberately OUTSIDE the snapshotted channel struct: a
 * timer-wheel registration is not guest state and must not ride along in a
 * snapshot (fdc.c keeps fdc_timer_handle out for the same reason). */
static struct {
    int           handle;      /* wheel handle, -1 = nothing pending */
    ata_pending_t what;
    UINT8         drive;       /* drive selected when the command was issued */
    UINT8         status_done;
    UINT16        polls;       /* ATA_PEND_ATAPI_TRAY: looks left */
} ata_pend[ATA_NUM_CHANNELS] = { { -1, ATA_PEND_NONE, 0, 0, 0 },
                                 { -1, ATA_PEND_NONE, 0, 0, 0 } };
#define ATA_TRAY_POLL_US 20000ull
#define ATA_TRAY_POLLS   400u          /* 8 s: Windows gives the command 10 */

static void ata_cancel_completion(UINT8 idx)
{
    if (idx >= ATA_NUM_CHANNELS) return;
    if (ata_pend[idx].handle >= 0) {
        timer_unregister(ata_pend[idx].handle);
        ata_pend[idx].handle = -1;
    }
    ata_pend[idx].what = ATA_PEND_NONE;
}

/* §media-pull — a live eject/swap is about to destroy this drive's CD backend
 * (host thread, vCPU parked; disk.c).  Nothing may keep reading the old disc:
 * staged/prefetched chunks of it are dropped (atapi_stage_reset also waits out
 * the worker), and a read still in flight on this drive is marked to fail at
 * its next step — the completion timer or the next sector load, both on the
 * vCPU — instead of resuming on whatever disc is in by then. */
void ata_cd_media_pulled(UINT8 channel, UINT8 drive)
{
    if (channel >= ATA_NUM_CHANNELS || drive >= ATA_DRIVES_PER_CH)
        return;
    ata_drive_state_t *d = &channels[channel].drive[drive];
    cd_backend_t *cd = get_cd_backend(d);
    pio_ctx_t *was = P;                  /* called with the guest stopped (setup UI / debug port) */
    pio_sel(channel);
    if (cd && (P->atapi_rd[0].cd == cd || P->atapi_rd[1].cd == cd)) {
        atapi_stage_reset();
        P->atapi_rd[0].cd = P->atapi_rd[1].cd = NULL;
    }
    P = was;
    BOOLEAN first_pending = ata_pend[channel].what == ATA_PEND_ATAPI_READY &&
                            (ata_pend[channel].drive & (ATA_DRIVES_PER_CH - 1)) == drive;
    /* Data phase of a read: atapi_remaining_blocks alone outlives an aborted
     * read, so the command and DRQ must say a read is still being drained. */
    BOOLEAN draining = d->atapi_remaining_blocks > 0 && (d->status & ATA_STAT_DRQ) &&
                       (d->atapi_cmd == ATAPI_CMD_READ_10 || d->atapi_cmd == ATAPI_CMD_READ_12 ||
                        d->atapi_cmd == ATAPI_CMD_READ_CD);
    if (first_pending || draining) {
        d->cd_media_pulled = TRUE;
        serial_printf("[ATA] media-pull: ch=%u drv=%u 의 읽기 (cmd=%x 남은 %u) 가 오류로 끝난다\n",
                      (UINT64)channel, (UINT64)drive, (UINT64)d->atapi_cmd, (UINT64)d->atapi_remaining_blocks);
    }
}

static void ata_completion_fire(void *arg, UINT64 sched);
/* §cd-pass — the drive is done with the guest's packet: its data, or its sense. */
static void atapi_pass_answer(ata_channel_t *ch, ata_drive_state_t *drv)
{
    const UINT8 *sense;
    UINT8 key, asc, ascq;
    const UINT32 n = cd_pass_result(&key, &asc, &ascq, &sense);
    if (key) {
        atapi_cmd_error(drv, key, asc);
        drv->ascq = ascq;
        __builtin_memcpy(g_pass_sense, sense, sizeof g_pass_sense);
        g_pass_sense_on = TRUE;
    } else if (n) {
        init_send_atapi_command(drv, drv->atapi_pkt[0], n, n, FALSE);
        drv->atapi_buf_len = n;
        drv->atapi_pass    = TRUE;
        ready_to_send_atapi(ch, drv);
        return;
    } else atapi_cmd_nop(drv);
    ata_raise_irq(ch);
}
/* Publish the completion the armed command was waiting for. */
static void ata_complete_now(UINT8 idx)
{
    pio_sel(idx);
    ata_channel_t *ch = &channels[idx];
    ata_pending_t what = ata_pend[idx].what;
    ata_drive_state_t *drv = &ch->drive[ata_pend[idx].drive & (ATA_DRIVES_PER_CH - 1)];
    ata_pend[idx].what = ATA_PEND_NONE;

    switch (what) {
    case ATA_PEND_PIO_READ: {
        BOOLEAN err;
        if (!pio_first_finish(&err)) {
            /* §disk-async — 호스트가 아직이다: BSY 그대로, 게스트 시간으로 조금 뒤 다시 본다 */
            if (!g_turbo) {   /* §turbo — G 를 세우고 기다린다: 폴링하면 호스트 읽기 동안 G 만 달려 디스크가 게스트에게 한없이 느려진다 */
                ata_pend[idx].what = ATA_PEND_PIO_READ;
                ata_pend[idx].handle = timer_register_bsp(ata_completion_fire, (void *)(UINTN)idx, ATA_POLL_US);
                if (ata_pend[idx].handle >= 0) break;
            }
            ata_pend[idx].what = ATA_PEND_NONE;            /* 휠이 찼다 — 여기서 기다린다 */
            disk_io_wait(&P->pio_rd[P->pio_cur]);
            pio_first_finish(&err);
        }
        if (!err) drv->status = ata_pend[idx].status_done;
        ata_raise_irq(ch);
        break; }
    case ATA_PEND_PIO_ERR:
        /* status/error were set by load_next_sector — only the IRQ waited */
        ata_raise_irq(ch);
        break;
    case ATA_PEND_ATAPI_READY: {
        BOOLEAN err;
        if (drv->cd_media_pulled) {     /* §media-pull — 첫 덩어리를 기다리던 중 디스크가 빠졌다 */
            atapi_read_pulled(ch, drv);
            break;
        }
        if (!atapi_first_finish(drv, &err)) {
            /* §disk-async — CD 가 아직이다: BSY 그대로 조금 뒤 다시 */
            if (!g_turbo) {   /* §turbo — 위와 같다 */
                ata_pend[idx].what = ATA_PEND_ATAPI_READY;
                ata_pend[idx].handle = timer_register_bsp(ata_completion_fire, (void *)(UINTN)idx, ATA_POLL_US);
                if (ata_pend[idx].handle >= 0) break;
            }
            ata_pend[idx].what = ATA_PEND_NONE;
            disk_io_wait(&P->atapi_rd[P->atapi_cur]);
            atapi_first_finish(drv, &err);
        }
        if (err) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        ready_to_send_atapi(ch, drv);
        break; }
    case ATA_PEND_ATAPI_TRAY: {
        const host_tray_t t = host_optical_tray_state();
        if (t == HOST_TRAY_BUSY && ata_pend[idx].polls) {
            ata_pend[idx].polls--;
            ata_pend[idx].what   = ATA_PEND_ATAPI_TRAY;
            ata_pend[idx].handle = timer_register_bsp(ata_completion_fire, (void *)(UINTN)idx, ATA_TRAY_POLL_US);
            if (ata_pend[idx].handle >= 0) break;
            ata_pend[idx].what = ATA_PEND_NONE;            /* the wheel is full: answered now, as «done» */
        }
        if (t == HOST_TRAY_REFUSED) {                      /* what a locked drive says: MEDIUM REMOVAL PREVENTED */
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, 0x53);
            drv->ascq = 0x02;
        } else atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break; }
    case ATA_PEND_ATAPI_PASS: {
        if (!cd_pass_done()) {
            const UINT16 n = ata_pend[idx].polls < 0xFFFF ? ++ata_pend[idx].polls : 0xFFFF;
            if (g_turbo) usleep(1000);                     /* §turbo — the guest's clock must not run away from the drive's */
            ata_pend[idx].what   = ATA_PEND_ATAPI_PASS;
            ata_pend[idx].handle = timer_register_bsp(ata_completion_fire, (void *)(UINTN)idx, n < 20 ? 100u : n < 200 ? 1000u : 10000u);
            if (ata_pend[idx].handle >= 0) break;
            ata_pend[idx].what = ATA_PEND_NONE;
            while (!cd_pass_done()) usleep(1000);          /* the wheel is full */
        }
        atapi_pass_answer(ch, drv);
        break; }
    case ATA_PEND_NONDATA:
    case ATA_PEND_PIO_WRITE:
        drv->status = ata_pend[idx].status_done;
        ata_raise_irq(ch);
        break;
    case ATA_PEND_DIAGNOSTIC:
        /* 0x90 은 «드라이브별» 명령이 아니다 — 채널의 두 장치가 함께 자가진단을
         * 끝내고 함께 BSY 에서 나온다.  시그니처도 여기서 놓는다: BSY 인 동안은
         * 게스트가 태스크파일을 못 읽으므로 «명령 시점» 과 구별되지 않지만,
         * 실제 순서(진단이 끝나야 시그니처가 선다)를 코드가 그대로 말하게 둔다. */
        for (UINT8 i = 0; i < ATA_DRIVES_PER_CH; i++) {
            ata_drive_state_t *d = &ch->drive[i];
            if (!d->disk) continue;
            if (is_cdrom(d)) set_atapi_signature(d);
            else             set_ata_signature(d);
            d->status = ATA_STAT_DRDY | ATA_STAT_SKC;
        }
        ata_raise_irq(ch);
        break;
    default:
        break;
    }
}

static void ata_completion_fire(void *arg, UINT64 sched)
{
    (void)sched;
    UINT8 idx = (UINT8)(UINTN)arg;
    if (idx >= ATA_NUM_CHANNELS) return;
    /* One-shot: off the wheel before acting, so the completion path is free to
     * arm a new one (mirrors fdc_timer_fire). */
    ata_pending_t what = ata_pend[idx].what;
    if (ata_pend[idx].handle >= 0) {
        timer_unregister(ata_pend[idx].handle);
        ata_pend[idx].handle = -1;
    }
    if (what == ATA_PEND_NONE) return;
    ata_complete_now(idx);
}

/* Arm the completion, leaving the drive BSY until it fires. */
static void ata_arm_completion(ata_channel_t *ch, ata_pending_t what,
                               UINT8 status_done, UINT64 delay_us)
{
    UINT8 idx = (UINT8)(ch - channels);
    ata_cancel_completion(idx);
    ata_pend[idx].what        = what;
    ata_pend[idx].drive       = selected_drive(ch);
    ata_pend[idx].status_done = status_done;
    ata_pend[idx].handle      = timer_register_bsp(ata_completion_fire,
                                                   (void *)(UINTN)idx,
                                                   delay_us);
    if (ata_pend[idx].handle < 0) {
        /* Wheel full — degrade to the old immediate completion rather than
         * leaving the drive BSY forever.  Louder than a silent stall. */
        serial_printf("[ata] ch%u: no timer slot, completing inline\n", (UINT64)idx);
        ata_complete_now(idx);
    }
}

/* ================================================================== */
/* ATAPI packet command dispatcher                                    */
/* ================================================================== */
/* Why a packet command was not executed — "SCSI-only" and "unknown" are not
 * the same thing.
 *
 * ★SCSI-only opcodes are REJECTED BY CONTRACT, not by omission.  A CD-ROM
 * answers them on a SCSI bus and refuses them on ATAPI, and the reference does
 * exactly that: 86Box marks them SCSI_ONLY in `scsi_cdrom_command_flags[]` and
 * `scsi_cdrom_pre_execution_check` answers ILLEGAL OPCODE the moment one
 * arrives with `bus_type < CDROM_BUS_SCSI`.  (Win95 setup probes with 0x2F
 * VERIFY(10); a period ATAPI drive says no and the guest carries on.)
 *
 * ★Everything else really is a hole in us until proven otherwise, so it keeps
 * the loud line.
 *
 * The list is a COPY of the reference's table (scsi/scsi_cdrom.c).  It is small
 * and these opcodes are frozen history, but it is still a copy — if the two
 * ever disagree, that file is the original. */
static BOOLEAN atapi_scsi_only(UINT8 op)
{
    switch (op) {
        case 0x01:                      /* REZERO UNIT            */
        case 0x0D:                      /* SEEK (6), vendor       */
        case 0x13:                      /* VERIFY (6)             */
        case 0x22:                      /* SET LIMITS             */
        case 0x26:                      /* vendor                 */
        case 0x2F:                      /* VERIFY (10)            */
        case 0xAF:                      /* VERIFY (12)            */
        case 0xEB:
            return TRUE;
        default:
            break;
    }
    return (op >= 0xC0 && op <= 0xCD) || (op >= 0xD8 && op <= 0xDE) ||
           (op >= 0xE0 && op <= 0xE1) || (op >= 0xE3 && op <= 0xE9) ||
           (op >= 0xED && op <= 0xEE);
}


/* ------------------------------------------------------------------ */
/* §dvd — the drive model and DVD-ROM media (each drive its type)        */
/*                                                                      */
/* Ported from 86Box scsi_cdrom.c GET CONFIGURATION / READ DVD STRUCTURE */
/* and cdrom.c cdrom_read_dvd_structure, so agreeing with 86Box is not   */
/* independent evidence.  ★One deliberate difference: 86Box refuses a DVD */
/* image in a CD drive (CD_STATUS_DVD_REJECTED, not ready); ours keeps    */
/* reading it as a big CD, which is what the default drive always did.   */
/* ------------------------------------------------------------------ */
#define ATAPI_CMD_GET_CONFIGURATION   0x46
#define ATAPI_CMD_GET_EVENT_STATUS    0x4A
#define ATAPI_CMD_READ_DVD_STRUCTURE  0xAD
#define ATAPI_ASC_INV_FIELD_IN_CMD    0x24
#define ATAPI_ASC_INCOMPATIBLE_FORMAT 0x30
#define DVD_LAYER_0_SECTORS           0x00210558u  /* 86Box cdrom.h */


/* Returns the byte count to send, 0 after an error was raised. */
static UINT32 atapi_get_configuration(ata_drive_state_t *drv, cd_backend_t *cd, const UINT8 *pkt)
{
    mmc_err_t e = { 0, 0 };
    UINT32 n = mmc_get_configuration(cd, pkt, atapi_buf, &e);     /* §mmc-shared — mmc.c */
    if (!n && e.key) atapi_cmd_error(drv, e.key, e.asc);
    return n;
}

/* The guest's packet (and its data, when it brings any) to the drive; BSY until that answers. */
static void atapi_pass_go(ata_channel_t *ch, ata_drive_state_t *drv)
{
    drv->atapi_out_total = 0;
    drv->atapi_out_pos   = 0;
    if (!cd_pass_send(drv->atapi_pkt, &g_pass_shape)) {
        atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, 0x04);
        drv->ascq = 0x01;
        ata_raise_irq(ch);
        return;
    }
    drv->status = ATA_STAT_BSY;
    ata_pend[(UINT8)(ch - channels)].polls = 0;
    ata_arm_completion(ch, ATA_PEND_ATAPI_PASS, 0, 100);
}
static void atapi_pass_begin(ata_channel_t *ch, ata_drive_state_t *drv)
{
    const cd_pass_shape_t *s = &g_pass_shape;
    g_pass_buf = cd_pass_buf();
    if (!g_pass_buf || s->len > CD_PASS_BUF) {
        /* still on the last one (the guest gave up waiting and reset us) · more than any program asks at a time */
        if (!g_pass_buf) { atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, 0x04); drv->ascq = 0x01; }
        else atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
        ata_raise_irq(ch);
        return;
    }
    if (!s->out || !s->len) { atapi_pass_go(ch, drv); return; }
    drv->atapi_pass      = TRUE;
    drv->atapi_cmd       = drv->atapi_pkt[0];
    drv->atapi_out_total = s->len;
    drv->atapi_out_pos   = 0;
    drv->atapi_buf_len   = 0;
    atapi_data_out_block(ch, drv);
}

/* The DVD structure read into atapi_buf.  Returns the bytes to send, 0 after an error. */
static UINT32 atapi_read_dvd_structure(ata_drive_state_t *drv, cd_backend_t *cd, const UINT8 *pkt)
{
    mmc_err_t e = { 0, 0 };
    UINT32 n = mmc_read_dvd_structure(cd, pkt, atapi_buf, &e);    /* §mmc-shared — mmc.c */
    if (!n && e.key) atapi_cmd_error(drv, e.key, e.asc);
    return n;
}

/* §cd-ua — the opcodes the switch in atapi_exec_packet implements (86Box
 * IMPLEMENTED); the rest fail ILLEGAL OPCODE ahead of the UA check.  Keep in
 * step with that switch. */
static BOOLEAN atapi_op_implemented(UINT8 op)
{
    switch (op) {
        case ATAPI_CMD_TEST_UNIT_READY:  case ATAPI_CMD_REQUEST_SENSE:
        case ATAPI_CMD_INQUIRY:          case ATAPI_CMD_READ_CAPACITY:
        case ATAPI_CMD_READ_10:          case ATAPI_CMD_READ_12:
        case ATAPI_CMD_READ_TOC:         case ATAPI_CMD_MODE_SENSE_6:
        case ATAPI_CMD_MODE_SENSE_10:    case ATAPI_CMD_MODE_SELECT_6:
        case ATAPI_CMD_MODE_SELECT_10:   case ATAPI_CMD_START_STOP_UNIT:
        case ATAPI_CMD_PREVENT_ALLOW:    case ATAPI_CMD_SEEK:
        case ATAPI_CMD_READ_SUBCHANNEL:  case ATAPI_CMD_MECHANISM_STATUS:
        case ATAPI_CMD_READ_CD:          case ATAPI_CMD_READ_DISC_INFO:
        case ATAPI_CMD_PLAY_AUDIO_10:    case ATAPI_CMD_PLAY_AUDIO_12:
        case ATAPI_CMD_PLAY_AUDIO_MSF:   case ATAPI_CMD_PAUSE_RESUME:
        case ATAPI_CMD_STOP_PLAY_SCAN:
        case ATAPI_CMD_GET_CONFIGURATION: case ATAPI_CMD_READ_DVD_STRUCTURE:
        case ATAPI_CMD_GET_EVENT_STATUS:
            return TRUE;
        default:
            return FALSE;
    }
}

static void atapi_exec_packet(ata_channel_t *ch, ata_drive_state_t *drv)
{
    UINT8 *pkt = drv->atapi_pkt;
    UINT8 atapi_command = pkt[0];
    cd_backend_t *cd = get_cd_backend(drv);

    ata_n_pkt++;
    ata_last_pkt = atapi_command;
    /* §atapi-log — ATAPI_LOG=<n>: CD 를 붙일 때마다(삽입·교체·꺼내기) 그 뒤 패킷 n 개를 시리얼에 — DEBUG_MODE 없이.
     *   «삽입을 게스트가 알아챘나» (TUR → NOT READY → UA → REQUEST SENSE → 다시 읽기) 를 판마다 같은 줄로 대조한다. */
    if (__builtin_expect(g_atapi_log_left != 0, 0)) {
        g_atapi_log_left--;
        serial_printf("[ATAPI-LOG] ata%u-%u us=%lu dma=%u op=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x · 전 sense=%x/%02x tr=%d ua=%d present=%d\n",
                      (UINT64)(ch - channels), (UINT64)(drv - ch->drive), tsc_to_us(tsc_now()), (UINT64)drv->atapi_packet_dma, (UINT64)pkt[0], (UINT64)pkt[1], (UINT64)pkt[2], (UINT64)pkt[3], (UINT64)pkt[4],
                      (UINT64)pkt[5], (UINT64)pkt[6], (UINT64)pkt[7], (UINT64)pkt[8], (UINT64)pkt[9],
                      (UINT64)drv->sense_key, (UINT64)drv->asc, (INT64)drv->cd_transition, (INT64)drv->cd_ua,
                      (INT64)(cd && cd->is_media_present(cd)));
        g_al_on = TRUE; g_al_t0 = tsc_to_us(tsc_now()); g_al_tready = 0; g_al_blk = 0; g_al_sync = 0; g_al_rdus = 0;
        g_al_limit = ((UINT32)drv->lbah << 8) | drv->lbam;
    }
    /* DSK: ATAPI packet timeline (capped) — does the guest keep asking
     * the CD for video data after playback stalls, and with what result? */
    { static UINT32 n;
      if (debug_class_is_on(DBG_CLS_DISK) && n < 400u) { n++;
          debug_printf(DBG_CLS_DISK, "[ATAPI] t=%d op=%02x pkt=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x sense=%02x/%02x\n",
              (UINT64)pic_debug_tick(), (UINT64)atapi_command, (UINT64)pkt[0], (UINT64)pkt[1], (UINT64)pkt[2], (UINT64)pkt[3],
              (UINT64)pkt[4], (UINT64)pkt[5], (UINT64)pkt[6], (UINT64)pkt[7], (UINT64)pkt[8],
              (UINT64)pkt[9], (UINT64)pkt[10], (UINT64)drv->sense_key, (UINT64)drv->asc); } }
    if (atapi_command == ATAPI_CMD_READ_10 || atapi_command == ATAPI_CMD_READ_12)
        ata_n_read++;

    /* §cd-ua — 86Box scsi_cdrom_pre_execution_check, in its order.  An opcode
     * we do not implement fails ILLEGAL OPCODE (default below) before any of
     * this, so it neither consumes a UA nor clears the sense.
     *
     * A pending UNIT ATTENTION fails exactly ONE command that cannot pass it
     * (cd_ua 1 -> 2), and the next command other than REQUEST SENSE drops it
     * (2 -> 0) whether or not the guest ever read it.  One failure, not a
     * latch: a DOS CD driver that never sends REQUEST SENSE loses one command
     * to it and carries on.
     *
     * While a disc is playing or paused the drive is ready and the transition
     * is left alone (86Box skip_ready_check). */
    BOOLEAN ready = TRUE;
    if (drv->cd_transition && drv->cd_empty_until && tsc_now() >= drv->cd_empty_until &&
        !(atapi_command == ATAPI_CMD_REQUEST_SENSE && drv->sense_key != ATAPI_SENSE_NONE))      /* that asks about the failure before */
        atapi_insert(drv);                              /* §cd-swap-time: the new disc is in */
    /* §cd-pass — a stored sense, a pending «new disc» are told here before the real drive is asked again */
    drv->atapi_pass = FALSE;
    const BOOLEAN playing_ = cd && cdda_current_backend() == cd && (cdda_is_playing() || cdda_is_paused());
    const BOOLEAN pass = cd_pass_wants(cd, pkt, playing_, TRUE, &g_pass_shape) &&
                         !(atapi_command == ATAPI_CMD_REQUEST_SENSE && (drv->sense_key || drv->cd_ua || drv->cd_transition));
    if (pass || atapi_op_implemented(atapi_command)) {
        /* 86Box ALLOW_UA: 03 · 12 · 46 · 4A (GET CONFIGURATION was missing here until 2026-11-29) */
        BOOLEAN allow_ua = atapi_command == ATAPI_CMD_REQUEST_SENSE ||
                           atapi_command == ATAPI_CMD_INQUIRY ||
                           atapi_command == ATAPI_CMD_GET_CONFIGURATION ||
                           atapi_command == ATAPI_CMD_GET_EVENT_STATUS;
        BOOLEAN present  = cd && cd->is_media_present(cd);
        if (cd && cdda_current_backend() == cd && (cdda_is_playing() || cdda_is_paused())) {
            ready = TRUE;
        } else if (drv->cd_transition) {
            if (atapi_empty_drive_op(atapi_command)) {
                ready = FALSE;
                if (!drv->cd_empty_until && (atapi_command == ATAPI_CMD_TEST_UNIT_READY || atapi_command == ATAPI_CMD_REQUEST_SENSE ||
                                             atapi_command == ATAPI_CMD_GET_EVENT_STATUS))
                    drv->cd_empty_until = tsc_now() + cd_swap_us() * tsc_per_us;
            } else {
                atapi_insert(drv);
                ready = present;
            }
        } else {
            ready = present;
            if (!present && drv->cd_out_unseen && (atapi_command == ATAPI_CMD_TEST_UNIT_READY || atapi_command == ATAPI_CMD_REQUEST_SENSE ||
                                                   atapi_command == ATAPI_CMD_GET_EVENT_STATUS)) {
                drv->cd_out_unseen = FALSE;
                drv->cd_out_until  = tsc_now() + cd_swap_us() * tsc_per_us;
            }
        }

        /* Not ready: the UA only marks disc changes, no reason to keep it. */
        if (!ready && drv->cd_ua > 0)
            drv->cd_ua = 0;

        if (drv->cd_ua == 1) {
            if (!allow_ua) {
                drv->cd_ua = 2;
                atapi_unit_attention(drv);
                ata_raise_irq(ch);
                return;
            }
        } else if (drv->cd_ua == 2) {
            if (atapi_command != ATAPI_CMD_REQUEST_SENSE)
                drv->cd_ua = 0;
        }

        /* Every command but REQUEST SENSE starts from clear sense — a success
         * leaves 00/00/00 behind, not the last failure.  Not the UA: that is
         * cd_ua, not the sense bytes. */
        if (atapi_command != ATAPI_CMD_REQUEST_SENSE) {
            drv->sense_key = ATAPI_SENSE_NONE;
            drv->asc       = 0;
            drv->ascq      = 0;
            g_pass_sense_on = FALSE;
        }
    }
    if (pass && ready) {
        if (playing_) cdda_stop();
        atapi_pass_begin(ch, drv);
        return;
    }

    switch (atapi_command) {

    case ATAPI_CMD_TEST_UNIT_READY:
        if (ready)
            atapi_cmd_nop(drv);
        else
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
        ata_raise_irq(ch);
        break;

    case ATAPI_CMD_REQUEST_SENSE: {
        UINT8 alloc_len = pkt[4];
        init_send_atapi_command(drv, atapi_command, 18, alloc_len, FALSE);

        for (UINTN i = 0; i < ATAPI_BUF_SIZE && i < 18; i++)
            atapi_buf[i] = 0;

        atapi_buf[0]  = 0x70 | (1 << 7);  /* Current errors, valid */
        atapi_buf[2]  = drv->sense_key;
        atapi_buf[7]  = 10;               /* Additional sense length */
        atapi_buf[12] = drv->asc;
        atapi_buf[13] = drv->ascq;
        /* §cd-ua — 86Box scsi_cdrom_request_sense, in its order.  Audio play
         * status first: a completed play over a stored error says 05/00/13;
         * with no stored error, a play in progress says 05/00/11 and a paused
         * — or completed (86Box's own mapping) — one 05/00/12.  Else a UA is
         * reported when the stored sense is nothing or NOT READY; reporting
         * it ends it.  The stored sense itself stays (the next other command
         * clears it).  (86Box moves a transition on to UNIT ATTENTION here: §cd-swap-time.) */
        BOOLEAN ours      = cd && cdda_current_backend() == cd;
        BOOLEAN playing   = ours && cdda_is_playing() && !cdda_is_paused();
        BOOLEAN paused    = ours && cdda_is_playing() && cdda_is_paused();
        BOOLEAN completed = ours && !cdda_is_playing() && cdda_play_completed();
        if (drv->sense_key != ATAPI_SENSE_NONE && completed) {
            atapi_buf[2]  = ATAPI_SENSE_ILLEGAL_REQUEST;
            atapi_buf[12] = ATAPI_ASC_AUDIO_PLAY_OPERATION;
            atapi_buf[13] = ATAPI_ASCQ_AUDIO_PLAY_COMPLETED;
        } else if (drv->sense_key == ATAPI_SENSE_NONE && (playing || paused || completed)) {
            atapi_buf[2]  = ATAPI_SENSE_ILLEGAL_REQUEST;
            atapi_buf[12] = ATAPI_ASC_AUDIO_PLAY_OPERATION;
            atapi_buf[13] = playing ? ATAPI_ASCQ_AUDIO_PLAY_IN_PROGRESS
                                    : ATAPI_ASCQ_AUDIO_PLAY_PAUSED;
        } else if (drv->cd_ua && (drv->sense_key == ATAPI_SENSE_NONE ||
                                  drv->sense_key == ATAPI_SENSE_NOT_READY)) {
            atapi_buf[2]  = ATAPI_SENSE_UNIT_ATTENTION;
            atapi_buf[12] = ATAPI_ASC_MEDIUM_CHANGED;
            atapi_buf[13] = 0;
        }
        if (atapi_buf[2] == ATAPI_SENSE_UNIT_ATTENTION)
            drv->cd_ua = 0;
        if (g_pass_sense_on && cd && cd->real && atapi_buf[2] == drv->sense_key) {
            /* the drive's own words, once — «being erased: so much of it done», asked for again and again, is new each time */
            for (UINT8 i = 3; i < 18; i++) if (i != 7) atapi_buf[i] = g_pass_sense[i];
            g_pass_sense_on = FALSE;
            drv->sense_key = ATAPI_SENSE_NONE; drv->asc = drv->ascq = 0;
        }

        drv->atapi_buf_len = 18;

        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_GET_CONFIGURATION:
    case ATAPI_CMD_READ_DVD_STRUCTURE: {
        UINT32 n = (atapi_command == ATAPI_CMD_GET_CONFIGURATION)
                 ? atapi_get_configuration(drv, cd, pkt)
                 : atapi_read_dvd_structure(drv, cd, pkt);
        if (n == 0) {
            if (!(drv->status & ATA_STAT_ERR))
                atapi_cmd_nop(drv);      /* zero allocation length */
            ata_raise_irq(ch);
            break;
        }
        init_send_atapi_command(drv, atapi_command, n, n, FALSE);
        drv->atapi_buf_len = n;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_INQUIRY: {
        UINT8 alloc_len = pkt[4];
        init_send_atapi_command(drv, atapi_command, 36, alloc_len, FALSE);

        for (UINTN i = 0; i < 36; i++)
            atapi_buf[i] = 0;

        atapi_buf[0] = 0x05;   /* CD-ROM */
        atapi_buf[1] = 0x80;   /* Removable */
        atapi_buf[2] = 0x00;   /* ISO, ECMA, ANSI version */
        atapi_buf[3] = 0x21;   /* ATAPI-2, response data format */
        atapi_buf[4] = 31;     /* Additional length (total 36) */

        /* Vendor ID (bytes 8-15) */
        static const char vendor[] = "OSADAPT ";
        for (int i = 0; i < 8; i++)
            atapi_buf[8 + i] = vendor[i];

        /* Product ID (bytes 16-31) */
        /* ★Never «Virtual» here: SafeDisc 1 (대항해시대Ⅳ PK, 1.45.011) asks the
         * drive for INQUIRY through ASPI and refuses a product name containing
         * it, any case — «CD가 들어 있지 않습니다» / «Cannot locate the CD-ROM».
         * Vendor and the IDENTIFY model do not matter; the product name does. */
        const char *product = cd_drive_is_writer(drv_cd(drv)) ? "DVD-RW DRIVE    " : mmc_drive_is_dvd(drv_cd(drv)) ? "DVD-ROM DRIVE   " : "CD-ROM DRIVE    ";
        for (int i = 0; i < 16; i++)
            atapi_buf[16 + i] = (UINT8)product[i];

        /* Product revision (bytes 32-35) */
        static const char rev[] = "0.1 ";
        for (int i = 0; i < 4; i++)
            atapi_buf[32 + i] = rev[i];

        drv->atapi_buf_len = 36;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_READ_CAPACITY: {
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        init_send_atapi_command(drv, atapi_command, 8, 8, FALSE);

        UINT32 max_lba = cd->sector_count - 1;
        atapi_buf[0] = (max_lba >> 24) & 0xFF;
        atapi_buf[1] = (max_lba >> 16) & 0xFF;
        atapi_buf[2] = (max_lba >> 8)  & 0xFF;
        atapi_buf[3] = (max_lba)       & 0xFF;
        atapi_buf[4] = (CD_SECTOR_SIZE >> 24) & 0xFF;
        atapi_buf[5] = (CD_SECTOR_SIZE >> 16) & 0xFF;
        atapi_buf[6] = (CD_SECTOR_SIZE >> 8)  & 0xFF;
        atapi_buf[7] = (CD_SECTOR_SIZE)       & 0xFF;

        drv->atapi_buf_len = 8;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_READ_10:
    case ATAPI_CMD_READ_12: {
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }

        UINT32 lba = ((UINT32)pkt[2] << 24) | ((UINT32)pkt[3] << 16)
                    | ((UINT32)pkt[4] << 8)  | pkt[5];

        UINT32 transfer_length;
        if (atapi_command == ATAPI_CMD_READ_10)
            transfer_length = ((UINT32)pkt[7] << 8) | pkt[8];
        else
            transfer_length = ((UINT32)pkt[6] << 24) | ((UINT32)pkt[7] << 16)
                            | ((UINT32)pkt[8] << 8)  | pkt[9];

        /* sector_count is one past the last LBA.  These two used to compare with it as if it
         * were the last one, so a read at the end reached the backend and failed as «medium
         * not present» (02/3A) — a driver probing the end of the disc saw an empty drive. */
        if (lba >= cd->sector_count) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_LBA_OUT_OF_RANGE);
            ata_raise_irq(ch);
            break;
        }
        if ((UINT64)lba + transfer_length > cd->sector_count)
            transfer_length = cd->sector_count - lba;

        if (transfer_length == 0) {
            atapi_cmd_nop(drv);
            ata_raise_irq(ch);
            break;
        }

        /* §cd-live — a real drive has no data in an audio track (and would try for seconds). */
        if (cd->real && cd_lba_is_audio_track(cd, lba)) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_ILLEGAL_MODE_FOR_TRACK);
            ata_raise_irq(ch);
            break;
        }

        /* The drive has one head: a data read ends audio play (reference
         * scsi_cdrom.c: "Any of these commands stop the audio playing"). */
        cdda_stop();
        init_send_atapi_command(drv, atapi_command,
                                transfer_length * CD_SECTOR_SIZE,
                                transfer_length * CD_SECTOR_SIZE, TRUE);
        drv->atapi_remaining_blocks = transfer_length;
        drv->atapi_next_lba = lba;
        atapi_start_read(drv, cd, FALSE);   /* §disk-async */
        /* Bochs routes READ(10)/READ(12) through start_seek → seek_timer →
         * ready_to_send_atapi; the non-READ packet commands below hand off
         * immediately, which is why the delay sits here and not inside
         * ready_to_send_atapi (11 callers share that). */
        ata_arm_completion(ch, ATA_PEND_ATAPI_READY, 0, ATA_DELAY_ATAPI_READ_US);
        break;
    }

    case ATAPI_CMD_READ_TOC: {
        /* §mmc-shared — the TOC is built in mmc.c (the virtio-scsi CD answers from the same code). */
        UINT16 alloc_len = ((UINT16)pkt[7] << 8) | pkt[8];
        mmc_err_t e = { 0, 0 };
        UINTN toc_len = mmc_read_toc(cd, pkt, atapi_buf, &e);
        if (!toc_len) {
            atapi_cmd_error(drv, e.key, e.asc);
            ata_raise_irq(ch);
            break;
        }

        init_send_atapi_command(drv, atapi_command, (UINT32)toc_len, alloc_len, FALSE);
        drv->atapi_buf_len = toc_len;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_MODE_SENSE_6:
    case ATAPI_CMD_MODE_SENSE_10: {
        UINT16 alloc_len;
        if (atapi_command == ATAPI_CMD_MODE_SENSE_10)
            alloc_len = ((UINT16)pkt[7] << 8) | pkt[8];
        else
            alloc_len = pkt[4];

        UINT8 pc = pkt[2] >> 6;
        UINT8 page_code = pkt[2] & 0x3F;

        /* Medium type must describe the disc actually loaded: 0x01 = 120mm
         * CD-ROM data only, 0x03 = data and audio combined, 0x70 = no disc.
         * We answered a constant 0x12 — not a medium type MMC defines at all.
         * 86Box derives it the same way (scsi_cdrom_command MODE SENSE: 1 for
         * a data-only CD, 3 for audio or mixed-mode).  Audio track = ADR/CTRL
         * with the data bit (0x04) clear. */
        UINT8 medium_type = 0x70;
        if (atapi_media_in(drv, cd)) {
            medium_type = 0x01;
            for (UINT8 i = 0; i < cd->track_count; i++)
                if ((cd->tracks[i].adr_ctrl & 0x04) == 0) { medium_type = 0x03; break; }
        }

        /* MODE SENSE(6) and MODE SENSE(10) carry DIFFERENT parameter headers:
         * 6 = 4 bytes (mode data length is one byte, len-1; medium type at
         * byte 1), 10 = 8 bytes (length is two bytes, len-2; medium type at
         * byte 2).  The page data therefore starts at a different offset.
         * See mode_sense_header(); 86Box splits the two the same way
         * (scsi_cdrom_command: mode_sense(dev, buf, 4, ...) vs (..., 8, ...)). */
        BOOLEAN ms10 = (atapi_command == ATAPI_CMD_MODE_SENSE_10);
        UINTN   hdr  = ms10 ? 8 : 4;

        /* §mode-pages — the page set and contents follow the reference's
         * tables (see atapi_ms_default above); a page outside its set is
         * INVALID FIELD IN CDB for every page control, as there. */
        if (!atapi_ms_page_supported(page_code)) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
            ata_raise_irq(ch);
            break;
        }

        for (UINTN i = 0; i < hdr; i++)
            atapi_buf[i] = 0;
        UINTN data_len = atapi_mode_sense_pages(drv, atapi_buf, hdr, pc, page_code);

        /* Mode Data Length reports what the guest actually receives: clamp
         * to the allocation first, then fill the field from the clamped
         * size — 86Box does `len = MIN(len, alloc_length)` and only then
         * writes the header.  An allocation of 0 transfers nothing there. */
        if (data_len > alloc_len)
            data_len = alloc_len;
        if (data_len == 0) {
            atapi_cmd_nop(drv);
            ata_raise_irq(ch);
            break;
        }
        mode_sense_header(atapi_buf, ms10, data_len, medium_type);

        init_send_atapi_command(drv, atapi_command, (UINT32)data_len, alloc_len, FALSE);
        drv->atapi_buf_len = data_len;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_MODE_SELECT_6:
    case ATAPI_CMD_MODE_SELECT_10: {
        /* §mode-pages — the parameter list arrives in a PIO data-out phase
         * and is applied when its last byte is in (atapi_mode_select_done).
         * 86Box scsi_cdrom_command GPCMD_MODE_SELECT_*: the length is the
         * CDB's parameter list length, and 0 completes at once. */
        UINT32 len = (atapi_command == ATAPI_CMD_MODE_SELECT_10)
                   ? (((UINT32)pkt[7] << 8) | pkt[8]) : pkt[4];
        if (len == 0) {
            atapi_cmd_nop(drv);
            ata_raise_irq(ch);
            break;
        }
        drv->atapi_cmd       = atapi_command;
        drv->atapi_out_total = len;
        drv->atapi_out_pos   = 0;
        drv->atapi_buf_len   = 0;
        atapi_data_out_block(ch, drv);
        break;
    }

    case ATAPI_CMD_START_STOP_UNIT: {
        BOOLEAN LoEj  = (pkt[4] >> 1) & 1;
        BOOLEAN Start = pkt[4] & 1;
        /* Stop (Start=0) and eject (LoEj=1, Start=0) spin the disc down, which
         * ends audio play — reference scsi_cdrom.c GPCMD_START_STOP_UNIT.
         * An image has no tray, so nothing else happens; a disc in this
         * computer's own drive comes out of it (§cd-tray) — unless the guest
         * locked it (MMC: 05/53/02). */
        if (LoEj && !Start && cd && cd->real && drv->cd_locked) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, 0x53);
            drv->ascq = 0x02;
            ata_raise_irq(ch);
            break;
        }
        if (!Start)
            cdda_stop();
        if (LoEj && disk_cd_tray(cd, !Start) && !Start) {
            /* The guest hears what the drive did: a locked drive refuses the command, it does not say «done» and keep
             * the disc (box: the desktop may be using it). */
            drv->status = ATA_STAT_BSY;
            ata_pend[(UINT8)(ch - channels)].polls = ATA_TRAY_POLLS;
            ata_arm_completion(ch, ATA_PEND_ATAPI_TRAY, 0, ATA_TRAY_POLL_US);
            break;
        }
        atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;
    }

    case ATAPI_CMD_PREVENT_ALLOW:
        if (atapi_media_in(drv, cd)) {
            drv->cd_locked = pkt[4] & 1;
            atapi_cmd_nop(drv);
        } else {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
        }
        ata_raise_irq(ch);
        break;

    case ATAPI_CMD_SEEK: {
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        UINT32 lba = ((UINT32)pkt[2] << 24) | ((UINT32)pkt[3] << 16)
                    | ((UINT32)pkt[4] << 8)  | pkt[5];
        if (lba > cd->sector_count) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_LBA_OUT_OF_RANGE);
            ata_raise_irq(ch);
            break;
        }
        cdda_stop();                    /* a seek ends audio play (reference GPCMD_SEEK_10) */
        atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;
    }

    case ATAPI_CMD_READ_SUBCHANNEL: {
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        BOOLEAN sub_q = (pkt[2] >> 6) & 1;
        BOOLEAN sub_msf = (pkt[1] >> 1) & 1;   /* CDB byte 1 bit 1: MSF address format */
        UINT16 alloc_len = ((UINT16)pkt[7] << 8) | pkt[8];
        UINTN ret_len = 4;  /* header only */

        /* Audio status byte (atapi_buf[1]):
         *   0x11 playing, 0x12 paused, 0x13 completed,
         *   0x14 stopped due to error, 0x15 no current audio status.
         * Pulled from the cdda module so DOS / Win audio CD players
         * see live playback state instead of a constant zero. */
        UINT8 audio_status;
        if (cdda_is_playing())      audio_status = cdda_is_paused() ? 0x12 : 0x11;
        else if (cdda_play_completed()) audio_status = 0x13;
        else                        audio_status = 0x15;

        atapi_buf[0] = 0;
        atapi_buf[1] = audio_status;
        atapi_buf[2] = 0;
        atapi_buf[3] = 0;

        if (sub_q) {
            UINT8 data_format = pkt[3];
            if (data_format == 1) {
                /* CD-ROM Current Position — 16 bytes total.  ADR/CTRL
                 * and current track come from the backend's tracks[]
                 * walk against the live cdda LBA (or 0 if idle). */
                ret_len = 16;
                UINT32 abs_lba = cdda_is_playing() ? cdda_current_lba() : 0;
                UINT8  adr_ctrl = 0x14;
                UINT8  trk = 1;
                UINT32 track_start = 0;
                UINT8  index = 1;
                /* §cd-pregap — INDEX 00 counts for the track it leads into, and
                 * there the relative time counts down to that track's start. */
                int ti = cd_track_at(cd, abs_lba, &index);
                if (ti >= 0) {
                    adr_ctrl    = cd->tracks[ti].adr_ctrl;
                    trk         = cd->tracks[ti].number;
                    track_start = cd->tracks[ti].start_lba;
                }
                UINT32 rel_lba = (abs_lba >= track_start)
                                ? (abs_lba - track_start) : (track_start - abs_lba);
                /* §cd-subq — a drive answers from the Q it is reading.  When the image
                 * carries the disc's own subchannel, its mode-1 Q (CRC good) gives the
                 * track · index · relative time as the disc has them (a dump's own
                 * quirks included).  Absolute time stays the LBA's. */
                if (cdda_is_playing() && cd->read_sub) {
                    UINT8 raw[96], q[12];
                    if (cd_backend_read_sub(cd, abs_lba, raw)) {
                        cd_sub_extract_q(raw, q);
                        #define BCD2BIN_(b) ((UINT32)((b) >> 4) * 10 + ((b) & 0x0F))
                        if (cd_subq_crc_ok(q) && (q[0] & 0x0F) == 1 && q[1] != 0xAA) {
                            adr_ctrl = (UINT8)(((q[0] & 0x0F) << 4) | (q[0] >> 4));
                            trk      = (UINT8)BCD2BIN_(q[1]);
                            index    = (UINT8)BCD2BIN_(q[2]);
                            rel_lba  = (BCD2BIN_(q[3]) * 60 + BCD2BIN_(q[4])) * 75 + BCD2BIN_(q[5]);
                        }
                        #undef BCD2BIN_
                    }
                }
                atapi_buf[4]  = 1;          /* format */
                atapi_buf[5]  = adr_ctrl;
                atapi_buf[6]  = trk;
                atapi_buf[7]  = index;
                if (sub_msf) {
                    /* MSF must match the READ TOC convention: absolute address carries
                     * the +150 (2-second) lead-in offset, relative address does not.
                     * A raw-LBA answer here (while the TOC is MSF) makes MCI CDAudio's
                     * position math inconsistent → "parameter out of range" on play. */
                    UINT32 abs_m = abs_lba + 150;
                    atapi_buf[8]  = 0;
                    atapi_buf[9]  = (UINT8)((abs_m / 75) / 60);
                    atapi_buf[10] = (UINT8)((abs_m / 75) % 60);
                    atapi_buf[11] = (UINT8)( abs_m % 75);
                    atapi_buf[12] = 0;
                    atapi_buf[13] = (UINT8)((rel_lba / 75) / 60);
                    atapi_buf[14] = (UINT8)((rel_lba / 75) % 60);
                    atapi_buf[15] = (UINT8)( rel_lba % 75);
                } else {
                    atapi_buf[8]  = (UINT8)((abs_lba >> 24) & 0xFF);
                    atapi_buf[9]  = (UINT8)((abs_lba >> 16) & 0xFF);
                    atapi_buf[10] = (UINT8)((abs_lba >> 8)  & 0xFF);
                    atapi_buf[11] = (UINT8)( abs_lba        & 0xFF);
                    /* §cd-pregap — in INDEX 00 the LBA-form relative address is
                     * negative (frames until the track start); MSF counts down. */
                    UINT32 rel_l = index == 0 ? (UINT32)(-(INT32)rel_lba) : rel_lba;
                    atapi_buf[12] = (UINT8)((rel_l >> 24) & 0xFF);
                    atapi_buf[13] = (UINT8)((rel_l >> 16) & 0xFF);
                    atapi_buf[14] = (UINT8)((rel_l >> 8)  & 0xFF);
                    atapi_buf[15] = (UINT8)( rel_l        & 0xFF);
                }
            } else if (data_format == 2 || data_format == 3) {
                ret_len = 24;
                atapi_buf[4] = data_format;
                if (data_format == 3) {
                    atapi_buf[5] = 0x14;
                    atapi_buf[6] = 1;
                }
                atapi_buf[8] = 0;  /* No UPC/ISRC */
                for (UINTN i = 9; i < 24; i++)
                    atapi_buf[i] = 0;
            } else {
                atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
                ata_raise_irq(ch);
                break;
            }
        }

        /* Sub-channel Data Length (bytes 2-3) = bytes that FOLLOW the 4-byte
         * header, so it is only known once the format branch above picked
         * ret_len.  We left it hardcoded 0 while returning 12 bytes of Q data;
         * 86Box reports 0x000c here. */
        atapi_buf[2] = (UINT8)((ret_len - 4) >> 8);
        atapi_buf[3] = (UINT8)((ret_len - 4) & 0xFF);

        init_send_atapi_command(drv, atapi_command, (UINT32)ret_len, alloc_len, FALSE);
        drv->atapi_buf_len = ret_len;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_MECHANISM_STATUS: {
        UINT16 alloc_len = ((UINT16)pkt[8] << 8) | pkt[9];
        init_send_atapi_command(drv, atapi_command, 8, alloc_len, FALSE);

        for (UINTN i = 0; i < 8; i++)
            atapi_buf[i] = 0;
        atapi_buf[5] = 1;  /* One slot */

        drv->atapi_buf_len = 8;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_READ_CD: {
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        UINT32 lba = ((UINT32)pkt[2] << 24) | ((UINT32)pkt[3] << 16)
                    | ((UINT32)pkt[4] << 8)  | pkt[5];
        UINT32 transfer_length = ((UINT32)pkt[6] << 16) | ((UINT32)pkt[7] << 8) | pkt[8];
        /* §cd-da-user — an audio sector is all user data: 2352 bytes whichever main-channel bits are set with it (MMC READ CD).
         * Windows' digital CD playback asks that way (expected type 001b).  Written back so every later step sees one form. */
        {   const UINT8 want = (pkt[1] >> 2) & 7;
            const BOOLEAN audio = cd_lba_is_audio_track(cd, lba);
            if (want == 1 && !audio && cd->track_count) {
                atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_ILLEGAL_MODE_FOR_TRACK);
                ata_raise_irq(ch);
                break;
            }
            if (audio && (pkt[9] & 0x10)) pkt[9] |= 0xF8;
        }
        UINT8 transfer_req = pkt[9];
        UINT8 sub_sel = pkt[10] & 0x07;     /* §cd-subq — 0 none · 1 raw P-W · 2 formatted Q · 4 R-W */

        /* R-W (100b) is refused: page 2A byte 5 says R-W is not supported. */
        if (sub_sel != 0 && sub_sel != 1 && sub_sel != 2) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
            ata_raise_irq(ch);
            break;
        }
        if (transfer_length == 0 || ((transfer_req & 0xF8) == 0 && sub_sel == 0)) {
            atapi_cmd_nop(drv);
            ata_raise_irq(ch);
            break;
        }

        BOOLEAN audio_raw = ((transfer_req & 0xF8) == 0xF8);
        if (!audio_raw && (transfer_req & 0xF8) != 0x10 && (transfer_req & 0xF8) != 0) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
            ata_raise_irq(ch);
            break;
        }
        /* Audio raw mode requires a backend with raw-frame support.
         * Without it (ISO / image / MODE1/2048 cue) the audio data
         * isn't on disc and we report ILLEGAL_REQUEST. */
        if (audio_raw && !cd->read_raw) {
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
            ata_raise_irq(ch);
            break;
        }

        UINT32 main_bytes, sub_bytes;
        read_cd_layout(pkt, &main_bytes, &sub_bytes);
        UINT32 sector_bytes = main_bytes + sub_bytes;
        cdda_stop();                    /* a read ends audio play — see READ(10) */
        init_send_atapi_command(drv, atapi_command,
                                transfer_length * sector_bytes,
                                transfer_length * sector_bytes, TRUE);
        drv->atapi_remaining_blocks = transfer_length;
        drv->atapi_next_lba = lba;
        atapi_start_read(drv, cd, audio_raw);   /* §disk-async */
        ata_arm_completion(ch, ATA_PEND_ATAPI_READY, 0,
                           ATA_DELAY_ATAPI_READ_US);      /* Bochs: 0xBE via seek_timer */
        break;
    }

    case ATAPI_CMD_GET_EVENT_STATUS: {
        /* ★§gesn (2026-11-29) — GET EVENT STATUS NOTIFICATION, polled, media class only (86Box scsi_cdrom ·
         *   QEMU cmd_get_event_status_notification).  Linux's sr polls it for media changes (it logged «cmd 0x4a NOT
         *   IMPLEMENTED» at every boot).  Layout = MMC (and QEMU): event header length big-endian, byte 5 = media
         *   status (bit 1 present · bit 0 tray open).  86Box writes the length little-endian and byte 5 = 1 («power
         *   status») — MMC's «tray open» — so its layout is not copied.  The NEW MEDIA event is our 86Box-modelled
         *   unit attention (cd_ua · not consumed here — ALLOW_UA); an empty drive (or one mid-change, cd_transition)
         *   answers NO CHANGE · media absent, as QEMU (86Box's MEDIA REMOVAL on every poll of an empty drive would
         *   read as a fresh change each time).  No CHECK_READY: it answers with no disc in. */
        if (!(pkt[1] & 0x01)) {                     /* asynchronous mode — not supported (allowed by MMC) */
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
            ata_raise_irq(ch);
            break;
        }
        UINT16 alloc_len = ((UINT16)pkt[7] << 8) | pkt[8];
        BOOLEAN in = atapi_media_in(drv, cd);
        UINT32 used;
        for (UINTN i = 0; i < 8; i++) atapi_buf[i] = 0;
        atapi_buf[3] = 1u << 4;                     /* supported event classes: media (class 4) */
        if (pkt[4] & (1u << 4)) {
            atapi_buf[2] = 4;                       /* notification class: media */
            atapi_buf[4] = (in && drv->cd_ua) ? 2 : 0;   /* NEW MEDIA · NO CHANGE */
            atapi_buf[5] = in ? 0x02 : 0x00;        /* media present */
            used = 8;
        } else {
            atapi_buf[2] = 0x80;                    /* NEA — no event available */
            used = 4;
        }
        atapi_buf[1] = (UINT8)(used - 4);           /* event data length, BE16 */
        if (alloc_len == 0) { atapi_cmd_nop(drv); ata_raise_irq(ch); break; }
        init_send_atapi_command(drv, atapi_command, used, alloc_len, FALSE);
        drv->atapi_buf_len = used < alloc_len ? used : alloc_len;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_READ_DISC_INFO: {
        /* Standard CD-only response — disc complete, single session,
         * first/last track from backend, disc type CD-DA/CD-ROM (0x00).
         * Window cut by host's alloc length (CDB[7..8] BE16). */
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        UINT16 alloc_len = ((UINT16)pkt[7] << 8) | pkt[8];
        if (alloc_len == 0) { atapi_cmd_nop(drv); ata_raise_irq(ch); break; }
        if (alloc_len > 34) alloc_len = 34;
        init_send_atapi_command(drv, atapi_command, 34, alloc_len, FALSE);
        mmc_read_disc_info(cd, atapi_buf);      /* §mmc-shared — mmc.c */
        drv->atapi_buf_len = 34;
        ready_to_send_atapi(ch, drv);
        break;
    }

    case ATAPI_CMD_PLAY_AUDIO_10: {
        /* CDB: pkt[2..5] = start LBA (BE), pkt[7..8] = transfer length
         * (sectors).  Hand off to cdda_play; backends without raw-frame
         * support (read_raw == NULL) reject internally. */
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        UINT32 lba = ((UINT32)pkt[2] << 24) | ((UINT32)pkt[3] << 16)
                   | ((UINT32)pkt[4] << 8)  | pkt[5];
        UINT32 len = ((UINT32)pkt[7] << 8)  | pkt[8];
        if (len == 0) { atapi_cmd_nop(drv); ata_raise_irq(ch); break; }
        atapi_cdda_output(drv);   /* page 0E ports for this play (§mode-pages) */
        if (!cd_lba_is_audio_track(cd, lba))
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST,
                            ATAPI_ASC_ILLEGAL_MODE_FOR_TRACK);
        else if (!cdda_play(cd, lba, lba + len))
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
        else
            atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;
    }

    case ATAPI_CMD_PLAY_AUDIO_12: {
        /* CDB: pkt[2..5] = start LBA (BE32), pkt[6..9] = transfer length
         * (sectors, BE32).  Wider-LBA form of PLAY_AUDIO_10; used by titles
         * that bypass MSCDEX with their own ATAPI driver and by later-MMC
         * drives where the 10-byte form is obsolete. */
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        UINT32 lba = ((UINT32)pkt[2] << 24) | ((UINT32)pkt[3] << 16)
                   | ((UINT32)pkt[4] << 8)  | pkt[5];
        UINT32 len = ((UINT32)pkt[6] << 24) | ((UINT32)pkt[7] << 16)
                   | ((UINT32)pkt[8] << 8)  | pkt[9];
        if (len == 0) { atapi_cmd_nop(drv); ata_raise_irq(ch); break; }
        atapi_cdda_output(drv);   /* page 0E ports for this play (§mode-pages) */
        if (!cd_lba_is_audio_track(cd, lba))
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST,
                            ATAPI_ASC_ILLEGAL_MODE_FOR_TRACK);
        else if (!cdda_play(cd, lba, lba + len))
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
        else
            atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;
    }

    case ATAPI_CMD_PLAY_AUDIO_MSF: {
        /* CDB: pkt[3..5] = start MSF, pkt[6..8] = end MSF (M:S:F each).
         * MSF→LBA: (m*60+s)*75 + f − 150 (the 2-second pre-gap offset). */
        if (!atapi_media_in(drv, cd)) {
            atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
            ata_raise_irq(ch);
            break;
        }
        INT32 start = ((INT32)pkt[3] * 60 + pkt[4]) * 75 + pkt[5] - 150;
        INT32 end   = ((INT32)pkt[6] * 60 + pkt[7]) * 75 + pkt[8] - 150;
        if (start < 0) start = 0;
        if (end <= start) { atapi_cmd_nop(drv); ata_raise_irq(ch); break; }
        atapi_cdda_output(drv);   /* page 0E ports for this play (§mode-pages) */
        if (!cd_lba_is_audio_track(cd, (UINT32)start))
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST,
                            ATAPI_ASC_ILLEGAL_MODE_FOR_TRACK);
        else if (!cdda_play(cd, (UINT32)start, (UINT32)end))
            atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_INV_FIELD_IN_CDB);
        else
            atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;
    }

    case ATAPI_CMD_PAUSE_RESUME:
        /* CDB byte 8, bit 0: 1 = Resume, 0 = Pause. */
        cdda_pause((pkt[8] & 1) == 0);
        atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;

    case ATAPI_CMD_STOP_PLAY_SCAN:
        cdda_stop();
        atapi_cmd_nop(drv);
        ata_raise_irq(ch);
        break;

    default:
        /* Same answer to the guest either way (ILLEGAL REQUEST / ILLEGAL
         * OPCODE, which is what the reference sends too) — only the log
         * differs, because only the reader needs to tell them apart. */
        if (atapi_scsi_only(atapi_command))
            serial_printf("  [ATAPI] cmd 0x%02x refused — SCSI-only opcode over "
                          "ATAPI (the reference refuses it too)\n",
                          (UINT64)atapi_command);
        else
            serial_printf("  [ATAPI] cmd 0x%02x NOT IMPLEMENTED — if a guest "
                          "depends on it, that is a gap in us\n",
                          (UINT64)atapi_command);
        atapi_cmd_error(drv, ATAPI_SENSE_ILLEGAL_REQUEST, ATAPI_ASC_ILLEGAL_OPCODE);
        ata_raise_irq(ch);
        break;
    }
}

/* ================================================================== */
/* Command handling                                                   */
/* ================================================================== */


/* Matches Bochs bx_hard_drive_c::command_aborted (harddrv.cc:3193).  DSC is set
 * on both drive kinds — see the ATAPI_STAT_* note above. */
static void command_aborted(ata_channel_t *ch, ata_drive_state_t *drv, UINT8 cmd)
{
    (void)cmd;
    drv->status = ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_ERR;
    drv->error  = 0x04;  /* ABRT */
    ata_raise_irq(ch);
}

/* A write command to a disk no write can land on (disk_is_writable — a read-only image or device): abort it
 * when it arrives.  The PIO and bus-master paths report a write done before the worker performs it
 * (§disk-async), so a refusal later could not reach the guest — it would see its data «written» and read
 * the old sectors back.  ABRT = the drive's answer to a command it will not do (command_aborted); the guest's
 * driver reports a write error. */
static BOOLEAN write_refused(ata_channel_t *ch, ata_drive_state_t *drv, UINT8 cmd)
{
    if (disk_is_writable(drv->disk)) return FALSE;
    static BOOLEAN noted;
    if (!noted) { noted = TRUE;
        serial_printf("[ata] ★쓰기 명령 %x 거절 (ABRT) — 디스크가 읽기 전용 (이후 같은 거절은 안 찍는다)\n", (UINT64)cmd); }
    command_aborted(ch, drv, cmd);
    return TRUE;
}

static void ata_exec_cmd(ata_channel_t *ch, UINT8 cmd)
{
    ata_drive_state_t *drv = cur_drive(ch);
    UINT8 idx = (UINT8)(ch - channels);
    drv->last_cmd = cmd;
    drv->error = 0;

    debug_printf(DBG_CLS_DISK,
        "ata exec_cmd ch=%d drv=%d cmd=%x features=%x nsect=%x\n",
        (UINT64)idx, (UINT64)selected_drive(ch), (UINT64)cmd,
        (UINT64)drv->features, (UINT64)drv->nsect);

    /* EXECUTE DEVICE DIAGNOSTIC (0x90) — ATA-4 §8.9.  Not a per-drive command:
     * BOTH devices on the channel run their self-test, selection returns to
     * device 0, and the Error register carries a DIAGNOSTIC CODE rather than
     * the usual error bits.  0x01 = "device 0 passed, device 1 passed or not
     * present" (0x81 would be device 1 failed; we never fail).
     *
     * We had no handler, so it fell into the abort default and a real Award
     * BIOS read the code as 0x04 — "device 0 sector-buffer error" — and printed
     * "Hard disk(s) Diagnosis fail" for a drive it had just detected correctly.
     * Handled AHEAD of the presence gate on purpose: this is also the one
     * command an absent-but-shadowed drive must still accept (86Box
     * hdc_ide.c:1788 carves out exactly this exception). */
    if (cmd == ATA_CMD_DIAGNOSTIC) {
        ch->device_reg &= (UINT8)~0x10;        /* selection back to device 0 */
        for (UINT8 i = 0; i < ATA_DRIVES_PER_CH; i++) {
            ata_drive_state_t *d = &ch->drive[i];
            d->error = 0x01;                   /* diagnostic code, not ABRT */
            if (!d->disk) continue;
            /* §nondata-bsy — 자가진단은 시간이 걸린다.  즉답하면 실 BIOS 의 대기
             * 루프가 통째로 안 돈다. */
            d->status = ATA_STAT_BSY;
        }
        ata_arm_completion(ch, ATA_PEND_DIAGNOSTIC, 0, ATA_DELAY_DIAGNOSTIC_US);
        return;
    }

    if (!drv->disk) {
        command_aborted(ch, drv, cmd);
        return;
    }

    /* ---- ATAPI (CD-ROM) drive ---- */
    if (is_cdrom(drv)) {
        if (__builtin_expect(g_atapi_log_left != 0, 0) && cmd != ATA_CMD_PACKET)   /* §atapi-log — the ATA side too (IDENTIFY · reset) */
            serial_printf("[ATAPI-LOG] ata%u-%u ATA cmd=%02x features=%02x nsect=%02x\n", (UINT64)(ch - channels),
                          (UINT64)(drv - ch->drive), (UINT64)cmd, (UINT64)drv->features, (UINT64)drv->nsect);
        switch (cmd) {
        case ATA_CMD_PACKET:
            /* PACKET command: prepare to receive 12-byte CDB */
            drv->atapi_packet_dma = drv->features & 1;
            drv->atapi_pkt_pos = 0;
            drv->atapi_out_total = 0;   /* an unfinished MODE SELECT is abandoned */
            drv->nsect = 0x01;  /* C/D=1, I/O=0 (command phase, host→device) */
            drv->status = ATAPI_STAT_DRQ;
            /* NOTE: no interrupt here (per ATA/ATAPI spec; Bochs harddrv.cc:2331) */
            return;

        case ATA_CMD_IDENTIFY_PACKET:
            /* Bochs harddrv.cc:2266 — raises IRQ after buffer filled. */
            build_identify_packet(drv);
            drv->pio_sects_left = 0;
            drv->pio_words_left = SECTOR_WORDS;
            drv->status = ATAPI_STAT_DRQ;
            ata_raise_irq(ch);
            return;

        case ATA_CMD_IDENTIFY:
            /* ATA IDENTIFY on ATAPI drive: abort and set ATAPI signature.
             * Bochs harddrv.cc:2134 — set_signature then command_aborted. */
            set_atapi_signature(drv);
            command_aborted(ch, drv, cmd);
            return;

        case ATA_CMD_DEVICE_RESET:
            /* DEVICE RESET (0x08) is MANDATORY on a PACKET device — ATA/ATAPI-4
             * §8.7.  Normal outputs: Error=01h (device passed), SectorCount=01h,
             * LBA Low=01h, LBA Mid=14h, LBA High=EBh, Status=00h, and the command
             * "shall not generate an interrupt".  Bochs harddrv.cc:2372 and 86Box
             * hdc_ide.c:2389 (WIN_SRST) both land on that same task file.
             *
             * ★Falling into the abort default below returned DRDY|ERR (0x41), and
             * that is a detection kill, not a cosmetic difference: a DOS ATAPI
             * driver that resets the device before probing (LG GSCDROM.SYS 1.24
             * does exactly this) reads ERR and concludes the drive is not ATAPI —
             * "No drives found, aborting installation" with the drive plainly
             * attached.  Status 0 here is the whole handshake. */
            set_atapi_signature(drv);
            drv->error  = 0x01;             /* device passed */
            drv->status = 0x00;             /* not even DRDY — spec's normal output */
            drv->atapi_pkt_pos         = 0;
            drv->atapi_total_remaining = 0;
            drv->atapi_out_total       = 0;
            drv->pio_words_left        = 0;
            drv->pio_sects_left        = 0;
            /* §cd-ua — 86Box device_reset = scsi_cdrom_reset: sense, UA and
             * transition all cleared.  (SRST does not touch them there.) */
            drv->sense_key     = ATAPI_SENSE_NONE;
            drv->asc           = 0;
            drv->ascq          = 0;
            drv->cd_ua         = 0;
            drv->cd_transition = FALSE;
            return;

        case ATA_CMD_SET_FEATURES:
        case ATA_CMD_CACHE_FLUSH:
            /* Bochs harddrv.cc:2354,2218 — flush/set-features raise IRQ. */
            drv->status = ATAPI_STAT_IDLE;
            ata_raise_irq(ch);
            return;

        default:
            /* All other ATA commands are invalid on ATAPI drives */
            command_aborted(ch, drv, cmd);
            return;
        }
    }

    /* ---- ATA (HDD) drive ---- */
    /* HDD command-completion status: DRDY | DSC (seek complete), with DRQ
     * added when host is expected to transfer data.  Bochs harddrv.cc
     * sets both bits together for all HDD command completions; without
     * DSC a polled IDE driver that gates on it (e.g. reading 0x50 to
     * confirm idle) would mis-classify our drive.  The ATAPI paths above
     * report the same bit via ATAPI_STAT_IDLE/_DRQ — see that note. */
    UINT8 hdd_idle = ATA_STAT_DRDY | ATA_STAT_SKC;
    UINT8 hdd_drq  = ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_DRQ;
    UINT16 count;

    switch (cmd) {
    case ATA_CMD_READ_PIO:
    case ATA_CMD_READ_EXT:
        /* Bochs harddrv.cc:648 → seek_timer → :660 raises IRQ when first
         * sector is in buffer. */
        count = drv->nsect ? drv->nsect : 256;
        drv->pio_lba = get_lba(ch, drv);
        drv->pio_sects_left = count;
        pio_start_read(drv);          /* §disk-async — 첫 묶음은 작업자가, 끝은 완료 타이머가 본다 */
        drv->pio_sects_left--;
        drv->pio_words_left = SECTOR_WORDS;
        drv->status = ATA_STAT_BSY;   /* BSY until the completion timer fires */
        ata_arm_completion(ch, ATA_PEND_PIO_READ, hdd_drq, ATA_DELAY_READ_US);
        break;

    case ATA_CMD_WRITE_PIO:
    case ATA_CMD_WRITE_EXT:
        /* Bochs harddrv.cc:2029 — WRITE command sets DRQ; host fills the
         * buffer; IRQ fires after each sector is written (see ata_data_write16). */
        if (write_refused(ch, drv, cmd)) return;
        count = drv->nsect ? drv->nsect : 256;
        drv->pio_lba = get_lba(ch, drv);
        drv->pio_sects_left = count;
        drv->pio_words_left = SECTOR_WORDS;
        pio_take(drv, "write");
        invalidate_pio_batch();
        P->batch_lba = drv->pio_lba;
        drv->status = hdd_drq;
        break;

    case ATA_CMD_READ_MULTIPLE:
        if (!drv->multi_count) {
            command_aborted(ch, drv, cmd);
            return;
        }
        count = drv->nsect ? drv->nsect : 256;
        drv->pio_lba = get_lba(ch, drv);
        drv->pio_sects_left = count;
        pio_start_read(drv);          /* §disk-async */
        drv->pio_sects_left--;
        drv->pio_words_left = SECTOR_WORDS;
        /* Initial block size = min(count, multi_count).  One sector
         * already in the buffer (just loaded), so set remaining to
         * (block - 1).  When this drops to 0 at a drain boundary and
         * there are more sectors to come, IRQ fires for next block. */
        {
            UINT8 first_block = (count > drv->multi_count)
                                  ? drv->multi_count
                                  : (UINT8)count;
            drv->pio_block_sects_left = (UINT8)(first_block - 1);
        }
        drv->status = ATA_STAT_BSY;   /* BSY until the completion timer fires */
        ata_arm_completion(ch, ATA_PEND_PIO_READ, hdd_drq, ATA_DELAY_READ_MULTIPLE_US);
        break;

    case ATA_CMD_WRITE_MULTIPLE:
        if (!drv->multi_count) {
            command_aborted(ch, drv, cmd);
            return;
        }
        if (write_refused(ch, drv, cmd)) return;
        count = drv->nsect ? drv->nsect : 256;
        drv->pio_lba = get_lba(ch, drv);
        drv->pio_sects_left = count;
        drv->pio_words_left = SECTOR_WORDS;
        pio_take(drv, "write");
        invalidate_pio_batch();
        P->batch_lba = drv->pio_lba;
        {
            UINT8 first_block = (count > drv->multi_count)
                                  ? drv->multi_count
                                  : (UINT8)count;
            drv->pio_block_sects_left = (UINT8)(first_block - 1);
        }
        drv->status = hdd_drq;
        break;

    case ATA_CMD_READ_DMA:
    case ATA_CMD_WRITE_DMA:
        /* BMDMA path — IRQ raised by ata_dma_complete on transfer finish. */
        if (cmd == ATA_CMD_WRITE_DMA && write_refused(ch, drv, cmd)) return;
        count = drv->nsect ? drv->nsect : 256;
        drv->dma_lba      = get_lba(ch, drv);
        drv->dma_count    = count;
        drv->dma_is_write = (cmd == ATA_CMD_WRITE_DMA);
        drv->dma_pending  = TRUE;
        drv->status = ATA_STAT_BSY;
        break;

    case ATA_CMD_IDENTIFY:
        /* Bochs harddrv.cc:2161 — raises IRQ after buffer filled. */
        build_identify(drv);
        drv->pio_sects_left = 0;
        drv->pio_words_left = SECTOR_WORDS;
        drv->status = hdd_drq;
        ata_raise_irq(ch);
        break;

    case ATA_CMD_IDENTIFY_PACKET:
        /* IDENTIFY PACKET on non-CD drive: abort. */
        command_aborted(ch, drv, cmd);
        break;

    case ATA_CMD_RECALIBRATE ... ATA_CMD_RECALIBRATE + 0x0F:
        /* 86Box hdc_ide.c WIN_RECAL ... 0x1f — BSY, then DRDY|DSC + IRQ (§nondata-bsy). */
        drv->status = ATA_STAT_BSY;
        ata_arm_completion(ch, ATA_PEND_NONDATA, hdd_idle, ATA_DELAY_SEEK_US);
        break;

    case ATA_CMD_SEEK ... ATA_CMD_SEEK + 0x0F: {
        /* 86Box hdc_ide.c WIN_SEEK ... 0x7f — BSY, then DRDY|DSC + IRQ, or IDNF for a
         * CHS target past the geometry (the sector number is ignored, as 86Box notes
         * a Phoenix BIOS implies).  No data moves: the backing store has no heads. */
        UINT8 done = hdd_idle;
        if (!(ch->device_reg & 0x40)) {
            UINT8 spt, heads;
            chs_geometry(drv, &spt, &heads);
            UINT16 cyl = ((UINT16)drv->lbah << 8) | drv->lbam;
            if (cyl >= disk_drive_cylinders(drv->disk) || (ch->device_reg & 0x0F) >= heads) {
                drv->error = 0x10;   /* IDNF */
                done = ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_ERR;
            }
        }
        drv->status = ATA_STAT_BSY;
        ata_arm_completion(ch, ATA_PEND_NONDATA, done, ATA_DELAY_SEEK_US);
        break;
    }

    case ATA_CMD_VERIFY:
    case ATA_CMD_VERIFY_ONCE:
        /* READ VERIFY SECTORS — READ SECTORS with the data transfer omitted:
         * the device checks the sectors are readable and reports through the
         * status/error registers only.  No DRQ, no data port involvement.
         *
         * ★This was the last thing standing between a real Award BIOS and a
         * booted disk.  Award verifies the boot drive during POST with 0x40;
         * we had no handler, it fell into the abort default (status 0x51 +
         * ABRT), the BIOS printed "Primary master hard disk fail" and then
         * INT 19h skipped the drive entirely — the boot attempt issued no read
         * command at all, only a device select, and ended in DISK BOOT FAILURE
         * on a disk that boots fine under SeaBIOS.
         *
         * Our backing store cannot report a media defect, so a verify that the
         * geometry can address always succeeds — 86Box hdc_ide.c (WIN_VERIFY)
         * takes the same position and only rejects the CHS-with-no-geometry
         * case.  ATAPI aborts, which the CD-ROM switch above already does. */
        if (!(ch->device_reg & 0x40) && drv->cur_spt == 0) {
            command_aborted(ch, drv, cmd);   /* CHS addressing, no geometry set */
        } else {
            drv->status = ATA_STAT_BSY;      /* §nondata-bsy — the canon times it */
            ata_arm_completion(ch, ATA_PEND_NONDATA, hdd_idle, ATA_DELAY_VERIFY_US);
        }
        break;

    case ATA_CMD_INIT_DEV_PARAMS:
        /* Bochs harddrv.cc:2122 — IRQ after init params completion.
         * §nondata-bsy — 완료까지 BSY.  기하는 지금 놓아도 된다: BSY 인 동안
         * 게스트는 IDENTIFY 로도 이 값을 못 물어본다. */
        drv->cur_spt   = drv->nsect;
        drv->cur_heads = (ch->device_reg & 0x0F) + 1;
        drv->status = ATA_STAT_BSY;
        ata_arm_completion(ch, ATA_PEND_NONDATA, hdd_idle, ATA_DELAY_SPECIFY_US);
        break;

    case ATA_CMD_SET_MULTIPLE:
        /* Bochs harddrv.cc:2246 — IRQ on success; abort on invalid. */
        if (drv->nsect == 0 || drv->nsect > 16 ||
            (drv->nsect & (drv->nsect - 1)) != 0) {
            command_aborted(ch, drv, cmd);
        } else {
            drv->multi_count = drv->nsect;
            drv->status = hdd_idle;
            ata_raise_irq(ch);
        }
        break;

    case ATA_CMD_CACHE_FLUSH:
    case ATA_CMD_SET_FEATURES:
        /* Bochs harddrv.cc:2354,2218 — IRQ after completion.
         * ★지연 없음이 맞다 — 86Box 도 BSY 를 세운 뒤 콜백을 인라인으로 부르고,
         * 실 BIOS 의 다음 상태 읽기가 곧바로 50 이다 (§nondata-bsy). */
        drv->status = hdd_idle;
        ata_raise_irq(ch);
        break;

    case ATA_CMD_IDLE:
    case ATA_CMD_IDLE_IMMEDIATE:
    case ATA_CMD_STANDBY:
    case ATA_CMD_STANDBY_IMMEDIATE:
        /* 전원관리 — ATA-4 §8.20/8.22.  캐시도 스핀다운도 모델링하지 않으므로 할
         * 일이 없지만, **abort 하면 안 된다**: 이것들은 mandatory 다 (실 Award
         * BIOS 가 0xE3 을 내고 0x50 을 기대한다).  86Box 는 BSY 를 세운 뒤 인라인
         * 완료(WIN_SETIDLE1)라 지연은 없다. */
        drv->status = hdd_idle;
        ata_raise_irq(ch);
        break;

    default:
        command_aborted(ch, drv, cmd);
        break;
    }
}

/* ================================================================== */
/* Data port — 16-bit read (called from string I/O bulk path too)     */
/* ================================================================== */

/* ATAPI data read: load CD blocks on demand, manage DRQ blocks.
 * Matches Bochs data-port read path at harddrv.cc:909 onward (case 0xa0).
 * IRQ is raised at each DRQ block boundary and at transfer completion. */
static UINT16 atapi_data_read16(ata_channel_t *ch, ata_drive_state_t *drv)
{
    cd_backend_t *cd = get_cd_backend(drv);
    const BOOLEAN pass = drv->atapi_pass;

    /* Load next CD block if buffer exhausted.  READ_CD with
     * transfer_req=0xF8 (raw audio) reads 2352-byte frames via
     * read_raw; everything else reads 2048-byte data sectors. */
    if (!pass && drv->atapi_buf_pos >= drv->atapi_buf_len) {
        if (drv->atapi_remaining_blocks > 0 && drv->cd_media_pulled) {
            /* §media-pull — 드라이브 버퍼에 이미 있던 섹터는 나갔다; 다음 섹터는 빠진 디스크다 */
            atapi_read_pulled(ch, drv);
            return 0xFFFF;
        }
        if (drv->atapi_remaining_blocks > 0 && cd) {
            BOOLEAN audio_raw =
                drv->atapi_cmd == ATAPI_CMD_READ_CD &&
                (drv->atapi_pkt[9] & 0xF8) == 0xF8;
            UINT32 main_b = CD_SECTOR_SIZE, sub_b = 0;    /* §cd-subq */
            if (drv->atapi_cmd == ATAPI_CMD_READ_CD) read_cd_layout(drv->atapi_pkt, &main_b, &sub_b);
            EFI_STATUS rs = EFI_SUCCESS;
            BOOLEAN raw_ = (BOOLEAN)(audio_raw && cd->read_raw);
            UINT64 al_t_ = g_al_on ? tsc_to_us(tsc_now()) : 0;
            if (main_b == 0) {
                /* sub-channel only: no frame to read */
            } else if (!atapi_take(drv, raw_)) {     /* §disk-async — 받아 둔 섹터가 없다: 동기로 읽는다 */
                disk_io_drain();
                rs = raw_ ? cd->read_raw(cd, drv->atapi_next_lba, 1, atapi_buf)
                          : cd->read_sectors(cd, drv->atapi_next_lba, 1, atapi_buf);
                if (g_al_on) g_al_sync++;
            }
            if (g_al_on) g_al_rdus += tsc_to_us(tsc_now()) - al_t_;
            if (sub_b) atapi_fill_sub(cd, drv->atapi_next_lba, drv->atapi_pkt[10] & 0x07);
            drv->atapi_buf_len = main_b + sub_b;
            /* §cd-edc — a raw READ CD of a DATA frame (sync, EDC/ECC asked for) is
             * held to the same check: 86Box (cdrom_readsector_raw → read_data
             * check=1, 03/11/06) and DOSBox-X (PR #3623, «Report bad sectors
             * recorded in raw CD images as ATAPI read errors», 03/11) both fail
             * it.  SafeDisc 1 reads its sectors this way — 대항해시대Ⅳ PK (1.45)
             * samples ~34 random LBAs in 0..10000 by READ CD after a READ of LBA
             * 800.  Audio frames have no sync and pass.  A real drive has judged
             * its sector itself: what it hands over is handed on. */
            if (!EFI_ERROR(rs) && raw_ && main_b && !cd->real && !cd_frame_edc_ok(atapi_buf)) rs = EFI_CRC_ERROR;
            if (EFI_ERROR(rs)) {
                /* §cd-edc — EDC failed: MEDIUM ERROR / UNRECOVERED READ ERROR, as a
                 * drive reports a sector ECC cannot fix.  Anything else = no disc. */
                if (rs == EFI_CRC_ERROR) {
                    drv->atapi_remaining_blocks = 0;
                    drv->atapi_total_remaining  = 0;
                    atapi_cmd_error(drv, ATAPI_SENSE_MEDIUM_ERROR, ATAPI_ASC_UNRECOVERED_READ);
                } else
                    atapi_cmd_error(drv, ATAPI_SENSE_NOT_READY, ATAPI_ASC_MEDIUM_NOT_PRESENT);
                ata_raise_irq(ch);
                return 0xFFFF;
            }
            drv->atapi_next_lba++;
            drv->atapi_remaining_blocks--;
            drv->atapi_buf_pos = 0;
        } else {
            return 0xFFFF;
        }
    }

    /* Read 16-bit word from buffer — past the frame, from its subchannel (§cd-subq;
     * both parts are even-sized, so a word never straddles them). */
    UINTN pos = drv->atapi_buf_pos;
    UINT16 word;
    UINT32 main_b_ = pass ? 0 : atapi_buf_main_len(drv);
    if (pass) word = pos + 1 < CD_PASS_BUF ? (UINT16)(g_pass_buf[pos] | ((UINT16)g_pass_buf[pos + 1] << 8)) : 0;
    else if (pos >= main_b_) { UINTN sp = pos - main_b_;
        word = sp + 1 < sizeof atapi_sub ? (UINT16)(atapi_sub[sp] | ((UINT16)atapi_sub[sp + 1] << 8)) : 0; }
    else word = (UINT16)atapi_buf[pos] | ((UINT16)atapi_buf[pos + 1] << 8);
    drv->atapi_buf_pos += 2;
    drv->atapi_drq_pos += 2;

    /* Check DRQ block completion */
    if (drv->atapi_drq_pos >= drv->atapi_drq_bytes) {
        drv->atapi_drq_pos = 0;
        drv->atapi_total_remaining -= drv->atapi_drq_bytes;

        if (drv->atapi_total_remaining > 0) {
            /* Bochs harddrv.cc:986 — next DRQ block, raise IRQ. */
            if (drv->atapi_total_remaining < drv->atapi_drq_bytes)
                drv->atapi_drq_bytes = drv->atapi_total_remaining;

            /* I/O=1, C/D=0 (data phase) */
            drv->nsect = (drv->nsect & ~0x03) | 0x02;
            drv->status = ATAPI_STAT_DRQ;
            drv->lbam = (UINT8)(drv->atapi_drq_bytes);
            drv->lbah = (UINT8)(drv->atapi_drq_bytes >> 8);
            if (__builtin_expect(g_al_on, 0)) g_al_blk++;
            ata_raise_irq(ch);
        } else {
            /* Bochs harddrv.cc:998 — all data sent, status phase, raise IRQ. */
            drv->nsect = (drv->nsect & ~0x03) | 0x03;  /* I/O=1, C/D=1 */
            drv->status = ATAPI_STAT_IDLE;
            drv->error  = 0;
            if (__builtin_expect(g_al_on, 0) && g_al_tready) {
                UINT64 t_ = tsc_to_us(tsc_now());
                serial_printf("[ATAPI-LOG] done limit=%u blocks=%u to_ready_us=%lu data_us=%lu sync_reads=%u read_us=%lu\n", (UINT64)g_al_limit,
                              (UINT64)g_al_blk, g_al_tready - g_al_t0, t_ - g_al_tready, (UINT64)g_al_sync, g_al_rdus);
                g_al_on = FALSE;
            }
            ata_raise_irq(ch);
        }
    }

    return word;
}

static UINT16 ata_data_read16(UINT16 port)
{
    ata_channel_t *ch = channel_from_port(port);
    ata_drive_state_t *drv = cur_drive(ch);
    if (!drv->disk)
        return 0xFFFF;

    /* ATAPI data transfer (PACKET command response or IDENTIFY PACKET) */
    if (is_cdrom(drv) && drv->last_cmd == ATA_CMD_PACKET &&
        drv->atapi_total_remaining > 0) {
        return atapi_data_read16(ch, drv);
    }

    /* ATA / IDENTIFY data transfer */
    if (drv->pio_words_left == 0)
        return 0xFFFF;

    UINT16 word = P->sector_buf[P->buf_pos++];
    drv->pio_words_left--;

    if (drv->pio_words_left == 0) {
        ata_sect_count_retire(drv);
        if (drv->pio_sects_left > 0) {
            /* Bochs harddrv.cc:870 — next sector loaded.  IRQ policy
             * depends on cmd: single-sector R/W = IRQ per sector,
             * multi-block R/W = IRQ per block boundary only. */
            load_next_sector(drv);
            drv->pio_sects_left--;
            drv->pio_words_left = SECTOR_WORDS;
            ata_tf_advance(ch, drv);

            if (drv->last_cmd == ATA_CMD_READ_MULTIPLE) {
                /* Multi-block path: decrement block counter.  When 0
                 * and more sectors remain, raise IRQ + start new block. */
                if (drv->pio_block_sects_left > 0) {
                    drv->pio_block_sects_left--;
                } else {
                    /* 방금 실은 섹터가 새 블록의 첫 섹터다 — 블록 경계마다 IRQ.
                     *
                     * ★«남은 섹터가 더 있나»(pio_sects_left > 0)로 게이트하면 안 된다.
                     * 여기서 pio_sects_left 는 **방금 실은 것 이후**의 수라, 전송의
                     * 마지막 짧은 블록(예: 17섹터를 multi=16 으로 16+1 로 나눈 뒤쪽)
                     * 에서는 0 이다 → IRQ 를 건너뛴다.  그런데 데이터는 DRQ 로 실려
                     * 있고 알리는 사람만 없는 상태가 된다.
                     *
                     * 실 BIOS 의 INT 13h 는 그 완료를 40:8E 플래그로 기다리므로
                     * (F000:ED44 의 리프레시-타임아웃 루프) IRQ 가 없으면 영영 굳는다.
                     * 정본(86Box)도 여기서 IRQ 를 올리고 남은 섹터를 마저 준다. */
                    UINT32 incl = (UINT32)drv->pio_sects_left + 1u;  /* 방금 실은 것 포함 */
                    UINT8  blk  = (incl > (UINT32)drv->multi_count)
                                    ? drv->multi_count : (UINT8)incl;
                    drv->pio_block_sects_left = (UINT8)(blk - 1);
                    ata_raise_irq(ch);
                }
            } else {
                /* Single-sector path: IRQ every sector boundary. */
                ata_raise_irq(ch);
            }
        } else {
            /* HDD transfer complete: drop DRQ, keep DRDY+DSC.  See
             * the hdd_idle convention in ata_exec_cmd above. */
            drv->status = ATA_STAT_DRDY | ATA_STAT_SKC;
        }
    }

    return word;
}

/* §write-bsy — BSY 길이 (µs).  `ATA_WRITE_BSY=0` = 예전 (즉답) · `=<µs>` = 그 길이 (시험용 · 1 = 기본값) */
static UINT64 ata_write_bsy_us(void)
{
    static long us = -1;
    if (us < 0) {
        const char *e = getenv("ATA_WRITE_BSY");
        us = e ? strtol(e, NULL, 10) : 1;
        if (us == 1) us = (long)ATA_DELAY_WRITE_US;
        if (us < 0) us = 0;
    }
    return (UINT64)us;
}
static BOOLEAN ata_write_bsy(void) { return ata_write_bsy_us() != 0; }

/* ★§ide-coalesce (12-11 사용자) — HV 에선 데이터 포트 쓰기가 KVM 의 coalesced 링에 쌓이고 (kvm.c) 다음 exit 에서 여기로 온다.
 *   링이 차면 KVM 이 exit 하지만, 섹터 (블록) 끝의 꼬리 몇 워드는 남는다 — 그 처리가 곧 BSY · IRQ 라 게스트가 커널 안 HLT 로
 *   IRQ14 를 기다리면 비울 계기가 없다.  그래서 쓰기 단계 (PIO 쓰기 · ATAPI 패킷 · MODE SELECT 데이터) 동안만 짧은 게스트 시간
 *   타이머를 건다: 그 기한이 KVM_RUN 을 끊고 (선점 신호) exit 이 링을 먼저 비운다.  단계가 끝나면 다시 걸지 않는다.
 *   주기 `ATA_POKE_US` (기본 20 µs) — 실기 섹터 PIO (ISA ~256 µs) 보다 짧다. */
static int g_ata_poke = -1;
static UINT64 g_ata_poke_us;
static BOOLEAN ata_out_phase(void)
{
    for (unsigned c = 0; c < ATA_NUM_CHANNELS; c++) {
        ata_drive_state_t *d = cur_drive(&channels[c]);
        if (!d->disk) continue;
        if (d->last_cmd == ATA_CMD_PACKET) { if (d->atapi_pkt_pos < ATAPI_PACKET_SIZE || d->atapi_out_total > 0) return TRUE; }
        else if (d->pio_words_left && (d->last_cmd == ATA_CMD_WRITE_PIO || d->last_cmd == ATA_CMD_WRITE_EXT ||
                                       d->last_cmd == ATA_CMD_WRITE_MULTIPLE)) return TRUE;
    }
    return FALSE;
}
static void ata_poke_arm(void);
static void ata_poke_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (g_ata_poke >= 0) { timer_unregister(g_ata_poke); g_ata_poke = -1; }   /* one-shot (ata_completion_fire 처럼) */
    ata_poke_arm();
}
static void ata_poke_arm(void)
{
    extern BOOLEAN kvm_coalesced_ide(void); extern int vcpu_cpu_is_jit(void);
    if (g_ata_poke >= 0 || vcpu_cpu_is_jit() || !kvm_coalesced_ide() || !ata_out_phase()) return;
    if (!g_ata_poke_us) { const char *e = getenv("ATA_POKE_US"); g_ata_poke_us = (e && *e) ? strtoull(e, NULL, 0) : 20; if (!g_ata_poke_us) g_ata_poke_us = 1; }
    g_ata_poke = timer_register_bsp(ata_poke_fire, NULL, g_ata_poke_us);
}

static void ata_data_write16_body(UINT16 port, UINT16 val);
static void ata_data_write16(UINT16 port, UINT16 val)
{
    ata_data_write16_body(port, val);
    ata_poke_arm();
}
static void ata_data_write16_body(UINT16 port, UINT16 val)
{
    ata_channel_t *ch = channel_from_port(port);
    ata_drive_state_t *drv = cur_drive(ch);
    if (!drv->disk)
        return;

    /* ATAPI: receiving PACKET command bytes (12-byte CDB via 16-bit writes) */
    if (drv->last_cmd == ATA_CMD_PACKET && drv->atapi_pkt_pos < ATAPI_PACKET_SIZE) {
        UINTN pos = drv->atapi_pkt_pos;
        drv->atapi_pkt[pos]     = (UINT8)val;
        drv->atapi_pkt[pos + 1] = (UINT8)(val >> 8);
        drv->atapi_pkt_pos += 2;

        if (drv->atapi_pkt_pos >= ATAPI_PACKET_SIZE) {
            /* Full packet received — dispatch */
            drv->status = ATA_STAT_BSY;
            atapi_exec_packet(ch, drv);
            /* DSK: command RESULT.  The entry-side trace shows what was
             * asked; a stream that stops mid-file is only explained by what the
             * device ANSWERED — status ERR + sense is the difference between "the
             * guest gave up" and "we failed the read". */
            { static UINT32 n;
              if (debug_class_is_on(DBG_CLS_DISK) && n < 400u) { n++;
                  debug_printf(DBG_CLS_DISK, "[ATAPI=] t=%d op=%02x status=%02x err=%02x sense=%02x/%02x len=%d\n",
                      (UINT64)pic_debug_tick(), (UINT64)drv->atapi_pkt[0], (UINT64)drv->status,
                      (UINT64)drv->error, (UINT64)drv->sense_key, (UINT64)drv->asc,
                      (UINT64)drv->atapi_buf_len); } }
        }
        return;
    }

    /* ATAPI: MODE SELECT parameter list (PIO data out, §mode-pages) */
    if (drv->last_cmd == ATA_CMD_PACKET && drv->atapi_out_total > 0) {
        atapi_data_out16(ch, drv, val);
        return;
    }

    /* ATA: PIO write */
    if (drv->pio_words_left == 0)
        return;

    P->sector_buf[P->buf_pos++] = val;
    drv->pio_words_left--;

    if (drv->pio_words_left == 0) {
        /* Bochs harddrv.cc:1245 — sector written.  IRQ policy depends
         * on cmd: single-sector WRITE = IRQ per sector, WRITE MULTIPLE
         * = IRQ at block boundary + final completion. */
        ata_sect_count_retire(drv);
        drv->pio_sects_left--;
        flush_sector(drv);
        if (drv->pio_sects_left > 0) {
            drv->pio_words_left = SECTOR_WORDS;
            ata_tf_advance(ch, drv);
            if (drv->last_cmd == ATA_CMD_WRITE_MULTIPLE) {
                /* Multi-block: decrement block counter, IRQ at boundary. */
                if (drv->pio_block_sects_left > 0) {
                    drv->pio_block_sects_left--;
                } else {
                    /* Block complete + more sectors remain → IRQ + new block */
                    UINT8 next_block = (drv->pio_sects_left > drv->multi_count)
                                         ? drv->multi_count
                                         : (UINT8)drv->pio_sects_left;
                    drv->pio_block_sects_left = (UINT8)(next_block - 1);
                    ata_raise_irq(ch);
                }
            } else if (ata_write_bsy()) {
                /* WRITE_SECTORS: IRQ every sector boundary — after the drive's BSY (§write-bsy) */
                drv->status = ATA_STAT_BSY;
                ata_arm_completion(ch, ATA_PEND_PIO_WRITE, ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_DRQ, ata_write_bsy_us());
            } else {
                /* WRITE_SECTORS: IRQ every sector boundary */
                ata_raise_irq(ch);
            }
        } else if (drv->last_cmd != ATA_CMD_WRITE_MULTIPLE && ata_write_bsy()) {
            /* §write-bsy — last sector: BSY, then DRDY+DSC and the final IRQ */
            drv->status = ATA_STAT_BSY;
            ata_arm_completion(ch, ATA_PEND_PIO_WRITE, ATA_STAT_DRDY | ATA_STAT_SKC, ata_write_bsy_us());
        } else {
            /* HDD transfer complete: drop DRQ, keep DRDY+DSC.  Final
             * IRQ raised unconditionally (matches Bochs for both
             * single-sector and multi-block cases). */
            drv->status = ATA_STAT_DRDY | ATA_STAT_SKC;
            ata_raise_irq(ch);
        }
    }
}

/* 32-bit (dword) data-port access.  The drive itself is a 16-bit device; on a
 * PCI/VLB controller it is the HOST ADAPTER that gathers two words per dword,
 * which is exactly what these do.
 *
 * ★Without this a real Award BIOS could not boot our disk at all.  It reads the
 * MBR with 32-bit `insl` (Award's default "IDE HDD 32-bit transfer mode"), and
 * our ioport layer answers an unhandled 32-bit read with 0xFFFFFFFF outright —
 * it does NOT split into two 16-bit reads.  So the BIOS got a sector of all-ones,
 * found no 0xAA55, retried the whole recalibrate/init/set-multiple/read cycle,
 * and ended in DISK BOOT FAILURE on a disk that boots fine under SeaBIOS (which
 * uses 16-bit PIO).  The status register said 0x58 — DRQ set, data ready — the
 * whole time; only the transfer width was wrong.
 *
 * IDENTIFY word 48 bit 0 ("dword transfers supported") stays 0 deliberately:
 * a guest that asks first still gets 16-bit, and Award does not ask. */
static UINT32 ata_data_read32(UINT16 port)
{
    UINT32 lo = ata_data_read16(port);
    UINT32 hi = ata_data_read16(port);
    return lo | (hi << 16);
}

static void ata_data_write32(UINT16 port, UINT32 val)
{
    ata_data_write16(port, (UINT16)val);
    ata_data_write16(port, (UINT16)(val >> 16));
}


/* ================================================================== */
/* Command block I/O (8-bit)                                          */
/* ================================================================== */

static UINT8 ata_cmd_read(UINT16 port)
{
    ata_channel_t *ch = channel_from_port(port);
    UINT8 reg = (UINT8)(port - ch->cmd_base);
    ata_drive_state_t *drv = cur_drive(ch);

    /* Absent device — TWO distinct cases, and conflating them is what made a
     * real Award BIOS spin ~880k status reads before giving up on the empty
     * slave slot (ATA-3/ATA-4; 86Box hdc_ide.c ide_readb/ide_status agrees):
     *
     *   channel empty  — nothing drives the bus at all.  DD7 is pulled down
     *                    and the remaining lines pulled up, so EVERY
     *                    command-block register reads 0x7F.  A host sees an
     *                    otherwise impossible pattern and concludes "nothing
     *                    here" at once.
     *   shadow         — this device is absent but its partner is present, so
     *                    the partner keeps driving the bus: the taskfile still
     *                    reads back what was written, and only STATUS reads
     *                    0x00 (the documented missing-device marker).
     *
     * Answering 0x00 for the whole register file in the shadow case would erase
     * the Device/Head readback the BIOS uses to confirm its select took effect,
     * leaving it to fall through to a multi-second timeout. */
    if (!drv->disk) {
        ata_drive_state_t *partner = &ch->drive[selected_drive(ch) ^ 1];
        if (!partner->disk)
            return 0x7F;
        /* else: shadow — fall through, STATUS/DEVICE handled in the switch */
    }

    switch (reg) {
    case ATA_REG_DATA:
        /* 8-bit fallback — return low byte of 16-bit word */
        return (UINT8)ata_data_read16(port);
    case ATA_REG_ERROR:    return drv->error;
    case ATA_REG_NSECT:    return drv->nsect;
    case ATA_REG_LBAL:     return drv->lbal;
    case ATA_REG_LBAM:     return drv->lbam;
    case ATA_REG_LBAH:     return drv->lbah;
    /* Device/Head: bits 7 and 5 are obsolete-but-always-1 on read, so the
     * value read back is 0xA0 (master) / 0xB0 (slave) even when the host
     * wrote bare 0x00 — and even for a shadow, where the present partner is
     * what drives the register. */
    case ATA_REG_DEVICE:   return (UINT8)(ch->device_reg | 0xA0);
    case ATA_REG_STATUS:
        /* Reading Status negates INTRQ.  Unconditional, as in both references:
         * the access negates the wire, not the drive that answers it. */
        ata_lower_irq(ch);
        return drv->disk ? drv->status : 0x00;
    default:               return 0xFF;
    }
}

static void ata_cmd_write(UINT16 port, UINT8 val)
{
    ata_channel_t *ch = channel_from_port(port);
    UINT8 reg = (UINT8)(port - ch->cmd_base);

    switch (reg) {
    case ATA_REG_DATA:
        ata_data_write16(port, val);  /* 8-bit fallback */
        break;
    case ATA_REG_ERROR:   cur_drive(ch)->features = val; break;  /* Features register */
    case ATA_REG_NSECT:   cur_drive(ch)->nsect = val; break;
    case ATA_REG_LBAL:    cur_drive(ch)->lbal = val;  break;
    case ATA_REG_LBAM:    cur_drive(ch)->lbam = val;  break;
    case ATA_REG_LBAH:    cur_drive(ch)->lbah = val;  break;
    case ATA_REG_DEVICE:  ch->device_reg = val;       break;
    case ATA_REG_STATUS:
        ata_lower_irq(ch);        /* a Command-register write clears the IRQ */
        ata_exec_cmd(ch, val);
        ata_poke_arm();           /* §ide-coalesce — 쓰기 단계가 열렸으면 */
        break;
    default: break;
    }
}

/* ================================================================== */
/* Control block I/O                                                  */
/* ================================================================== */

static UINT8 ata_ctrl_read(UINT16 port)
{
    ata_channel_t *ch = channel_from_port(port);
    ata_drive_state_t *drv = cur_drive(ch);
    if (drv->disk) return drv->status;
    /* Same two-case absence rule as the command block — see ata_cmd_read. */
    return ch->drive[selected_drive(ch) ^ 1].disk ? 0x00 : 0x7F;
}

static void ata_ctrl_write(UINT16 port, UINT8 val)
{
    ata_channel_t *ch = channel_from_port(port);
    UINT8 old = ch->devctl;
    UINT8 idx = (UINT8)(ch - channels);
    ch->devctl = val;
    debug_printf(DBG_CLS_DISK,
        "ata ctrl_write ch=%d port=%x val=%x (nIEN=%d SRST=%d)\n",
        (UINT64)idx, (UINT64)port, (UINT64)val,
        (UINT64)((val >> 1) & 1), (UINT64)((val >> 2) & 1));

    if ((old & ATA_DEVCTL_SRST) && !(val & ATA_DEVCTL_SRST)) {
        /* A reset retires whatever command was in flight — a completion that
         * fired afterwards would publish DRQ over the post-reset task file. */
        ata_cancel_completion(idx);
        invalidate_pio_batch();   /* §disk-async — 걸린 호스트 I/O 를 끝내고 첫 묶음 대기를 버린다 */
        atapi_stage_reset();
        /* The reset leaves DEVICE 0 selected (ATA: the Device register reads 00h after
         * the reset protocol; 86Box ide_write_devctl `dev->cur_dev &= ~1`).  We kept
         * whatever DEV bit was last written, so a BIOS that SRSTs the channel after
         * its Setup last selected the slave (Award 4.51G, vli486sv2g, Save & Exit:
         * 1F6=F1 still latched) read the absent slave's 0x00 and waited forever for
         * DRDY — the oracle reads the master's 0x50 there (2026-11-20). */
        ch->device_reg &= (UINT8)~0x10u;
        for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++) {
            ata_drive_state_t *drv = &ch->drive[d];
            if (!drv->disk) continue;
            drv->status = ATA_STAT_DRDY | ATA_STAT_SKC;
            drv->error  = 0x01;
            drv->pio_words_left = 0;
            drv->pio_sects_left = 0;

            if (is_cdrom(drv)) {
                set_atapi_signature(drv);
                drv->atapi_pkt_pos = 0;
                drv->atapi_total_remaining = 0;
                drv->atapi_out_total = 0;
            } else {
                drv->nsect  = 0x01;
                drv->lbal   = 0x01;
                drv->lbam   = 0x00;
                drv->lbah   = 0x00;
            }
        }
    }
}

/* ================================================================== */
/* Registration                                                       */
/* ================================================================== */

void ata_dev_ioport_init(void)
{
    /* ATA command block.  All registers are byte rw per ATA-1/2.  The
     * data port (0x1F0 / 0x170) is additionally 16-bit native for PIO
     * transfers and supports INS/OUTS for REP-prefixed bulk moves. */
    for (UINT16 p = ATA_PRIMARY_BASE; p < ATA_PRIMARY_BASE + 8; p++) {
        ioport_set_read8 (p, ata_cmd_read);
        ioport_set_write8(p, ata_cmd_write);
    }
    ioport_set_read16 (ATA_PRIMARY_BASE, ata_data_read16);
    ioport_set_write16(ATA_PRIMARY_BASE, ata_data_write16);
    ioport_set_read32 (ATA_PRIMARY_BASE, ata_data_read32);
    ioport_set_write32(ATA_PRIMARY_BASE, ata_data_write32);

    /* Control port 0x3F6: read=Alternate Status, write=Device Control. */
    ioport_set_read8 (ATA_PRIMARY_CTRL, ata_ctrl_read);
    ioport_set_write8(ATA_PRIMARY_CTRL, ata_ctrl_write);

    /* Secondary channel — mirror of primary at 0x170/0x376. */
    for (UINT16 p = ATA_SECONDARY_BASE; p < ATA_SECONDARY_BASE + 8; p++) {
        ioport_set_read8 (p, ata_cmd_read);
        ioport_set_write8(p, ata_cmd_write);
    }
    ioport_set_read16 (ATA_SECONDARY_BASE, ata_data_read16);
    ioport_set_write16(ATA_SECONDARY_BASE, ata_data_write16);
    ioport_set_read32 (ATA_SECONDARY_BASE, ata_data_read32);
    ioport_set_write32(ATA_SECONDARY_BASE, ata_data_write32);

    ioport_set_read8 (ATA_SECONDARY_CTRL, ata_ctrl_read);
    ioport_set_write8(ATA_SECONDARY_CTRL, ata_ctrl_write);

    /* §stor-ctl — Machine ▶ Storage Controllers ▶ Onboard IDE: a channel the board has off does not decode its ports
     * (reads float 0xFF — no controller there), as the period BIOS's «On-Chip Primary/Secondary IDE: Disabled». */
    const setup_cfg_t *sc = setup_cfg_get();
    for (int ch = 0; sc && ch < 2; ch++) {
        if (setup_ide_channel_on(sc, ch)) continue;
        ioport_set_decode_range(ch ? ATA_SECONDARY_BASE : ATA_PRIMARY_BASE, 8, FALSE);
        ioport_set_decode(ch ? ATA_SECONDARY_CTRL : ATA_PRIMARY_CTRL, FALSE);
        serial_printf("[ata] channel %d off (Onboard IDE)\n", (INT64)ch);
    }

    /* PIIX3 IDE: the legacy channels decode on the PCI function, not
     * the ISA bus — PCI-paced (PIO sector loops: 256 inw per sector). */
    ioport_set_bus(ATA_PRIMARY_BASE,   8, TRUE);
    ioport_set_bus(ATA_PRIMARY_CTRL,   1, TRUE);
    ioport_set_bus(ATA_SECONDARY_BASE, 8, TRUE);
    ioport_set_bus(ATA_SECONDARY_CTRL, 1, TRUE);

    /* §ata-pace — 데이터 포트는 페이싱하지 «않는다».  전송시간은 명령 완료 지연이
     * 이미 청구하고 있고, 워드마다 또 물리면 **같은 512 B 를 두 번 청구**한다.
     *
     * 근거:
     *   ① 우리 ATA_DELAY_* 는 86Box 의 ramdisk 산술을 그대로 가져온 값이고(§delays),
     *      그 내역이 `HDD_OVERHEAD_TIME 50 µs + ide_get_xfer_time(512) 153.6 µs`다 —
     *      **전송시간이 이미 들어 있다.**
     *   ② 정본은 데이터 포트 접근 자체엔 시간을 안 쓴다: 86Box `ide_readw`(hdc_ide.c)
     *      는 `ide_read_data()` 를 그냥 부르고, 전송시간은 전부
     *      `ide_get_xfer_time(ide, 512 * sec_count)` 로 **명령 콜백**에만 넣는다.
     *   ③ 데이터 포트까지 페이싱하면 PIO 한 섹터에 256회 × PCI 200 ns = 51.2 µs 가
     *      더 붙는다 (READ SECTOR +25.6 %, READ MULTIPLE 16섹터 +41 %).
     *
     * ★전송시간은 명령 완료 지연으로 **한 번만** 청구된다.  나머지 7 포트(상태/명령 레지스터)의 PCI 페이스는 그대로 둔다 —
     *   그건 실제 버스 사이클이고 이중 청구가 아니다.
     *
     * ★오라클과 벽시계를 직접 비교하지 마라: 그쪽 디스크는 speed_preset 0(ramdisk)이라
     *   시크·전송 모델이 아예 없다. */
    {
        const UINT16 dports[2] = { ATA_PRIMARY_BASE, ATA_SECONDARY_BASE };
        for (UINT8 i = 0; i < 2; i++)
            ioport_set_nopace(dports[i]);
    }
}

/* ================================================================== */
/* DMA interface — used by piix3_ide.c (BMDMA)                        */
/* ================================================================== */

BOOLEAN ata_dma_get_request(UINT8 channel, ata_dma_request_t *req)
{
    if (channel >= ATA_NUM_CHANNELS)
        return FALSE;
    ata_channel_t *ch = &channels[channel];
    ata_drive_state_t *drv = cur_drive(ch);
    if (!drv->dma_pending)
        return FALSE;

    req->disk         = drv->disk;
    req->lba          = drv->dma_lba;
    req->sector_count = drv->dma_count;
    req->is_write     = drv->dma_is_write;
    return TRUE;
}

/* ★§atapi-dma (2026-11-29) — PACKET with the DMA feature bit (data-in).  IDENTIFY PACKET has always offered
 *   MWDMA2, but the bus master only knew ATA READ/WRITE DMA: a DMA PACKET left DRQ up with nobody to move the data
 *   («BMDMA start — no ATA DMA pending») — Linux libata sends every ATAPI command whose length is a multiple of 16 by
 *   DMA (MODE SENSE page 2A · 128 B at sr probe) and waited 30 s for the lost interrupt before falling back to PIO.
 *   Bochs bmdma_read_sector (ATAPI): the bus master takes the same byte stream the data port gives — here
 *   atapi_data_read16 itself, so READ(10)/READ CD block refills · media errors · the closing status phase + INTRQ
 *   (I/O=1 C/D=1) are the PIO path's own.  Data-out (MODE SELECT · a disc being written, §cd-pass) goes the same way back. */
BOOLEAN ata_atapi_dma_pending(UINT8 channel)
{
    if (channel >= ATA_NUM_CHANNELS) return FALSE;
    ata_channel_t *ch = &channels[channel];
    ata_drive_state_t *drv = cur_drive(ch);
    if (!drv->disk || !is_cdrom(drv) || drv->last_cmd != ATA_CMD_PACKET || !drv->atapi_packet_dma) return FALSE;
    if (drv->atapi_out_total > 0) return (drv->status & ATA_STAT_DRQ) != 0;
    return (drv->status & ATA_STAT_DRQ) && drv->atapi_total_remaining > 0;
}
UINT32 ata_atapi_dma_read(UINT8 channel, UINT8 *buf, UINT32 max)
{
    ata_channel_t *ch = &channels[channel];
    ata_drive_state_t *drv = cur_drive(ch);
    UINT32 n = 0;
    while (n + 2 <= max && drv->atapi_total_remaining > 0 && (drv->status & ATA_STAT_DRQ)) {
        UINT16 w = atapi_data_read16(ch, drv);
        if (!(drv->status & ATA_STAT_DRQ) && (drv->status & ATA_STAT_ERR)) break;   /* a read error ended it */
        buf[n] = (UINT8)w; buf[n + 1] = (UINT8)(w >> 8);
        n += 2;
    }
    return n;
}
/* A DMA PACKET is under way but its data is not ready yet (BSY — e.g. the CD read in flight). */
BOOLEAN ata_atapi_dma_armed(UINT8 channel)
{
    if (channel >= ATA_NUM_CHANNELS) return FALSE;
    ata_drive_state_t *drv = cur_drive(&channels[channel]);
    return drv->disk && is_cdrom(drv) && drv->last_cmd == ATA_CMD_PACKET && drv->atapi_packet_dma
        && (drv->status & ATA_STAT_BSY);
}
/* Data-out: how much the drive wants, `table` = what the PRD table holds (it settles a write's sector size); 0 = data-in. */
UINT32 ata_atapi_dma_out_len(UINT8 channel, UINT32 table)
{
    ata_drive_state_t *drv = cur_drive(&channels[channel]);
    if (drv->atapi_out_total == 0) return 0;
    if (drv->atapi_pass && drv->atapi_out_pos == 0) {
        cd_pass_fix_len(drv->atapi_pkt, &g_pass_shape, table);
        if (g_pass_shape.len <= CD_PASS_BUF) drv->atapi_out_total = drv->atapi_drq_bytes = g_pass_shape.len;
    }
    return drv->atapi_out_total - drv->atapi_out_pos;
}
void ata_atapi_dma_write(UINT8 channel, const UINT8 *buf, UINT32 n)
{
    ata_channel_t *ch = &channels[channel];
    ata_drive_state_t *drv = cur_drive(ch);
    for (UINT32 i = 0; i < n && drv->atapi_out_total > 0; i += 2)
        atapi_data_out16(ch, drv, (UINT16)(buf[i] | (i + 1 < n ? (UINT16)buf[i + 1] << 8 : 0)));
}
BOOLEAN ata_atapi_dma_error(UINT8 channel)
{
    return (cur_drive(&channels[channel])->status & ATA_STAT_ERR) != 0;
}

void ata_dma_complete(UINT8 channel, BOOLEAN success)
{
    if (channel >= ATA_NUM_CHANNELS)
        return;
    ata_channel_t *ch = &channels[channel];
    ata_drive_state_t *drv = cur_drive(ch);
    drv->dma_pending = FALSE;

    /* DSC on both drive kinds, same as the PIO completions above and as
     * QEMU's ide_dma_cb (READY_STAT|SEEK_STAT). */
    if (success) {
        drv->status = ATA_STAT_DRDY | ATA_STAT_SKC;
        drv->error  = 0;
    } else {
        drv->status = ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_ERR;
        drv->error  = 0x40;  /* UNC */
    }
    ata_raise_irq(ch);
}

/* ================================================================== */
/* Snapshot support — payload v2                                       */
/*                                                                     */
/* v1 dumped channels[] verbatim plus the whole 32 KB PIO batch buffer.*/
/* No other implementation can produce that (it encodes our field      */
/* order, our padding and our host-side prefetch strategy), which is   */
/* the same wall VGA and FDC hit.  v2 is an explicit layout in the ATA */
/* register model, so the 86Box axis can marshal into it — the mirror  */
/* lives in tools/86box/src/src/disk/hdc_ide.c (osa_ata_*).            */
/*                                                                     */
/* Field-by-field derivation:                                          */
/*   docs/oracle/INVESTIGATION-86box-ata-mapping.md                           */
/*                                                                     */
/* ★Unlike DMA and FDC, a snapshot here CAN land mid-transfer: the     */
/* guest drains a sector with 256 separate insw, and the safepoint is  */
/* a command boundary, so the in-flight sector data is real state and  */
/* is carried (note §1).  What is NOT carried is the READ prefetch     */
/* remainder — pure cache, re-read from pio_lba on demand — and the    */
/* completed-but-unflushed WRITE sectors, which are instead FLUSHED TO */
/* DISK at save time.  A real controller has already written those;    */
/* our batching only delays them, so flushing makes us more faithful   */
/* and leaves exactly one 512-byte sector to serialize.                */
/*                                                                     */
/* ATAPI: 86Box keeps its ATAPI state in scsi_common_t/cdrom_t, a      */
/* separate device entirely.  Both axes carry it since v3 — see the    */
/* ATAPI record below (ata_snap_atapi_t · note §7).                    */
/* ================================================================== */

typedef struct {
    UINT8  device_reg;      /* Device/Head — one per channel, per ATA */
    UINT8  devctl;
    UINT8  pad[2];
} ata_snap_chan_t;

typedef struct {
    UINT8  present;         /* 0 = none, 1 = ATA, 2 = ATAPI */

    /* Task file */
    UINT8  status;
    UINT8  error;
    UINT8  features;
    UINT8  nsect;
    UINT8  lbal;
    UINT8  lbam;
    UINT8  lbah;
    UINT8  command;         /* our last_cmd / 86Box ide->command */

    UINT8  irqstat;         /* 86Box only → we write 0 */
    UINT8  service;         /*        ″                */
    UINT8  reset;           /*        ″                */
    UINT8  block_count;     /* 86Box counts up inside a block; we count down */

    UINT8  multi_count;     /* SET MULTIPLE block size (86Box blocksize) */
    UINT8  cur_heads;       /* INITIALIZE DEVICE PARAMETERS (86Box cfg_hpc) */
    UINT8  cur_spt;         /*                              (86Box cfg_spt) */
    UINT8  params_specified;

    UINT8  pio_block_sects_left;  /* ours → 86Box writes 0 */
    UINT8  dma_pending;     /* ours; 86Box completes DMA inline → 0 is right */
    UINT8  dma_is_write;    /*        ″                                      */

    UINT16 pio_sects_left;
    /* Reserved (formerly a words-remaining counter — the same quantity as
     * pio_pos counted the other way).  Kept so the 48-byte record shape is
     * unchanged. */
    UINT16 rsvd_words_left;
    /* Byte position within the current sector, 0..511, WRAPPING at 512 —
     * 86Box's tf->pos convention on both axes (hdc_ide.c: "tf->pos 가 512 에서
     * 랩하므로").  It follows that pos == 0 is shared by "no transfer" and
     * "sector armed, nothing moved yet", and pos alone cannot tell them
     * apart.  The discriminator is DRQ in `status`, which is what the
     * hardware itself uses and which both axes carry authentically. */
    UINT16 pio_pos;
    UINT16 dma_count;

    UINT8  pad[4];          /* 8-align the two UINT64 below */

    UINT64 dma_lba;
    UINT64 pio_lba;         /* next LBA to transfer — see note §3.1 */
} ata_snap_drive_t;

/* ATAPI.  v3 widened this from our fields alone to cover the 86Box side too
 * (note §7): 86Box keeps its ATAPI state in scsi_cdrom_t, a full SCSI command
 * state machine, and the fields below marked "86Box" are the D1 ratchet at
 * work — state that axis holds and we had nowhere to put.
 *
 * The data buffer (note §7.2): 86Box buffers a whole command result in one
 * realloc'd array indexed by tf->pos; we stream a block at a time from
 * atapi_next_lba.  The record holds the unread rest left-aligned (canonical
 * form, ≤ one block); a medium read hands the rest to next_lba /
 * remaining_blocks and is re-read.  A generated reply (INQUIRY · READ TOC ·
 * MODE SENSE …) longer than one block can't be, so `flags` carries a
 * truncation bit and the 86Box side logs when it fires — KNOWN incomplete,
 * never silently wrong.  Mode pages are not carried (note §7.3). */
typedef struct {
    UINT8  cmd;
    UINT8  pkt[ATAPI_PACKET_SIZE];
    UINT8  packet_dma;
    UINT8  sense_key;                /* 86Box sense[2]  */
    UINT8  asc;                      /* 86Box sense[12] */
    UINT8  ascq;                     /* 86Box sense[13] */
    UINT8  cd_locked;                /* ours; 86Box models no medium lock */
    UINT8  packet_status;            /* 86Box PHASE_*; we encode phase in status/nsect */
    UINT8  unit_attention;           /* 86Box */
    UINT8  flags;                    /* bit 0 = data buffer truncated (§7.3) */
    UINT8  pad[3];

    UINT16 pkt_pos;
    UINT16 buf_pos;
    UINT16 buf_len;
    UINT16 drq_pos;

    UINT32 total_remaining;
    UINT32 drq_bytes;
    UINT32 remaining_blocks;
    UINT32 next_lba;
    UINT32 total_length;             /* 86Box */
    UINT32 block_len;                /* 86Box */
    UINT32 sector_len;               /* 86Box */
    UINT32 buffer_pos;               /* 86Box */

    /* 86Box keeps a full 256-byte sense buffer and REQUEST SENSE returns it;
     * we synthesize a response from key/asc/ascq alone.  Carried so that axis
     * round-trips — our side only fills the three bytes it models. */
    UINT8  sense[256];
} ata_snap_atapi_t;

#define ATA_SNAP_ATAPI_FLAG_BUF_TRUNC  0x01
#define ATA_SNAP_ATAPI_FLAG_IRQ_DUE    0x02   /* ended by the save itself: the PIC may be saved already, its interrupt comes after the load */

typedef struct {
    ata_snap_chan_t  chan[ATA_NUM_CHANNELS];
    ata_snap_drive_t drv[ATA_NUM_CHANNELS * ATA_DRIVES_PER_CH];
    ata_snap_atapi_t atapi[ATA_NUM_CHANNELS * ATA_DRIVES_PER_CH];
    /* In-flight sector, per drive — 86Box's shape (ide->buffer is per drive).
     * Ours is one shared buffer; see note §3.2. */
    UINT8            pio_buf[ATA_NUM_CHANNELS * ATA_DRIVES_PER_CH][512];
    UINT8            atapi_buf[ATAPI_BUF_SIZE];
} ata_snap_v2_t;

/* Pinned on both axes: changing one side alone stops compiling instead of
 * silently mis-decoding. */
_Static_assert(sizeof(ata_snap_chan_t)  ==    4, "ATA channel record must be 4 bytes");
_Static_assert(sizeof(ata_snap_drive_t) ==   48, "ATA drive record must be 48 bytes");
_Static_assert(sizeof(ata_snap_atapi_t) ==  320, "ATAPI record must be 320 bytes");
_Static_assert(sizeof(ata_snap_v2_t)    == 5880, "ATA payload must be 5880 bytes");

static UINT32 ata_snap_size_fn(void) { return (UINT32)sizeof(ata_snap_v2_t); }

/* Flat drive index shared with the 86Box side: (channel << 1) + drive,
 * matching its ide_drives[(board << 1) + d]. */
#define ATA_SNAP_DRV_IDX(c, d)  (((c) << 1) + (d))

/* The drive currently draining/filling the shared PIO buffer, or 0xFF.
 * pio_words_left is non-zero only while the data register is live. */
static UINT8 ata_pio_owner_idx(UINT8 c)   /* the drive of channel c whose PIO data register is live */
{
    for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++)
        if (channels[c].drive[d].pio_words_left > 0)
            return ATA_SNAP_DRV_IDX(c, d);
    return 0xFF;
}

/* Commit the completed-but-unflushed sectors of an in-flight WRITE batch.
 * See the header comment: a real controller would already have written them,
 * so this both shrinks the payload and moves us toward the hardware. */
static void ata_snap_flush_pending_write(ata_drive_state_t *drv)
{
    if (P->batch_cur_sect == 0)
        return;
    if (!drv || !drv->disk)
        return;
    if (drv->last_cmd != ATA_CMD_WRITE_PIO &&
        drv->last_cmd != ATA_CMD_WRITE_EXT &&
        drv->last_cmd != ATA_CMD_WRITE_MULTIPLE)
        return;

    EFI_STATUS s = disk_write_sectors(drv->disk, P->batch_lba, P->batch_cur_sect, P->sector_buf);
    if (EFI_ERROR(s)) {
        serial_print("  [ATA-SNAP] pending write flush FAILED\n");
        return;
    }
    /* The partial sector now starts the batch: its LBA is pio_lba, which
     * flush_sector has already advanced past every committed sector. */
    for (UINTN w = 0; w < SECTOR_WORDS; w++)
        P->sector_buf[w] = P->sector_buf[(UINTN)P->batch_cur_sect * SECTOR_WORDS + w];
    P->batch_lba      = drv->pio_lba;
    P->batch_cur_sect = 0;
    P->buf_pos        = SECTOR_WORDS - drv->pio_words_left;
}

static void ata_snap_save(void *buf)
{
    ata_snap_v2_t *out = (ata_snap_v2_t *)buf;
    UINT8 due = 0;                                          /* a bit a channel: IRQ_DUE */
    /* §disk-async — 걸린 호스트 I/O 를 끝낸다: 첫 묶음이 아직이면 데이터만 세우고(상태는 BSY 그대로 — 완료 타이머가
     *   낸다), 미리 읽기·쓰기도 끝까지.  저장하는 섹터가 «도착한» 바이트여야 한다. */
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {   /* each channel's own staging */
        if (ata_pend[c].what == ATA_PEND_ATAPI_TRAY) {      /* §cd-tray — a snapshot does not wait for a tray: «done» */
            const UINT8 dr = ata_pend[c].drive & (ATA_DRIVES_PER_CH - 1);
            ata_cancel_completion(c);
            atapi_cmd_nop(&channels[c].drive[dr]);
            ata_raise_irq(&channels[c]);
            due |= 1u << c;
        }
        if (ata_pend[c].what == ATA_PEND_ATAPI_PASS) {      /* §cd-pass — most take milliseconds; a disc being erased does not (below) */
            for (int k = 0; k < 2000 && !cd_pass_done(); k++) usleep(1000);
            if (cd_pass_done()) {
                const UINT8 dr = ata_pend[c].drive & (ATA_DRIVES_PER_CH - 1);
                ata_cancel_completion(c);
                atapi_pass_answer(&channels[c], &channels[c].drive[dr]);
            }
            due |= 1u << c;
        }
        pio_sel(c);
        if (P->pio_first) { BOOLEAN err_; disk_io_wait(&P->pio_rd[P->pio_cur]); pio_first_finish(&err_); }
        if (P->atapi_first) disk_io_wait(&P->atapi_rd[P->atapi_cur]);   /* 끝만 기다린다 — 상태 전이는 완료 타이머가 */
    }
    { extern void piix3_ide_settle(void); piix3_ide_settle(); }   /* BM DMA 완료가 ATA 상태를 바꾼다 — 저장 «전» 에 */
    disk_io_drain();
    UINT8 owner[ATA_NUM_CHANNELS];

    for (UINTN k = 0; k < sizeof(*out); k++)
        ((UINT8 *)out)[k] = 0;

    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {
        pio_sel(c);
        owner[c] = ata_pio_owner_idx(c);
        if (owner[c] != 0xFF)
            ata_snap_flush_pending_write(&channels[c].drive[owner[c] & 1]);
    }

    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {
        out->chan[c].device_reg = channels[c].device_reg;
        out->chan[c].devctl     = channels[c].devctl;

        for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++) {
            const UINT8 i = ATA_SNAP_DRV_IDX(c, d);
            ata_drive_state_t *drv = &channels[c].drive[d];
            ata_snap_drive_t  *o   = &out->drv[i];

            o->present  = drv->disk ? (is_cdrom(drv) ? 2 : 1) : 0;
            o->status   = drv->status;
            o->error    = drv->error;
            o->features = drv->features;
            o->nsect    = drv->nsect;
            o->lbal     = drv->lbal;
            o->lbam     = drv->lbam;
            o->lbah     = drv->lbah;
            o->command  = drv->last_cmd;
            /* irqstat / service / reset / block_count stay 0 — 86Box-only
             * bookkeeping with no counterpart on this side. */

            o->multi_count       = drv->multi_count;
            o->cur_heads         = drv->cur_heads;
            o->cur_spt           = drv->cur_spt;
            /* We apply 0x91 unconditionally, so "has it been issued" is not a
             * separate flag here; 86Box gates IDENTIFY words 54-56 on it. */
            o->params_specified  = (drv->cur_heads || drv->cur_spt) ? 1 : 0;

            o->pio_block_sects_left = drv->pio_block_sects_left;
            o->dma_pending          = drv->dma_pending ? 1 : 0;
            o->dma_is_write         = drv->dma_is_write ? 1 : 0;

            /* ★Emitted in 86BOX'S meaning, not ours (M4-c): "sectors still to
             * transfer, INCLUDING the one in flight" = its `tf->secount`,
             * which is exactly our `nsect`.  Our internal counter means
             * something different on a READ — "sectors not yet staged into the
             * buffer" — because setup pre-loads one sector and decrements.
             *
             * Emitting our value would put two different meanings in one
             * exchange field, which is the trap this note keeps catching.  The
             * field is redundant with nsect on both axes and neither loader
             * uses it as a ledger (86Box restores tf->secount from nsect and
             * never reads this back); it stays for diagnostics and layout
             * stability.  See INVESTIGATION-86box-ata-mapping.md §10.4. */
            o->pio_sects_left = drv->nsect;
            /* pio_pos is the only ledger for the within-sector position, in
             * 86Box's wrapping convention: a drained sector (words_left == 0)
             * is position 0, exactly as that axis encodes it, and DRQ in
             * `status` says whether the register is live at all.  Emitting the
             * unwrapped 512 instead is what broke the round-trip before —
             * the loader masked it back to 0 and re-derived 256. */
            o->pio_pos        = (UINT16)(((SECTOR_WORDS - drv->pio_words_left) * 2)
                                         & 0x1FF);
            o->dma_count      = drv->dma_count;
            o->dma_lba        = drv->dma_lba;
            o->pio_lba        = drv->pio_lba;

            ata_snap_atapi_t *a = &out->atapi[i];
            a->cmd        = drv->atapi_cmd;
            for (UINT8 k = 0; k < ATAPI_PACKET_SIZE; k++)
                a->pkt[k] = drv->atapi_pkt[k];
            a->packet_dma       = drv->atapi_packet_dma ? 1 : 0;
            a->sense_key        = drv->sense_key;
            a->asc              = drv->asc;
            a->ascq             = drv->ascq;
            a->cd_locked        = drv->cd_locked ? 1 : 0;
            a->unit_attention   = drv->cd_transition ? 1 : drv->cd_ua;      /* mid-swap: the news is still to be told */
            /* Mirror the three bytes we model into the sense buffer's fixed
             * positions so the 86Box axis reads them where it expects; the
             * rest stays zero because we generate REQUEST SENSE rather than
             * storing it.  packet_status / total_length /
             * block_len / sector_len / buffer_pos are 86Box-only ledgers. */
            a->sense[2]         = drv->sense_key;
            a->sense[12]        = drv->asc;
            a->sense[13]        = drv->ascq;
            a->pkt_pos          = (UINT16)drv->atapi_pkt_pos;
            a->buf_pos          = (UINT16)drv->atapi_buf_pos;
            a->buf_len          = (UINT16)drv->atapi_buf_len;
            a->drq_pos          = (UINT16)drv->atapi_drq_pos;
            a->total_remaining  = drv->atapi_total_remaining;
            a->drq_bytes        = drv->atapi_drq_bytes;
            a->remaining_blocks = drv->atapi_remaining_blocks;
            a->next_lba         = drv->atapi_next_lba;
            if ((drv->atapi_pass && (drv->status & ATA_STAT_DRQ)) || (ata_pend[c].what == ATA_PEND_ATAPI_PASS && ata_pend[c].drive == d)) {
                /* §cd-pass — the real drive's data and its unfinished work stay with the running machine: in the saved one the
                 * command has failed (ABORTED COMMAND), and the guest asks again */
                o->status = ATAPI_STAT_IDLE | ATA_STAT_ERR; o->error = (0x0B << 4) | ATA_ERR_ABRT; o->nsect = (UINT8)((drv->nsect & ~3) | 3);
                a->sense_key = a->sense[2] = 0x0B; a->asc = a->sense[12] = 0x08; a->ascq = a->sense[13] = 0;
                a->buf_pos = a->buf_len = a->drq_pos = 0; a->total_remaining = a->drq_bytes = a->remaining_blocks = 0;
                due |= 1u << c;
            }
            if ((due & 1u << c) && drv == cur_drive(&channels[c])) a->flags |= ATA_SNAP_ATAPI_FLAG_IRQ_DUE;
        }
    }

    /* Each channel's in-flight sector goes in its owner's slot (one live transfer per
     * channel — two channels can both be mid-sector); the other slots stay zero. */
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {
        if (owner[c] == 0xFF) continue;
        pio_sel(c);
        const UINT16 *src = &P->sector_buf[(UINTN)P->batch_cur_sect * SECTOR_WORDS];
        for (UINTN w = 0; w < SECTOR_WORDS; w++) {
            out->pio_buf[owner[c]][w * 2]     = (UINT8)(src[w] & 0xFF);
            out->pio_buf[owner[c]][w * 2 + 1] = (UINT8)(src[w] >> 8);
        }
    }

    for (UINTN k = 0; k < ATAPI_BUF_SIZE; k++)
        out->atapi_buf[k] = atapi_buf[k];
}

static EFI_STATUS ata_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(ata_snap_v2_t)) return EFI_COMPROMISED_DATA;
    const ata_snap_v2_t *in = (const ata_snap_v2_t *)buf;
    UINT8 owner[ATA_NUM_CHANNELS] = { 0xFF, 0xFF };

    if (g_ata_poke >= 0) { timer_unregister(g_ata_poke); g_ata_poke = -1; }   /* §ide-coalesce */
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {
        /* Drop any completion the pre-load guest had in flight — the timer
         * wheel is host state and is not part of the snapshot (fdc_snap_load
         * does the same). */
        ata_cancel_completion(c);
        channels[c].device_reg = in->chan[c].device_reg;
        channels[c].devctl     = in->chan[c].devctl;

        for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++) {
            const UINT8 i = ATA_SNAP_DRV_IDX(c, d);
            const ata_snap_drive_t *o = &in->drv[i];
            ata_drive_state_t *drv = &channels[c].drive[d];

            /* `present` is not restored — the disk pointer is a live host
             * attachment (disk_attach_to_controllers at boot), exactly as in
             * v1.  It rides along so the 86Box axis can tell HDD from ATAPI. */
            drv->status   = o->status;
            drv->error    = o->error;
            drv->features = o->features;
            drv->nsect    = o->nsect;
            drv->lbal     = o->lbal;
            drv->lbam     = o->lbam;
            drv->lbah     = o->lbah;
            drv->last_cmd = o->command;

            drv->multi_count = o->multi_count;
            drv->cur_heads   = o->cur_heads;
            drv->cur_spt     = o->cur_spt;

            drv->pio_block_sects_left = o->pio_block_sects_left;
            drv->dma_pending  = o->dma_pending ? TRUE : FALSE;
            drv->dma_is_write = o->dma_is_write ? TRUE : FALSE;
            drv->dma_count    = o->dma_count;
            drv->dma_lba      = o->dma_lba;

            /* Re-derive the words counter with the exact inverse of what save
             * wrote, gated on the hardware's own liveness bit.  DRQ clear means
             * no transfer is in flight, whatever pos says — our engine holds
             * "pio_words_left > 0 iff DRQ" as an invariant (the PIO paths drop
             * DRQ in the same branch that lands words_left on 0), and 86Box
             * holds the same one.
             *
             * ★DRQ alone is not enough: an ATAPI data phase also raises it, and
             * there the position lives in atapi_drq_pos/buf_pos instead —
             * ata_data_read16 takes its ATAPI branch BEFORE consulting
             * pio_words_left, so a non-zero value here would never be read but
             * would still make this drive the pio_buf owner and clobber the
             * shared sector batch.  Mirror that branch's own condition. */
            const ata_snap_atapi_t *a = &in->atapi[i];
            BOOLEAN atapi_phase = is_cdrom(drv) && o->command == ATA_CMD_PACKET &&
                                  a->total_remaining > 0;
            /* §write-bsy — 쓰기 섹터 사이의 BSY (다음 섹터가 남았다) 도 데이터 단계가 살아 있다: 완료는 아래에서 다시 건다 */
            const BOOLEAN wr_bsy = !atapi_phase && (o->status & ATA_STAT_BSY) && o->nsect &&
                                   (o->command == ATA_CMD_WRITE_PIO || o->command == ATA_CMD_WRITE_EXT);
            drv->pio_words_left = (!atapi_phase && ((o->status & ATA_STAT_DRQ) || wr_bsy))
                                    ? (UINT16)((512 - (o->pio_pos & 0x1FF)) / 2)
                                    : 0;

            /* ★pio_sects_left is DERIVED from nsect, not read back (M4-c).
             * One ledger: nsect now means the same thing on both axes
             * ("sectors remaining, in-flight one included" = ATA-4 Sector
             * Count), while our internal counter excludes a sector already
             * staged in the read buffer.  Trusting the payload field instead
             * made a cross-loaded READ come back one too high and run a sector
             * PAST the end of the command.
             *
             * ★The 0-encoding is disambiguated by the hardware's own liveness
             * bit rather than by guessing: Sector Count 0 means 256 at command
             * issue and 0 remaining at completion, and those two are told apart
             * by whether a transfer is actually in flight (DRQ).  A command
             * cannot simultaneously have 0 sectors left and a live data
             * transfer.  The 256 case is reachable: setup does not rewrite
             * nsect, so a 256-sector READ sits at nsect == 0 until its first
             * sector drains.
             *
             * READ stages one sector at setup and decrements; WRITE does not,
             * so only the read family carries the off-by-one. */
            {
                const BOOLEAN pio_live = !atapi_phase &&
                                         (o->status & ATA_STAT_DRQ) != 0;
                UINT16 remaining = o->nsect ? (UINT16)o->nsect
                                            : (pio_live ? 256u : 0u);
                BOOLEAN read_staged = pio_live &&
                                      (o->command == ATA_CMD_READ_PIO ||
                                       o->command == ATA_CMD_READ_EXT ||
                                       o->command == ATA_CMD_READ_MULTIPLE);
                if (read_staged && remaining)
                    remaining--;
                drv->pio_sects_left = remaining;

                /* Load-path only: a derived field is invisible in the payload
                 * by construction, so without this line there is no way to
                 * check the derivation against a fabricated mid-transfer TLV.
                 * Fires only when a PIO transfer was actually in flight, which
                 * an idle safepoint never is. */
                if (pio_live)
                    serial_printf("[ATA] snap load: ch%d dev%d cmd=%02x "
                                  "nsect=%d DRQ=1 staged=%d -> pio_sects_left=%d\n",
                                  (INT64)c, (INT64)i, (UINT64)o->command,
                                  (INT64)o->nsect, (INT64)(read_staged ? 1 : 0),
                                  (INT64)drv->pio_sects_left);
            }
            drv->pio_lba        = o->pio_lba;
            if (drv->pio_words_left > 0 && owner[c] == 0xFF)
                owner[c] = i;

            ata_drive_state_t *dv = drv;
            dv->atapi_cmd = a->cmd;
            for (UINT8 k = 0; k < ATAPI_PACKET_SIZE; k++)
                dv->atapi_pkt[k] = a->pkt[k];
            dv->atapi_packet_dma      = a->packet_dma ? TRUE : FALSE;
            dv->atapi_out_total       = 0;   /* §mode-pages: a data-out phase is not carried */
            dv->atapi_pass            = FALSE;
            dv->sense_key             = a->sense_key;
            dv->asc                   = a->asc;
            dv->ascq                  = a->ascq;
            dv->cd_locked             = a->cd_locked ? TRUE : FALSE;
            /* §cd-ua — the UA rides in the record's 86Box unit_attention
             * byte.  The transition does not (86Box keeps it in cd_status,
             * outside this record): the restored disc is simply in. */
            dv->cd_ua                 = a->unit_attention <= 2 ? a->unit_attention : 0;
            dv->cd_transition         = FALSE;
            dv->cd_empty_until        = 0;
            dv->cd_out_unseen         = FALSE;
            dv->cd_out_until          = 0;
            { cd_backend_t *rcd = get_cd_backend(dv);
              dv->cd_present = rcd && rcd->is_media_present(rcd); }
            dv->cd_media_pulled       = FALSE;
            /* Prefer the discrete bytes; fall back to the sense buffer's
             * fixed positions when the payload came from the 86Box axis,
             * which keeps the whole buffer and not the three scalars. */
            if (!a->sense_key && !a->asc && !a->ascq) {
                dv->sense_key = a->sense[2];
                dv->asc       = a->sense[12];
                dv->ascq      = a->sense[13];
            }
            dv->atapi_pkt_pos         = a->pkt_pos;
            dv->atapi_buf_pos         = a->buf_pos;
            dv->atapi_buf_len         = a->buf_len;
            dv->atapi_drq_pos         = a->drq_pos;
            dv->atapi_total_remaining = a->total_remaining;
            dv->atapi_drq_bytes       = a->drq_bytes;
            dv->atapi_remaining_blocks = a->remaining_blocks;
            dv->atapi_next_lba        = a->next_lba;
            /* §cd-subq — saved inside a READ CD block's subchannel: atapi_sub is not in
             * the record, so read it again for the frame being sent (next_lba - 1). */
            if (dv->atapi_cmd == ATAPI_CMD_READ_CD && (dv->atapi_pkt[10] & 0x07) &&
                dv->atapi_buf_pos < dv->atapi_buf_len && dv->atapi_next_lba > 0) {
                cd_backend_t *rcd = get_cd_backend(dv);
                if (rcd) atapi_fill_sub(rcd, dv->atapi_next_lba - 1, dv->atapi_pkt[10] & 0x07);
            }
        }
    }

    /* Rebuild the shared PIO buffer as a one-sector batch.  load_next_sector
     * then sees batch_cur_sect + 1 == batch_n and refetches from pio_lba, so
     * dropping the READ prefetch costs nothing (note §2.3). */
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {   /* each channel's own staging */
        pio_sel(c);
        invalidate_pio_batch();
        atapi_stage_reset();      /* §disk-async — 받아 둔 CD 섹터는 저장되지 않았다: 다음 섹터는 동기로 */
        if (owner[c] == 0xFF) continue;
        ata_drive_state_t *drv = &channels[c].drive[owner[c] & 1];
        const UINT8 *src = in->pio_buf[owner[c]];
        for (UINTN w = 0; w < SECTOR_WORDS; w++)
            P->sector_buf[w] = (UINT16)(src[w * 2] | ((UINT16)src[w * 2 + 1] << 8));
        P->batch_n        = 1;
        P->batch_cur_sect = 0;
        P->batch_lba      = drv->pio_lba;
        P->buf_pos        = SECTOR_WORDS - drv->pio_words_left;
        P->pio_owner      = drv;
    }

    for (UINTN k = 0; k < ATAPI_BUF_SIZE; k++)
        atapi_buf[k] = in->atapi_buf[k];

    /* §write-bsy — 섹터를 받고 BSY 인 채 저장된 PIO 쓰기: 완료 타이머는 스냅샷 밖이라 (위에서 지웠다) 다시 건다.
     *   안 걸면 게스트가 IRQ14 를 영영 기다린다.  다음 섹터가 남았으면 DRQ, 마지막이면 DRDY+DSC. */
    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++) {
        ata_channel_t *ch = &channels[c];
        ata_drive_state_t *drv = cur_drive(ch);
        if (!drv->disk || is_cdrom(drv) || !(drv->status & ATA_STAT_BSY)) continue;
        if (drv->last_cmd != ATA_CMD_WRITE_PIO && drv->last_cmd != ATA_CMD_WRITE_EXT) continue;
        ata_arm_completion(ch, ATA_PEND_PIO_WRITE,
                           drv->nsect ? (UINT8)(ATA_STAT_DRDY | ATA_STAT_SKC | ATA_STAT_DRQ)
                                      : (UINT8)(ATA_STAT_DRDY | ATA_STAT_SKC),
                           ata_write_bsy_us() ? ata_write_bsy_us() : ATA_DELAY_WRITE_US);
        serial_printf("[ATA] snap load: ch%d 쓰기 BSY (nsect=%d) — 완료를 다시 건다 (§write-bsy)\n",
                      (INT64)c, (INT64)drv->nsect);
    }

    for (UINT8 c = 0; c < ATA_NUM_CHANNELS; c++)
        for (UINT8 d = 0; d < ATA_DRIVES_PER_CH; d++)
            if (in->atapi[ATA_SNAP_DRV_IDX(c, d)].flags & ATA_SNAP_ATAPI_FLAG_IRQ_DUE)
                ata_arm_completion(&channels[c], ATA_PEND_PIO_ERR, 0, 100);        /* only the interrupt is left of it */

    ata_poke_arm();   /* §ide-coalesce — 불러온 상태가 쓰기 단계면 깨움을 다시 건다 (휠은 스냅샷에 없다) */
    return EFI_SUCCESS;
}

static snapshot_device_ops_t ata_snap_ops = {
    .name        = "ata",
    .magic       = 0x20415441U,    /* 'ATA ' */
    .version     = 3,
    .size        = ata_snap_size_fn,
    .fingerprint = NULL,
    .save        = ata_snap_save,
    .load        = ata_snap_load,
};

/* ================================================================== */
/* ATAPI device-emul selftest (DEBUG_MODE only)                        */
/*                                                                      */
/* Drives the static atapi_exec_packet() dispatcher against a synthetic */
/* ata_channel_t / ata_drive_state_t pair (NIEN set so ata_raise_irq    */
/* short-circuits without touching the real PIC).  No VM entry, no      */
/* guest I/O — verifies dispatch + response shape + UA mechanic across  */
/* the canonical PACKET command set.  See atapi_selftest.h for the      */
/* rationale on why this lives inside ata.c rather than its own TU.     */
/* ================================================================== */

#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

#define SELFTEST_SECTORS  4

/* Synthetic cd_backend for the selftest — separate from
 * cd_backend_selftest.c's RAM canary because that one lives in another
 * TU and we want this test's state fully local. */
static UINT8 atapi_st_storage[SELFTEST_SECTORS * CD_SECTOR_SIZE];

static EFI_STATUS atapi_st_read(cd_backend_t *self, UINT64 lba,
                                UINTN count, VOID *buf)
{
    (void)self;
    if (lba + count > SELFTEST_SECTORS) return EFI_END_OF_MEDIA;
    UINT8 *src = atapi_st_storage + lba * CD_SECTOR_SIZE;
    UINT8 *dst = buf;
    for (UINTN i = 0; i < count * CD_SECTOR_SIZE; i++) dst[i] = src[i];
    return EFI_SUCCESS;
}

static BOOLEAN atapi_st_present(cd_backend_t *self)
{ (void)self; return TRUE; }

static cd_backend_t   atapi_st_cd;
static emu_disk_t     atapi_st_disk;
static ata_channel_t  atapi_st_ch;

static void atapi_st_setup(void)
{
    for (UINTN i = 0; i < sizeof(atapi_st_storage); i++)
        atapi_st_storage[i] = (UINT8)(i & 0xFF);

    /* cd_backend (sector 0 = pattern, single data track, present). */
    for (UINTN i = 0; i < sizeof(atapi_st_cd); i++)
        ((UINT8 *)&atapi_st_cd)[i] = 0;
    atapi_st_cd.read_sectors     = atapi_st_read;
    atapi_st_cd.is_media_present = atapi_st_present;
    atapi_st_cd.sector_count     = SELFTEST_SECTORS;
    atapi_st_cd.track_count      = 1;
    atapi_st_cd.tracks[0].number     = 1;
    atapi_st_cd.tracks[0].adr_ctrl   = 0x14;
    atapi_st_cd.tracks[0].start_lba  = 0;
    atapi_st_cd.tracks[0].length_lba = SELFTEST_SECTORS;
    atapi_st_cd.kind_name        = "ram";

    /* emu_disk wrapper — only the kind + cd_backend fields matter to
     * atapi_exec_packet's call path (via get_cd_backend()). */
    for (UINTN i = 0; i < sizeof(atapi_st_disk); i++)
        ((UINT8 *)&atapi_st_disk)[i] = 0;
    atapi_st_disk.kind        = EMU_DISK_CD;
    atapi_st_disk.cd_backend  = &atapi_st_cd;
    atapi_st_disk.param.valid = TRUE;

    /* Channel + drive — NIEN suppresses the IRQ-raise side effect, so
     * the dispatcher runs to completion without touching the real PIC.
     * The other channel fields can stay zero. */
    for (UINTN i = 0; i < sizeof(atapi_st_ch); i++)
        ((UINT8 *)&atapi_st_ch)[i] = 0;
    atapi_st_ch.devctl = ATA_DEVCTL_NIEN;
    atapi_st_ch.drive[0].disk = &atapi_st_disk;
    atapi_st_ch.drive[0].sense_key = ATAPI_SENSE_NONE;
}

/* Issue one CDB through the dispatcher.  Returns the post-call status
 * byte; atapi_buf holds the response (length = atapi_st_ch.drive[0]
 * .atapi_buf_len).  Sense state on drv is mutated as the dispatcher
 * sees fit (UA may drain on REQUEST_SENSE, etc.). */
static UINT8 atapi_st_exec(const UINT8 *cdb)
{
    ata_drive_state_t *drv = &atapi_st_ch.drive[0];
    for (UINTN i = 0; i < ATAPI_PACKET_SIZE; i++)
        drv->atapi_pkt[i] = cdb[i];
    drv->atapi_buf_len = 0;
    drv->status = 0;
    drv->error  = 0;

    atapi_exec_packet(&atapi_st_ch, drv);

    return drv->status;
}

/* Tiny pass/fail accumulator + log helpers — same shape as the
 * cd_backend_selftest battery output for grep symmetry. */
typedef struct { UINTN pass, fail; } st_tally_t;

/* Tag on the per-case lines.  Two batteries share this tally, so the prefix
 * follows whichever is running instead of always claiming ATAPI. */
static const char *st_tag = "ATAPI-SELFTEST";

static void st_pass(st_tally_t *t, const char *name)
{
    t->pass++;
    serial_printf("[%a] %s: PASS\n", st_tag, name);
}

static void st_fail(st_tally_t *t, const char *name, const char *why)
{
    t->fail++;
    serial_printf("[%a] %s: FAIL %s\n", st_tag, name, why);
}

#define ST_CHECK(t, name, cond, why) \
    do { if (cond) st_pass((t), (name)); else st_fail((t), (name), (why)); } while (0)

void atapi_selftest(void)
{
    serial_print("\n--- ATAPI Device-Emul Self-Test ---\n\n");
    st_tag = "ATAPI-SELFTEST";
    atapi_st_setup();
    ata_drive_state_t *drv = &atapi_st_ch.drive[0];

    st_tally_t t = { 0, 0 };
    UINT8 cdb[ATAPI_PACKET_SIZE];

    /* Case 1: TEST UNIT READY against present media — no error. */
    for (UINTN i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_CMD_TEST_UNIT_READY;
    (void)atapi_st_exec(cdb);
    ST_CHECK(&t, "tur_present",
             (drv->status & ATA_STAT_ERR) == 0,
             "ERR set on TUR against present media");

    /* Case 2: INQUIRY — verify 36-byte response, byte 0 = 0x05, byte 1 = 0x80. */
    for (UINTN i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_CMD_INQUIRY;
    cdb[4] = 36;
    (void)atapi_st_exec(cdb);
    ST_CHECK(&t, "inquiry_len",
             drv->atapi_buf_len == 36,
             "INQUIRY response length != 36");
    ST_CHECK(&t, "inquiry_devtype",
             (atapi_buf[0] & 0x1F) == 0x05,
             "INQUIRY PDT != CD-ROM");
    ST_CHECK(&t, "inquiry_removable",
             (atapi_buf[1] & 0x80) != 0,
             "INQUIRY byte 1 RMB bit not set");

    /* Case 3: READ CAPACITY — 8 bytes, last_lba = sector_count - 1
     * big-endian, blk_size = 2048 big-endian. */
    for (UINTN i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_CMD_READ_CAPACITY;
    (void)atapi_st_exec(cdb);
    ST_CHECK(&t, "read_cap_len",
             drv->atapi_buf_len == 8,
             "READ_CAPACITY response length != 8");
    {
        UINT32 last_lba = ((UINT32)atapi_buf[0] << 24)
                        | ((UINT32)atapi_buf[1] << 16)
                        | ((UINT32)atapi_buf[2] <<  8)
                        | (UINT32)atapi_buf[3];
        UINT32 blk_size = ((UINT32)atapi_buf[4] << 24)
                        | ((UINT32)atapi_buf[5] << 16)
                        | ((UINT32)atapi_buf[6] <<  8)
                        | (UINT32)atapi_buf[7];
        ST_CHECK(&t, "read_cap_last_lba",
                 last_lba == SELFTEST_SECTORS - 1,
                 "READ_CAPACITY last_lba mismatch");
        ST_CHECK(&t, "read_cap_blk_size",
                 blk_size == CD_SECTOR_SIZE,
                 "READ_CAPACITY blk_size != 2048");
    }

    /* Case 4: READ TOC (format 0, alloc 12) — 12 bytes, first_tr=1,
     * last_tr=1 for our single-track synthetic disc. */
    for (UINTN i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_CMD_READ_TOC;
    cdb[7] = 0x00;
    cdb[8] = 0x0C;
    (void)atapi_st_exec(cdb);
    ST_CHECK(&t, "read_toc_len",
             drv->atapi_buf_len >= 4,
             "READ_TOC response too short for header");
    ST_CHECK(&t, "read_toc_first_track",
             atapi_buf[2] == 1,
             "READ_TOC first_track != 1");
    ST_CHECK(&t, "read_toc_last_track",
             atapi_buf[3] == 1,
             "READ_TOC last_track != 1");

    /* Cases 5-11: §cd-ua, 86Box scsi_cdrom's UNIT ATTENTION / transition /
     * sense-clear sequence.  st_cmd runs one CDB with no allocation surprises. */
#define ST_CMD(op_, len_) do { \
        for (UINTN i_ = 0; i_ < ATAPI_PACKET_SIZE; i_++) cdb[i_] = 0; \
        cdb[0] = (op_); cdb[4] = (len_); (void)atapi_st_exec(cdb); } while (0)
#define ST_FAILED_WITH(key_) \
        ((drv->status & ATA_STAT_ERR) && drv->error == (((key_) << 4) | ATA_ERR_ABRT))

    /* Case 5: a disc into an empty drive (power-on too) = pending UA — the
     * first TUR fails UNIT ATTENTION, the sense bytes stay untouched. */
    drv->cd_present = TRUE; drv->cd_transition = FALSE; drv->cd_ua = 1;
    drv->sense_key = ATAPI_SENSE_NONE; drv->asc = 0; drv->ascq = 0;
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    ST_CHECK(&t, "ua_tur_fails",
             ST_FAILED_WITH(ATAPI_SENSE_UNIT_ATTENTION) && drv->cd_ua == 2 &&
             drv->sense_key == ATAPI_SENSE_NONE,
             "pending UA did not fail TUR once (86Box unit_attention 1 -> 2)");

    /* Case 6: REQUEST SENSE reports 06/28 from the UA and ends it. */
    ST_CMD(ATAPI_CMD_REQUEST_SENSE, 18);
    ST_CHECK(&t, "ua_req_sense",
             drv->atapi_buf_len == 18 && atapi_buf[2] == ATAPI_SENSE_UNIT_ATTENTION &&
             atapi_buf[12] == ATAPI_ASC_MEDIUM_CHANGED && drv->cd_ua == 0,
             "REQUEST SENSE did not report 06/28 and end the UA");

    /* Case 7: then the drive is ready. */
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    ST_CHECK(&t, "ua_then_ready", (drv->status & ATA_STAT_ERR) == 0,
             "TUR after the UA was read still failed");

    /* Case 8: INQUIRY passes a pending UA without consuming it. */
    drv->cd_ua = 1;
    ST_CMD(ATAPI_CMD_INQUIRY, 36);
    ST_CHECK(&t, "ua_inquiry_passes",
             (drv->status & ATA_STAT_ERR) == 0 && drv->cd_ua == 1,
             "INQUIRY failed or consumed a pending UA");

    /* Case 9: a reported UA the guest never reads is dropped by the next
     * command other than REQUEST SENSE — one failure, not a latch. */
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    ST_CHECK(&t, "ua_not_a_latch",
             (drv->status & ATA_STAT_ERR) == 0 && drv->cd_ua == 0,
             "an unread UA failed a second command");

    /* Case 10: a successful command clears the last failure's sense. */
    drv->sense_key = ATAPI_SENSE_ILLEGAL_REQUEST; drv->asc = ATAPI_ASC_INV_FIELD_IN_CDB;
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    ST_CHECK(&t, "sense_cleared_by_success",
             drv->sense_key == ATAPI_SENSE_NONE && drv->asc == 0,
             "TUR left the previous command's sense behind");

    /* Case 11: a disc replaced in one step (transition): TUR 02/3A,
     * REQUEST SENSE reports that; empty for CD_SWAP_MS; then TUR 06, RS 06/28. */
    drv->cd_transition = TRUE; drv->cd_ua = 0; drv->cd_empty_until = 0;
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    BOOLEAN tr_tur = ST_FAILED_WITH(ATAPI_SENSE_NOT_READY) &&
                     drv->asc == ATAPI_ASC_MEDIUM_NOT_PRESENT;
    ST_CMD(ATAPI_CMD_REQUEST_SENSE, 18);
    BOOLEAN tr_rs = atapi_buf[2] == ATAPI_SENSE_NOT_READY &&
                    atapi_buf[12] == ATAPI_ASC_MEDIUM_NOT_PRESENT &&
                    drv->cd_transition && drv->cd_empty_until;
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);                /* another asker, right behind: the drive is still empty */
    tr_rs = tr_rs && ST_FAILED_WITH(ATAPI_SENSE_NOT_READY) && drv->cd_transition;
    drv->cd_empty_until = 1;                             /* the time is over */
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    BOOLEAN tr_ua = ST_FAILED_WITH(ATAPI_SENSE_UNIT_ATTENTION);
    ST_CMD(ATAPI_CMD_REQUEST_SENSE, 18);
    BOOLEAN tr_rs2 = atapi_buf[2] == ATAPI_SENSE_UNIT_ATTENTION &&
                     atapi_buf[12] == ATAPI_ASC_MEDIUM_CHANGED;
    ST_CMD(ATAPI_CMD_TEST_UNIT_READY, 0);
    ST_CHECK(&t, "transition_sequence",
             tr_tur && tr_rs && tr_ua && tr_rs2 && (drv->status & ATA_STAT_ERR) == 0,
             "swap sequence is not TUR 02/3A, RS 02/3A, (CD_SWAP_MS) TUR 06, RS 06/28, TUR ok");

    /* Case 12: taken out and another disc in before the guest looked = replaced in one step; seen empty just now = empty
     * for the rest of CD_SWAP_MS; an empty drive of old = straight to the UA. */
    drv->cd_transition = FALSE; drv->cd_ua = 0; drv->cd_present = TRUE; drv->cd_out_unseen = FALSE; drv->cd_out_until = 0;
    atapi_media_now(drv, FALSE); atapi_media_now(drv, TRUE);
    const BOOLEAN out_unseen = drv->cd_transition && !drv->cd_empty_until && !drv->cd_ua;
    drv->cd_transition = FALSE;
    atapi_media_now(drv, FALSE); drv->cd_out_unseen = FALSE; drv->cd_out_until = tsc_now() + 1000000ull * tsc_per_us;
    atapi_media_now(drv, TRUE);
    const BOOLEAN out_seen = drv->cd_transition && drv->cd_empty_until;
    drv->cd_transition = FALSE;
    atapi_media_now(drv, FALSE); drv->cd_out_unseen = FALSE; drv->cd_out_until = 1;
    atapi_media_now(drv, TRUE);
    const BOOLEAN out_old = !drv->cd_transition && drv->cd_ua == 1;
    drv->cd_ua = 0;
    ST_CHECK(&t, "out_and_in_sequence", out_unseen && out_seen && out_old,
             "a disc out and another in: the guest is not shown an empty drive for long enough");
#undef ST_CMD
#undef ST_FAILED_WITH

    serial_printf("[ATAPI-SELFTEST] total: %d PASS / %d FAIL\n\n",
                  (UINT64)t.pass, (UINT64)t.fail);
}

/* ================================================================== */
/* CHS task-file advance selftest (DEBUG_MODE only)                    */
/*                                                                     */
/* ata_tf_advance() and get_lba() are the INVERSE and FORWARD halves   */
/* of one CHS<->LBA mapping, so they can be checked against each       */
/* other with no disk, no VM entry and no guest: step the registers N  */
/* times and the decode must read start + N, every time.               */
/*                                                                     */
/* ★This exists because no guest we can drive exercises the path.      */
/* SeaBIOS addresses our disk in LBA mode (measured: Device/Head =     */
/* 0xE0 on the HDD channel), so a FreeDOS boot proves only that the    */
/* LBA early-return left it alone.  Without this test the CHS arm      */
/* would ship on a code-reading argument alone — and it is precisely   */
/* the kind of arithmetic (1-based sectors, two nested rollovers)      */
/* where a reading is easy to get wrong.  The rollovers are the point: */
/* a straight run inside one track would pass with the head/cylinder   */
/* logic entirely broken.                                              */
/* ================================================================== */

static void ata_chs_st_case(st_tally_t *t, const char *name,
                            UINT8 spt, UINT8 heads,
                            UINT16 cyl0, UINT8 head0, UINT8 sect0,
                            UINTN steps)
{
    ata_channel_t ch;
    for (UINTN i = 0; i < sizeof(ch); i++) ((UINT8 *)&ch)[i] = 0;
    ata_drive_state_t *drv = &ch.drive[0];

    /* CHS mode: bit 6 clear.  0xA0 is the obsolete-bits pattern a real
     * guest writes; carrying it proves ata_tf_advance preserves bits 4-7. */
    ch.device_reg = (UINT8)(0xA0 | (head0 & 0x0F));
    drv->cur_spt   = spt;      /* non-zero so chs_geometry never needs a disk */
    drv->cur_heads = heads;
    drv->lbal = sect0;
    drv->lbam = (UINT8)(cyl0 & 0xFF);
    drv->lbah = (UINT8)(cyl0 >> 8);

    const UINT64 base = get_lba(&ch, drv);
    BOOLEAN ok = TRUE;
    UINTN   bad_step = 0;
    UINT64  got = base, want = base;

    for (UINTN k = 1; k <= steps; k++) {
        ata_tf_advance(&ch, drv);
        got  = get_lba(&ch, drv);
        want = base + k;
        if (got != want) { ok = FALSE; bad_step = k; break; }
        /* The registers must stay inside their architected ranges — a decode
         * can come out right while the fields themselves are nonsense. */
        if (drv->lbal == 0 || drv->lbal > spt ||
            (ch.device_reg & 0x0F) >= heads ||
            (ch.device_reg & 0xF0) != 0xA0) {
            ok = FALSE; bad_step = k; break;
        }
    }

    if (ok) {
        st_pass(t, name);
    } else {
        serial_printf("  [ATA-CHS] %a: step %d -> lba %d, want %d "
                      "(c=%d h=%d s=%d devreg=%x)\n",
                      name, (INT64)bad_step, (UINT64)got, (UINT64)want,
                      (UINT64)(((UINT16)drv->lbah << 8) | drv->lbam),
                      (UINT64)(ch.device_reg & 0x0F), (UINT64)drv->lbal,
                      (UINT64)ch.device_reg);
        st_fail(t, name, "CHS advance disagrees with CHS decode");
    }
}

void ata_chs_selftest(void)
{
    serial_print("\n--- ATA CHS Task-File Advance Self-Test ---\n\n");
    st_tag = "ATA-CHS-SELFTEST";
    st_tally_t t = { 0, 0 };

    /* Enough steps to cross many track and cylinder boundaries, from start
     * positions that sit just before each kind of rollover. */
    ata_chs_st_case(&t, "chs_63x16_from_c0h0s1",   63, 16,    0,  0,  1, 4096);
    ata_chs_st_case(&t, "chs_63x16_track_edge",    63, 16,    5,  3, 63,  256);
    ata_chs_st_case(&t, "chs_63x16_cyl_edge",      63, 16,   12, 15, 63,  256);
    ata_chs_st_case(&t, "chs_17x4_small_geom",     17,  4,    0,  0,  1, 1024);
    ata_chs_st_case(&t, "chs_255x16_max_spt",     255, 16,    2,  1,254,  512);
    ata_chs_st_case(&t, "chs_63x1_single_head",    63,  1,    7,  0, 60,  256);
    ata_chs_st_case(&t, "chs_1x1_degenerate",       1,  1,    3,  0,  1,   64);
    ata_chs_st_case(&t, "chs_63x16_high_cyl",      63, 16, 1023, 15, 63,  128);

    /* LBA mode must be a no-op here — the registers stay parked at the
     * command's start address and pio_lba carries progress instead (§3.1).
     * Getting this backwards is the failure that would break cross-load. */
    {
        ata_channel_t ch;
        for (UINTN i = 0; i < sizeof(ch); i++) ((UINT8 *)&ch)[i] = 0;
        ata_drive_state_t *drv = &ch.drive[0];
        ch.device_reg = 0xE5;              /* LBA bit set, LBA[27:24] = 5 */
        drv->cur_spt = 63; drv->cur_heads = 16;
        drv->lbal = 0x11; drv->lbam = 0x22; drv->lbah = 0x33;
        const UINT64 before = get_lba(&ch, drv);
        for (UINTN k = 0; k < 8; k++) ata_tf_advance(&ch, drv);
        ST_CHECK(&t, "lba_mode_is_noop",
                 get_lba(&ch, drv) == before && ch.device_reg == 0xE5 &&
                 drv->lbal == 0x11 && drv->lbam == 0x22 && drv->lbah == 0x33,
                 "ata_tf_advance touched the registers in LBA mode");
    }

    serial_printf("[ATA-CHS-SELFTEST] total: %d PASS / %d FAIL\n\n",
                  (UINT64)t.pass, (UINT64)t.fail);
}

/* ================================================================== */
/* Mode page selftest (DEBUG_MODE only, §mode-pages)                   */
/*                                                                     */
/* Expected bytes are the reference's (86Box scsi_cdrom.c tables), not */
/* ours read back: 5A 41 is what Win98 asks at every mount and what    */
/* the 86Box port log answered with `00 0E 03 00 00 00 00 00 01 06 FF  */
/* FF 00 00 00 00` (medium type 03 there: an audio disc).  The MODE    */
/* SELECT cases feed the parameter list through the data-out path the  */
/* guest uses, word by word.                                           */
/* ================================================================== */

static BOOLEAN ms_st_bytes(UINTN at, const UINT8 *want, UINTN n)
{
    for (UINTN i = 0; i < n; i++)
        if (atapi_buf[at + i] != want[i]) return FALSE;
    return TRUE;
}

static void ms_st_sense10(UINT8 pc_page, UINT16 alloc)
{
    UINT8 cdb[ATAPI_PACKET_SIZE] = { ATAPI_CMD_MODE_SENSE_10, 0, pc_page, 0, 0, 0, 0,
                                     (UINT8)(alloc >> 8), (UINT8)alloc, 0, 0, 0 };
    (void)atapi_st_exec(cdb);
}

/* MODE SELECT(10), PF=1, with `plist` (header included) through data-out. */
static void ms_st_select10(const UINT8 *plist, UINT16 n)
{
    ata_drive_state_t *drv = &atapi_st_ch.drive[0];
    UINT8 cdb[ATAPI_PACKET_SIZE] = { ATAPI_CMD_MODE_SELECT_10, 0x10, 0, 0, 0, 0, 0,
                                     (UINT8)(n >> 8), (UINT8)n, 0, 0, 0 };
    drv->lbam = 0; drv->lbah = 0;
    (void)atapi_st_exec(cdb);
    for (UINT16 i = 0; i < n && drv->atapi_out_total > 0; i += 2)
        atapi_data_out16(&atapi_st_ch, drv,
                         (UINT16)(plist[i] | ((i + 1 < n ? plist[i + 1] : 0) << 8)));
}

void ata_ms_selftest(void)
{
    serial_print("\n--- ATAPI Mode Page Self-Test ---\n\n");
    st_tag = "ATAPI-MS-SELFTEST";
    st_tally_t t = { 0, 0 };
    atapi_st_setup();
    ata_drive_state_t *drv = &atapi_st_ch.drive[0];
    __builtin_memcpy(drv->ms_saved, atapi_ms_default, sizeof drv->ms_saved);

    ms_st_sense10(0x41, 16);              /* page 01, changeable */
    {
        static const UINT8 hdr[2]  = { 0x00, 0x0E };
        static const UINT8 page[8] = { 0x01, 0x06, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        ST_CHECK(&t, "sense_01_changeable",
                 !(drv->status & ATA_STAT_ERR) && drv->atapi_buf_len == 16 &&
                 ms_st_bytes(0, hdr, 2) && ms_st_bytes(8, page, 8),
                 "5A 41 differs from the reference's answer");
    }

    ms_st_sense10(0x0E, 0x18);            /* page 0E, current */
    {
        static const UINT8 page[16] = { 0x8E, 0x0E, 0x04, 0x00, 0x00, 0x00, 0x00, 0x4B,
                                        0x01, 0xFF, 0x02, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        ST_CHECK(&t, "sense_0e_default",
                 !(drv->status & ATA_STAT_ERR) && drv->atapi_buf_len == 24 &&
                 ms_st_bytes(8, page, 16),
                 "page 0E power-on value differs from the reference");
    }

    ms_st_sense10(0x2A, 0x1C);            /* page 2A, current */
    {
        UINT8 page[20] = { 0x2A, 0x12, 0x07, 0x00, 0x7F, 0x01, 0x2D, 0x03,
                                        (ATAPI_MS_SPEED_X * 176u) >> 8, (ATAPI_MS_SPEED_X * 176u) & 0xFF,
                                        0x01, 0x00, 0x00, 0x00,
                                        (ATAPI_MS_SPEED_X * 176u) >> 8, (ATAPI_MS_SPEED_X * 176u) & 0xFF,
                                        0x00, 0x00, 0x00, 0x00 };
        if (cd_drive_is_writer(drv_cd(drv))) { page[2] = 0x3F; page[3] = 0x37; }      /* §cd-pass */
        else if (mmc_drive_is_dvd(drv_cd(drv)))
            page[2] |= 0x08;              /* §dvd-caps — the one byte we differ in */
        ST_CHECK(&t, "sense_2a_current",
                 !(drv->status & ATA_STAT_ERR) && drv->atapi_buf_len == 28 &&
                 ms_st_bytes(8, page, 20),
                 "page 2A differs from the reference's table + speed (+ §dvd-caps)");
    }

    ms_st_sense10(0x3F, 0x400);           /* all pages: the reference's 64 slots */
    ST_CHECK(&t, "sense_all_pages_len",
             !(drv->status & ATA_STAT_ERR) &&
             drv->atapi_buf_len == 8 + (8 + 8 + 16 + 22 + 20) + 59 * 2,
             "0x3F length is not 5 pages + 59 empty slot headers");

    ms_st_sense10(0x05, 0x40);            /* outside the set */
    ST_CHECK(&t, "sense_unsupported_page",
             (drv->status & ATA_STAT_ERR) && drv->asc == ATAPI_ASC_INV_FIELD_IN_CDB,
             "page 05 not refused with INVALID FIELD IN CDB");

    {   /* Win98 CD Player's own MODE SELECT(10): page 0E, volumes changed. */
        static const UINT8 plist[24] = { 0, 0, 0, 0, 0, 0, 0, 0,
                                         0x0E, 0x0E, 0x04, 0x00, 0x00, 0x00, 0x00, 0x4B,
                                         0x01, 0x80, 0x02, 0x40, 0x00, 0x00, 0x00, 0x00 };
        ms_st_select10(plist, 24);
        ST_CHECK(&t, "select_0e_applies",
                 !(drv->status & ATA_STAT_ERR) && drv->atapi_out_total == 0 &&
                 drv->ms_saved[0x0e][9] == 0x80 && drv->ms_saved[0x0e][11] == 0x40,
                 "MODE SELECT page 0E did not take the volumes");
        ms_st_sense10(0x0E, 0x18);
        ST_CHECK(&t, "select_0e_reads_back",
                 atapi_buf[8 + 9] == 0x80 && atapi_buf[8 + 11] == 0x40,
                 "MODE SENSE does not report the selected volumes");
        ms_st_sense10(0x8E, 0x18);        /* defaults stay the defaults */
        ST_CHECK(&t, "select_leaves_defaults",
                 atapi_buf[8 + 9] == 0xFF && atapi_buf[8 + 11] == 0xFF,
                 "PC=2 reports the selected values");
    }

    {   /* A byte the changeable mask forbids: page 2A, all-zero mask. */
        static const UINT8 plist[30] = { 0, 0, 0, 0, 0, 0, 0, 0,
                                         0x2A, 0x12, 0x00 };
        ms_st_select10(plist, 30);
        ST_CHECK(&t, "select_unchangeable_refused",
                 (drv->status & ATA_STAT_ERR) &&
                 drv->asc == ATAPI_ASC_INV_FIELD_IN_PARAM_LIST && drv->atapi_out_total == 0,
                 "changing page 2A byte 2 was not refused");
    }

    {   /* Data-out arrives in blocks no larger than the host's byte count. */
        static const UINT8 plist[24] = { 0, 0, 0, 0, 0, 0, 0, 0,
                                         0x0E, 0x0E, 0x04, 0x00, 0x00, 0x00, 0x00, 0x4B,
                                         0x01, 0x10, 0x02, 0x20, 0x00, 0x00, 0x00, 0x00 };
        UINT8 cdb[ATAPI_PACKET_SIZE] = { ATAPI_CMD_MODE_SELECT_10, 0x10, 0, 0, 0, 0, 0, 0, 24, 0, 0, 0 };
        drv->lbam = 10; drv->lbah = 0;
        (void)atapi_st_exec(cdb);
        BOOLEAN first = drv->atapi_drq_bytes == 10 && (drv->status & ATA_STAT_DRQ) &&
                        (drv->nsect & 0x03) == 0;
        for (UINT16 i = 0; i < 10; i += 2)
            atapi_data_out16(&atapi_st_ch, drv, (UINT16)(plist[i] | (plist[i + 1] << 8)));
        BOOLEAN second = drv->atapi_drq_bytes == 10 && drv->atapi_out_total == 24;
        for (UINT16 i = 10; i < 24; i += 2)
            atapi_data_out16(&atapi_st_ch, drv, (UINT16)(plist[i] | (plist[i + 1] << 8)));
        ST_CHECK(&t, "select_blocks_by_byte_count",
                 first && second && !(drv->status & ATA_STAT_ERR) &&
                 drv->ms_saved[0x0e][9] == 0x10 && drv->ms_saved[0x0e][11] == 0x20,
                 "data-out did not follow the byte count limit");
    }

    /* The MODE SELECTs above pushed this fake drive's page 0E into cdda;
     * put the power-on ports back before any real drive is heard. */
    cdda_set_output(1, 255, 2, 255);

    serial_printf("[ATAPI-MS-SELFTEST] total: %d PASS / %d FAIL\n\n",
                  (UINT64)t.pass, (UINT64)t.fail);
}

#endif /* DEBUG_MODE >= 1 */
