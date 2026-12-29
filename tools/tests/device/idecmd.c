/*
 * tools/tests/idecmd.c
 *
 * OS Adapter Layer 2 scenario S44 — ATA command set surface beyond S14
 * idetest.  Covers four ATA commands:
 *
 *   RECALIBRATE (0x10)
 *   SET MULTIPLE (0xC6)
 *   READ/WRITE MULTIPLE (0xC4/0xC5)
 *   CACHE FLUSH (0xE7)
 *
 * Phase plan:
 *   A. Setup — drive select, wait BSY=0 + RDY=1
 *   B. RECALIBRATE — cmd 0x10, expect IRQ14 + status idle
 *   C. SET MULTIPLE valid (nsect=4)  → IRQ + idle
 *   D. SET MULTIPLE invalid (nsect=3 not power of 2) → ABORT (ERR set)
 *   E. SET MULTIPLE invalid (nsect=32 >16)          → ABORT
 *   F. SET MULTIPLE 1 (re-baseline)
 *      READ MULTIPLE LBA 0 nsect=1 multi=1 → 1 IRQ, drain 256 words,
 *      verify last word = 0xAA55 (MBR sig)
 *   G. SET MULTIPLE 4
 *      READ MULTIPLE LBA 0 nsect=4 multi=4 → drain 4*256, count IRQs.
 *      Per ATA spec, IRQ fires once per multi-block (so nsect=4
 *      multi=4 → 1 IRQ for the whole thing).  This phase reveals any
 *      axis divergence in how multi-block IRQ is scheduled.
 *   H. WRITE MULTIPLE roundtrip LBA 1000 (well past MBR/boot sector)
 *      nsect=1 multi=1:
 *        - READ_SECTORS LBA 1000 → save 256 words
 *        - WRITE_MULTIPLE LBA 1000 with pattern (0x0001..0x0100)
 *        - READ_MULTIPLE LBA 1000 → verify pattern read back
 *        - WRITE_MULTIPLE LBA 1000 with saved data
 *        - READ_MULTIPLE LBA 1000 → verify restored
 *   I. CACHE FLUSH (0xE7) → IRQ + idle
 *
 * Mask IRQ14 at PIC2 + use status-poll BSY/DRQ throughout (per S41
 * kbdcmd pattern).  No ISR install — IRQ counting done by ISR is
 * S14's pattern; here we just observe status transitions.
 *
 * For Phase G we DO install an IRQ14 ISR briefly to count IRQs across
 * the multi-block transfer, then uninstall.  This is the only place
 * where IRQ count is the 3-axis comparison key.
 *
 * Fixture: build/fixtures/installed-idecmd.img (built from FD14FLP-
 * installed.img by the generic pattern rule).  Use of LBA 1000 for
 * WRITE roundtrip is safe — well past MBR + partition table + FAT
 * structures; whatever is there is saved + restored.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * ATA primary channel ports (same as S14 idetest)
 * =====================================================================
 */

#define ATA_DATA        0x1F0
#define ATA_ERR         0x1F1
#define ATA_FEATURES    0x1F1
#define ATA_SECCNT      0x1F2
#define ATA_LBA0        0x1F3
#define ATA_LBA1        0x1F4
#define ATA_LBA2        0x1F5
#define ATA_DRIVE       0x1F6
#define ATA_STATUS      0x1F7
#define ATA_COMMAND     0x1F7
#define ATA_ALT_STATUS  0x3F6
#define ATA_DEVICE_CTL  0x3F6

#define ATA_SR_ERR      0x01
#define ATA_SR_DRQ      0x08
#define ATA_SR_SRV      0x10
#define ATA_SR_DF       0x20
#define ATA_SR_RDY      0x40
#define ATA_SR_BSY      0x80
#define ATA_SR_DSC      0x10   /* drive seek complete (== SRV bit alias for HDD) */

#define ATA_CMD_RECALIBRATE       0x10
#define ATA_CMD_READ_SECTORS      0x20
#define ATA_CMD_WRITE_SECTORS     0x30
#define ATA_CMD_READ_MULTIPLE     0xC4
#define ATA_CMD_WRITE_MULTIPLE    0xC5
#define ATA_CMD_SET_MULTIPLE      0xC6
#define ATA_CMD_CACHE_FLUSH       0xE7
#define ATA_CMD_IDENTIFY          0xEC

#define ATA_DRV_LBA     0x40
#define ATA_DRV_DRV0    0x00

#define IRQ14_VECTOR    0x76

#define PIC1_CMD        0x20
#define PIC2_CMD        0xA0
#define PIC1_DATA       0x21
#define PIC2_DATA       0xA1
#define PIC_EOI         0x20

#define BDA_SEG           0x0040u
#define IRQ14_COUNT_OFF   0x00FAu  /* 2 bytes — disjoint from S10/S12/S14/S16/S17/S41/S43 */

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

