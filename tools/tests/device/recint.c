/*
 * tools/tests/device/recint.c
 *
 * SB16 RECORDING of the card's OWN sources (§rec-tap) — the CD input and FM
 * («MIDI» on the CT1745 input mixer).  The host jacks are left out: Mic and
 * Line switches stay off, so only what the card itself plays can land in the
 * buffer.  The CD is a generated tone disc (tools/recint-cd.py: track 1 =
 * 630 Hz at −6 dBFS, 30 s), FM is OPL channel 0 at ~440 Hz.  The guest measures
 * what it recorded (16-bit stereo, 22050 Hz, single-cycle, ch5) and logs:
 *
 *   fm        FM switches on (3Dh=40h · 3Eh=20h), FM 31        → hz ≈ 440, L and R
 *   fmoff     all input switches off, FM still sounding          → silence
 *   cd        CD switches on (3Dh=04h · 3Eh=02h), CD 31          → hz ≈ 630, peak ≈ 16300
 *   cdmaster0 the same with master 0 (output muted)              → unchanged: the input
 *             mixer is before the master
 *   cdvol21   CD 21 (−20 dB)                                     → peak ≈ 1/10 of cd
 *   cdwin     the Win98 driver's mixer (all sources on · gain ×2 · CD 28) → peak ≈ cd
 *
 * Built as DOS .COM like the other device tests (installed-%.img fixture);
 * ini experiments/ini/sound/recint.ini.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

/* ---- Sound Blaster ---- */
#define SB_BASE   0x220
#define SB_RESET  (SB_BASE + 0x06)
#define SB_READ   (SB_BASE + 0x0A)
#define SB_WRITE  (SB_BASE + 0x0C)
#define SB_RSTAT  (SB_BASE + 0x0E)
#define SB_ACK16  (SB_BASE + 0x0F)
#define SB_MIXI   (SB_BASE + 0x04)
#define SB_MIXD   (SB_BASE + 0x05)
#define FM_ADDR   0x388
#define FM_DATA   0x389

/* ---- ATAPI on the secondary channel (helpers verbatim from cdlvl.c / atapitst.c) ---- */
#define ATA2_DATA        0x170
#define ATA2_FEATURES    0x171
#define ATA2_SECCNT      0x172
#define ATA2_LBA0        0x173
#define ATA2_LBA1        0x174
#define ATA2_LBA2        0x175
#define ATA2_DRIVE       0x176
#define ATA2_STATUS      0x177
#define ATA2_COMMAND     0x177
#define ATA2_ALT_STATUS  0x376
#define ATA_SR_ERR       0x01
#define ATA_SR_DRQ       0x08
#define ATA_SR_BSY       0x80
#define ATA_CMD_PACKET   0xA0
#define ATA_DRV_MASTER   0x00
#define ATAPI_TEST_UNIT_READY 0x00
#define ATAPI_REQUEST_SENSE   0x03
#define ATAPI_READ_TOC        0x43
#define ATAPI_PLAY_AUDIO_10   0x45
#define ATAPI_STOP_PLAY_SCAN  0x4E
#define ATAPI_PACKET_SIZE     12

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

static unsigned long ticks(void) { return *(volatile unsigned long __far *)MK_FP(0x0040, 0x006C); }
static void wait_ticks(unsigned int n) { unsigned long t0 = ticks(); while (ticks() - t0 < n) ; }

/* ------------------------------------------------------------------ ATAPI */

static unsigned char ata2_alt_status(void) { return in_byte(ATA2_ALT_STATUS); }

static int wait_not_busy(unsigned long n) { while (n--) if (!(ata2_alt_status() & ATA_SR_BSY)) return 1; return 0; }

static int wait_drq(unsigned long n)
{
    while (n--) {
        unsigned char s = ata2_alt_status();
        if (s & ATA_SR_ERR) return 0;
        if (!(s & ATA_SR_BSY) && (s & ATA_SR_DRQ)) return 1;
    }
    return 0;
}

