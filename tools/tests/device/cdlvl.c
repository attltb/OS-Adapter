/*
 * tools/tests/device/cdlvl.c
 *
 * Output LEVEL reference, part two (sb16lvl.c is part one): General MIDI
 * through the MPU-401 and CD-DA through the SB16's CD input, so the axes'
 * audio taps can be compared segment by segment (tools/audio-level.py).
 *   1 midi   MPU-401 UART: program 80 (square lead), CC7/CC11 127, A4 vel 127
 *   2 organ  the same with program 19 (church organ)
 *   3 cd     PLAY AUDIO (10), 3 s from 20 s into the first audio track,
 *            SB16 CD 31 · master 31
 * ATAPI helpers are cddatest.c's (verbatim).  Same fixture rule as the rest.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define ATA2_DATA        0x170
#define ATA2_ERR         0x171
#define ATA2_FEATURES    0x171
#define ATA2_SECCNT      0x172
#define ATA2_LBA0        0x173
#define ATA2_LBA1        0x174
#define ATA2_LBA2        0x175
#define ATA2_DRIVE       0x176
#define ATA2_STATUS      0x177
#define ATA2_COMMAND     0x177
#define ATA2_ALT_STATUS  0x376

#define ATA_SR_ERR      0x01
#define ATA_SR_DRQ      0x08
#define ATA_SR_RDY      0x40
#define ATA_SR_BSY      0x80

#define ATA_CMD_PACKET           0xA0
#define ATA_CMD_IDENTIFY_PACKET  0xA1

#define ATAPI_TEST_UNIT_READY    0x00
#define ATAPI_REQUEST_SENSE      0x03
#define ATAPI_READ_SUBCHANNEL    0x42
#define ATAPI_READ_TOC           0x43
#define ATAPI_MODE_SENSE_6       0x1A
#define ATAPI_START_STOP_UNIT    0x1B
#define ATAPI_PREVENT_ALLOW      0x1E
#define ATAPI_READ_DISC_INFO     0x51
#define ATAPI_PLAY_AUDIO_10      0x45
#define ATAPI_PLAY_AUDIO_MSF     0x47
#define ATAPI_PAUSE_RESUME       0x4B
#define ATAPI_STOP_PLAY_SCAN     0x4E
#define ATAPI_MODE_SENSE_10      0x5A
#define ATAPI_SEEK_10            0x2B
#define ATAPI_PLAY_AUDIO_12      0xA5
#define ATAPI_MECHANISM_STATUS   0xBD
#define ATAPI_READ_CD            0xBE

#define ATAPI_PACKET_SIZE        12

#define ATA_DRV_MASTER  0x00

/* CMOS RTC for wall-clock measurement (pitrate cross-check). */
#define CMOS_INDEX  0x70
#define CMOS_DATA   0x71
#define CMOS_REG_SECOND  0x00
#define CMOS_REG_STATUSA 0x0A
#define STATUSA_UIP      0x80

#define IRQ15_VECTOR  0x77
#define PIC1_CMD   0x20
#define PIC2_CMD   0xA0
#define PIC_EOI    0x20

#define BDA_SEG          0x0040u
#define IRQ15_COUNT_OFF  0x00E8u

/* ===================================================================== */
/* Port I/O extras + IVT install (verbatim from atapitst.c).             */
/* ===================================================================== */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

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

static unsigned char cmos_read_dbg(unsigned char reg)
{
    out_byte(CMOS_INDEX, reg | 0x80);
    return in_byte(CMOS_DATA);
}

static unsigned int rtc_sec_dbg(void)
{
    unsigned int s, t;
    do {
        while (cmos_read_dbg(CMOS_REG_STATUSA) & STATUSA_UIP) { }
        s = ((cmos_read_dbg(CMOS_REG_SECOND) >> 4) & 0x0F) * 10
          + (cmos_read_dbg(CMOS_REG_SECOND) & 0x0F);
        t = ((cmos_read_dbg(CMOS_REG_SECOND) >> 4) & 0x0F) * 10
          + (cmos_read_dbg(CMOS_REG_SECOND) & 0x0F);
    } while (s != t);
    return s;
}

/* BIOS tick counter via INT 1Ah AH=00h.  Returns CX:DX (high:low) ~18.2 Hz.
 * Avoid raw `[046Ch]` access — that generates a segment relocation in tiny
 * .COM (W1019) which DOS won't fix up at load → silent hang. */
