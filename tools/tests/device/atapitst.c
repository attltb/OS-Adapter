/*
 * tools/tests/atapitst.c
 *
 * OS Adapter Layer 2 scenario S19 — ATAPI PACKET command set on the
 * secondary IDE channel.  Probes IDENTIFY PACKET DEVICE + four MMC
 * commands (TEST UNIT READY, INQUIRY, READ CAPACITY, READ TOC) via
 * the standard ATA/ATAPI PIO protocol.  No READ(10) data-sector
 * verification — scope-out per the S19 design conversation; that
 * would add multi-block DRQ + 2 KB PIO drain + IRQ15 fragmentation
 * paths on top of the protocol scaffolding here.
 *
 * Filename `atapitst` is 8 chars — FAT 8.3 fit.
 *
 * What's verified:
 *   Phase A — ATA IDENTIFY PACKET DEVICE (cmd 0xA1).  Confirms a
 *             responder is present on secondary master and that the
 *             signature word indicates "ATAPI device".
 *   Phase B — ATAPI TEST UNIT READY (cmd 0x00).  Pass when media
 *             present, FAIL with ERR set otherwise.
 *   Phase C — ATAPI INQUIRY (cmd 0x12).  Verify byte 0 = 0x05
 *             (Peripheral Device Type = CD-ROM).  Log vendor/product
 *             strings for cross-axis visibility.
 *   Phase D — ATAPI READ CAPACITY (cmd 0x25).  Verify block size
 *             field == 2048 (the CD-ROM sector size).
 *   Phase E — ATAPI READ TOC (cmd 0x43, format 0).  Read 12-byte
 *             reply, verify first-track / last-track field sanity.
 *
 * IRQ15 path being exercised:
 *   guest IDENTIFY PACKET / PACKET completion
 *     → ata.c raises IRQ at slave PIC line 7 (per ATA secondary)
 *     → PIC2 IR7 → cascade to PIC1 IR2 → CPU INT 0x77
 *     → our ISR reads 0x177 (clears IRQ at controller), EOI slave
 *       (0xA0 ← 0x20), EOI master (0x20 ← 0x20)
 *
 * BDA scratch (disjoint from S10/S12/S14/S16/S17):
 *   0x40:0xE8  irq15_count    (2 bytes)
 *
 * Test fixture binds a USB-CD (FD14LIVE.iso) which our hypervisor's
 * auto-mount routes to the secondary master slot.  Bochs and native
 * QEMU receive the same ISO via their respective USB MSC paths —
 * SeaBIOS's ATAPI-CDROM El Torito flow doesn't run here (we boot
 * from the HDD instead), but the ATAPI device is still attached and
 * answers PACKET commands.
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

#define TAG "[ATAPITST] "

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

int main(void)
{
    unsigned long saved_isr;
    unsigned char cdb[ATAPI_PACKET_SIZE];
    unsigned int  i;
    int           rc;
    unsigned int  irq_before, irq_after;
    char          tmp[42];

    log_str(TAG); log_str("begin\n");

    irq15_count_reset();
    saved_isr = install_ivt_cs(IRQ15_VECTOR, (unsigned int)atapi_irq15_isr);

    /* ===== Phase A — IDENTIFY PACKET DEVICE ===== */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("init_busy"); log_str(" FAIL\n"); goto cleanup;
    }
    drive_select_master();
    if (!wait_not_busy(0x40000UL)) {
        log_tag("select_busy"); log_str(" FAIL\n"); goto cleanup;
    }

    irq_before = irq15_count_read();
    out_byte(ATA2_COMMAND, ATA_CMD_IDENTIFY_PACKET);

    if (!wait_drq(0x80000UL)) {
        unsigned char st = ata2_status(), er = in_byte(ATA2_ERR);
        log_tag("identify_pkt_drq_timeout"); log_str("status=");
        log_hex8(st); log_str(" err="); log_hex8(er); log_str(" FAIL\n");
        goto cleanup;
    }

    for (i = 0; i < 256; i++) id_buf[i] = in_word(ATA2_DATA);
    irq_after = irq15_count_read();

    /* Word 0: bit 15:14 = 10 (ATAPI), bits 12:8 = device type
     * (0x05 = CD-ROM), bits 7:5 = packet command set version, etc.
     * "ATAPI device" signature: high byte = 0x80 + (devtype << 0).
     * Practical test: just check bit 15 set (ATAPI) and bit 14 clear
     * (per ATAPI spec, top two bits identify the response shape:
     * 10b = ATAPI removable, 11b = ATAPI fixed). */
    log_tag("identify_pkt_word0"); log_hex16(id_buf[0]);
    log_str(" irq15_delta="); log_dec(irq_after - irq_before);
    log_str(" "); log_pass((id_buf[0] & 0xC000) == 0x8000);
    log_nl();

    id_extract_ascii(id_buf, 27, 20, tmp);
    log_tag("identify_pkt_model"); log_str("\""); log_str(tmp); log_str("\"\n");

    /* ===== Phase A1 — Drain UNIT_ATTENTION via REQUEST SENSE =====
     *
     * Spec-correct ATAPI behavior: after attach (or media change) the
     * drive latches UNIT_ATTENTION + MEDIUM_CHANGED.  The first non-
     * exempt command returns CHECK CONDITION + ERR until REQUEST SENSE
     * drains the latched sense.  INQUIRY and REQUEST SENSE themselves
     * are exempt.
     *
     * Whether UA is still pending at our test's entry point depends on
     * what the BIOS / DOS boot path probed beforehand: native QEMU's
     * SeaBIOS+UDVD2 chain happens to clear it; ours+Bochs don't.  To
     * make the test 3-way symmetric we issue REQUEST SENSE explicitly
     * here — it's a no-op when UA isn't set, and the right preamble
     * when it is. */
    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_REQUEST_SENSE;
    cdb[4] = 18;    /* allocation length */
    for (i = 0; i < 18; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 18);
    log_tag("request_sense_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" sense_key=");
    log_hex8(resp_buf[2] & 0x0F);  /* low 4 bits */
    log_str(" asc="); log_hex8(resp_buf[12]);
    log_nl();

    /* ===== Phase B — TEST UNIT READY ===== */

    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_TEST_UNIT_READY;

    irq_before = irq15_count_read();
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    irq_after = irq15_count_read();

    log_tag("test_unit_ready"); log_str("rc=");
    log_dec((unsigned int)(rc + 100));  /* offset to avoid signed log */
    log_str(" irq15_delta="); log_dec(irq_after - irq_before);
    log_str(" "); log_pass(rc == 0); log_nl();

    /* ===== Phase C — INQUIRY ===== */

    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_INQUIRY;
    cdb[4] = 36;     /* allocation length */

    for (i = 0; i < 36; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 36);

    log_tag("inquiry_rc"); log_dec((unsigned int)(rc + 100)); log_nl();
    log_tag("inquiry_devtype"); log_hex8(resp_buf[0]);
    log_str(" "); log_pass((resp_buf[0] & 0x1F) == 0x05);  /* CD-ROM */
    log_nl();

    /* Vendor at bytes 8-15, product at 16-31, revision at 32-35.
     * Build a NUL-terminated string for logging. */
    for (i = 0; i < 8;  i++) tmp[i]      = (char)resp_buf[8 + i];
    tmp[8] = 0;
    rtrim(tmp);
    log_tag("inquiry_vendor"); log_str("\""); log_str(tmp); log_str("\"\n");

    for (i = 0; i < 16; i++) tmp[i]      = (char)resp_buf[16 + i];
    tmp[16] = 0;
    rtrim(tmp);
    log_tag("inquiry_product"); log_str("\""); log_str(tmp); log_str("\"\n");

    /* ===== Phase D — READ CAPACITY ===== */

    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_READ_CAPACITY;

    for (i = 0; i < 8; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 8);

    /* Response (big-endian): bytes 0-3 = last LBA, 4-7 = block size. */
    {
        unsigned long last_lba =
            ((unsigned long)resp_buf[0] << 24) |
            ((unsigned long)resp_buf[1] << 16) |
            ((unsigned long)resp_buf[2] <<  8) |
            (unsigned long)resp_buf[3];
        unsigned long blk_size =
            ((unsigned long)resp_buf[4] << 24) |
            ((unsigned long)resp_buf[5] << 16) |
            ((unsigned long)resp_buf[6] <<  8) |
            (unsigned long)resp_buf[7];
        log_tag("read_capacity_rc"); log_dec((unsigned int)(rc + 100)); log_nl();
        log_tag("read_capacity_last_lba"); log_hex32(last_lba); log_nl();
        log_tag("read_capacity_blk_size"); log_hex32(blk_size);
        log_str(" "); log_pass(blk_size == 2048UL); log_nl();
    }

    /* ===== Phase E — READ TOC ===== */

    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = ATAPI_READ_TOC;
    /* format=0 in CDB[2][3:0]; MSF=0 in CDB[1][1]; start_track=0 in CDB[6]. */
    cdb[7] = 0x00;
    cdb[8] = 0x0C;   /* allocation length = 12 */

    for (i = 0; i < 12; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 12);

    {
        unsigned int toc_len = ((unsigned int)resp_buf[0] << 8)
                             | resp_buf[1];
        unsigned char first_tr = resp_buf[2];
        unsigned char last_tr  = resp_buf[3];
        log_tag("read_toc_rc"); log_dec((unsigned int)(rc + 100)); log_nl();
        log_tag("read_toc_header"); log_str("toc_len=");
        log_hex16(toc_len);
        log_str(" first_tr="); log_hex8(first_tr);
        log_str(" last_tr="); log_hex8(last_tr);
        log_str(" "); log_pass(first_tr >= 1 && last_tr >= first_tr);
        log_nl();
    }

    /* ===== Phase F — 거절되는 두 종류의 opcode =====
     *
     * ★게스트에게 가는 답은 둘 다 같아야 한다 — CHECK CONDITION + 센스
     * ILLEGAL REQUEST(5) / ASC ILLEGAL OPCODE(0x20).  갈리는 것은 호스트 로그
     * 뿐이고, 그게 이 두 케이스를 넣는 이유다:
     *   0x2F VERIFY(10) — SCSI 버스에서만 받는 opcode.  ATAPI 에서 거절하는 것이
     *                     계약이고 정본(86Box)도 같은 답을 낸다.  Win95 설치가
     *                     실제로 이걸 던진다(2026-08-16 실측).
     *   0x9F            — 아무도 정의한 적 없는 opcode.  «정말 모른다» 쪽.
     * 둘을 같은 문장으로 찍으면 읽는 사람이 없는 결함을 쫓는다. */
    {
        static const unsigned char rejects[2] = { 0x2F, 0x9F };
        unsigned int k;
        for (k = 0; k < 2; k++) {
            for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
            cdb[0] = rejects[k];
            rc = atapi_xfer(cdb, (unsigned char *)0, 0);

            /* 거절은 rc != 0 (CHECK CONDITION) 이어야 하고, 그 뒤 REQUEST SENSE
             * 가 5/0x20 을 돌려줘야 한다. */
            log_tag("reject_rc"); log_str("op="); log_hex8(rejects[k]);
            log_str(" rc="); log_dec((unsigned int)(rc + 100));
            log_str(" "); log_pass(rc != 0); log_nl();

            for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
            cdb[0] = ATAPI_REQUEST_SENSE;
            cdb[4] = 18;
            for (i = 0; i < 18; i++) resp_buf[i] = 0;
            (void)atapi_xfer(cdb, resp_buf, 18);
            log_tag("reject_sense"); log_str("op="); log_hex8(rejects[k]);
            log_str(" key="); log_hex8(resp_buf[2] & 0x0F);
            log_str(" asc="); log_hex8(resp_buf[12]);
            log_str(" ");
            log_pass((resp_buf[2] & 0x0F) == 0x05 && resp_buf[12] == 0x20);
            log_nl();
        }
    }

    log_tag("total_irq15"); log_dec(irq15_count_read()); log_nl();

cleanup:
    restore_ivt(IRQ15_VECTOR, saved_isr);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