static int wait_complete(unsigned long n)
{
    while (n--) if (!(ata2_alt_status() & (ATA_SR_BSY | ATA_SR_DRQ))) return 1;
    return 0;
}

static int atapi_xfer(const unsigned char *cdb, unsigned char *resp, unsigned int len)
{
    unsigned int i;
    if (!wait_not_busy(0x40000UL)) return -1;
    out_byte(ATA2_DRIVE, ATA_DRV_MASTER);
    for (i = 0; i < 4; i++) (void)ata2_alt_status();
    if (!wait_not_busy(0x40000UL)) return -1;
    out_byte(ATA2_FEATURES, 0); out_byte(ATA2_SECCNT, 0); out_byte(ATA2_LBA0, 0);
    out_byte(ATA2_LBA1, (unsigned char)(len & 0xFF)); out_byte(ATA2_LBA2, (unsigned char)(len >> 8));
    out_byte(ATA2_COMMAND, ATA_CMD_PACKET);
    if (!wait_drq(0x80000UL)) return -1;
    for (i = 0; i < ATAPI_PACKET_SIZE; i += 2)
        out_word(ATA2_DATA, (unsigned int)cdb[i] | ((unsigned int)cdb[i + 1] << 8));
    if (resp && len) {
        if (!wait_drq(0x80000UL)) return -2;
        for (i = 0; i + 1 < len; i += 2) {
            unsigned int w = in_word(ATA2_DATA);
            resp[i] = (unsigned char)w; resp[i + 1] = (unsigned char)(w >> 8);
        }
        if (i < len) resp[i] = (unsigned char)in_word(ATA2_DATA);
    }
    if (!wait_complete(0x80000UL)) return -2;
    return (in_byte(ATA2_STATUS) & ATA_SR_ERR) ? -1 : 0;
}

static unsigned char cdb[ATAPI_PACKET_SIZE];
static unsigned char toc_buf[260];
static void cdb_init(unsigned char op) { unsigned int i; for (i = 0; i < ATAPI_PACKET_SIZE; i++) cdb[i] = 0; cdb[0] = op; }

/* ------------------------------------------------------------------ SB / FM */

static int dsp_w(unsigned char v)
{
    unsigned long n = 0x10000UL;
    while (n--) if (!(in_byte(SB_WRITE) & 0x80)) { out_byte(SB_WRITE, v); return 1; }
    return 0;
}

static int dsp_reset(void)
{
    unsigned long n;
    out_byte(SB_RESET, 1);
    for (n = 0; n < 100; n++) (void)in_byte(SB_RSTAT);
    out_byte(SB_RESET, 0);
    n = 0x10000UL;
    while (n--) if (in_byte(SB_RSTAT) & 0x80) return in_byte(SB_READ) == 0xAA;
    return 0;
}

static void mix_w(unsigned char i, unsigned char v) { out_byte(SB_MIXI, i); out_byte(SB_MIXD, v); }

static void fm_w(unsigned char r, unsigned char v)
{
    int i;
    out_byte(FM_ADDR, r);
    for (i = 0; i < 6; i++) (void)in_byte(FM_ADDR);
    out_byte(FM_DATA, v);
    for (i = 0; i < 35; i++) (void)in_byte(FM_ADDR);
}

/* Polled block ends (IRQ 5 masked — an ISR touching a global needs a DGROUP
 * relocation a .COM cannot carry; see sb16rec.c). */
static unsigned int g_irq;
static void poll_irq(void)
{
    unsigned char st;
    out_byte(SB_MIXI, 0x82);
    st = in_byte(SB_MIXD);
    if (st & 1) { (void)in_byte(SB_RSTAT); g_irq++; }
    if (st & 2) { (void)in_byte(SB_ACK16); g_irq++; }
}

static unsigned char pool[16400];
static unsigned long buf_lin;
#define BUF_BYTES 8192u            /* 2048 stereo frames of 16 bits */
#define FRAMES    2048u