extern unsigned long bios_ticks(void);
#pragma aux bios_ticks =            \
    "xor ah, ah"                    \
    "int 1ah"                       \
    "mov ax, dx"                    \
    "mov dx, cx"                    \
    value [dx ax]                   \
    modify [ax cx dx];

/* ===================================================================== */
/* IRQ15 ISR — same shape as atapitst.c.                                 */
/* ===================================================================== */

void __interrupt __far cdda_irq15_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ15_COUNT_OFF);
    (void)in_byte(ATA2_STATUS);
    out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);
    (*counter)++;
}

static unsigned int irq15_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ15_COUNT_OFF);
    return *p;
}

static void irq15_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ15_COUNT_OFF);
    *p = 0;
}

/* ===================================================================== */
/* ATA status / wait helpers.                                            */
/* ===================================================================== */

static unsigned char ata2_alt_status(void) { return in_byte(ATA2_ALT_STATUS); }
static unsigned char ata2_status(void)     { return in_byte(ATA2_STATUS); }

static int wait_not_busy(unsigned long spin_max)
{
    while (spin_max--) {
        if ((ata2_alt_status() & ATA_SR_BSY) == 0) return 1;
    }
    return 0;
}

static int wait_drq(unsigned long spin_max)
{
    while (spin_max--) {
        unsigned char s = ata2_alt_status();
        if (s & ATA_SR_ERR) return 0;
        if ((s & ATA_SR_BSY) == 0 && (s & ATA_SR_DRQ)) return 1;
    }
    return 0;
}

static int wait_complete(unsigned long spin_max)
{
    while (spin_max--) {
        unsigned char s = ata2_alt_status();
        if ((s & (ATA_SR_BSY | ATA_SR_DRQ)) == 0) return 1;
    }
    return 0;
}

static void drive_select_master(void)
{
    unsigned int i;
    out_byte(ATA2_DRIVE, ATA_DRV_MASTER);
    for (i = 0; i < 4; i++) (void)ata2_alt_status();
}

/* Wait n BIOS ticks (n × ~55 ms).  Wraps safely across the 24h rollover
 * because we compare absolute counter values and only advance forward. */
static void wait_ticks(unsigned int n)
{
    unsigned long start = bios_ticks();
    unsigned long target = start + n;
    while (bios_ticks() < target) { /* spin */ }
}

/* ===================================================================== */
/* ATAPI PACKET transfer (verbatim from atapitst.c).                     */
/* ===================================================================== */

static int atapi_xfer(const unsigned char *cdb,
                      unsigned char *resp_buf, unsigned int resp_len)
{
    unsigned int i;
    unsigned char status;

    if (!wait_not_busy(0x40000UL)) return -1;
    drive_select_master();
    if (!wait_not_busy(0x40000UL)) return -1;

    out_byte(ATA2_FEATURES, 0x00);
    out_byte(ATA2_SECCNT,   0x00);
    out_byte(ATA2_LBA0,     0x00);
    out_byte(ATA2_LBA1, (unsigned char)(resp_len & 0xFF));
    out_byte(ATA2_LBA2, (unsigned char)((resp_len >> 8) & 0xFF));

    out_byte(ATA2_COMMAND, ATA_CMD_PACKET);

    if (!wait_drq(0x80000UL)) return -1;

    for (i = 0; i < ATAPI_PACKET_SIZE; i += 2) {
        unsigned int w = (unsigned int)cdb[i]
                       | ((unsigned int)cdb[i + 1] << 8);
        out_word(ATA2_DATA, w);
    }

    if (resp_buf && resp_len > 0) {
        if (!wait_drq(0x80000UL)) return -2;
        for (i = 0; i + 1 < resp_len; i += 2) {
            unsigned int w = in_word(ATA2_DATA);
            resp_buf[i]     = (unsigned char)(w & 0xFF);
            resp_buf[i + 1] = (unsigned char)((w >> 8) & 0xFF);
        }
        if (i < resp_len) {
            unsigned int w = in_word(ATA2_DATA);
            resp_buf[i] = (unsigned char)(w & 0xFF);
        }
    }

    if (!wait_complete(0x80000UL)) return -2;

    status = ata2_status();
    if (status & ATA_SR_ERR) return -1;
    return 0;
}


#define SB_MIXI 0x224
#define SB_MIXD 0x225
#define MPU_DATA 0x330
#define MPU_STAT 0x331

