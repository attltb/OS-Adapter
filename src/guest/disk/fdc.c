/*
 * fdc.c — Virtual 82077AA Floppy Disk Controller.
 *
 * Emulates a single 82077AA FDC with up to 4 drives.
 * Data transfers use ISA DMA channel 2.  IRQ6 signals
 * command completion (seek end, result phase entry).
 *
 * Bochs reference:  iodev/floppy.cc
 * SeaBIOS reference: src/hw/floppy.c
 */

#include "guest/disk/fdc.h"
#include "guest/machine.h"
#include "guest/command.h"
#include "guest/ioport.h"
#include "guest/disk/disk_internal.h"
#include "guest/dma/dma.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "tools/snapshot.h"
#include "tools/timer.h"

/* Forward decl — definition near end of file. */
static snapshot_device_ops_t fdc_snap_ops;

/* ================================================================== */
/* Constants                                                           */
/* ================================================================== */

#define FDC_MAX_DRIVES      4
#define FDC_SECTOR_SIZE     512

/* ================================================================== */
/* Per-drive state                                                     */
/* ================================================================== */

typedef struct {
    emu_disk_t *disk;           /* NULL = no drive present */
    UINT8  cylinder;            /* current head position */
    UINT8  head;                /* current head (0 or 1) */
    UINT8  sector;              /* current sector (1-based) */
    UINT8  eot;                 /* end-of-track sector number */
    BOOLEAN motor_on;           /* motor state from DOR */
    BOOLEAN dir_changed;        /* disk change line (DIR bit 7) */
} fdc_drive_state_t;

/* ================================================================== */
/* Controller state                                                    */
/* ================================================================== */

static struct {
    /* Registers */
    UINT8 dor;                  /* Digital Output Register */
    UINT8 msr;                  /* Main Status Register */
    UINT8 dsr;                  /* Data Rate Select Register (raw last write) */
    /* DRATE SEL — the low two bits of DSR and of CCR are the SAME physical
     * bits per the 82077AA datasheet, so a write to either port lands here.
     * We keep no timing model, but the guest's choice is state. */
    UINT8 rate;

    /* Status registers (result phase) */
    UINT8 st0;
    UINT8 st1;
    UINT8 st2;

    /* Command FIFO */
    UINT8 cmd_buf[16];
    UINT8 cmd_len;
    UINT8 cmd_pos;
    UINT8 result_buf[16];
    UINT8 result_len;
    UINT8 result_pos;
    BOOLEAN in_result;

    /* Active command tracking */
    UINT8 pending_command;      /* command currently being executed */
    BOOLEAN TC;                 /* Terminal Count from DMA */

    /* Interrupt state */
    BOOLEAN pending_irq;
    BOOLEAN pending_irq_after_dma;  /* set by DMA callback, checked after dma_set_drq returns */
    UINT8 reset_sensei;         /* 4 → 0: number of sense-int's left after reset */

    /* Configure command state */
    UINT8 config;               /* configure byte (EIS, EFIFO, POLL, FIFOTHR) */
    UINT8 pretrk;               /* precompensation track */
    UINT8 perp_mode;            /* perpendicular mode */
    UINT8 specify[2];           /* SPECIFY: [0] = SRT|HUT, [1] = HLT|ND */
    /* LOCK command state.  Its architectural job is to protect the CONFIGURE
     * values from a SOFTWARE reset (only a hard reset clears it); it is also
     * DUMPREG result byte 7 bit 7.  Both were missing — see
     * docs/oracle/INVESTIGATION-86box-fdc-mapping.md §3.1-3.2. */
    UINT8 lock;

    /* Sector buffer for DMA transfers */
    UINT8 floppy_buffer[FDC_SECTOR_SIZE];
    UINT16 floppy_buffer_index;

    /* Format track state */
    UINT16 format_count;        /* format operations remaining */
    UINT8  format_fillbyte;     /* fill byte for format */

    /* Per-drive state */
    fdc_drive_state_t drive[FDC_MAX_DRIVES];
} fdc;

/* One-shot completion timer (Bochs floppy.cc s.floppy_timer_index analogue).
 * Kept OUTSIDE the snapshotted fdc struct: the timer-wheel registration is
 * host-side state, not guest state, so it must not ride along in a snapshot.
 * -1 = no completion pending. */
static int fdc_timer_handle = -1;

/* ================================================================== */
/* Helpers                                                             */
/* ================================================================== */

static inline UINT8 current_drive(void)
{
    return fdc.dor & 0x03;
}

static inline fdc_drive_state_t *cur_drv(void)
{
    return &fdc.drive[current_drive()];
}

/* MT (Multi-Track) is bit 7 of the command byte, and pending_command holds
 * that byte for every command that can reach increment_sector().  Keeping a
 * separate multi_track flag was a second ledger for the same bit; deriving it
 * removes the chance of the two disagreeing (same treatment the DMA payload
 * gave its decoded mode fields). */
static inline BOOLEAN fdc_multi_track(void)
{
    return (fdc.pending_command & FDC_CMD_MT) != 0;
}

/* ================================================================== */
/* IRQ                                                                 */
/* ================================================================== */

static void raise_interrupt(void)
{
    gsi_spark(FDC_IRQ);
    fdc.pending_irq = TRUE;
    fdc.reset_sensei = 0;
    /* vcpu_run's pre-VMRUN try_irq_dispatch handles injection — no
     * in-line dispatch (callers may run on AP). */
}

/* Forward declarations */
static void enter_result_phase(void);

/*
 * Called after dma_set_drq() returns in fdc_exec_cmd().
 * At that point the DMA transfer has completed synchronously
 * and the callback has set st0/st1/st2 + pending_irq_after_dma.
 */
static void fdc_dma_complete(void)
{
    if (!fdc.pending_irq_after_dma)
        return;
    fdc.pending_irq_after_dma = FALSE;
    enter_result_phase();
}

/* ================================================================== */
/* Phase transitions                                                   */
/* ================================================================== */

static void enter_idle_phase(void)
{
    fdc.pending_command = 0;
    fdc.msr &= FDC_MSR_NDMA;
    fdc.msr |= FDC_MSR_RQM;
    fdc.cmd_pos = 0;
    fdc.in_result = FALSE;
}

/* MSR for the whole result phase — §one writer.
 *
 * ★CB (bit 4) belongs here.  82077AA datasheet, MSR bit 4: "CB goes high
 * when the last byte of the command phase is written, and low at the end of
 * the RESULT phase" — so it is asserted for every result byte, not just the
 * transfer commands.  Six of the seven result-phase entries used to omit it
 * and only enter_result_phase() had it, which is how the omission survived:
 * the commands that carry data looked right.
 *
 * What the omission cost (measured 2026-08-07, real Award ROM axis): the
 * BIOS's post-reset SENSE INTERRUPT drill polls CB to learn that another
 * result byte is coming.  With CB clear it wrote the one command byte, read
 * ST0, and then span on MSR — 12,176 reads, all 0xC0, never taking the second
 * byte (PCN).  POST never finished FDC init, and the controller stayed parked
 * in the result phase for the rest of the machine's life, so Win95 Setup's
 * DETECTFLOPPY later read MSR, saw DIO=1 (controller-to-host: no command can
 * be issued) and gave up after four tries — no *PNP0700 node, no floppy
 * controller in the installed system.  86Box fdc_sis() sets the same bit:
 * `fdc->stat = (fdc->stat & 0xf) | 0xd0`.
 *
 * NOTE: the low nibble (ACTA-ACTD drive-seeking) is cleared here where 86Box
 * preserves it.  That difference is untested — no observed symptom either
 * way — so it is left alone rather than folded into this fix. */
static void enter_result_msr(void)
{
    fdc.msr &= FDC_MSR_NDMA;
    fdc.msr |= FDC_MSR_RQM | FDC_MSR_DIO | FDC_MSR_BUSY;
}

static void enter_result_phase(void)
{
    UINT8 drv = current_drive();
    fdc_drive_state_t *d = &fdc.drive[drv];

    /* Build 7-byte result for read/write/format commands */
    fdc.result_buf[0] = fdc.st0;
    fdc.result_buf[1] = fdc.st1;
    fdc.result_buf[2] = fdc.st2;
    fdc.result_buf[3] = d->cylinder;
    fdc.result_buf[4] = d->head;
    fdc.result_buf[5] = d->sector;
    fdc.result_buf[6] = 2;  /* sector size code: 512 bytes */
    fdc.result_len = 7;
    fdc.result_pos = 0;
    fdc.in_result = TRUE;

    enter_result_msr();

    fdc.pending_command = 0;

    raise_interrupt();
}