/* =====================================================================
 * IVT install — same pattern as S10/S16/S43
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
 * IRQ14 ISR — increment BDA counter, EOI both PICs.  Constants only,
 * no DS-relative globals — see [[watcom-isr-in-tiny-com]].
 * =====================================================================
 */

void __interrupt __far ata_irq14_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ14_COUNT_OFF);

    /* Read status to clear the IDE INTRQ (reading status acks the IRQ
     * at the controller side).  Constant port number — no global. */
    (void)in_byte(ATA_STATUS);

    /* EOI slave + master (IRQ14 = slave PIC line 6). */
    out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);

    (*counter)++;
}

static unsigned int irq14_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ14_COUNT_OFF);
    return *p;
}

static void irq14_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ14_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * Wait helpers
 * =====================================================================
 */

static unsigned char ata_wait_bsy_clear(void)
{
    unsigned long spin = 0x100000UL;
    unsigned char s = 0;
    while (spin--) {
        s = in_byte(ATA_STATUS);
        if (!(s & ATA_SR_BSY)) return s;
    }
    return s;
}

static unsigned char ata_wait_drq(void)
{
    unsigned long spin = 0x100000UL;
    unsigned char s = 0;
    while (spin--) {
        s = in_byte(ATA_STATUS);
        if (!(s & ATA_SR_BSY) && (s & ATA_SR_DRQ)) return s;
        if (s & ATA_SR_ERR) return s;
    }
    return s;
}

static unsigned char ata_wait_idle(void)
{
    unsigned long spin = 0x100000UL;
    unsigned char s = 0;
    while (spin--) {
        s = in_byte(ATA_STATUS);
        if (!(s & ATA_SR_BSY) && !(s & ATA_SR_DRQ)) return s;
    }
    return s;
}

/* =====================================================================
 * PIC mask helpers
 * =====================================================================
 */

static void pic2_mask_irq14(void)
{
    unsigned char m = in_byte(PIC2_DATA);
    m |= (1u << 6);
    out_byte(PIC2_DATA, m);
}

static void pic2_unmask_irq14(void)
{
    unsigned char m = in_byte(PIC2_DATA);
    m &= ~(1u << 6);
    out_byte(PIC2_DATA, m);
    /* Cascade — also unmask master line 2 (slave cascade). */
    m = in_byte(PIC1_DATA);
    m &= ~(1u << 2);
    out_byte(PIC1_DATA, m);
}

/* =====================================================================
 * Command issue helpers
 * =====================================================================
 */

static void ata_select_drive(void)
{
    out_byte(ATA_DRIVE, ATA_DRV_LBA | ATA_DRV_DRV0);
    /* 400 ns delay: read alt-status 4× per ATA spec */
    (void)in_byte(ATA_ALT_STATUS);
    (void)in_byte(ATA_ALT_STATUS);
    (void)in_byte(ATA_ALT_STATUS);
    (void)in_byte(ATA_ALT_STATUS);
}

static void ata_set_lba_and_count(unsigned long lba, unsigned char count)
{
    out_byte(ATA_SECCNT, count);
    out_byte(ATA_LBA0,   (unsigned char)(lba & 0xFF));
    out_byte(ATA_LBA1,   (unsigned char)((lba >> 8) & 0xFF));
    out_byte(ATA_LBA2,   (unsigned char)((lba >> 16) & 0xFF));
    out_byte(ATA_DRIVE,
        ATA_DRV_LBA | ATA_DRV_DRV0 | (unsigned char)((lba >> 24) & 0x0F));
}

/* Drain SECTOR_WORDS (256) from data port */
static void ata_drain_sector(unsigned int *buf)
{
    unsigned int i;
    for (i = 0; i < 256; i++) buf[i] = in_word(ATA_DATA);
}