static void pick_buf(void)
{
    unsigned long a = ((unsigned long)read_ds() << 4) + (unsigned int)pool;
    a = (a + 1) & ~1UL;
    if ((a >> 16) != ((a + BUF_BYTES - 1) >> 16)) a = (a + 0xFFFFUL) & ~0xFFFFUL;
    buf_lin = a;
}

static int __far *buf16(void) { return MK_FP((unsigned int)(buf_lin >> 4), (unsigned int)(buf_lin & 15)); }

/* One 16-bit signed stereo single-cycle recording on ch5, 22050 Hz. */
static unsigned int record(void)
{
    unsigned int a = (unsigned int)((buf_lin >> 1) & 0xFFFF), c = (BUF_BYTES / 2) - 1, i;
    int __far *p = buf16();
    unsigned long t0;
    for (i = 0; i < BUF_BYTES / 2; i++) p[i] = 0x5555;
    dsp_reset();
    _disable();
    out_byte(0xD4, 0x05); out_byte(0xD8, 0); out_byte(0xD6, 0x45);   /* ch5 single, write */
    out_byte(0xC4, a & 0xFF); out_byte(0xC4, a >> 8); out_byte(0x8B, (unsigned char)((buf_lin >> 16) & 0xFE));
    out_byte(0xC6, c & 0xFF); out_byte(0xC6, c >> 8); out_byte(0xD4, 0x01);
    _enable();
    g_irq = 0;
    dsp_w(0x42); dsp_w(0x56); dsp_w(0x22);                             /* 22050 */
    dsp_w(0xB8); dsp_w(0x30);                                          /* 16-bit input · signed stereo */
    dsp_w((FRAMES * 2 - 1) & 0xFF); dsp_w((FRAMES * 2 - 1) >> 8);
    t0 = ticks();
    while (g_irq < 1 && ticks() - t0 < 36) poll_irq();
    return g_irq;
}

#define TAG "[RECINT] "

static void kv(const char *k, unsigned int v) { log_str(" "); log_str(k); log_str("="); log_dec(v); }

/* Left and right: peak, and the left channel's frequency (zero crossings with
 * hysteresis, after the first non-silent frame). */
static void analyse(const char *name, unsigned int irq)
{
    int __far *p = buf16();
    unsigned int i, cross = 0, lead = FRAMES, pk[2] = { 0, 0 }, left5555 = 0;
    int s, state = 0;
    for (i = 0; i < FRAMES * 2; i++) {
        s = p[i];
        if (s == 0x5555) left5555++;
        if (s < 0) s = -s;
        if ((unsigned int)s > pk[i & 1]) pk[i & 1] = (unsigned int)s;
    }
    for (i = 0; i < FRAMES; i++) { s = p[i * 2]; if (s > 512 || s < -512) { lead = i; break; } }
    for (i = lead; i < FRAMES; i++) {
        s = p[i * 2];
        if (state <= 0 && s > 512)       { if (state < 0) cross++; state = 1; }
        else if (state >= 0 && s < -512) { if (state > 0) cross++; state = -1; }
    }
    log_str(TAG); log_str(name);
    kv("irq", irq); kv("peakL", pk[0]); kv("peakR", pk[1]);
    kv("hz", lead < FRAMES ? (unsigned int)((unsigned long)cross * 22050UL / (2UL * (FRAMES - lead))) : 0);
    kv("unwritten", left5555);
    log_nl();
}

static void inputs(unsigned char l, unsigned char r) { mix_w(0x3D, l); mix_w(0x3E, r); }