/* ================================================================== */
/* Deferred completion timer                                           */
/*                                                                     */
/* Bochs floppy.cc completes commands asynchronously: floppy_command() */
/* sets the controller BUSY and calls activate_timer(step_delay /      */
/* sector_time); timer() later runs the DMA transfer / seek finish and */
/* raises IRQ6.  We mirror that observable contract — the command's    */
/* completion IRQ and result phase arrive a media-access quantum AFTER */
/* the guest returns from the command-byte OUT, not synchronously      */
/* inside it.  That intermediate "BUSY, no result yet" window is what   */
/* interrupt-driven vendor install drivers (e.g. the Korean MS-DOS 6.2 */
/* Setup file-copy loop) wait on; our old synchronous completion       */
/* skipped it and those drivers timed the read out as an error.        */
/*                                                                     */
/* Delay magnitude: our guest runs natively (KVM) on a real wall-clock */
/* timer, unlike Bochs's virtual (instruction-driven) clock.  Scaling  */
/* seek delay by cylinder count the way Bochs does would impose real   */
/* multi-hundred-ms stalls with no benefit to the guest's IRQ-driven   */
/* contract, so every deferred command completes one media-access      */
/* quantum (≈ Bochs's per-sector 200000/spt µs) later.                 */
/* ================================================================== */

static UINT64 fdc_completion_delay_us(UINT8 drv)
{
    UINT8 spt = fdc.drive[drv].disk ? disk_drive_spt(fdc.drive[drv].disk) : 18;
    if (spt == 0) spt = 18;
    /* Bochs: time to access one sector at 300 rpm = 200000/spt µs. */
    return 200000ULL / spt;
}

static void fdc_cancel_timer(void)
{
    if (fdc_timer_handle >= 0) {
        timer_unregister(fdc_timer_handle);
        fdc_timer_handle = -1;
    }
}

/* Runs on BSP (timer_register_bsp) one media-access quantum after the
 * command was issued.  Dispatches on pending_command exactly like Bochs
 * floppy.cc timer(): finish the seek / read-ID / DMA transfer and raise
 * the completion IRQ. */
/* §disk-async — 아래(디스크 I/O 절)에 정의 */
static BOOLEAN fdc_rd_deferred;
/* §media-pull — the disk left the drive while a READ/WRITE/FORMAT on it waited
 * for its completion timer (fdc_dev_attach).  The command ends abnormal with
 * MA — the head finds no address mark, as on a drive emptied mid-command —
 * instead of transferring against whatever disk is in by then. */
static BOOLEAN fdc_media_pulled;
#define FDC_POLL_US 50ull
static BOOLEAN fdc_trk_settle(void);
static void    fdc_activate_timer(UINT64 delay_us);
static BOOLEAN floppy_read_sector(UINT8 drv, UINT32 lba);
static UINT32  chs_to_lba(UINT8 drv, UINT8 cyl, UINT8 head, UINT8 sect);

static void fdc_timer_fire(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;

    /* One-shot: pull ourselves off the wheel before acting so a callee
     * that re-arms the timer (none currently do) can't collide. */
    fdc_cancel_timer();

    UINT8 cmd = fdc.pending_command & 0x1F;
    switch (cmd) {
    case FDC_CMD_RECALIBRATE:
    case FDC_CMD_SEEK:
        /* ST0 was computed when the command was issued; the head-step
         * delay has elapsed — finish and signal seek-end. */
        enter_idle_phase();
        raise_interrupt();
        break;

    case FDC_CMD_READ_ID:
        /* ST0/ST1/ST2 already set at issue; publish the result phase. */
        enter_result_phase();
        break;

    case FDC_CMD_READ:
    case FDC_CMD_WRITE:
    case FDC_CMD_FORMAT_TRACK:
        if (fdc_media_pulled) {                     /* §media-pull */
            UINT8 drv_ = current_drive();
            fdc_media_pulled = FALSE;
            fdc_rd_deferred  = FALSE;
            fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv_].head << 2) | drv_;
            fdc.st1 = FDC_ST1_MA;
            fdc.st2 = 0;
            enter_result_phase();
            return;
        }
        if (cmd != FDC_CMD_READ) goto transfer;
        if (fdc_rd_deferred) {                      /* §disk-async — 첫 섹터를 지금 */
            if (!fdc_trk_settle()) { fdc_activate_timer(FDC_POLL_US); return; }   /* 아직 — BSY 그대로 */
            fdc_rd_deferred = FALSE;
            {   UINT8 drv_ = current_drive();
                fdc_drive_state_t *d_ = &fdc.drive[drv_];
                if (!floppy_read_sector(drv_, chs_to_lba(drv_, d_->cylinder, d_->head, d_->sector))) {
                    fdc.st0 = FDC_ST0_IC_ABNORMAL | (d_->head << 2) | drv_;
                    fdc.st1 = FDC_ST1_DE;
                    fdc.st2 = 0;
                    enter_result_phase();
                    return;
                } }
        }
    transfer:
        /* Run the DMA transfer now (our DMA model moves the whole transfer
         * in one pass) and enter the result phase + raise IRQ. */
        dma_set_drq(FDC_DMA_CHAN, TRUE);
        fdc_dma_complete();
        break;

    default:
        break;
    }
}

/* Arm the one-shot completion timer, replacing any still-pending one. */
static void fdc_activate_timer(UINT64 delay_us)
{
    fdc_media_pulled = FALSE;   /* §media-pull — 표시는 지금 걸린 명령에만 (새 명령 · 스냅샷 재무장) */
    if (fdc_timer_handle >= 0)
        timer_unregister(fdc_timer_handle);
    fdc_timer_handle = timer_register_bsp(fdc_timer_fire, NULL, delay_us);
}

/* ================================================================== */
/* CHS → LBA conversion                                               */
/* ================================================================== */

static UINT32 chs_to_lba(UINT8 drv, UINT8 cyl, UINT8 head, UINT8 sect)
{
    fdc_drive_state_t *d = &fdc.drive[drv];
    if (!d->disk)
        return 0;
    UINT8 heads = disk_drive_heads(d->disk);
    UINT8 spt   = disk_drive_spt(d->disk);
    if (heads == 0) heads = 2;
    if (spt == 0) spt = 18;
    return ((UINT32)cyl * heads + head) * spt + (sect - 1);
}

/* ================================================================== */
/* Disk I/O                                                            */
/* ================================================================== */

/* ★§disk-async — 실린더 캐시.  READ 명령 때 그 실린더(양면 전부)를 작업자가 읽고, 첫 섹터는 명령 때가 아니라
 *   완료 타이머 때 꺼낸다 (아직이면 BSY 로 조금 뒤 다시).  DMA 가 이어 읽는 섹터도 여기서.  쓰기는 동기 그대로
 *   (512 B 라 작다) — 겹치면 캐시도 같이 고친다.  미디어 교체·리셋·스냅샷 적재에서 버린다. */
#define FDC_TRK_MAX 72u                   /* 2.88 MB: 36 섹터 × 2 면 */
static UINT8         fdc_trk[FDC_TRK_MAX * FDC_SECTOR_SIZE] __attribute__((aligned(512)));
static disk_io_req_t fdc_trk_req;
static BOOLEAN       fdc_trk_on, fdc_trk_ok;    /* 걸려 있다 · 받은 데이터가 유효하다 */
                                                /* fdc_rd_deferred (위) — READ 의 첫 섹터를 타이머 때 꺼낸다 */

static void fdc_trk_drop(void)
{
    if (fdc_trk_on) { disk_io_wait(&fdc_trk_req); fdc_trk_on = FALSE; }
    fdc_trk_ok = FALSE;
    fdc_rd_deferred = FALSE;
}
static BOOLEAN fdc_trk_covers(emu_disk_t *disk, UINT32 lba)
{
    return fdc_trk_req.disk == disk && lba >= fdc_trk_req.lba && lba < fdc_trk_req.lba + fdc_trk_req.count;
}
/* 실린더 첫 LBA 부터 heads × spt 섹터를 넘긴다 (이미 들고 있으면 그대로). */
static void fdc_trk_fetch(emu_disk_t *disk, UINT32 lba0, UINT32 n)
{
    if (n > FDC_TRK_MAX) n = FDC_TRK_MAX;
    UINT64 total = disk_drive_total_sectors(disk);
    if (total && lba0 + n > total) n = (lba0 < total) ? (UINT32)(total - lba0) : 0;
    if (!n) return;
    if ((fdc_trk_on || fdc_trk_ok) && fdc_trk_req.disk == disk && fdc_trk_req.lba == lba0 && fdc_trk_req.count == n) return;
    fdc_trk_drop();
    fdc_trk_req.disk = disk; fdc_trk_req.lba = lba0; fdc_trk_req.count = n;
    fdc_trk_req.buf = fdc_trk; fdc_trk_req.is_write = FALSE; fdc_trk_req.cd = NULL;
    disk_io_submit(&fdc_trk_req);
    fdc_trk_on = TRUE;
    { static BOOLEAN noted;   /* 경로가 실제로 쓰였다는 한 줄 (최초 1회) */
      if (!noted) { noted = TRUE;
          serial_printf("[disk-async] FDC 실린더 비동기 첫 읽기 lba=%u n=%u\n", (UINT64)lba0, (UINT64)n); } }
}
/* 걸린 읽기가 끝났으면 받아 둔다.  아직이면 FALSE. */
static BOOLEAN fdc_trk_settle(void)
{
    if (!fdc_trk_on) return TRUE;
    if (!disk_io_done(&fdc_trk_req)) return FALSE;
    fdc_trk_on = FALSE;
    fdc_trk_ok = !EFI_ERROR(fdc_trk_req.st);
    return TRUE;
}

