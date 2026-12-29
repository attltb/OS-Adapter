/*
 * tools/tests/idetest.c
 *
 * OS Adapter Layer 2 scenario S14 — IDE primary channel protocol PIO
 * (port-level mechanism, not backend data integrity).
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Same FDAUTO.BAT-
 * injection fixture pattern as S8/S9/S10/S11/S12/S13.
 *
 * Scope is the ATA "controller side" — IDENTIFY DEVICE, READ SECTORS,
 * status / error register transitions, IRQ14 dispatch — anything that
 * goes through our `src/guest/disk/ata.c` emulation and is invariant
 * across the backends image_disk.c / virtual.c / cd_backend.c.
 *
 * What's NOT here (deliberately, per user discussion):
 *   - Sector content compare: data depends on the disk image fed to
 *     the backend, which differs across axes only in the disk
 *     metadata (cylinder padding on the 86Box disk, etc.).  Backend integrity is
 *     covered by existing scenarios (S1/S2/S3 install, S4-S6 floppy
 *     end-to-end, S5/S5b write paths).
 *   - Multi-backend matrix: too expensive.  This test runs on the
 *     installed-floppy fixture (C: image file: MBR + FAT — the
 *     standard case).  Backend-specific divergences get dedicated
 *     tests if/when they show up.
 *
 * 3-way comparison fields:
 *   - Mechanism (status BSY→DRQ→IDLE, IRQ14 count, command acceptance,
 *     LBA addressing): expected identical
 *   - IDENTIFY model/serial/firmware strings: emulator-specific →
 *     normalized in the diff
 *   - IDENTIFY LBA28 sector count: should match if all axes mount
 *     the same disk image (they do — same `installed-floppy` source)
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * ATA primary channel ports (PIIX3 IDE controller, primary base 0x1F0).
 * Secondary (0x170) not exercised — same protocol, redundant for L2.
 * =====================================================================
 */

#define ATA_DATA        0x1F0      /* 16-bit data port */
#define ATA_ERR         0x1F1      /* read: error reg */
#define ATA_FEATURES    0x1F1      /* write: features reg */
#define ATA_SECCNT      0x1F2      /* sector count */
#define ATA_LBA0        0x1F3      /* LBA bits 0-7 */
#define ATA_LBA1        0x1F4      /* LBA bits 8-15 */
#define ATA_LBA2        0x1F5      /* LBA bits 16-23 */
#define ATA_DRIVE       0x1F6      /* drive/head + high LBA nibble */
#define ATA_STATUS      0x1F7      /* read: status reg */
#define ATA_COMMAND     0x1F7      /* write: command reg */
#define ATA_ALT_STATUS  0x3F6      /* read alt status (no IRQ clear) */
#define ATA_DEVICE_CTL  0x3F6      /* write device control */

/* Status register bits */
#define ATA_SR_ERR      0x01
#define ATA_SR_DRQ      0x08
#define ATA_SR_SRV      0x10
#define ATA_SR_DF       0x20
#define ATA_SR_RDY      0x40
#define ATA_SR_BSY      0x80

/* Commands */
#define ATA_CMD_READ_SECTORS    0x20
#define ATA_CMD_IDENTIFY        0xEC
#define ATA_CMD_BOGUS           0xFA   /* invalid → expect ERR */

/* Drive/head register bits */
#define ATA_DRV_LBA     0x40   /* LBA addressing mode */
#define ATA_DRV_DRV0    0x00   /* select master */
#define ATA_DRV_DRV1    0x10   /* select slave */

/* IRQ14 → INT 0x76 after BIOS PIC remap (slave PIC base 0x70, IRQ14 = slot 6) */
#define IRQ14_VECTOR    0x76

/* PIC EOI */
#define PIC1_CMD        0x20
#define PIC2_CMD        0xA0
#define PIC_EOI         0x20

/* BDA counter slot for IRQ14 — disjoint from S10 (0xF8) and S12 (0xF0). */
#define IRQ14_COUNT_SEG 0x0040u
#define IRQ14_COUNT_OFF 0x00ECu