int main(void)
{
    unsigned int r, i;
    int rc;
    unsigned long lba = 0;

    log_str(TAG); log_str("begin\n");
    if (!dsp_reset()) { log_str(TAG); log_str("reset=FAIL\n"); goto done; }
    pick_buf();
    out_byte(0x21, in_byte(0x21) | 0x20);              /* IRQ 5 masked — poll_irq */
    mix_w(0x80, 0x02); mix_w(0x81, 0x22);              /* IRQ 5 · DMA 1 + HDMA 5 */
    mix_w(0x30, 0xF8); mix_w(0x31, 0xF8);              /* master 31 */
    mix_w(0x34, 0xF8); mix_w(0x35, 0xF8);              /* FM 31 */
    mix_w(0x36, 0xF8); mix_w(0x37, 0xF8);              /* CD 31 */
    mix_w(0x3F, 0x00); mix_w(0x40, 0x00);              /* input gain ×1 */

    /* ---- FM: OPL2-mode voice on channel 0 (sb16lvl.c's), carrier sine ~440 Hz ---- */
    for (r = 0x20; r <= 0xF5; r++) fm_w((unsigned char)r, 0);
    fm_w(0x01, 0x20);
    fm_w(0x20, 0x01); fm_w(0x23, 0x21);
    fm_w(0x40, 0x3F); fm_w(0x43, 0x00);
    fm_w(0x60, 0xF0); fm_w(0x63, 0xF0);
    fm_w(0x80, 0x0F); fm_w(0x83, 0x0F);
    fm_w(0xE0, 0x00); fm_w(0xE3, 0x00);
    fm_w(0xC0, 0x31);
    fm_w(0xA0, 0x44);
    fm_w(0xB0, 0x32);                                  /* key on, block 4, fnum 580 */
    wait_ticks(9);

    inputs(0x40, 0x20);                                /* FM.L → left ADC · FM.R → right ADC */
    r = record(); analyse("fm", r);
    inputs(0x00, 0x00);
    r = record(); analyse("fmoff", r);
    fm_w(0xB0, 0x12);                                  /* key off */
    wait_ticks(9);

    /* ---- CD: the tone disc's first audio track (cdlvl.c's TOC walk) ---- */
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
    cdb_init(ATAPI_PLAY_AUDIO_10);
    cdb[2] = (unsigned char)(lba >> 24); cdb[3] = (unsigned char)(lba >> 16);
    cdb[4] = (unsigned char)(lba >> 8);  cdb[5] = (unsigned char)lba;
    cdb[7] = 0x03; cdb[8] = 0x84;                      /* 900 frames = 12 s */
    rc = atapi_xfer(cdb, (unsigned char *)0, 0);
    log_str(TAG); log_str("play_rc="); log_dec((unsigned int)(rc + 100)); log_nl();
    wait_ticks(9);

    inputs(0x04, 0x02);                                /* CD.L → left · CD.R → right */
    r = record(); analyse("cd", r);
    mix_w(0x30, 0x00); mix_w(0x31, 0x00);              /* master to the bottom (−62 dB) */
    r = record(); analyse("cdmaster0", r);
    mix_w(0x30, 0xF8); mix_w(0x31, 0xF8);
    mix_w(0x36, 0xA8); mix_w(0x37, 0xA8);              /* CD 21 = −20 dB */
    r = record(); analyse("cdvol21", r);
    mix_w(0x36, 0xF8); mix_w(0x37, 0xF8);
    /* what the Win98 SB16 driver leaves for Sound Recorder (measured 11-21):
     * every source on · input gain ×2 · CD 28 (−6 dB) → the same level as cd */
    inputs(0x55, 0x2B);
    mix_w(0x3F, 0x40); mix_w(0x40, 0x40);
    mix_w(0x36, 0xE0); mix_w(0x37, 0xE0);
    r = record(); analyse("cdwin", r);
    mix_w(0x3F, 0x00); mix_w(0x40, 0x00);
    mix_w(0x36, 0xF8); mix_w(0x37, 0xF8);
    inputs(0x00, 0x00);

    cdb_init(ATAPI_STOP_PLAY_SCAN);
    (void)atapi_xfer(cdb, (unsigned char *)0, 0);
done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