static BOOLEAN floppy_read_sector(UINT8 drv, UINT32 lba)
{
    fdc_drive_state_t *d = &fdc.drive[drv];
    if (!d->disk)
        return FALSE;
    if (fdc_trk_covers(d->disk, lba)) {
        if (fdc_trk_on) { disk_io_wait(&fdc_trk_req); fdc_trk_settle(); }   /* 보통 이미 끝났다 */
        if (fdc_trk_ok) {
            __builtin_memcpy(fdc.floppy_buffer, fdc_trk + (UINTN)(lba - fdc_trk_req.lba) * FDC_SECTOR_SIZE, FDC_SECTOR_SIZE);
            fdc.floppy_buffer_index = 0;
            return TRUE;
        }
    }
    EFI_STATUS s = disk_read_sectors(d->disk, lba, 1, fdc.floppy_buffer);
    fdc.floppy_buffer_index = 0;
    return !EFI_ERROR(s);
}

/* Returns 0 on success, FDC_ST1_NW for write-protect, FDC_ST1_DE for
 * generic write failure.  Callers use this to set ST1 + signal the
 * correct error class to the guest (BIOS INT 13h then maps NW to AH=03
 * write-protected vs DE/other to AH=04 sector-not-found / 0x10 CRC). */
static UINT8 floppy_write_sector(UINT8 drv, UINT32 lba)
{
    fdc_drive_state_t *d = &fdc.drive[drv];
    if (!d->disk)
        return FDC_ST1_DE;
    if (fdc_trk_covers(d->disk, lba)) {                 /* §disk-async — 캐시도 같은 바이트로 */
        if (fdc_trk_on) { disk_io_wait(&fdc_trk_req); fdc_trk_settle(); }
        if (fdc_trk_ok)
            __builtin_memcpy(fdc_trk + (UINTN)(lba - fdc_trk_req.lba) * FDC_SECTOR_SIZE, fdc.floppy_buffer, FDC_SECTOR_SIZE);
    }
    EFI_STATUS s = disk_write_sectors(d->disk, lba, 1, fdc.floppy_buffer);
    fdc.floppy_buffer_index = 0;
    if (s != EFI_SUCCESS && fdc_trk_covers(d->disk, lba)) fdc_trk_ok = FALSE;
    if (s == EFI_SUCCESS) return 0;
    if (s == EFI_WRITE_PROTECTED) return FDC_ST1_NW;
    return FDC_ST1_DE;
}

/* ================================================================== */
/* Sector increment (after each sector transfer)                       */
/* ================================================================== */

/* Mirror Bochs reset_changeline(): a head step (cylinder change) with media
 * present deasserts the disk-change line (82077AA DSKCHG).  No-op on an empty
 * slot — the line stays latched so the guest keeps seeing "no disk / media
 * changed" until a disk is present and stepped.  Called from every site that
 * moves the head: read/write implied seek, the transfer cylinder advance, and
 * the explicit SEEK/RECALIBRATE commands. */
static void fdc_reset_changeline(UINT8 drv)
{
    if (fdc.drive[drv].disk)
        fdc.drive[drv].dir_changed = FALSE;
}

static void increment_sector(void)
{
    UINT8 drv = current_drive();
    fdc_drive_state_t *d = &fdc.drive[drv];

    if (!d->disk)
        return;

    UINT8 spt   = disk_drive_spt(d->disk);
    UINT8 heads = disk_drive_heads(d->disk);
    UINT16 tracks = disk_drive_cylinders(d->disk);
    if (spt == 0) spt = 18;
    if (heads == 0) heads = 2;
    if (tracks == 0) tracks = 80;

    d->sector++;
    if ((d->sector > d->eot) || (d->sector > spt)) {
        d->sector = 1;
        if (fdc_multi_track()) {
            d->head++;
            if (d->head >= heads) {
                d->head = 0;
                d->cylinder++;
                fdc_reset_changeline(drv);
            }
        } else {
            d->cylinder++;
            fdc_reset_changeline(drv);
        }
        if (d->cylinder >= tracks) {
            d->cylinder = (UINT8)tracks;
        }
    }
}

/* ================================================================== */
/* DMA callbacks — registered on channel 2                             */
/*                                                                     */
/* "write" in DMA terms = I/O → memory  (floppy READ to guest)        */
/* "read"  in DMA terms = memory → I/O  (floppy WRITE from guest)     */
/* ================================================================== */

static UINT16 fdc_dma_write_cb(UINT8 *buffer, UINT16 maxlen)
{
    /*
     * Floppy READ: fill buffer with disk data for DMA (→ guest memory).
     *
     * Our DMA calls this callback once with maxlen = entire remaining
     * byte count.  We must handle multiple sectors in a single call,
     * reading each from disk and copying into the DMA buffer.
     *
     * The first sector is already in floppy_buffer (loaded by fdc_exec_cmd).
     */
    UINT8 drv = current_drive();
    UINT16 total = 0;

    while (total < maxlen) {
        /* Copy from floppy_buffer into DMA buffer */
        UINT16 avail = FDC_SECTOR_SIZE - fdc.floppy_buffer_index;
        UINT16 chunk = maxlen - total;
        if (chunk > avail) chunk = avail;

        for (UINT16 i = 0; i < chunk; i++)
            buffer[total + i] = fdc.floppy_buffer[fdc.floppy_buffer_index + i];
        fdc.floppy_buffer_index += chunk;
        total += chunk;

        if (fdc.floppy_buffer_index >= FDC_SECTOR_SIZE) {
            /* Sector fully consumed — advance to next */
            increment_sector();
            fdc.floppy_buffer_index = 0;

            /* If there's more DMA space, pre-load next sector */
            if (total < maxlen) {
                UINT32 lba = chs_to_lba(drv, fdc.drive[drv].cylinder,
                                        fdc.drive[drv].head,
                                        fdc.drive[drv].sector);
                if (!floppy_read_sector(drv, lba)) {
                    fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv].head << 2) | drv;
                    fdc.st1 = FDC_ST1_DE;
                    fdc.st2 = 0;
                    fdc.pending_irq_after_dma = TRUE;
                    return total;
                }
            }
        }
    }

    /* DMA will update count and check TC after we return.
     * Result phase + IRQ are deferred to post-DMA hook. */
    fdc.st0 = (fdc.drive[drv].head << 2) | drv;
    fdc.st1 = 0;
    fdc.st2 = 0;
    fdc.pending_irq_after_dma = TRUE;
    return total;
}

static UINT16 fdc_dma_read_cb(UINT8 *buffer, UINT16 maxlen)
{
    /*
     * Floppy WRITE / FORMAT: consume data from DMA buffer (memory → I/O).
     *
     * Same principle as write_cb: handle the full maxlen in one call,
     * no recursive dma_set_drq.
     */
    UINT8 drv = current_drive();

    /* ---- Format Track ---- */
    if (fdc.pending_command == FDC_CMD_FORMAT_TRACK) {
        /*
         * Format sends 4 bytes per sector: C, H, R, N.
         * maxlen = format_count (already ×4 from fdc_exec_cmd).
         * Process all format headers in one pass.
         */
        UINT16 total = 0;
        while (total < maxlen && fdc.format_count > 0) {
            fdc.format_count--;
            UINT8 phase = 3 - (fdc.format_count & 0x03);
            switch (phase) {
            case 0:
                fdc.drive[drv].cylinder = buffer[total];
                break;
            case 1:
                /* head — validate only */
                break;
            case 2:
                fdc.drive[drv].sector = buffer[total];
                break;
            case 3: {
                for (UINT16 i = 0; i < FDC_SECTOR_SIZE; i++)
                    fdc.floppy_buffer[i] = fdc.format_fillbyte;
                UINT32 lba = chs_to_lba(drv, fdc.drive[drv].cylinder,
                                        fdc.drive[drv].head,
                                        fdc.drive[drv].sector);
                UINT8 e = floppy_write_sector(drv, lba);
                if (e) {
                    fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv].head << 2) | drv;
                    fdc.st1 = e;
                    fdc.st2 = 0;
                    fdc.format_count = 0;
                    fdc.pending_irq_after_dma = TRUE;
                    return total;
                }
                break;
            }
            }
            total++;
        }
        fdc.st0 = (fdc.drive[drv].head << 2) | drv;
        fdc.st1 = 0;
        fdc.st2 = 0;
        fdc.format_count = 0;
        fdc.pending_irq_after_dma = TRUE;
        return total;
    }

    /* ---- Normal Write ---- */
    UINT16 total = 0;

    while (total < maxlen) {
        /* Fill floppy_buffer from DMA data */
        UINT16 space = FDC_SECTOR_SIZE - fdc.floppy_buffer_index;
        UINT16 chunk = maxlen - total;
        if (chunk > space) chunk = space;

        for (UINT16 i = 0; i < chunk; i++)
            fdc.floppy_buffer[fdc.floppy_buffer_index + i] = buffer[total + i];
        fdc.floppy_buffer_index += chunk;
        total += chunk;

        if (fdc.floppy_buffer_index >= FDC_SECTOR_SIZE) {
            /* Sector complete — flush to disk */
            UINT32 lba = chs_to_lba(drv, fdc.drive[drv].cylinder,
                                    fdc.drive[drv].head,
                                    fdc.drive[drv].sector);
            UINT8 e = floppy_write_sector(drv, lba);
            if (e) {
                fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv].head << 2) | drv;
                fdc.st1 = e;
                fdc.st2 = 0;
                fdc.pending_irq_after_dma = TRUE;
                return total;
            }
            increment_sector();
            fdc.floppy_buffer_index = 0;
        }
    }

    fdc.st0 = (fdc.drive[drv].head << 2) | drv;
    fdc.st1 = 0;
    fdc.st2 = 0;
    fdc.pending_irq_after_dma = TRUE;
    return total;
}

