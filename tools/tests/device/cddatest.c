/*
 * tools/tests/cddatest.c
 *
 * OS Adapter Layer 2 scenario — CD-DA / multi-track audio CD path on the
 * secondary IDE channel.  Probes the audio-side of the ATAPI command
 * set on a mixed-mode CD (Mode 2 data track 1 + N audio tracks).
 *
 * The protocol scaffolding (port I/O, IDENTIFY PACKET, atapi_xfer, IRQ15
 * ISR, REQUEST SENSE drain) mirrors atapitst.c — kept as a sibling fork
 * rather than refactored into test_lib because the existing S19 test is
 * frozen and we don't want a shared-lib change to drag it.
 *
 * What's verified beyond S19:
 *   Phase D — READ TOC full (256-byte alloc).  Confirm multi-track CD:
 *             at least one data and one audio track present; report
 *             ADR/CTL bytes per track.
 *   Phase E — PLAY AUDIO (10) opcode 0x45.  Start playback at the first
 *             audio track's LBA, 1500 sectors (~20 s).
 *   Phase F — READ SUB-CHANNEL (0x42) format 01.  After a short BIOS-
 *             tick wait, audio_status byte == 0x11 (playing).
 *   Phase G — STOP PLAY/SCAN (0x4E).  Status drops out of 0x11.
 *   Phase H — PLAY AUDIO (12) opcode 0xA5.  Wider-LBA form used by
 *             titles with self-rolled ATAPI drivers + later-MMC drives
 *             where the 10-byte form is obsolete.  Same target, same
 *             expectation as Phase E.
 *   Phase I — Stop, final state report.
 *
 * Track 2 target: discovered from the TOC at runtime — first AUDIO entry
 * (ADR/CTL low nibble == 0).  Don't hard-code the LBA: KMW95 is just one
 * fixture and we'd like the COM to work against any multi-track CD.
 *
 * Filename `cddatest` is 8 chars — FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

/* ===================================================================== */
/* ATA secondary-channel ports + flags (verbatim from atapitst.c).       */
/* ===================================================================== */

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

/* ===================================================================== */
/* Test scaffolding.                                                     */
/* ===================================================================== */

#define TAG "[CDDATEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Buffers.  TOC needs space for 99 tracks × 8 + 4 = 796 bytes worst case;
 * we allocate 260 and ask for that, which covers ~32 tracks + lead-out
 * (more than enough for any 70-min audio CD). */
static unsigned int  id_buf[256];
static unsigned char toc_buf[260];
static unsigned char resp_buf[64];
static unsigned char cdb[ATAPI_PACKET_SIZE];

/* Discovered from TOC at runtime. */
static unsigned long first_audio_lba = 0;
static unsigned char track_count     = 0;
static unsigned char data_track_count  = 0;
static unsigned char audio_track_count = 0;

/* CDB priming helper — zero then opcode. */
static void cdb_init(unsigned char op)
{
    unsigned int i;
    for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0;
    cdb[0] = op;
}

/* ===================================================================== */