/* Push SECTOR_WORDS (256) to data port */
static void ata_push_sector(const unsigned int *buf)
{
    unsigned int i;
    for (i = 0; i < 256; i++) out_byte_word(ATA_DATA, buf[i]);
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[IDECMD] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * Sector buffers (BSS — 4 * 512 byte = 2 KB total, fits tiny model)
 * =====================================================================
 */

static unsigned int saved_lba1000[256];
static unsigned int pattern[256];
static unsigned int read_back[256];
static unsigned int read_multi_buf[4 * 256];

#define LBA_SAFE  1000UL

/* =====================================================================
 * Phases
 * =====================================================================
 */

static void phase_a_setup(void)
{
    unsigned char s;
    ata_select_drive();
    s = ata_wait_bsy_clear();
    log_tag("setup_status"); log_str("="); log_hex8(s);
    log_str(" "); log_pass((s & ATA_SR_RDY) && !(s & ATA_SR_BSY)); log_nl();
}

static void phase_b_recalibrate(void)
{
    unsigned char s;
    ata_select_drive();
    out_byte(ATA_COMMAND, ATA_CMD_RECALIBRATE);
    s = ata_wait_idle();
    log_tag("recalibrate"); log_str("status="); log_hex8(s);
    log_str(" "); log_pass(!(s & ATA_SR_ERR) && (s & ATA_SR_RDY) && !(s & ATA_SR_DRQ));
    log_nl();
}

/* Issue SET MULTIPLE with given nsect.  Returns final status. */
static unsigned char issue_set_multiple(unsigned char nsect)
{
    ata_select_drive();
    out_byte(ATA_SECCNT, nsect);
    out_byte(ATA_COMMAND, ATA_CMD_SET_MULTIPLE);
    return ata_wait_idle();
}

static void phase_c_set_multi_valid(void)
{
    unsigned char s = issue_set_multiple(4);
    log_tag("setmul_4"); log_str("status="); log_hex8(s);
    log_str(" "); log_pass(!(s & ATA_SR_ERR)); log_nl();
}

static void phase_d_set_multi_invalid_3(void)
{
    unsigned char s = issue_set_multiple(3);
    unsigned char e = in_byte(ATA_ERR);
    log_tag("setmul_3"); log_str("status="); log_hex8(s);
    log_str(" err="); log_hex8(e); log_str(" ");
    log_pass(s & ATA_SR_ERR); log_nl();
}

static void phase_e_set_multi_invalid_32(void)
{
    unsigned char s = issue_set_multiple(32);
    unsigned char e = in_byte(ATA_ERR);
    log_tag("setmul_32"); log_str("status="); log_hex8(s);
    log_str(" err="); log_hex8(e); log_str(" ");
    log_pass(s & ATA_SR_ERR); log_nl();
}

static void phase_f_read_multi_1(void)
{
    unsigned char s;
    unsigned int  mbr_sig;

    /* multi=1 baseline.  Re-issue SET MULTIPLE since previous invalid
     * commands may have left state at last-valid value. */
    issue_set_multiple(1);

    ata_select_drive();
    ata_set_lba_and_count(0, 1);
    out_byte(ATA_COMMAND, ATA_CMD_READ_MULTIPLE);

    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("rdmul_1"); log_str("no_drq status="); log_hex8(s);
        log_str(" FAIL\n");
        return;
    }
    ata_drain_sector(read_back);
    mbr_sig = read_back[255];
    s = ata_wait_idle();
    log_tag("rdmul_1"); log_str("status="); log_hex8(s);
    log_str(" mbr_sig="); log_hex16(mbr_sig);
    log_str(" "); log_pass(mbr_sig == 0xAA55 && !(s & ATA_SR_ERR));
    log_nl();
}

static void phase_g_read_multi_4(void)
{
    /* multi=4, nsect=4.  Install IRQ14 ISR to count IRQs.
     *
     * Per ATA spec, IRQ fires once per multi-block (the whole 4-sector
     * block in one DRQ session).  Bochs and our (post-fix) impl both
     * comply; legacy native QEMU may differ.
     *
     * IRQ14 stays unmasked throughout the test — prior phases'
     * controller IRQs go to the BIOS default INT 0x76 handler which
     * just EOIs.  We install our counting ISR only for this phase, so
     * no spurious carryover from set_multiple etc. */
    unsigned char s;
    unsigned long saved_isr;
    unsigned int  i, irq_count;
    unsigned int  mbr_sig;

    /* Set multi=4 BEFORE installing our ISR — that IRQ goes to BIOS. */
    issue_set_multiple(4);

    /* Install + reset counter. */
    saved_isr = install_ivt_cs(IRQ14_VECTOR, (unsigned int)ata_irq14_isr);
    irq14_count_reset();

    ata_select_drive();
    ata_set_lba_and_count(0, 4);
    out_byte(ATA_COMMAND, ATA_CMD_READ_MULTIPLE);

    /* Drain 4 sectors worth of data.  ata_wait_drq before each chunk
     * — the data port stays drainable as long as DRQ is set. */
    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("rdmul_4"); log_str("no_drq FAIL\n");
        goto cleanup;
    }
    for (i = 0; i < 4 * 256; i++)
        read_multi_buf[i] = in_word(ATA_DATA);

    s = ata_wait_idle();
    irq_count = irq14_count_read();
    mbr_sig = read_multi_buf[255];   /* last word of sector 0 */
    log_tag("rdmul_4"); log_str("status="); log_hex8(s);
    log_str(" mbr_sig="); log_hex16(mbr_sig);
    log_str(" irq_count="); log_dec(irq_count);
    log_str(" "); log_pass(mbr_sig == 0xAA55 && !(s & ATA_SR_ERR));
    log_nl();