/* ================================================================== */
/* Command processing                                                  */
/* ================================================================== */

static UINT8 fdc_cmd_param_count(UINT8 cmd)
{
    switch (cmd & 0x1F) {
    case FDC_CMD_SPECIFY:            return 2;
    case FDC_CMD_SENSE_DRIVE_STATUS: return 1;
    case FDC_CMD_RECALIBRATE:        return 1;
    case FDC_CMD_SENSE_INT:          return 0;
    case FDC_CMD_SEEK:               return 2;
    case FDC_CMD_READ:               return 8;
    case FDC_CMD_WRITE:              return 8;
    case FDC_CMD_READ_ID:            return 1;
    case FDC_CMD_FORMAT_TRACK:       return 5;
    case FDC_CMD_VERSION:            return 0;
    case FDC_CMD_PERPENDICULAR:      return 1;
    case FDC_CMD_CONFIGURE:          return 3;
    case FDC_CMD_LOCK:               return 0;
    case FDC_CMD_DUMPREG:            return 0;
    default:                         return 0;
    }
}

static void fdc_exec_cmd(void)
{
    UINT8 raw_cmd = fdc.cmd_buf[0];
    UINT8 cmd = raw_cmd & 0x1F;
    UINT8 drv, head;
    UINT32 logical_sector;

    debug_printf(DBG_CLS_DISK, "fdc exec_cmd raw=%x cmd=%x\n",
                 (UINT64)raw_cmd, (UINT64)cmd);

    fdc.result_len = 0;
    fdc.result_pos = 0;
    fdc.in_result  = FALSE;

    switch (cmd) {

    /* ---- Specify ---- */
    case FDC_CMD_SPECIFY:
        /* Keep both bytes: SRT/HUT/HLT drive no timing here, but DUMPREG
         * reports them verbatim (result bytes 4 and 5).  We used to take only
         * the ND bit and discard the rest, which is why DUMPREG had nothing to
         * put there — see the investigation note §3.1. */
        fdc.specify[0] = fdc.cmd_buf[1];
        fdc.specify[1] = fdc.cmd_buf[2];
        fdc.msr &= ~FDC_MSR_NDMA;
        if (fdc.cmd_buf[2] & 0x01)
            fdc.msr |= FDC_MSR_NDMA;
        enter_idle_phase();
        return;

    /* ---- Sense Drive Status ---- */
    case FDC_CMD_SENSE_DRIVE_STATUS: {
        drv = fdc.cmd_buf[1] & 0x03;
        head = (fdc.cmd_buf[1] >> 2) & 0x01;
        fdc.drive[drv].head = head;
        UINT8 st3 = 0x28 | (head << 2) | drv;
        /* T0 reports the TRACK-0 SENSOR, which is mechanical — it reads the
         * head carriage, not the media.  An empty drive parked at track 0
         * still asserts it (86Box fdc.c case 0x04: `if (fdd_track0(drive))
         * res[10] |= 0x10`, no media test).  Same for RDY (0x20) above. */
        if (fdc.drive[drv].cylinder == 0)
            st3 |= 0x10;  /* T0 — track 0 */
        fdc.result_buf[0] = st3;
        fdc.result_len = 1;
        fdc.result_pos = 0;
        fdc.in_result = TRUE;
        enter_result_msr();
        fdc.cmd_pos = 0;
        return;
    }

    /* ---- Recalibrate ---- */
    case FDC_CMD_RECALIBRATE: {
        drv = fdc.cmd_buf[1] & 0x03;
        fdc.dor &= 0xFC;
        fdc.dor |= drv;
        UINT8 recal_prev_cyl = fdc.drive[drv].cylinder;
        fdc.drive[drv].cylinder = 0;

        /* Head positioning is media-independent: the carriage steps out to the
         * track-0 sensor whether or not a disk is in the drive, so an empty
         * drive completes a recalibrate normally (86Box fdc.c case 0x07 gates
         * only on drive type + motor, then sets EC solely from `!fdd_track0()`).
         * EC is "77 steps and still no track 0" = the DRIVE is broken; hanging
         * it on an empty slot reports a hardware fault where the truth is just
         * "no disk".  We always reach cylinder 0, so EC never applies. */
        fdc.st0 = FDC_ST0_SE | drv;
        /* A head step deasserts DSKCHG only with media present (Bochs clears
         * it when the cylinder actually changes, i.e. it wasn't already at 0);
         * fdc_reset_changeline() itself no-ops on an empty slot, so the line
         * stays latched there — which is what an empty drive must report. */
        if (recal_prev_cyl != 0)
            fdc_reset_changeline(drv);
        fdc.msr &= FDC_MSR_NDMA;
        fdc.msr |= (1 << drv);  /* drive busy */
        fdc.cmd_pos = 0;

        /* Deferred completion — the head-step delay elapses, then the
         * timer finishes the seek and raises IRQ (Bochs floppy.cc). */
        fdc.pending_command = raw_cmd;
        fdc_activate_timer(fdc_completion_delay_us(drv));
        return;
    }

    /* ---- Sense Interrupt Status ---- */
    case FDC_CMD_SENSE_INT:
        if (fdc.reset_sensei > 0) {
            drv = 4 - fdc.reset_sensei;
            fdc.st0 &= 0xF8;
            fdc.st0 |= (fdc.drive[drv].head << 2) | drv;
            fdc.reset_sensei--;
        } else if (!fdc.pending_irq) {
            fdc.st0 = FDC_ST0_IC_INVALID;
        }
        fdc.result_buf[0] = fdc.st0;
        fdc.result_buf[1] = fdc.drive[fdc.st0 & 0x03].cylinder;
        fdc.result_len = 2;
        fdc.result_pos = 0;
        fdc.in_result = TRUE;
        fdc.pending_irq = FALSE;
        enter_result_msr();
        fdc.cmd_pos = 0;
        return;

    /* ---- Seek ---- */
    case FDC_CMD_SEEK: {
        drv = fdc.cmd_buf[1] & 0x03;
        fdc.dor &= 0xFC;
        fdc.dor |= drv;
        fdc.drive[drv].head = (fdc.cmd_buf[1] >> 2) & 0x01;

        /* Media-independent, same as Recalibrate — the carriage steps with an
         * empty drive too.  86Box's seek consults only drive type + motor and
         * notes that "failed SEEK's still report success, unlike failed
         * RECALIBRATE's" (fdc.c case 0x0f), i.e. SE with no EC. */
        /* Seek to a new cylinder steps the head, deasserting DSKCHG; a seek to
         * the current cylinder is a no-op step (Bochs conditions the clear on
         * the cylinder actually changing).  Empty slot → the line stays. */
        if (fdc.cmd_buf[2] != fdc.drive[drv].cylinder)
            fdc_reset_changeline(drv);
        fdc.drive[drv].cylinder = fdc.cmd_buf[2];
        fdc.st0 = FDC_ST0_SE | (fdc.drive[drv].head << 2) | drv;

        fdc.msr &= FDC_MSR_NDMA;
        fdc.msr |= (1 << drv);
        fdc.cmd_pos = 0;

        /* Deferred completion — see Recalibrate. */
        fdc.pending_command = raw_cmd;
        fdc_activate_timer(fdc_completion_delay_us(drv));
        return;
    }

    /* ---- Read / Write Normal Data ---- */
    case FDC_CMD_READ:
    case FDC_CMD_WRITE: {
        drv = fdc.cmd_buf[1] & 0x03;
        fdc.dor &= 0xFC;
        fdc.dor |= drv;
        head = fdc.cmd_buf[3] & 0x01;
        UINT8 cyl    = fdc.cmd_buf[2];
        UINT8 sect   = fdc.cmd_buf[4];
        UINT8 eot    = fdc.cmd_buf[6];

        fdc.pending_command = raw_cmd;

        /* No media: the head finds no ID address mark anywhere on the track.
         * That is ST1=MA with a plain abnormal termination — 86Box reaches the
         * identical result by letting the read time out (fdd.c fdd_readsector
         * with no image → fdd_notfound → fdc_noidam → fdc_error(st1=1), whose
         * ST0 is 0x40 | head | drive with NO equipment-check bit).  EC would
         * claim the drive itself is faulty. */
        if (!fdc.drive[drv].disk) {
            fdc.st0 = FDC_ST0_IC_ABNORMAL | (head << 2) | drv;
            fdc.st1 = FDC_ST1_MA;
            fdc.st2 = 0;
            enter_result_phase();
            return;
        }

        /* Validate head match */
        if (head != ((fdc.cmd_buf[1] >> 2) & 1)) {
            fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv].head << 2) | drv;
            fdc.st1 = FDC_ST1_ND;
            fdc.st2 = 0;
            enter_result_phase();
            return;
        }

        /* Validate sector in range */
        UINT8 spt = disk_drive_spt(fdc.drive[drv].disk);
        if (spt == 0) spt = 18;
        if (sect > spt) {
            fdc.drive[drv].cylinder = cyl;
            fdc.drive[drv].head     = head;
            fdc.drive[drv].sector   = sect;
            fdc.st0 = FDC_ST0_IC_ABNORMAL | (head << 2) | drv;
            fdc.st1 = FDC_ST1_ND;
            fdc.st2 = 0;
            enter_result_phase();
            return;
        }

        if (eot == 0) eot = spt;

        /* Implied seek: a cylinder change steps the head, deasserting DSKCHG
         * (Bochs floppy.cc clears the changeline on this same condition). */
        if (cyl != fdc.drive[drv].cylinder)
            fdc_reset_changeline(drv);
        fdc.drive[drv].cylinder = cyl;
        fdc.drive[drv].head     = head;
        fdc.drive[drv].sector   = sect;
        fdc.drive[drv].eot      = eot;

        logical_sector = chs_to_lba(drv, cyl, head, sect);

        if (cmd == FDC_CMD_READ && fdc.drive[drv].disk) {
            /* §disk-async — 실린더를 작업자에게 넘기고 첫 섹터는 완료 타이머 때 꺼낸다 (읽기 오류도 그때 결과
             *   단계로 — 86Box 의 모양.  Bochs 는 명령 자리에서 즉시 낸다). */
            UINT8 hd_ = disk_drive_heads(fdc.drive[drv].disk), spt_ = disk_drive_spt(fdc.drive[drv].disk);
            if (hd_ == 0) hd_ = 2;
            if (spt_ == 0) spt_ = 18;
            fdc_trk_fetch(fdc.drive[drv].disk, chs_to_lba(drv, cyl, 0, 1), (UINT32)hd_ * spt_);
            fdc_rd_deferred = TRUE;
            fdc.msr &= FDC_MSR_NDMA;
            fdc.msr |= FDC_MSR_BUSY;
        } else if (cmd == FDC_CMD_READ) {
            /* Read the first sector from disk up front (Bochs does the
             * floppy_xfer synchronously in floppy_command; only the DRQ +
             * transfer-to-memory + IRQ are timer-deferred).  A read failure
             * is an immediate result-phase error, matching Bochs. */
            if (!floppy_read_sector(drv, logical_sector)) {
                fdc.st0 = FDC_ST0_IC_ABNORMAL | (head << 2) | drv;
                fdc.st1 = FDC_ST1_DE;
                fdc.st2 = 0;
                enter_result_phase();
                return;
            }
            fdc.msr &= FDC_MSR_NDMA;
            fdc.msr |= FDC_MSR_BUSY;
        } else {
            /* Write: DMA pulls from guest memory at timer time. */
            fdc.floppy_buffer_index = 0;
            fdc.msr &= FDC_MSR_NDMA;
            fdc.msr |= FDC_MSR_BUSY;
        }
        /* Deferred completion — the transfer + result phase + IRQ run one
         * media-access quantum later in fdc_timer_fire. */
        fdc_activate_timer(fdc_completion_delay_us(drv));
        return;
    }

    /* ---- Read ID ---- */
    case FDC_CMD_READ_ID: {
        drv = fdc.cmd_buf[1] & 0x03;
        fdc.drive[drv].head = (fdc.cmd_buf[1] >> 2) & 0x01;
        fdc.dor &= 0xFC;
        fdc.dor |= drv;

        if (!fdc.drive[drv].motor_on) {
            fdc.msr &= FDC_MSR_NDMA;
            fdc.msr |= FDC_MSR_BUSY;
            fdc.cmd_pos = 0;
            /* Hang controller — no result */
            return;
        }

        /* No media: the head sweeps the track and finds no ID address mark.
         * Per the 82077AA datasheet the command TERMINATES with MA set — it
         * does not hang, and 86Box agrees (fdd_readaddress with no image →
         * fdd_notfound → fdc_noidam → error result + IRQ).  Bochs does hang
         * here ("Hang controller", floppy.cc read ID) and we used to copy
         * that; with the drive correctly reporting empty it made SeaBIOS
         * spin on floppy_wait_irq forever instead of handing DOS an error,
         * so Setup's "insert the disk" recovery never ran. */
        if (!fdc.drive[drv].disk) {
            fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv].head << 2) | drv;
            fdc.st1 = FDC_ST1_MA;
            fdc.st2 = 0;
            fdc.msr &= FDC_MSR_NDMA;
            fdc.msr |= FDC_MSR_BUSY;
            fdc.cmd_pos = 0;
            fdc.pending_command = raw_cmd;
            fdc_activate_timer(fdc_completion_delay_us(drv));
            return;
        }

        /* Return current position as the ID — deferred result phase. */
        fdc.st0 = (fdc.drive[drv].head << 2) | drv;
        fdc.st1 = 0;
        fdc.st2 = 0;
        fdc.msr &= FDC_MSR_NDMA;
        fdc.msr |= FDC_MSR_BUSY;
        fdc.cmd_pos = 0;
        fdc.pending_command = raw_cmd;
        fdc_activate_timer(fdc_completion_delay_us(drv));
        return;
    }

    /* ---- Format Track ---- */
    case FDC_CMD_FORMAT_TRACK: {
        drv = fdc.cmd_buf[1] & 0x03;
        fdc.dor &= 0xFC;
        fdc.dor |= drv;
        fdc.drive[drv].head = (fdc.cmd_buf[1] >> 2) & 0x01;

        fdc.format_count    = fdc.cmd_buf[3];  /* sectors per track */
        fdc.format_fillbyte = fdc.cmd_buf[5];
        fdc.pending_command = FDC_CMD_FORMAT_TRACK;

        /* No media — same class as an empty-drive read: MA, no EC (see the
         * Read/Write branch).  86Box: fdd_writesector with no image handler →
         * fdd_notfound → fdc_noidam. */
        if (!fdc.drive[drv].disk) {
            fdc.st0 = FDC_ST0_IC_ABNORMAL | (fdc.drive[drv].head << 2) | drv;
            fdc.st1 = FDC_ST1_MA;
            fdc.st2 = 0;
            enter_result_phase();
            return;
        }

        /* 4 header bytes per sector */
        fdc.format_count <<= 2;

        fdc.msr &= FDC_MSR_NDMA;
        fdc.msr |= FDC_MSR_BUSY;
        /* Deferred completion — DMA + result phase + IRQ run in the timer. */
        fdc_activate_timer(fdc_completion_delay_us(drv));
        return;
    }

    /* ---- Version ---- */
    case FDC_CMD_VERSION:
        fdc.result_buf[0] = 0x90;  /* 82077AA */
        fdc.result_len = 1;
        fdc.result_pos = 0;
        fdc.in_result = TRUE;
        enter_result_msr();
        fdc.cmd_pos = 0;
        return;

    /* ---- Perpendicular Mode ---- */
    case FDC_CMD_PERPENDICULAR:
        fdc.perp_mode = fdc.cmd_buf[1];
        serial_printf("  [FDC] PERPENDICULAR mode=0x%x\n", (UINT64)fdc.cmd_buf[1]);
        enter_idle_phase();
        return;

    /* ---- Configure ---- */
    case FDC_CMD_CONFIGURE:
        fdc.config = fdc.cmd_buf[2];
        fdc.pretrk = fdc.cmd_buf[3];
        enter_idle_phase();
        return;

    /* ---- Lock / Unlock ---- */
    case FDC_CMD_LOCK:
        serial_printf("  [FDC] LOCK %s\n", (raw_cmd & 0x80) ? "set" : "clear");
        fdc.lock = (raw_cmd & 0x80) ? 1 : 0;
        fdc.result_buf[0] = fdc.lock ? 0x10 : 0x00;
        fdc.result_len = 1;
        fdc.result_pos = 0;
        fdc.in_result = TRUE;
        enter_result_msr();
        fdc.cmd_pos = 0;
        return;

    /* ---- Dump Registers ---- */
    /* 82077AA result byte order — bytes 7-9 used to be shifted by one and
     * byte 7 reported CONFIGURE bit 6 (EIS) where LOCK belongs, so PRETRK
     * never left the controller at all.  The root cause was the two missing
     * registers now filled in above (LOCK, SPECIFY).  86Box fdc.c case 0x0e
     * and Bochs floppy.cc:2768 agree byte-for-byte with this table; see
     * docs/oracle/INVESTIGATION-86box-fdc-mapping.md §3.1. */
    case FDC_CMD_DUMPREG:
        fdc.result_buf[0] = fdc.drive[0].cylinder;
        fdc.result_buf[1] = fdc.drive[1].cylinder;
        fdc.result_buf[2] = fdc.drive[2].cylinder;
        fdc.result_buf[3] = fdc.drive[3].cylinder;
        fdc.result_buf[4] = fdc.specify[0];             /* SRT | HUT */
        fdc.result_buf[5] = fdc.specify[1];             /* HLT | ND  */
        fdc.result_buf[6] = fdc.drive[current_drive()].eot;  /* SC/EOT */
        fdc.result_buf[7] = (UINT8)((fdc.lock ? 0x80 : 0x00) |
                                    (fdc.perp_mode & 0x7F));
        fdc.result_buf[8] = fdc.config;
        fdc.result_buf[9] = fdc.pretrk;
        fdc.result_len = 10;
        fdc.result_pos = 0;
        fdc.in_result = TRUE;
        enter_result_msr();
        fdc.cmd_pos = 0;
        return;

    /* ---- Invalid / Unsupported ---- */
    default:
        fdc.st0 = FDC_ST0_IC_INVALID;
        fdc.result_buf[0] = fdc.st0;
        fdc.result_len = 1;
        fdc.result_pos = 0;
        fdc.in_result = TRUE;
        enter_result_msr();
        fdc.cmd_pos = 0;
        return;
    }
}