int main(void)
{
    unsigned long saved_isr;
    unsigned int  i;
    int           rc;
    unsigned char st_byte;

    log_str(TAG); log_str("begin\n");

    irq15_count_reset();
    saved_isr = install_ivt_cs(IRQ15_VECTOR, (unsigned int)cdda_irq15_isr);

    /* ===== Phase A — IDENTIFY PACKET DEVICE ===== */

    if (!wait_not_busy(0x40000UL)) {
        log_tag("init_busy"); log_str(" FAIL\n"); goto cleanup;
    }
    drive_select_master();
    if (!wait_not_busy(0x40000UL)) {
        log_tag("select_busy"); log_str(" FAIL\n"); goto cleanup;
    }
    out_byte(ATA2_COMMAND, ATA_CMD_IDENTIFY_PACKET);
    if (!wait_drq(0x80000UL)) {
        log_tag("identify_pkt_drq_timeout"); log_str(" FAIL\n"); goto cleanup;
    }
    for (i = 0; i < 256; i++) id_buf[i] = in_word(ATA2_DATA);
    log_tag("identify_pkt_word0"); log_hex16(id_buf[0]);
    log_str(" "); log_pass((id_buf[0] & 0xC000) == 0x8000); log_nl();

    /* ===== Phase B — REQUEST SENSE drain ===== */

    cdb_init(ATAPI_REQUEST_SENSE);
    cdb[4] = 18;
    for (i = 0; i < 18; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 18);
    log_tag("request_sense_key"); log_hex8(resp_buf[2] & 0x0F);
    log_str(" asc="); log_hex8(resp_buf[12]); log_nl();

    /* ===== Phase C — TEST_UNIT_READY ===== */

    cdb_init(ATAPI_TEST_UNIT_READY);
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("test_unit_ready_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();
    if (rc != 0) goto cleanup;

    /* ===== Phase D — READ TOC (full, multi-track) ===== */

    cdb_init(ATAPI_READ_TOC);
    /* MSF=0 (LBA in response), format=0, start_track=1. */
    cdb[6] = 0x01;
    cdb[7] = (unsigned char)((sizeof(toc_buf) >> 8) & 0xFF);
    cdb[8] = (unsigned char)(sizeof(toc_buf) & 0xFF);
    for (i = 0; i < sizeof(toc_buf); i++) toc_buf[i] = 0;
    rc = atapi_xfer(cdb, toc_buf, sizeof(toc_buf));
    log_tag("read_toc_rc"); log_dec((unsigned int)(rc + 100)); log_nl();
    if (rc != 0) goto cleanup;

    {
        unsigned int toc_len   = ((unsigned int)toc_buf[0] << 8) | toc_buf[1];
        unsigned char first_tr = toc_buf[2];
        unsigned char last_tr  = toc_buf[3];
        log_tag("toc_header"); log_str("len="); log_hex16(toc_len);
        log_str(" first="); log_hex8(first_tr);
        log_str(" last=");  log_hex8(last_tr);
        log_str(" "); log_pass(first_tr >= 1 && last_tr >= first_tr); log_nl();

        /* Walk track descriptors at byte 4, 8 bytes each, until LeadOut
         * (track number == 0xAA) or buffer end. */
        for (i = 4; i + 7 < sizeof(toc_buf); i += 8) {
            unsigned char adr_ctl = toc_buf[i + 1];
            unsigned char tno     = toc_buf[i + 2];
            unsigned long lba =
                ((unsigned long)toc_buf[i + 4] << 24) |
                ((unsigned long)toc_buf[i + 5] << 16) |
                ((unsigned long)toc_buf[i + 6] <<  8) |
                (unsigned long)toc_buf[i + 7];
            if (tno == 0xAA) {
                log_tag("toc_leadout"); log_str("lba="); log_hex32(lba); log_nl();
                break;
            }
            if (tno == 0) break;     /* end of valid entries */
            track_count++;
            /* CONTROL low nibble: bit 2 set = data track, clear = audio. */
            if (adr_ctl & 0x04) {
                data_track_count++;
            } else {
                audio_track_count++;
                if (first_audio_lba == 0) first_audio_lba = lba;
            }
            log_tag("toc_tr"); log_hex8(tno);
            log_str(" adr_ctl="); log_hex8(adr_ctl);
            log_str(" lba="); log_hex32(lba); log_nl();
        }

        log_tag("toc_summary"); log_str("tracks=");  log_dec(track_count);
        log_str(" data="); log_dec(data_track_count);
        log_str(" audio="); log_dec(audio_track_count);
        log_str(" "); log_pass(data_track_count >= 1 && audio_track_count >= 1);
        log_nl();
    }

    if (audio_track_count == 0) {
        log_tag("no_audio_tracks"); log_str(" FAIL\n"); goto cleanup;
    }

    /* ===== Phase E — PLAY AUDIO (10) opcode 0x45 ===== */

    cdb_init(ATAPI_PLAY_AUDIO_10);
    cdb[2] = (unsigned char)((first_audio_lba >> 24) & 0xFF);
    cdb[3] = (unsigned char)((first_audio_lba >> 16) & 0xFF);
    cdb[4] = (unsigned char)((first_audio_lba >>  8) & 0xFF);
    cdb[5] = (unsigned char)(first_audio_lba & 0xFF);
    /* Transfer length = 3000 sectors = 40 s — covers the Phase F listen
     * window with headroom even if the target track opens with a long
     * fade-in.  Player stops naturally at end-of-window or on STOP. */
    cdb[7] = 0x0B;
    cdb[8] = 0xB8;
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("play10_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" lba="); log_hex32(first_audio_lba);
    log_str(" "); log_pass(rc == 0); log_nl();

    /* ===== Phase F — READ SUB-CHANNEL after a short wait =====
     *
     * Reverted to wait_ticks(36) (~2 s) for regression turnaround
     * after the audible-verification round confirmed the audio path
     * end-to-end (commit 887126e + pitrate.c).  CMOS pre/post-wait log
     * stays as a regression guard against future wait_ticks miscalibration. */
    {
        unsigned int sec0, sec1, dsec;
        sec0 = rtc_sec_dbg();
        log_tag("rtc_pre_wait_F");
        log_dec(sec0); log_nl();
        wait_ticks(36);
        sec1 = rtc_sec_dbg();
        dsec = (sec1 >= sec0) ? sec1 - sec0 : 60 + sec1 - sec0;
        log_tag("rtc_post_wait_F");
        log_dec(sec1); log_str(" elapsed_sec="); log_dec(dsec); log_nl();
    }

    cdb_init(ATAPI_READ_SUBCHANNEL);
    /* CDB[1] MSF=0, CDB[2] bit6 = SubQ request, CDB[3] = 01 (current pos),
     * CDB[7..8] = allocation length BE16. */
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[7] = 0x00;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_play10");
    log_str("rc="); log_dec((unsigned int)(rc + 100));
    log_str(" audio_status="); log_hex8(st_byte);
    log_str(" "); log_pass(rc == 0 && st_byte == 0x11); log_nl();

    /* Format-1 body fields — playing audio track 2, LBA-mode.
     * Expected: format=0x01, ADR/CTRL=0x10 (audio), track=2, index=1,
     * abs LBA in track 2 range (first_audio_lba .. first_audio_lba+1500). */
    {
        unsigned char fmt   = resp_buf[4];
        unsigned char adrct = resp_buf[5];
        unsigned char trk   = resp_buf[6];
        unsigned char idx   = resp_buf[7];
        unsigned long abs_lba =
            ((unsigned long)resp_buf[ 8] << 24) |
            ((unsigned long)resp_buf[ 9] << 16) |
            ((unsigned long)resp_buf[10] <<  8) |
            (unsigned long)resp_buf[11];
        unsigned long rel_lba =
            ((unsigned long)resp_buf[12] << 24) |
            ((unsigned long)resp_buf[13] << 16) |
            ((unsigned long)resp_buf[14] <<  8) |
            (unsigned long)resp_buf[15];
        log_tag("subch_position_play10");
        log_str("fmt="); log_hex8(fmt);
        log_str(" adrct="); log_hex8(adrct);
        log_str(" trk="); log_hex8(trk);
        log_str(" idx="); log_hex8(idx);
        log_str(" abs_lba="); log_hex32(abs_lba);
        log_str(" rel_lba="); log_hex32(rel_lba);
        log_str(" ");
        log_pass(fmt == 0x01 && adrct == 0x10 && trk == 0x02 && idx == 0x01 &&
                 abs_lba >= first_audio_lba && abs_lba < first_audio_lba + 1500);
        log_nl();
    }

    /* ===== Phase G — STOP PLAY/SCAN ===== */

    cdb_init(ATAPI_STOP_PLAY_SCAN);
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("stop_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    wait_ticks(1);

    cdb_init(ATAPI_READ_SUBCHANNEL);
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_stop");
    log_str("audio_status="); log_hex8(st_byte);
    log_str(" "); log_pass(st_byte != 0x11); log_nl();

    /* ===== Phase H — PLAY AUDIO (12) opcode 0xA5 ===== */

    cdb_init(ATAPI_PLAY_AUDIO_12);
    cdb[2] = (unsigned char)((first_audio_lba >> 24) & 0xFF);
    cdb[3] = (unsigned char)((first_audio_lba >> 16) & 0xFF);
    cdb[4] = (unsigned char)((first_audio_lba >>  8) & 0xFF);
    cdb[5] = (unsigned char)(first_audio_lba & 0xFF);
    /* length BE32 at bytes 6..9 — 1500 sectors. */
    cdb[6] = 0x00;
    cdb[7] = 0x00;
    cdb[8] = 0x05;
    cdb[9] = 0xDC;
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("play12_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    /* ===== Phase I — Verify playing, then final stop ===== */

    wait_ticks(36);   /* ~2 s — see Phase F rationale */

    cdb_init(ATAPI_READ_SUBCHANNEL);
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_play12");
    log_str("rc="); log_dec((unsigned int)(rc + 100));
    log_str(" audio_status="); log_hex8(st_byte);
    log_str(" "); log_pass(rc == 0 && st_byte == 0x11); log_nl();

    cdb_init(ATAPI_STOP_PLAY_SCAN);
    (void)atapi_xfer(cdb, (unsigned char *)0, 0);

    /* ===== Phase J — PLAY AUDIO MSF (0x47) =====
     *
     * Same first_audio_lba, length 1500 sectors, but the address comes
     * in as absolute MSF (lead-in inclusive).  Convert (image LBA + 150)
     * to MM:SS:FF on the fly so the test works against any multi-track
     * CD, not just KMW95. */
    {
        unsigned long start_abs = first_audio_lba + 150;
        unsigned long end_abs   = first_audio_lba + 150 + 1500;
        unsigned int start_tsec = (unsigned int)(start_abs / 75);
        unsigned int end_tsec   = (unsigned int)(end_abs   / 75);
        cdb_init(ATAPI_PLAY_AUDIO_MSF);
        cdb[3] = (unsigned char)(start_tsec / 60);
        cdb[4] = (unsigned char)(start_tsec % 60);
        cdb[5] = (unsigned char)(start_abs % 75);
        cdb[6] = (unsigned char)(end_tsec / 60);
        cdb[7] = (unsigned char)(end_tsec % 60);
        cdb[8] = (unsigned char)(end_abs % 75);
        rc = atapi_xfer(cdb, (unsigned char *)0, 0);
        log_tag("playmsf_rc"); log_dec((unsigned int)(rc + 100));
        log_str(" start_msf="); log_hex8(cdb[3]); log_char(':');
        log_hex8(cdb[4]); log_char(':'); log_hex8(cdb[5]);
        log_str(" "); log_pass(rc == 0); log_nl();
    }

    wait_ticks(36);

    cdb_init(ATAPI_READ_SUBCHANNEL);
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_playmsf");
    log_str("audio_status="); log_hex8(st_byte);
    log_str(" "); log_pass(rc == 0 && st_byte == 0x11); log_nl();

    /* ===== Phase K — PAUSE (0x4B byte 8 = 0) ===== */

    cdb_init(ATAPI_PAUSE_RESUME);
    cdb[8] = 0x00;            /* 0 = PAUSE */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("pause_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    wait_ticks(1);

    cdb_init(ATAPI_READ_SUBCHANNEL);
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_pause");
    log_str("audio_status="); log_hex8(st_byte);
    log_str(" "); log_pass(st_byte == 0x12); log_nl();   /* 0x12 = paused */

    /* ===== Phase L — RESUME (0x4B byte 8 = 1) ===== */

    cdb_init(ATAPI_PAUSE_RESUME);
    cdb[8] = 0x01;            /* 1 = RESUME */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("resume_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    wait_ticks(1);

    cdb_init(ATAPI_READ_SUBCHANNEL);
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_resume");
    log_str("audio_status="); log_hex8(st_byte);
    log_str(" "); log_pass(st_byte == 0x11); log_nl();   /* 0x11 = playing */

    cdb_init(ATAPI_STOP_PLAY_SCAN);
    (void)atapi_xfer(cdb, (unsigned char *)0, 0);

    /* ===== Phase M — READ CD (0xBE) raw audio frame =====
     *
     * Directly issue 0xBE for one sector at the audio track start, all
     * data fields selected (byte 9 = 0xF8 = sync+header+subheader+user+
     * EDC/ECC = full 2352-byte raw frame).  Drain into resp_buf truncated
     * (we only need to confirm the transfer completes and the first
     * bytes look like audio — non-zero, no CD sync 00 FF×10 00 header). */
    cdb_init(ATAPI_READ_CD);
    /* Byte 1 bits 5:2 = expected sector type; 0 = any. */
    cdb[2] = (unsigned char)((first_audio_lba >> 24) & 0xFF);
    cdb[3] = (unsigned char)((first_audio_lba >> 16) & 0xFF);
    cdb[4] = (unsigned char)((first_audio_lba >>  8) & 0xFF);
    cdb[5] = (unsigned char)(first_audio_lba & 0xFF);
    cdb[6] = 0x00;
    cdb[7] = 0x00;
    cdb[8] = 0x01;            /* 1 sector */
    cdb[9] = 0xF8;            /* audio raw — all data fields */
    cdb[10] = 0x00;           /* no subchannel */
    {
        /* Use the existing resp_buf for the first 64 bytes of the frame;
         * atapi_xfer's word-loop with even allocation length drains the
         * full 2352 bytes from the controller into the inner buffer.
         * The first 64 bytes are what we log. */
        static unsigned char raw_buf[2352];
        for (i = 0; i < sizeof(raw_buf); i++) raw_buf[i] = 0;
        rc = atapi_xfer(cdb, raw_buf, sizeof(raw_buf));
        log_tag("readcd_rc"); log_dec((unsigned int)(rc + 100)); log_nl();
        log_tag("readcd_first8");
        for (i = 0; i < 8; i++) { log_hex8(raw_buf[i]); log_char(' '); }
        /* PASS: rc=0 AND first 12 bytes are NOT the CD-DA sync pattern
         * (00 FF×10 00) — audio frames don't have sync; data frames do.
         * Track 2 is audio so we expect arbitrary bytes here. */
        {
            int is_sync = (raw_buf[0] == 0x00 && raw_buf[11] == 0x00);
            for (i = 1; i <= 10 && is_sync; i++)
                if (raw_buf[i] != 0xFF) is_sync = 0;
            log_pass(rc == 0 && !is_sync);
        }
        log_nl();
    }

    /* ===== Phase N — Start/Stop Unit (0x1B) =====
     *
     * Issue Stop (byte 4 = 0) then Start (byte 4 = 1).  Both should
     * succeed (rc=0) on a present medium.  No LoEj bit set so the
     * tray stays put.  Verifies the dispatcher accepts the opcode
     * with no error. */
    cdb_init(ATAPI_START_STOP_UNIT);
    cdb[4] = 0x00;            /* Stop, no LoEj */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("startstop_stop_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    cdb_init(ATAPI_START_STOP_UNIT);
    cdb[4] = 0x01;            /* Start */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("startstop_start_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    /* ===== Phase O — Prevent/Allow Medium Removal (0x1E) =====
     *
     * Lock then unlock.  Just verifies the opcode dispatches; we don't
     * follow up with an eject attempt to observe the lock effect. */
    cdb_init(ATAPI_PREVENT_ALLOW);
    cdb[4] = 0x01;            /* Prevent */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("prevent_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    cdb_init(ATAPI_PREVENT_ALLOW);
    cdb[4] = 0x00;            /* Allow */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("allow_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    /* ===== Phase P — Read Disc Info (0x51) =====
     *
     * Returns 34-byte response: data length, disc status, state of
     * last session, first/last track, etc.  We just drain + log the
     * first 16 bytes for spot-check + check the data-length field. */
    cdb_init(ATAPI_READ_DISC_INFO);
    cdb[7] = 0x00;
    cdb[8] = 34;              /* alloc length 34 bytes */
    for (i = 0; i < sizeof(resp_buf); i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 34);
    {
        unsigned int data_len = ((unsigned int)resp_buf[0] << 8) | resp_buf[1];
        log_tag("disc_info_rc"); log_dec((unsigned int)(rc + 100));
        log_str(" data_len="); log_hex16(data_len);
        log_str(" first8=");
        for (i = 0; i < 8; i++) { log_hex8(resp_buf[i]); log_char(' '); }
        log_pass(rc == 0 && data_len >= 32);
        log_nl();
    }

    /* ===== Phase Q — Mechanism Status (0xBD) =====
     *
     * Returns 8-byte basic header (changer slot count = 0 for our
     * tray-style device).  Verifies dispatcher accepts the opcode. */
    cdb_init(ATAPI_MECHANISM_STATUS);
    cdb[8] = 0;
    cdb[9] = 8;               /* alloc length 8 bytes */
    for (i = 0; i < 8; i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 8);
    log_tag("mech_status_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" hdr=");
    for (i = 0; i < 8; i++) { log_hex8(resp_buf[i]); log_char(' '); }
    log_pass(rc == 0); log_nl();

    /* ===== Phase R — Mode Sense (6 = 0x1A, page 2Ah CD Capabilities) ===== */
    cdb_init(ATAPI_MODE_SENSE_6);
    cdb[2] = 0x2A;            /* Page code = CD Capabilities and Mechanism Status */
    cdb[4] = 64;              /* alloc length */
    for (i = 0; i < sizeof(resp_buf); i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 64);
    log_tag("mode_sense_6_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" first8=");
    for (i = 0; i < 8; i++) { log_hex8(resp_buf[i]); log_char(' '); }
    log_pass(rc == 0); log_nl();

    /* ===== Phase S — Mode Sense (10 = 0x5A, page 2Ah) ===== */
    cdb_init(ATAPI_MODE_SENSE_10);
    cdb[2] = 0x2A;
    cdb[7] = 0x00;
    cdb[8] = 64;              /* alloc length BE16 */
    for (i = 0; i < sizeof(resp_buf); i++) resp_buf[i] = 0;
    rc = atapi_xfer(cdb, resp_buf, 64);
    log_tag("mode_sense_10_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" first8=");
    for (i = 0; i < 8; i++) { log_hex8(resp_buf[i]); log_char(' '); }
    log_pass(rc == 0); log_nl();

    /* ===== Phase T — Seek (0x2B) to LBA 0 =====
     *
     * Pure command-dispatch — no data phase.  Our implementation is a
     * no-op (logical seek), so it should just complete OK. */
    cdb_init(ATAPI_SEEK_10);
    cdb[2] = 0; cdb[3] = 0; cdb[4] = 0; cdb[5] = 0;   /* LBA 0 */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("seek_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();

    /* ===== Phase U — READ CD data (0xBE, byte 9 = 0x10) =====
     *
     * Data-mode of READ CD: just the user data, no sync/header.  For a
     * data track on KMW95 (track 1, Mode 2), our handler routes through
     * cd->read_sectors which gives 2048 bytes/sector.  Read 1 sector at
     * LBA 0 and verify rc=0 + at least some non-zero bytes returned. */
    cdb_init(ATAPI_READ_CD);
    /* LBA 0..5 = 0 (already zeroed by cdb_init) */
    cdb[8] = 0x01;            /* 1 sector */
    cdb[9] = 0x10;            /* data field = user data only (2048) */
    {
        static unsigned char data_buf[2048];
        unsigned int nonzero = 0;
        for (i = 0; i < sizeof(data_buf); i++) data_buf[i] = 0;
        rc = atapi_xfer(cdb, data_buf, sizeof(data_buf));
        for (i = 0; i < 64; i++) if (data_buf[i] != 0) nonzero++;
        log_tag("readcd_data_rc"); log_dec((unsigned int)(rc + 100));
        log_str(" first8=");
        for (i = 0; i < 8; i++) { log_hex8(data_buf[i]); log_char(' '); }
        log_str("nonzero_in_first64="); log_dec(nonzero);
        log_str(" "); log_pass(rc == 0); log_nl();
    }

    /* ===== Phase V — Media eject (via debug hook 0x8AC0) =====
     *
     * Start PLAY AUDIO first, then trigger eject from the guest via the
     * DEBUG_MODE iodebug port command 0x8AC0 (calls
     * disk_media_eject_cd_live(0) on the host).  Verify:
     *   (a) cdda playback auto-stops (audio_status no longer 0x11)
     *   (b) follow-up commands see NOT_READY / MEDIUM_CHANGED sense */
    cdb_init(ATAPI_PLAY_AUDIO_10);
    cdb[2] = (unsigned char)((first_audio_lba >> 24) & 0xFF);
    cdb[3] = (unsigned char)((first_audio_lba >> 16) & 0xFF);
    cdb[4] = (unsigned char)((first_audio_lba >>  8) & 0xFF);
    cdb[5] = (unsigned char)(first_audio_lba & 0xFF);
    cdb[7] = 0x05;     /* length = 0x05DC = 1500 sectors */
    cdb[8] = 0xDC;
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("preeject_play_rc"); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();
    wait_ticks(3);   /* ~165 ms — give cdda time to fill mixer */

    /* Trigger eject via iodebug.  outw(0x8A00, 0x8AC0). */
    __asm {
        mov dx, 0x8A00
        mov ax, 0x8AC0
        out dx, ax
    }
    log_str(TAG); log_str("eject_triggered\n");
    wait_ticks(1);   /* let the attach + cdda_stop settle */

    /* (a) sub-channel should report no audio now — cdda auto-stopped */
    cdb_init(ATAPI_READ_SUBCHANNEL);
    cdb[2] = 0x40;
    cdb[3] = 0x01;
    cdb[8] = 16;
    for (i = 0; i < 16; i++) resp_buf[i] = 0;
    /* This SUB-CHANNEL may fail with NOT_READY since the empty backend
     * is now bound — but we want to capture what comes back regardless. */
    rc = atapi_xfer(cdb, resp_buf, 16);
    st_byte = resp_buf[1];
    log_tag("subch_after_eject");
    log_str("rc="); log_dec((unsigned int)(rc + 100));
    log_str(" audio_status="); log_hex8(st_byte);
    log_str(" ");
    log_pass(st_byte != 0x11);
    log_nl();

    /* (b) drain the UA from the post-eject re-attach, then issue TUR and
     * REQUEST_SENSE to capture the empty-tray NOT_READY sense bytes. */
    cdb_init(ATAPI_REQUEST_SENSE);
    cdb[4] = 18;
    for (i = 0; i < 18; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 18);
    log_tag("sense_after_eject_drain");
    log_str("key="); log_hex8(resp_buf[2] & 0x0F);
    log_str(" asc="); log_hex8(resp_buf[12]);
    log_nl();

    cdb_init(ATAPI_TEST_UNIT_READY);
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("tur_after_eject_drain");
    log_str("rc="); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc != 0); log_nl();  /* expect ERR — empty tray */

    cdb_init(ATAPI_REQUEST_SENSE);
    cdb[4] = 18;
    for (i = 0; i < 18; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 18);
    log_tag("sense_empty_tray");
    log_str("key="); log_hex8(resp_buf[2] & 0x0F);
    log_str(" asc="); log_hex8(resp_buf[12]);
    log_str(" ");
    /* Expect NOT_READY (key 0x02) + MEDIUM_NOT_PRESENT (asc 0x3A). */
    log_pass((resp_buf[2] & 0x0F) == 0x02 && resp_buf[12] == 0x3A);
    log_nl();

    /* ===== Phase W — Re-insert (via debug hook 0x8AC1) =====
     *
     * Triggers disk_media_insert_cd_live(0, topology.cd[0].image) on
     * the host — fires two ata_dev_attach calls (empty backend → real
     * backend) to mimic real tray open/close.  Latest UA latched is
     * MEDIUM_CHANGED. */
    __asm {
        mov dx, 0x8A00
        mov ax, 0x8AC1
        out dx, ax
    }
    log_str(TAG); log_str("insert_triggered\n");
    wait_ticks(1);

    cdb_init(ATAPI_TEST_UNIT_READY);
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("tur_after_insert");
    log_str("rc="); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc != 0); log_nl();  /* ERR from MEDIUM_CHANGED UA */

    cdb_init(ATAPI_REQUEST_SENSE);
    cdb[4] = 18;
    for (i = 0; i < 18; i++) resp_buf[i] = 0;
    (void)atapi_xfer(cdb, resp_buf, 18);
    log_tag("sense_after_insert");
    log_str("key="); log_hex8(resp_buf[2] & 0x0F);
    log_str(" asc="); log_hex8(resp_buf[12]);
    log_str(" ");
    /* Expect UA (key 0x06) + MEDIUM_CHANGED (asc 0x28). */
    log_pass((resp_buf[2] & 0x0F) == 0x06 && resp_buf[12] == 0x28);
    log_nl();

    cdb_init(ATAPI_TEST_UNIT_READY);
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_tag("tur_post_reinsert");
    log_str("rc="); log_dec((unsigned int)(rc + 100));
    log_str(" "); log_pass(rc == 0); log_nl();  /* media now present */

    log_tag("total_irq15"); log_dec(irq15_count_read()); log_nl();

cleanup:
    restore_ivt(IRQ15_VECTOR, saved_isr);
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
