/*
 * tools/tests/device/cdswap.c
 *
 * A guest's view of disc changes in the CD drive.  The PIO helpers are atapitst.c's.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

/* =====================================================================
 * ATA secondary-channel ports.
 * =====================================================================
 */

#define ATA2_DATA        0x170
#define ATA2_ERR         0x171
#define ATA2_FEATURES    0x171
#define ATA2_SECCNT      0x172
#define ATA2_LBA0        0x173
#define ATA2_LBA1        0x174    /* byte count low (ATAPI) */
#define ATA2_LBA2        0x175    /* byte count high (ATAPI) */
#define ATA2_DRIVE       0x176
#define ATA2_STATUS      0x177
#define ATA2_COMMAND     0x177
#define ATA2_ALT_STATUS  0x376

#define ATA_SR_ERR      0x01
#define ATA_SR_DRQ      0x08
#define ATA_SR_RDY      0x40
#define ATA_SR_BSY      0x80

/* ATA-level commands */
#define ATA_CMD_PACKET           0xA0
#define ATA_CMD_IDENTIFY_PACKET  0xA1

/* ATAPI packet (CDB) command bytes */
#define ATAPI_TEST_UNIT_READY  0x00
#define ATAPI_REQUEST_SENSE    0x03
#define ATAPI_INQUIRY          0x12
#define ATAPI_READ_CAPACITY    0x25
#define ATAPI_READ_TOC         0x43

#define ATAPI_PACKET_SIZE      12

/* Drive select: bit 6 = LBA mode, bit 4 = drive (0=master, 1=slave) */
#define ATA_DRV_MASTER  0x00
#define ATA_DRV_SLAVE   0x10

/* IRQ15 = slave PIC line 7.  After BIOS remap (slave base 0x70),
 * vector = 0x77. */
#define IRQ15_VECTOR  0x77

#define PIC1_CMD   0x20
#define PIC2_CMD   0xA0
#define PIC_EOI    0x20

#define BDA_SEG          0x0040u
#define IRQ15_COUNT_OFF  0x00E8u

/* =====================================================================
 * Port I/O — extras the helpers don't provide.
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

/* =====================================================================
 * IVT install — install_ivt_cs / restore_ivt
 * (per `[[watcom-isr-in-tiny-com]]`).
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
 * IRQ15 ISR — count + cascade EOI.  Body uses MK_FP-based __far
 * access only (DS=0 prologue per `[[watcom-isr-in-tiny-com]]`).
 * =====================================================================
 */

void __interrupt __far atapi_irq15_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ15_COUNT_OFF);

    /* Reading 0x177 (status reg) clears IRQ15 at the controller —
     * 0x376 (alt status) does not. */
    (void)in_byte(ATA2_STATUS);

    /* Cascade EOI: slave first, then master (see S17 auxtest comment). */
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

/* =====================================================================
 * ATA status polling — alt status to avoid clearing IRQ pending.
 * =====================================================================
 */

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

/* Wait until both BSY and DRQ are clear (command complete). */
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
    /* Tiny stall — 4 alt-status reads per ATA spec. */
    for (i = 0; i < 4; i++) (void)ata2_alt_status();
}

/* =====================================================================
 * ATAPI PACKET helper.  Issues 0xA0, writes the 12-byte CDB, then
 * (optionally) drains the response.  Returns:
 *    0 = success (no error bit set after wait_complete)
 *   -1 = pre-DRQ timeout or ERR set
 *   -2 = post-CDB wait timeout
 *
 * `resp_buf` may be NULL when the command has no data-in phase
 * (TEST UNIT READY etc); `resp_len` must match the CDB allocation
 * length for commands that DO return data.  All data reads are
 * word-aligned; if resp_len is odd we round up and the last byte is
 * left at 0 (no current ATAPI command in the test uses odd-length
 * response buffers).
 */