/* ================================================================== */
/* Controller reset                                                    */
/* ================================================================== */

static void fdc_reset(void)
{
    /* Abandon any in-flight command completion — reset supersedes it. */
    fdc_cancel_timer();
    fdc_trk_drop();   /* §disk-async */

    fdc.msr = FDC_MSR_RQM;
    fdc.in_result = FALSE;
    fdc.cmd_pos = 0;
    fdc.pending_command = 0;
    fdc.TC = FALSE;
    fdc.floppy_buffer_index = 0;
    fdc.st0 = FDC_ST0_IC_READY_CHANGE;

    /* This is a SOFTWARE reset (DOR bit 2 released), and that is exactly what
     * LOCK exists to survive: the 82077AA's LOCK command protects the values
     * set by CONFIGURE from being cleared by a software reset.  We used to
     * clear neither, i.e. behave as though permanently locked.  Bochs
     * floppy.cc:405 gates the same two registers on the same bit.  (86Box
     * gates only the FIFO fields it derives from config and leaves config
     * itself stale — see the investigation note §3.2.)  LOCK itself is
     * cleared only by a hard reset, which is fdc_dev_init(). */
    if (!fdc.lock) {
        fdc.config = 0;
        fdc.pretrk = 0;
    }

    /* reset_sensei MUST be set AFTER raise_interrupt(): raise_interrupt()
     * clears reset_sensei (correct for normal command completions, whose
     * following SENSE_INT reports that command's ST0 — not reset-poll data).
     * The post-reset drive-poll drill needs reset_sensei = 4 so the four
     * SENSE_INTs return ST0 = 0xC0|drive (IC=11 "ready line changed") for
     * drives 0-3.  Setting it before raise_interrupt (as we did) let
     * raise_interrupt zero it, so only the first SENSE_INT saw the pending
     * IRQ (0xC0) and the next three fell to IC=10 "invalid command" (0x80).
     * That 0x80 makes stricter vendor install-disk drivers (e.g. the Korean
     * MS-DOS 6.2 Setup, which software-resets the FDC before each file) treat
     * the source diskette as failed.  Order matches Bochs floppy.cc reset:
     * status_reg0 = 0xc0; raise_interrupt(); reset_sensei = 4; */
    raise_interrupt();
    fdc.reset_sensei = 4;
}