cleanup:
    restore_ivt(IRQ14_VECTOR, saved_isr);
}

static void phase_h_write_multi_roundtrip(void)
{
    unsigned char s;
    unsigned int i;
    int verify_ok;

    /* Build pattern: 0x0001, 0x0002, ..., 0x0100 */
    for (i = 0; i < 256; i++)
        pattern[i] = (unsigned int)(i + 1);

    /* Reset to multi=1 for the roundtrip. */
    issue_set_multiple(1);

    /* Step 1: Save LBA_SAFE (READ SECTORS) */
    ata_select_drive();
    ata_set_lba_and_count(LBA_SAFE, 1);
    out_byte(ATA_COMMAND, ATA_CMD_READ_SECTORS);
    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("wrmul_save"); log_str("no_drq FAIL\n");
        return;
    }
    ata_drain_sector(saved_lba1000);
    ata_wait_idle();
    log_tag("wrmul_save"); log_str("first_word=");
    log_hex16(saved_lba1000[0]); log_nl();

    /* Step 2: WRITE MULTIPLE pattern */
    ata_select_drive();
    ata_set_lba_and_count(LBA_SAFE, 1);
    out_byte(ATA_COMMAND, ATA_CMD_WRITE_MULTIPLE);
    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("wrmul_write_pat"); log_str("no_drq FAIL\n");
        return;
    }
    ata_push_sector(pattern);
    s = ata_wait_idle();
    log_tag("wrmul_write_pat"); log_str("status="); log_hex8(s);
    log_str(" "); log_pass(!(s & ATA_SR_ERR)); log_nl();

    /* Step 3: READ MULTIPLE → verify pattern */
    ata_select_drive();
    ata_set_lba_and_count(LBA_SAFE, 1);
    out_byte(ATA_COMMAND, ATA_CMD_READ_MULTIPLE);
    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("wrmul_verify_pat"); log_str("no_drq FAIL\n");
        return;
    }
    ata_drain_sector(read_back);
    ata_wait_idle();
    verify_ok = 1;
    for (i = 0; i < 256; i++) {
        if (read_back[i] != pattern[i]) { verify_ok = 0; break; }
    }
    log_tag("wrmul_verify_pat"); log_str(" ");
    log_pass(verify_ok);
    if (!verify_ok) {
        log_str(" first_diff_idx="); log_dec(i);
        log_str(" want="); log_hex16(pattern[i]);
        log_str(" got="); log_hex16(read_back[i]);
    }
    log_nl();

    /* Step 4: WRITE MULTIPLE saved original */
    ata_select_drive();
    ata_set_lba_and_count(LBA_SAFE, 1);
    out_byte(ATA_COMMAND, ATA_CMD_WRITE_MULTIPLE);
    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("wrmul_restore"); log_str("no_drq FAIL\n");
        return;
    }
    ata_push_sector(saved_lba1000);
    s = ata_wait_idle();
    log_tag("wrmul_restore"); log_str("status="); log_hex8(s);
    log_str(" "); log_pass(!(s & ATA_SR_ERR)); log_nl();

    /* Step 5: READ → verify restored */
    ata_select_drive();
    ata_set_lba_and_count(LBA_SAFE, 1);
    out_byte(ATA_COMMAND, ATA_CMD_READ_MULTIPLE);
    s = ata_wait_drq();
    if (!(s & ATA_SR_DRQ)) {
        log_tag("wrmul_verify_restore"); log_str("no_drq FAIL\n");
        return;
    }
    ata_drain_sector(read_back);
    ata_wait_idle();
    verify_ok = 1;
    for (i = 0; i < 256; i++) {
        if (read_back[i] != saved_lba1000[i]) { verify_ok = 0; break; }
    }
    log_tag("wrmul_verify_restore"); log_str(" ");
    log_pass(verify_ok); log_nl();
}

static void phase_i_cache_flush(void)
{
    unsigned char s;
    ata_select_drive();
    out_byte(ATA_COMMAND, ATA_CMD_CACHE_FLUSH);
    s = ata_wait_idle();
    log_tag("cache_flush"); log_str("status="); log_hex8(s);
    log_str(" "); log_pass(!(s & ATA_SR_ERR) && (s & ATA_SR_RDY));
    log_nl();
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    /* IRQ14 left unmasked (BIOS default) — prior phases' IRQs are
     * handled by the BIOS INT 0x76 ISR (just EOI + return).  Phase G
     * installs our counting ISR for its window only. */

    phase_a_setup();
    phase_b_recalibrate();
    phase_c_set_multi_valid();
    phase_d_set_multi_invalid_3();
    phase_e_set_multi_invalid_32();
    phase_f_read_multi_1();
    phase_g_read_multi_4();
    phase_h_write_multi_roundtrip();
    phase_i_cache_flush();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
