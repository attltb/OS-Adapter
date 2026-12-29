/*
 * tools/tests/device/dvdtest.c
 *
 * DVD-ROM drive and media: INQUIRY · GET CONFIGURATION · READ DVD STRUCTURE (each format and
 * layer) · READ(10) past the first layer and past 4 GiB of a sparse image (tools/tests/device/
 * dvdimg.py).  The PIO helpers are atapitst.c's.  Prints the bytes; the verdict is the line diff
 * against 86Box running the same image in its DVD drive.
 */

#include <i86.h>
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

#define TAG "[DVD] "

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

static void kv(const char *k, unsigned int v) { log_str(TAG); log_str(k); log_str("="); log_hex16(v); log_nl(); }

static void dump(const char *k, unsigned int n)
{
    unsigned int i, j;
    for (i = 0; i < n; i += 16) {
        log_str(TAG); log_str(k); log_str(" "); log_hex16(i); log_str(":");
        for (j = 0; j < 16 && i + j < n; j++) { log_str(" "); log_hex8(g_b[i + j]); }
        log_nl();
    }
}

static void cdb_clear(unsigned char *c) { unsigned int i; for (i = 0; i < ATAPI_PACKET_SIZE; i++) c[i] = 0; }

/* Result line: rc, then sense when the command failed. */
static void sense(const char *k)
{
    unsigned char c[ATAPI_PACKET_SIZE];
    int rc;
    cdb_clear(c); c[0] = 0x03; c[4] = 18;
    rc = atapi_xfer(c, g_b, 18);
    log_str(TAG); log_str(k); log_str(" sense="); log_hex8((unsigned char)(rc == 0 ? g_b[2] & 0x0F : 0xEE));
    log_str("/"); log_hex8(g_b[12]); log_nl();
}

static void cmd(const char *k, unsigned char *c, unsigned int n, unsigned int show)
{
    int rc;
    unsigned int i;
    for (i = 0; i < sizeof g_b; i++) g_b[i] = 0xEE;
    rc = atapi_xfer(c, g_b, n);
    log_str(TAG); log_str(k); log_str(" rc="); log_hex8((unsigned char)rc); log_nl();
    if (rc == 0) dump(k, show);
    else sense(k);
}

static void structure(const char *k, unsigned char layer, unsigned char format, unsigned int alloc, unsigned int show)
{
    unsigned char c[ATAPI_PACKET_SIZE];
    cdb_clear(c); c[0] = 0xAD; c[6] = layer; c[7] = format;
    c[8] = (unsigned char)(alloc >> 8); c[9] = (unsigned char)alloc;
    cmd(k, c, alloc, show);
}

static void read10(const char *k, unsigned long lba)
{
    unsigned char c[ATAPI_PACKET_SIZE];
    cdb_clear(c); c[0] = 0x28;
    c[2] = (unsigned char)(lba >> 24); c[3] = (unsigned char)(lba >> 16);
    c[4] = (unsigned char)(lba >> 8);  c[5] = (unsigned char)lba;
    c[8] = 1;
    cmd(k, c, 2048, 8);
}

int main(void)
{
    unsigned char c[ATAPI_PACKET_SIZE];
    unsigned long saved;
    unsigned long last;

    log_str(TAG); log_str("begin\n");
    irq15_count_reset();
    saved = install_ivt_cs(IRQ15_VECTOR, (unsigned int)atapi_irq15_isr);
    if (!wait_not_busy(0x40000UL)) { log_str(TAG); log_str("busy\n"); goto done; }
    drive_select_master();

    /* A fresh disc owes one UNIT ATTENTION: take it first. */
    cdb_clear(c); cmd("tur1", c, 0, 0);
    cdb_clear(c); cmd("tur2", c, 0, 0);

    cdb_clear(c); c[0] = 0x12; c[4] = 36; cmd("inq", c, 36, 36);
    cdb_clear(c); c[0] = 0x25; cmd("cap", c, 8, 8);
    last = ((unsigned long)g_b[0] << 24) | ((unsigned long)g_b[1] << 16) | ((unsigned long)g_b[2] << 8) | g_b[3];

    /* Every feature, then one, then one that does not exist. */
    cdb_clear(c); c[0] = 0x46; c[8] = 96; cmd("cfg_all", c, 96, 96);
    cdb_clear(c); c[0] = 0x46; c[1] = 2; c[3] = 0x1F; c[8] = 32; cmd("cfg_1f", c, 32, 16);
    cdb_clear(c); c[0] = 0x46; c[1] = 2; c[3] = 0x40; c[8] = 32; cmd("cfg_40", c, 32, 16);

    structure("st0_l0", 0, 0x00, 24, 24);
    structure("st0_l1", 1, 0x00, 24, 24);
    structure("st0_l2", 2, 0x00, 24, 24);
    structure("st1", 0, 0x01, 8, 8);
    structure("st4", 0, 0x04, 8, 8);
    structure("stff", 0, 0xFF, 20, 20);
    structure("st2", 0, 0x02, 8, 8);

    cdb_clear(c); c[0] = 0x51; c[8] = 34; cmd("disc", c, 34, 34);

    read10("rd_16", 16UL);
    read10("rd_17", 17UL);
    read10("rd_l1", 0x210568UL);
    read10("rd_4g", 0x200040UL);
    read10("rd_last", last);
    read10("rd_past", last + 1);

done:
    restore_ivt(IRQ15_VECTOR, saved);
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