/* ================================================================== */
/* I/O port callbacks                                                  */
/* ================================================================== */

static UINT8 fdc_io_read(UINT16 port)
{
    UINT8 reg = (UINT8)(port - FDC_PRIMARY_BASE);
    UINT8 val;

    switch (reg) {
    case FDC_REG_SRA:
        val = 0x00;
        break;

    case FDC_REG_SRB:
        val = 0x00;
        break;

    case FDC_REG_MSR:
        val = fdc.msr;
        break;

    case FDC_REG_FIFO:
        if (fdc.in_result && fdc.result_pos < fdc.result_len) {
            val = fdc.result_buf[fdc.result_pos++];
            if (fdc.result_pos >= fdc.result_len) {
                fdc.in_result = FALSE;
                enter_idle_phase();
            }
        } else {
            val = 0xFF;
        }
        break;

    case FDC_REG_DIR: {
        /* 82077AA AT-mode DIR: the FDC drives ONLY bit 7 (DSKCHG).  Bits 6-0
         * are undriven, and on this chassis nothing else decodes 0x3F7 either
         * — the PIIX3 IDE claims 0x1F0-0x1F7 + 0x3F6 and stops there — so they
         * read back as the bus pull-up (1s).  We were driving them to 0, which
         * is a value no period board can produce.
         *
         * Two independent references agree on the shape:
         *   Bochs iodev/floppy.cc 0x3F7 — reads the hard-disk controller for
         *     bits 6-0, masks to 0x7F, then ORs in DSKCHG *only* when the
         *     selected drive's motor bit is set in the DOR.
         *   86Box src/floppy/fdc.c case 7 (AT path) — (changed || empty)
         *     ? 0x80 : 0x00 under the same motor gate, then `ret |= 0x7F`.
         *
         * An EMPTY drive reads "changed": DSKCHG is asserted with no media in
         * the slot, which is how the OS separates "no disk" from "the same
         * disk as last time".  We cannot tell an absent drive from an empty
         * one (disk == NULL covers both) and both assert the line, so one
         * test answers for the pair. */
        UINT8   drv     = current_drive();
        BOOLEAN motor   = ((fdc.dor >> (4 + drv)) & 1) != 0;
        BOOLEAN changed = fdc.drive[drv].dir_changed || fdc.drive[drv].disk == NULL;
        val = (motor && changed) ? 0x80 : 0x00;
        val |= 0x7F;
        break;
    }

    default:
        val = 0xFF;
        break;
    }
    debug_printf(DBG_CLS_DISK, "fdc read port=%x reg=%d val=%x\n",
                 (UINT64)port, (UINT64)reg, (UINT64)val);
    return val;
}

static void fdc_io_write(UINT16 port, UINT8 val)
{
    UINT8 reg = (UINT8)(port - FDC_PRIMARY_BASE);
    debug_printf(DBG_CLS_DISK, "fdc write port=%x reg=%d val=%x\n",
                 (UINT64)port, (UINT64)reg, (UINT64)val);

    switch (reg) {
    case FDC_REG_DOR: {
        UINT8 old_dor = fdc.dor;
        fdc.dor = val;

        /* Track motor state per drive (bits 4-7) */
        for (UINT8 i = 0; i < FDC_MAX_DRIVES; i++)
            fdc.drive[i].motor_on = (val >> (4 + i)) & 1;

        /* Reset transition: was in reset (bit 2 = 0), now released (bit 2 = 1) */
        if (!(old_dor & FDC_DOR_RESET) && (val & FDC_DOR_RESET)) {
            fdc_reset();
        }
        /* Enter reset */
        if ((old_dor & FDC_DOR_RESET) && !(val & FDC_DOR_RESET)) {
            fdc_cancel_timer();
            fdc.msr = FDC_MSR_RQM;
            fdc.in_result = FALSE;
            fdc.cmd_pos = 0;
            fdc.pending_command = 0;
        }
        break;
    }

    case FDC_REG_DSR:
        fdc.dsr  = val;
        fdc.rate = val & 0x03;   /* DRATE SEL1/0 — same bits as CCR's */
        break;

    case FDC_REG_FIFO:
        if (fdc.in_result)
            break;  /* ignore writes during result phase */

        if (fdc.cmd_pos == 0) {
            fdc.cmd_buf[0] = val;
            fdc.cmd_len = 1 + fdc_cmd_param_count(val);
            fdc.cmd_pos = 1;
            if (fdc.cmd_len == 1) {
                fdc_exec_cmd();
            }
        } else if (fdc.cmd_pos < fdc.cmd_len) {
            fdc.cmd_buf[fdc.cmd_pos++] = val;
            if (fdc.cmd_pos >= fdc.cmd_len) {
                fdc_exec_cmd();
                if (fdc.cmd_pos != 0)  /* exec didn't reset pos */
                    fdc.cmd_pos = 0;
            }
        }
        break;

    case FDC_REG_CCR:
        /* Configuration Control Register.  Bits 1-0 are the SAME DRATE SEL
         * bits as DSR bits 1-0 (82077AA datasheet), so both ports write one
         * register.  We model no transfer timing, so this only records the
         * guest's choice rather than acting on it — but it is guest state and
         * dropping the write entirely lost it (investigation note §3.5).
         * Bochs keeps one `DSR` whose low bits both ports update; 86Box
         * updates its `rate` from CCR only, which is an upstream gap. */
        fdc.rate = val & 0x03;
        break;

    default:
        break;
    }
}

/* ================================================================== */
/* Init / Registration                                                 */
/* ================================================================== */