static void mix_w(unsigned char i, unsigned char v) { out_byte(SB_MIXI, i); out_byte(SB_MIXD, v); }

static void mpu_cmd(unsigned char c)
{
    unsigned long n = 0x10000UL;
    while (n-- && (in_byte(MPU_STAT) & 0x40)) ;
    out_byte(MPU_STAT, c);
    n = 0x10000UL;
    while (n--) if (!(in_byte(MPU_STAT) & 0x80)) { (void)in_byte(MPU_DATA); break; }
}

static void midi(unsigned char b)
{
    unsigned long n = 0x10000UL;
    while (n-- && (in_byte(MPU_STAT) & 0x40)) ;
    out_byte(MPU_DATA, b);
}

#define TAG "[CDLVL] "
static void mark(const char *n) { log_str(TAG); log_str("seg "); log_str(n); log_nl(); }

static unsigned char toc_buf[260];
static unsigned char cdb[ATAPI_PACKET_SIZE];

static void cdb_init(unsigned char op)
{
    unsigned int i;
    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = op;
}

int main(void)
{
    unsigned int  i;
    int           rc;
    unsigned long lba = 0;

    log_str(TAG); log_str("begin\n");
    mix_w(0x30, 31 << 3); mix_w(0x31, 31 << 3);
    mix_w(0x36, 31 << 3); mix_w(0x37, 31 << 3);

    /* ===== MIDI ===== */
    mpu_cmd(0xFF);
    mpu_cmd(0x3F);
    wait_ticks(18);
    midi(0xC0); midi(80);
    midi(0xB0); midi(7);  midi(127);
    midi(0xB0); midi(11); midi(127);
    midi(0xB0); midi(91); midi(0);
    midi(0xB0); midi(93); midi(0);
    wait_ticks(9);
    mark("midi");
    midi(0x90); midi(69); midi(127);
    wait_ticks(27);
    midi(0x80); midi(69); midi(0);

    /* second voice: church organ — no detuned stereo layers to beat */
    wait_ticks(18);
    midi(0xC0); midi(19);
    wait_ticks(4);
    mark("organ");
    midi(0x90); midi(69); midi(127);
    wait_ticks(27);
    midi(0x80); midi(69); midi(0);

    /* ===== CD ===== */
    wait_ticks(36);
    /* Drain the power-on unit attention (cddatest Phase B), then TOC — retried,
     * each failure followed by a REQUEST SENSE. */
    for (i = 0, rc = -1; i < 6 && rc != 0; i++) {
        cdb_init(ATAPI_REQUEST_SENSE); cdb[4] = 18;
        (void)atapi_xfer(cdb, toc_buf, 18);
        cdb_init(ATAPI_TEST_UNIT_READY);
        if (atapi_xfer(cdb, (unsigned char *)0, 0) != 0) { wait_ticks(4); continue; }
        cdb_init(ATAPI_READ_TOC);
        cdb[6] = 0x01; cdb[7] = (unsigned char)(sizeof(toc_buf) >> 8); cdb[8] = (unsigned char)sizeof(toc_buf);
        rc = atapi_xfer(cdb, toc_buf, sizeof(toc_buf));
        if (rc != 0) wait_ticks(4);
    }
    for (i = 4; rc == 0 && i + 7 < sizeof(toc_buf); i += 8) {
        if (toc_buf[i + 2] == 0 || toc_buf[i + 2] == 0xAA) break;
        if (!(toc_buf[i + 1] & 0x04)) {
            lba = ((unsigned long)toc_buf[i + 4] << 24) | ((unsigned long)toc_buf[i + 5] << 16)
                | ((unsigned long)toc_buf[i + 6] << 8) | toc_buf[i + 7];
            break;
        }
    }
    log_str(TAG); log_str("toc_rc="); log_dec((unsigned int)(rc + 100));
    log_str(" audio_lba="); log_hex32(lba); log_nl();
    lba += 75UL * 20;
    mark("cd");
    cdb_init(ATAPI_PLAY_AUDIO_10);
    cdb[2] = (unsigned char)(lba >> 24); cdb[3] = (unsigned char)(lba >> 16);
    cdb[4] = (unsigned char)(lba >> 8);  cdb[5] = (unsigned char)lba;
    cdb[7] = 0; cdb[8] = 225;                              /* 3 s */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_str(TAG); log_str("play_rc="); log_dec((unsigned int)(rc + 100)); log_nl();
    wait_ticks(80);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