/* =====================================================================
 * Port I/O — extras the helpers don't provide.
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

/* =====================================================================
 * IRQ14 ISR — increment BDA counter, EOI to BOTH slaves (cascade).
 * BDA __far ptr per [[watcom-isr-in-tiny-com]] — DS=0 at ISR entry.
 * =====================================================================
 */

void __interrupt __far ide_irq14_isr(void)
{
    unsigned int __far *counter = MK_FP(IRQ14_COUNT_SEG, IRQ14_COUNT_OFF);
    /* Read alt status (0x3F6) does NOT clear IRQ; reading 0x1F7
     * DOES clear it.  Read 0x1F7 here so the controller deasserts. */
    (void)in_byte(ATA_STATUS);
    /* IRQ14 is on slave PIC line 6; EOI both. */
    out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);
    (*counter)++;
}

static unsigned int irq14_count_read(void)
{
    unsigned int __far *p = MK_FP(IRQ14_COUNT_SEG, IRQ14_COUNT_OFF);
    return *p;
}

static void irq14_count_reset(void)
{
    unsigned int __far *p = MK_FP(IRQ14_COUNT_SEG, IRQ14_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * IVT install / restore (per [[watcom-isr-in-tiny-com]]).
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
 * Status helpers.
 * =====================================================================
 */

static unsigned char ata_status(void) { return in_byte(ATA_STATUS); }
static unsigned char ata_alt_status(void) { return in_byte(ATA_ALT_STATUS); }

/* Wait until BSY clears.  Use alt status so IRQ pending isn't cleared. */
static int wait_not_busy(unsigned long spin_max)
{
    while (spin_max--) {
        if ((ata_alt_status() & ATA_SR_BSY) == 0) return 1;
    }
    return 0;
}

/* Wait for DRQ set (data available / ready to write).  */
static int wait_drq(unsigned long spin_max)
{
    while (spin_max--) {
        unsigned char s = ata_alt_status();
        if (s & ATA_SR_ERR) return 0;
        if ((s & ATA_SR_BSY) == 0 && (s & ATA_SR_DRQ)) return 1;
    }
    return 0;
}

/* =====================================================================
 * IDENTIFY buffer — 256 words.  Lives in DGROUP (BSS).
 * =====================================================================
 */

#define ID_WORDS    256
static unsigned int id_buf[ID_WORDS];
static unsigned int sec_buf[256];   /* 512 bytes for READ SECTORS */

/* Phase D — CHS addressing.  CHS_N sectors is enough to step past a track
 * boundary (and, from the right start, a cylinder boundary) so the
 * head/cylinder carries are actually exercised and not just the sector++. */
#define CHS_N       4
static unsigned int chs_buf[CHS_N * 256];

/* Extract an ASCII string from the IDENTIFY block.  Bytes within each
 * word are stored in REVERSED order on disk — swap them so the
 * characters come out in human-readable order. */
static void id_extract_ascii(const unsigned int *id, unsigned int word_off,
                              unsigned int word_count, char *out)
{
    unsigned int i, j = 0;
    for (i = 0; i < word_count; i++) {
        unsigned int w = id[word_off + i];
        out[j++] = (char)((w >> 8) & 0xFF);
        out[j++] = (char)(w & 0xFF);
    }
    out[j] = 0;
    /* Trim trailing spaces. */
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == 0))
        out[--j] = 0;
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[IDETEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    unsigned long saved_isr;
    unsigned int  i;
    unsigned char status, err;
    unsigned int  irq_before, irq_after;
    char          tmp[42];

    log_str(TAG); log_str("begin\n");

    /* Install IRQ14 ISR.  Note: SeaBIOS doesn't install a default
     * INT 0x76 handler for IRQ14 (BIOS uses polled INT 13h on the
     * IDE channel), so we're starting from a generic stub. */
    irq14_count_reset();
    saved_isr = install_ivt_cs(IRQ14_VECTOR, (unsigned int)ide_irq14_isr);

    /* ===== Phase A — IDENTIFY DEVICE ===== */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("init_busy_timeout"); log_str(" FAIL\n"); goto cleanup;
    }

    /* Select drive 0 (master).  LBA bit isn't needed for IDENTIFY but
     * harmless to set. */
    out_byte(ATA_DRIVE, ATA_DRV_LBA | ATA_DRV_DRV0);
    /* Tiny stall — 4 alt-status reads per ATA spec for select to settle. */
    for (i = 0; i < 4; i++) (void)ata_alt_status();

    if (!wait_not_busy(0x40000UL)) {
        log_tag("select_busy_timeout"); log_str(" FAIL\n"); goto cleanup;
    }

    /* Issue IDENTIFY. */
    irq_before = irq14_count_read();
    out_byte(ATA_COMMAND, ATA_CMD_IDENTIFY);

    if (!wait_drq(0x80000UL)) {
        status = ata_status();
        err    = in_byte(ATA_ERR);
        log_tag("identify_drq_timeout"); log_str("status=");
        log_hex8(status); log_str(" err="); log_hex8(err);
        log_str(" FAIL\n"); goto cleanup;
    }

    /* Read 256 words from data port. */
    for (i = 0; i < ID_WORDS; i++) id_buf[i] = in_word(ATA_DATA);

    /* Status should be ready (DRQ clear, BSY clear).  Reading the
     * regular status (not alt) clears the pending IRQ on the
     * controller, so we leave that to the ISR's read for IRQ-driven
     * tests; here we read alt to inspect quiescently. */
    status = ata_alt_status();
    irq_after = irq14_count_read();

    log_tag("identify_status"); log_str("after_read=");
    log_hex8(status);
    log_str(" irq14_delta="); log_dec(irq_after - irq_before);
    log_str(" "); log_pass((status & ATA_SR_BSY) == 0 &&
                            (status & ATA_SR_DRQ) == 0);
    log_nl();

    /* Identify fields. */
    id_extract_ascii(id_buf, 10, 10, tmp);   /* serial,  20 bytes */
    log_tag("identify_serial");   log_str("\""); log_str(tmp); log_str("\"\n");
    id_extract_ascii(id_buf, 23, 4,  tmp);   /* firmware, 8 bytes */
    log_tag("identify_firmware"); log_str("\""); log_str(tmp); log_str("\"\n");
    id_extract_ascii(id_buf, 27, 20, tmp);   /* model,   40 bytes */
    log_tag("identify_model");    log_str("\""); log_str(tmp); log_str("\"\n");

    /* LBA28 sector count = word 60 (low) | word 61 (high) << 16 */
    {
        unsigned long total_sec =
            ((unsigned long)id_buf[61] << 16) | id_buf[60];
        log_tag("identify_lba28_sectors"); log_str("=");
        log_hex32(total_sec); log_nl();
    }

    /* Capabilities word 49 — bit 9 = LBA supported, bit 8 = DMA. */
    log_tag("identify_caps_w49"); log_str("="); log_hex16(id_buf[49]); log_nl();

    /* ===== Phase B — READ SECTORS LBA 0, count=1 ===== */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("phaseB_busy_timeout"); log_str(" FAIL\n"); goto cleanup;
    }

    /* Drive/head: LBA mode + drive 0 + high LBA nibble = 0 */
    out_byte(ATA_DRIVE, ATA_DRV_LBA | ATA_DRV_DRV0 | 0x00);
    for (i = 0; i < 4; i++) (void)ata_alt_status();

    out_byte(ATA_SECCNT, 1);
    out_byte(ATA_LBA0,   0);
    out_byte(ATA_LBA1,   0);
    out_byte(ATA_LBA2,   0);

    irq_before = irq14_count_read();
    out_byte(ATA_COMMAND, ATA_CMD_READ_SECTORS);

    if (!wait_drq(0x80000UL)) {
        status = ata_status();
        err    = in_byte(ATA_ERR);
        log_tag("read_drq_timeout"); log_str("status=");
        log_hex8(status); log_str(" err="); log_hex8(err);
        log_str(" FAIL\n"); goto cleanup;
    }

    for (i = 0; i < 256; i++) sec_buf[i] = in_word(ATA_DATA);

    status = ata_alt_status();
    irq_after = irq14_count_read();

    log_tag("read_status"); log_str("after_read="); log_hex8(status);
    log_str(" irq14_delta="); log_dec(irq_after - irq_before);
    log_str(" "); log_pass((status & ATA_SR_BSY) == 0 &&
                            (status & ATA_SR_DRQ) == 0 &&
                            (irq_after - irq_before) == 1);
    log_nl();

    /* MBR signature 0x55 0xAA at offset 510-511 — sec_buf[255] high byte
     * = 0xAA, low byte = 0x55.  Stored as little-endian word = 0xAA55. */
    log_tag("read_mbr_sig"); log_str("word255=");
    log_hex16(sec_buf[255]);
    log_str(" "); log_pass(sec_buf[255] == 0xAA55);
    log_nl();

    /* =================================================================
     * Phase D — CHS addressing: does the task file follow the transfer?
     *
     * ATA-4 6.2 says that when a command completes the command block
     * registers name the LAST sector transferred and Sector Count reads 0.
     * In CHS mode the task file IS the position ledger, so a multi-sector
     * read has to walk sector -> head -> cylinder as it goes.
     *
     * Two things make this phase worth its length:
     *   - Every other phase here (and every guest we can boot) addresses
     *     the disk in LBA mode, where the registers deliberately stay
     *     parked at the command's start address.  Without this, the CHS
     *     arm of the emulation never executes outside a unit test.
     *   - The expected data needs no external fixture: the same sectors
     *     are re-read through LBA afterwards and compared, so the test is
     *     self-checking on any disk image.
     * ================================================================= */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("phaseD_busy_timeout"); log_str(" FAIL\n"); goto cleanup;
    }

    {
        unsigned int  heads = id_buf[3];
        unsigned int  spt   = id_buf[6];
        unsigned int  cse;               /* which case */

        log_tag("chs_geometry"); log_str("heads="); log_dec(heads);
        log_str(" spt="); log_dec(spt); log_nl();

        if (heads == 0 || spt == 0) {
            log_tag("chs_geometry_unusable"); log_str(" FAIL\n");
            goto phaseC;
        }

        /* Case 0 starts two sectors from the end of a track (crosses a head
         * boundary); case 1 starts at the last sector of the last head of
         * cylinder 0 (crosses a cylinder boundary). */
        for (cse = 0; cse < 2; cse++) {
            unsigned long start = (cse == 0)
                                    ? (unsigned long)spt - 2UL
                                    : (unsigned long)heads * spt - 1UL;
            unsigned long last  = start + CHS_N - 1UL;
            unsigned int  track = heads * spt;
            unsigned int  s, i, bad;
            unsigned int  cyl0, hd0, sec0;
            unsigned int  wcyl, whd, wsec;
            unsigned int  gcyl, ghd, gsec, gcnt;

            cyl0 = (unsigned int)(start / track);
            hd0  = (unsigned int)((start % track) / spt);
            sec0 = (unsigned int)((start % track) % spt) + 1;

            wcyl = (unsigned int)(last / track);
            whd  = (unsigned int)((last % track) / spt);
            wsec = (unsigned int)((last % track) % spt) + 1;

            /* CHS mode = LBA bit CLEAR.  0xA0 is the obsolete-bits pattern. */
            out_byte(ATA_DRIVE, (unsigned char)(0xA0 | ATA_DRV_DRV0 | (hd0 & 0x0F)));
            for (i = 0; i < 4; i++) (void)ata_alt_status();

            out_byte(ATA_SECCNT, (unsigned char)CHS_N);
            out_byte(ATA_LBA0,   (unsigned char)sec0);
            out_byte(ATA_LBA1,   (unsigned char)(cyl0 & 0xFF));
            out_byte(ATA_LBA2,   (unsigned char)(cyl0 >> 8));

            out_byte(ATA_COMMAND, ATA_CMD_READ_SECTORS);

            for (s = 0; s < CHS_N; s++) {
                if (!wait_drq(0x80000UL)) {
                    status = ata_status();
                    err    = in_byte(ATA_ERR);
                    log_tag("chs_drq_timeout"); log_str("case=");
                    log_dec(cse); log_str(" sector="); log_dec(s);
                    log_str(" status="); log_hex8(status);
                    log_str(" err="); log_hex8(err);
                    log_str(" FAIL\n"); goto phaseC;
                }
                for (i = 0; i < 256; i++)
                    chs_buf[s * 256 + i] = in_word(ATA_DATA);
            }

            /* ---- The registers after completion ---- */
            gcnt = in_byte(ATA_SECCNT);
            gsec = in_byte(ATA_LBA0);
            gcyl = (unsigned int)in_byte(ATA_LBA1) |
                   ((unsigned int)in_byte(ATA_LBA2) << 8);
            ghd  = in_byte(ATA_DRIVE) & 0x0F;

            log_tag("chs_taskfile"); log_str("case="); log_dec(cse);
            log_str(" got c="); log_dec(gcyl);
            log_str(" h="); log_dec(ghd);
            log_str(" s="); log_dec(gsec);
            log_str(" want c="); log_dec(wcyl);
            log_str(" h="); log_dec(whd);
            log_str(" s="); log_dec(wsec);
            log_str(" "); log_pass(gcyl == wcyl && ghd == whd && gsec == wsec);
            log_nl();

            log_tag("chs_seccount_zero"); log_str("case="); log_dec(cse);
            log_str(" seccnt="); log_dec(gcnt);
            log_str(" "); log_pass(gcnt == 0);
            log_nl();

            /* ---- Same sectors through LBA, compared word for word ---- */
            bad = 0;
            for (s = 0; s < CHS_N; s++) {
                unsigned long lba = start + s;

                if (!wait_not_busy(0x40000UL)) { bad = 0xFFFF; break; }
                out_byte(ATA_DRIVE, (unsigned char)(ATA_DRV_LBA | ATA_DRV_DRV0 |
                                     (unsigned char)((lba >> 24) & 0x0F)));
                for (i = 0; i < 4; i++) (void)ata_alt_status();
                out_byte(ATA_SECCNT, 1);
                out_byte(ATA_LBA0, (unsigned char)(lba & 0xFF));
                out_byte(ATA_LBA1, (unsigned char)((lba >> 8) & 0xFF));
                out_byte(ATA_LBA2, (unsigned char)((lba >> 16) & 0xFF));
                out_byte(ATA_COMMAND, ATA_CMD_READ_SECTORS);

                if (!wait_drq(0x80000UL)) { bad = 0xFFFF; break; }
                for (i = 0; i < 256; i++) sec_buf[i] = in_word(ATA_DATA);
                for (i = 0; i < 256; i++)
                    if (sec_buf[i] != chs_buf[s * 256 + i]) { bad++; break; }
            }

            log_tag("chs_data_matches_lba"); log_str("case="); log_dec(cse);
            log_str(" mismatched_sectors="); log_dec(bad);
            log_str(" "); log_pass(bad == 0);
            log_nl();
        }
    }

phaseC:
    /* ===== Phase C — Bad command → ERR ===== */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("phaseC_busy_timeout"); log_str(" FAIL\n"); goto cleanup;
    }

    out_byte(ATA_COMMAND, ATA_CMD_BOGUS);
    /* Bad commands should set ERR in status without going through DRQ. */
    {
        unsigned long spin = 0x40000UL;
        while (spin--) {
            status = ata_alt_status();
            if ((status & ATA_SR_BSY) == 0) break;
        }
    }
    err = in_byte(ATA_ERR);
    log_tag("bad_cmd_status"); log_str("status=");
    log_hex8(status);
    log_str(" err="); log_hex8(err);
    log_str(" err_bit="); log_dec((status & ATA_SR_ERR) != 0);
    log_str(" "); log_pass(status & ATA_SR_ERR);
    log_nl();

cleanup:
    restore_ivt(IRQ14_VECTOR, saved_isr);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