void fdc_dev_init(void)
{
    fdc_cancel_timer();

    fdc.dor        = 0;
    fdc.msr        = FDC_MSR_RQM;
    fdc.dsr        = 0;
    fdc.st0        = 0;
    fdc.st1        = 0;
    fdc.st2        = 0;
    fdc.cmd_len    = 0;
    fdc.cmd_pos    = 0;
    fdc.result_len = 0;
    fdc.result_pos = 0;
    fdc.in_result  = FALSE;
    fdc.pending_command = 0;
    fdc.TC          = FALSE;
    fdc.pending_irq = FALSE;
    fdc.pending_irq_after_dma = FALSE;
    fdc.reset_sensei = 0;
    fdc.config      = 0;
    fdc.pretrk      = 0;
    fdc.perp_mode   = 0;
    fdc.specify[0]  = 0;
    fdc.specify[1]  = 0;
    fdc.rate        = 0;
    /* Hard reset — the only thing that clears LOCK (a software reset must
     * not, that being the whole point of the command). */
    fdc.lock        = 0;
    fdc.floppy_buffer_index = 0;
    fdc.format_count = 0;
    fdc.format_fillbyte = 0;

    for (UINT8 i = 0; i < FDC_MAX_DRIVES; i++) {
        fdc.drive[i].disk        = NULL;
        fdc.drive[i].cylinder    = 0;
        fdc.drive[i].head        = 0;
        fdc.drive[i].sector      = 1;
        fdc.drive[i].eot         = 0;
        fdc.drive[i].motor_on    = FALSE;
        fdc.drive[i].dir_changed = FALSE;
    }

    /* Register DMA channel 2 callbacks */
    dma_register_channel(FDC_DMA_CHAN, fdc_dma_read_cb, fdc_dma_write_cb);

    snapshot_register(&fdc_snap_ops);

    serial_print("[FDC-DEV] Virtual 82077AA initialized\n");
}

/* ================================================================== */
/* Snapshot support — payload v2                                       */
/*                                                                     */
/* v1 was a raw dump of the `fdc` struct.  That cannot be produced by  */
/* another implementation (it encodes our field order, our padding and */
/* our host pointers), which is the same wall the VGA payload hit.  v2 */
/* is an explicit layout expressed in the 82077AA programming model,   */
/* so the 86Box axis can marshal into it — 86Box's counterpart lives   */
/* in tools/86box/src/src/floppy/fdc.c (osa_fdc_*).                    */
/*                                                                     */
/* Field-by-field derivation, including which fields exist on only one */
/* side and why 0 is then the CORRECT value rather than a hole:        */
/*   docs/oracle/INVESTIGATION-86box-fdc-mapping.md                           */
/*                                                                     */
/* Not carried (investigation note §4): the sector buffer, its index   */
/* and format_count.  Those are live only inside a command, and load   */
/* already drops the completion timer, so a snapshot taken mid-command */
/* cannot resume on either axis.  §3.6 records that as open homework — */
/* `interrupt` below carries the material a re-arm would need.         */
/* ================================================================== */

typedef struct {
    /* Controller registers */
    UINT8  dor;
    UINT8  msr;             /* 86Box `stat` */
    UINT8  dsr;             /* raw last DSR write */
    UINT8  rate;            /* DRATE SEL — written by both DSR and CCR */
    UINT8  lock;
    UINT8  perp;
    UINT8  config;
    UINT8  pretrk;
    UINT8  specify[2];      /* SRT|HUT, HLT|ND */

    /* Status */
    UINT8  st0;
    UINT8  st1;             /* our live register; 86Box has none → 0 */
    UINT8  st2;             /*              ″                        */
    UINT8  st5;             /* 86Box sticky error bits; we have none → 0 */
    UINT8  st6;             /*              ″                        */
    UINT8  error;           /*              ″                        */

    /* Interrupt / reset */
    UINT8  fintr;           /* our pending_irq */
    UINT8  reset_stat;      /* our reset_sensei, 4→0 */
    UINT8  tc;

    /* Command phase — see §2.1 */
    UINT8  command;         /* raw command byte (MT/MF/SK included) */
    UINT8  pnum;            /* parameters received */
    UINT8  ptot;            /* parameters expected */

    /* Result phase — right-aligned to res[10], see §2.2 */
    UINT8  paramstogo;

    /* Current operation */
    UINT8  cur_drive;
    UINT8  rw_drive;
    UINT8  cur_head;
    UINT8  cur_sector;
    UINT8  rw_track;
    UINT8  gap;             /* 86Box latches params[6]; we do not → 0 */
    UINT8  dtl;             /* 86Box latches params[7]; we do not → 0 */

    /* Format */
    UINT8  format_state;    /* 86Box state machine; we have none → 0 */
    UINT8  format_n;        /*              ″                        */
    UINT8  format_sectors;  /*              ″                        */
    /* Keeps `interrupt` on an even offset so the packed 86Box mirror and this
     * naturally-aligned struct agree byte for byte.  Not a field: the FORMAT
     * fill byte that used to sit here is params[4] on BOTH axes, so storing it
     * again was a second ledger for one value. */
    UINT8  reserved0;

    UINT8  params[15];
    UINT8  res[11];

    INT16  interrupt;       /* command in progress; 86Box uses <0 for resets */

    /* Per drive.  Motor state is deliberately absent — it is DOR bits 4-7 on
     * both axes, and carrying it separately invites the two to disagree. */
    UINT16 pcn[4];          /* FDC present cylinder number */
    UINT16 phys_track[4];   /* physical carriage position (86Box fdd[].track) */
    UINT16 eot[4];
    UINT8  head[4];
    UINT8  changed[4];      /* disk change line (86Box fdd_changed[]) */

    /* ---- v3 ---------------------------------------------------------- *
     * Remaining time on the in-flight completion timer, 0 = nothing armed.
     *
     * This is the one piece of machine state that lives ONLY in the host
     * timer wheel: the guest side says "busy" (MSR) but no guest register
     * says WHEN the access ends, so a save that omits it produces a load
     * whose drive is busy forever.  v2 payloads decode as 0 = idle, which
     * is exactly right for them, so old snapshots keep loading.
     *
     * Split into halves on purpose: the struct's alignment is 2 and the
     * 86Box mirror is #pragma packed, so a UINT32 here would insert padding
     * on one side only and break the byte-for-byte agreement. */
    UINT16 pending_us_lo;
    UINT16 pending_us_hi;
} fdc_snap_v3_t;

/* Pin the layout on both axes: 86Box carries the mirror assert, so changing
 * one side alone stops compiling instead of silently mis-decoding. */
_Static_assert(sizeof(fdc_snap_v3_t) == 98, "FDC payload must be 98 bytes (v3)");
/* 이전 판(94 B, v2)은 tools/snap_migrate_pending_us.py 로 옮긴다 — 버전 게이트가
 * 하드 리젝하므로 여기서 크기로 관용할 이유가 없다(판별자는 하나면 된다). */
_Static_assert(sizeof(((fdc_snap_v3_t *)0)->params) == 15, "params[15]");
_Static_assert(sizeof(((fdc_snap_v3_t *)0)->res) == 11, "res[11]");

static UINT32 fdc_snap_size_fn(void) { return (UINT32)sizeof(fdc_snap_v3_t); }

static void fdc_snap_save(void *buf)
{
    fdc_snap_v3_t *out = (fdc_snap_v3_t *)buf;
    UINT8 drv = current_drive();
    if (fdc_rd_deferred) {   /* §disk-async — 첫 섹터를 지금 들여놓는다: 저장되는 floppy_buffer 가 예전과 같은 모양이게 */
        fdc_drive_state_t *d_ = &fdc.drive[drv];
        if (fdc_trk_on) { disk_io_wait(&fdc_trk_req); fdc_trk_settle(); }
        fdc_rd_deferred = FALSE;
        (void)floppy_read_sector(drv, chs_to_lba(drv, d_->cylinder, d_->head, d_->sector));
    }

    for (UINTN k = 0; k < sizeof(*out); k++)
        ((UINT8 *)out)[k] = 0;

    out->dor        = fdc.dor;
    out->msr        = fdc.msr;
    out->dsr        = fdc.dsr;
    out->rate       = fdc.rate;
    out->lock       = fdc.lock;
    out->perp       = fdc.perp_mode;
    out->config     = fdc.config;
    out->pretrk     = fdc.pretrk;
    out->specify[0] = fdc.specify[0];
    out->specify[1] = fdc.specify[1];

    out->st0        = fdc.st0;
    out->st1        = fdc.st1;
    out->st2        = fdc.st2;
    /* st5/st6/error stay 0 — we hold ST1/ST2 live instead of accumulating
     * sticky bits, so there is nothing to put there (note §2.3). */

    out->fintr      = fdc.pending_irq ? 1 : 0;
    out->reset_stat = fdc.reset_sensei;
    out->tc         = fdc.TC ? 1 : 0;

    /* Command phase: our cmd_pos/cmd_len count the command byte, pnum/ptot
     * do not.  cmd_pos == 0 (idle) ↔ pnum == ptot == 0. */
    out->command    = fdc.cmd_buf[0];
    out->pnum       = fdc.cmd_pos ? (UINT8)(fdc.cmd_pos - 1) : 0;
    out->ptot       = fdc.cmd_len ? (UINT8)(fdc.cmd_len - 1) : 0;
    for (UINT8 i = 0; i < 15; i++)
        out->params[i] = fdc.cmd_buf[i + 1];

    /* Result phase: only the bytes the guest has yet to read are
     * architectural state, and they sit right-aligned at res[10]. */
    if (fdc.in_result && fdc.result_pos < fdc.result_len) {
        UINT8 togo = (UINT8)(fdc.result_len - fdc.result_pos);
        if (togo > 11) togo = 11;
        out->paramstogo = togo;
        for (UINT8 k = 0; k < togo; k++)
            out->res[11 - togo + k] = fdc.result_buf[fdc.result_pos + k];
    }

    out->cur_drive  = drv;
    out->rw_drive   = drv;
    out->cur_head   = fdc.drive[drv].head;
    out->cur_sector = fdc.drive[drv].sector;
    out->rw_track   = fdc.drive[drv].cylinder;
    /* gap/dtl stay 0 — we do not latch READ/WRITE params 6 and 7. */

    out->interrupt  = (INT16)fdc.pending_command;

    for (UINT8 i = 0; i < FDC_MAX_DRIVES; i++) {
        /* We conflate the FDC's present-cylinder register with the drive's
         * physical position; both slots therefore get the same value and the
         * 86Box axis round-trips the distinction (note §2.4). */
        out->pcn[i]        = fdc.drive[i].cylinder;
        out->phys_track[i] = fdc.drive[i].cylinder;
        out->eot[i]        = fdc.drive[i].eot;
        out->head[i]       = fdc.drive[i].head;
        out->changed[i]    = fdc.drive[i].dir_changed ? 1 : 0;
    }

    /* v3: how much of the media-access quantum is left.  0 when nothing is in
     * flight, which is also what a v2 reader/writer means. */
    {
        UINT64 rem = timer_remaining_us(fdc_timer_handle);
        out->pending_us_lo = (UINT16)(rem & 0xFFFFu);
        out->pending_us_hi = (UINT16)((rem >> 16) & 0xFFFFu);
    }
}