static int atapi_xfer(const unsigned char *cdb,
                      unsigned char *resp_buf, unsigned int resp_len)
{
    unsigned int i;
    unsigned char status;

    if (!wait_not_busy(0x40000UL)) return -1;
    drive_select_master();
    if (!wait_not_busy(0x40000UL)) return -1;

    /* Tell the controller the maximum byte count for the data-in
     * phase via LBA mid/high (this is the ATAPI byte count window). */
    out_byte(ATA2_FEATURES, 0x00);    /* PIO, no DMA, no overlap */
    out_byte(ATA2_SECCNT,   0x00);
    out_byte(ATA2_LBA0,     0x00);
    out_byte(ATA2_LBA1, (unsigned char)(resp_len & 0xFF));
    out_byte(ATA2_LBA2, (unsigned char)((resp_len >> 8) & 0xFF));

    /* Issue PACKET. */
    out_byte(ATA2_COMMAND, ATA_CMD_PACKET);

    /* Wait for DRQ to ship the 12-byte CDB. */
    if (!wait_drq(0x80000UL)) return -1;

    /* Write 12 bytes = 6 words to the data port.  Byte order: CDB
     * is byte-oriented but ATA PIO is word-wide, so pair adjacent
     * CDB bytes little-endian into each word. */
    for (i = 0; i < ATAPI_PACKET_SIZE; i += 2) {
        unsigned int w = (unsigned int)cdb[i]
                       | ((unsigned int)cdb[i + 1] << 8);
        out_word(ATA2_DATA, w);
    }

    /* If a data phase follows, drain it. */
    if (resp_buf && resp_len > 0) {
        if (!wait_drq(0x80000UL)) return -2;
        for (i = 0; i + 1 < resp_len; i += 2) {
            unsigned int w = in_word(ATA2_DATA);
            resp_buf[i]     = (unsigned char)(w & 0xFF);
            resp_buf[i + 1] = (unsigned char)((w >> 8) & 0xFF);
        }
        if (i < resp_len) {
            /* Odd tail: read a word, take the low byte. */
            unsigned int w = in_word(ATA2_DATA);
            resp_buf[i] = (unsigned char)(w & 0xFF);
        }
    }

    /* Wait for command completion (BSY and DRQ both clear). */
    if (!wait_complete(0x80000UL)) return -2;

    status = ata2_status();
    if (status & ATA_SR_ERR) return -1;
    return 0;
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[SWAP] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* IDENTIFY PACKET response buffer + INQUIRY/CAP/TOC small buffer. */
static unsigned int  id_buf[256];
static unsigned char resp_buf[64];

/* Trim trailing spaces on a NUL-terminated string. */
static void rtrim(char *s)
{
    int n = 0;
    while (s[n]) n++;
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == 0)) s[--n] = 0;
}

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
    rtrim(out);
}

/* =====================================================================
 * main
 * =====================================================================
 */


static unsigned char g_b[2112];
static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }

static void cdb_clear(unsigned char *c) { unsigned int i; for (i = 0; i < ATAPI_PACKET_SIZE; i++) c[i] = 0; }

/* TEST UNIT READY: the state as «key/asc», 00/00 = ready. */
static unsigned int tur_state(void)
{
    unsigned char c[ATAPI_PACKET_SIZE];
    int rc;
    cdb_clear(c);
    rc = atapi_xfer(c, 0, 0);
    if (rc == 0) return 0;
    cdb_clear(c); c[0] = 0x03; c[4] = 18;
    if (atapi_xfer(c, g_b, 18) != 0) return 0xEEEE;
    return ((unsigned int)(g_b[2] & 0x0F) << 8) | g_b[12];
}

static void show_disc(void)
{
    unsigned char c[ATAPI_PACKET_SIZE];
    unsigned long last;
    unsigned int i;
    cdb_clear(c); c[0] = 0x25;
    if (atapi_xfer(c, g_b, 8) != 0) { log_str(TAG); log_str("cap failed\n"); return; }
    last = ((unsigned long)g_b[0] << 24) | ((unsigned long)g_b[1] << 16) | ((unsigned long)g_b[2] << 8) | g_b[3];
    log_str(TAG); log_str("last_lba="); log_hex32(last); log_nl();
    cdb_clear(c); c[0] = 0x28; c[5] = 17; c[8] = 1;
    if (atapi_xfer(c, g_b, 2048) != 0) { log_str(TAG); log_str("read failed\n"); return; }
    log_str(TAG); log_str("lba17:");
    for (i = 0; i < 8; i++) { log_str(" "); log_hex8(g_b[i]); }
    log_nl();
}

/* Follows the drive for about 3 minutes and reports every state change: empty · unit attention ·
 * ready, and what the disc is when it becomes ready.  The disc changes come from the host side. */
int main(void)
{
    unsigned long saved, t0;
    unsigned int st, prev = 0xFFFF;

    log_str(TAG); log_str("begin\n");
    irq15_count_reset();
    saved = install_ivt_cs(IRQ15_VECTOR, (unsigned int)atapi_irq15_isr);
    drive_select_master();
    t0 = ticks();
    while (ticks() - t0 < 18UL * 180) {
        unsigned long w = ticks();
        st = tur_state();
        if (st != prev) {
            log_str(TAG); log_str("state="); log_hex16(st);
            log_str(" t="); log_dec((unsigned int)((ticks() - t0) / 18)); log_nl();
            if (st == 0) show_disc();
            prev = st;
        }
        while (ticks() - w < 9) ;
    }
    restore_ivt(IRQ15_VECTOR, saved);
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