static EFI_STATUS fdc_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(fdc_snap_v3_t)) return EFI_COMPROMISED_DATA;
    const fdc_snap_v3_t *in = (const fdc_snap_v3_t *)buf;
    fdc_trk_drop();   /* §disk-async */

    /* Retire the completion the machine being REPLACED had in flight; the one
     * the payload describes is re-armed at the end of this function, after the
     * state its handler dispatches on (pending_command) has been restored. */
    fdc_cancel_timer();

    fdc.dor        = in->dor;
    fdc.msr        = in->msr;
    fdc.dsr        = in->dsr;
    fdc.rate       = in->rate;
    fdc.lock       = in->lock;
    fdc.perp_mode  = in->perp;
    fdc.config     = in->config;
    fdc.pretrk     = in->pretrk;
    fdc.specify[0] = in->specify[0];
    fdc.specify[1] = in->specify[1];

    fdc.st0 = in->st0;
    fdc.st1 = in->st1;
    fdc.st2 = in->st2;

    fdc.pending_irq  = in->fintr ? TRUE : FALSE;
    fdc.reset_sensei = in->reset_stat;
    fdc.TC           = in->tc ? TRUE : FALSE;

    fdc.cmd_buf[0] = in->command;
    for (UINT8 i = 0; i < 15; i++)
        fdc.cmd_buf[i + 1] = in->params[i];
    fdc.cmd_pos = (in->pnum || in->ptot) ? (UINT8)(in->pnum + 1) : 0;
    fdc.cmd_len = (in->pnum || in->ptot) ? (UINT8)(in->ptot + 1) : 0;

    /* Rebuild the result FIFO from its remaining bytes; nothing observable
     * depends on how many were already consumed. */
    {
        UINT8 togo = in->paramstogo;
        if (togo > 11) togo = 11;
        fdc.result_len = togo;
        fdc.result_pos = 0;
        fdc.in_result  = togo ? TRUE : FALSE;
        for (UINT8 k = 0; k < togo; k++)
            fdc.result_buf[k] = in->res[11 - togo + k];
    }

    /* 86Box encodes its reset sub-states as negative command codes; we have
     * no such states, so they land as idle. */
    fdc.pending_command = (in->interrupt > 0) ? (UINT8)in->interrupt : 0;

    for (UINT8 i = 0; i < FDC_MAX_DRIVES; i++) {
        /* pcn is the FDC-visible register — the one SENSE INTERRUPT and
         * DUMPREG report — so it wins where our single field must choose. */
        fdc.drive[i].cylinder    = (UINT8)in->pcn[i];
        fdc.drive[i].eot         = (UINT8)in->eot[i];
        fdc.drive[i].head        = in->head[i];
        fdc.drive[i].dir_changed = in->changed[i] ? TRUE : FALSE;
        /* Motor state is a view of DOR bits 4-7, exactly as the DOR write
         * handler derives it — not a separately carried field. */
        fdc.drive[i].motor_on    = ((in->dor >> (4 + i)) & 1) ? TRUE : FALSE;
    }
    if (in->cur_drive < FDC_MAX_DRIVES)
        fdc.drive[in->cur_drive].sector = in->cur_sector;

    /* FORMAT's fill byte is command parameter 4 on both axes. */
    fdc.format_fillbyte     = in->params[4];
    fdc.format_count        = 0;
    fdc.floppy_buffer_index = 0;

    /* drive[].disk is a live host pointer, deliberately untouched here — the
     * attach that set it up survives the load (as in ATA). */

    /* Re-arm the in-flight completion.  Without this the restored guest sees a
     * drive that is BSY with nothing left to end it. */
    {
        UINT64 rem = (UINT64)in->pending_us_lo | ((UINT64)in->pending_us_hi << 16);
        if (rem) fdc_activate_timer(rem);
    }
    return EFI_SUCCESS;
}

static snapshot_device_ops_t fdc_snap_ops = {
    .name        = "fdc",
    .magic       = 0x20434446U,    /* 'FDC ' */
    /* v3: + pending_us.  동일 축 로드는 version 불일치를 하드 리젝하므로
     * (snapshot.c load_device_stream) 기존 자산은
     * tools/snap_migrate_pending_us.py 로 옮긴다. */
    .version     = 3,
    .size        = fdc_snap_size_fn,
    .fingerprint = NULL,
    .save        = fdc_snap_save,
    .load        = fdc_snap_load,
};

void fdc_dev_detach_all(void)
{
    fdc_cancel_timer();
    for (UINT8 i = 0; i < FDC_MAX_DRIVES; i++) {
        fdc.drive[i].disk        = NULL;
        fdc.drive[i].dir_changed = TRUE;
    }
}

/* Per 82077AA datasheet: the disk-change line latches whenever a disk is
 * removed or installed and is cleared only after a head step.  Setting it
 * on every attach covers both first boot and live insert; guests poll DIR
 * before relying on cached BPB so this is the signal that drives BPB
 * re-read after media swap. */
void fdc_dev_attach(UINT8 drive_num, emu_disk_t *disk)
{
    if (drive_num >= FDC_MAX_DRIVES)
        return;

    fdc_trk_drop();   /* §disk-async — 미디어가 바뀌었다 */
    {   UINT8 c = fdc.pending_command & 0x1F;       /* §media-pull — 이 드라이브의 전송 명령이 완료를 기다리던 중 */
        if (fdc_timer_handle >= 0 && current_drive() == drive_num &&
            (c == FDC_CMD_READ || c == FDC_CMD_WRITE || c == FDC_CMD_FORMAT_TRACK))
        {   fdc_media_pulled = TRUE;
            serial_printf("[FDC] media-pull: drive=%u 의 명령 %x 가 MA 로 끝난다\n", (UINT64)drive_num, (UINT64)c); } }
    fdc.drive[drive_num].disk        = disk;
    fdc.drive[drive_num].dir_changed = TRUE;

    serial_print("  [FDC-EMU] attach drive=");
    serial_print_dec(drive_num);
    if (disk) {
        serial_print(" bios=");
        serial_print_hex(disk_drive_bios_id(disk));
    } else {
        serial_print(" (eject)");
    }
    serial_print("\n");
}

void fdc_dev_ioport_init(void)
{
    /* 82077AA FDC: byte-only.  0x3F0/0x3F1 are read-only per datasheet
     * (PS/2 mode status A/B); 0x3F2 (DOR) is write-only.  We register
     * read8+write8 across the range and let fdc_io_read/write branch
     * internally — matching current handler behavior which returns
     * 0 for non-readable ports (same effect as the bus pull-up rule).
     *
     * Port 0x3F6 is ATA primary control, owned by ata.c; not touched
     * here (Bochs floppy.cc delegates identically).  0x3F7 is FDC
     * DIR (read) / CCR (write). */
    /* ★0x3F0/0x3F1 belong to the SUPER I/O on a board that has one.
     *
     * They are the FDC's PS/2-mode status A/B in the datasheet, but on this
     * chassis the W83877F puts its configuration index/data window there, and
     * the period BIOS writes several hundred bytes through it.  Claiming them
     * here anyway is what made that whole sequence land on a handler that
     * logged and dropped it — the root of the missing COM/LPT ports
     * (docs/device/DESIGN-SERIAL-LPT.md §0, §2.4).
     *
     * 86Box draws the same line: floppy/fdc.c registers from `base + 2` when a
     * super I/O is present and from `base` when it is not. */
    UINT16 first = machine_get()->has_w83877_superio
                       ? (UINT16)(FDC_PRIMARY_BASE + 2) : FDC_PRIMARY_BASE;
    for (UINT16 p = first; p < FDC_PRIMARY_BASE + 6; p++) {
        ioport_set_read8 (p, fdc_io_read);
        ioport_set_write8(p, fdc_io_write);
    }
    ioport_set_read8 (FDC_PRIMARY_BASE + FDC_REG_DIR, fdc_io_read);
    ioport_set_write8(FDC_PRIMARY_BASE + FDC_REG_DIR, fdc_io_write);
}
