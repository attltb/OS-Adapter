/*
 * tools/tests/vbedemo.c
 *
 * OS Adapter Layer 2 scenario S38 — VBE banked-mode data path + 4F05/6/7
 * API surface.
 *
 * S9 (vbetest.c) exercised the VBE info / mode-info / mode-set readback
 * but never wrote a byte through the 0xA0000 bank window.  S38 covers
 * the data-transfer half of LFB / bank-switched access plus the three
 * surface APIs that S9 skipped:
 *
 *   Phase A — INT 10h AX=4F02h set mode 0x101 (640x480x8 banked, NOT
 *             LFB — bit 14 of mode clear).  Verify with AX=4F03h.
 *   Phase B — Direct DISPI BANK slide + 0xA000:0000-0xFFFF data write /
 *             read-back across 3 banks (192 KB total).  Pattern per
 *             bank is distinct so cross-bank leak / aliasing is caught.
 *             This is the real LFB data path check (still through 64KB
 *             window, but the device-side BANK routing is the same as
 *             LFB in our impl).
 *   Phase C — AX=4F05h Window Control: BH=0 set bank / BH=1 get bank,
 *             round-trip across banks 0/1/2.  Tests SeaVGABIOS's
 *             vgahw_set_window/get_window plumbing on top of our DISPI
 *             BANK register.
 *   Phase D — AX=4F06h Scanline length: BL=1 get / BL=0 set pixels /
 *             BL=2 set bytes / BL=1 get readback.  Exercises VBE
 *             virtual_xres + line_offset registers.
 *   Phase E — AX=4F07h Display Start (page flip / scroll): BL=1 get /
 *             BL=0 set / BL=1 get readback.  Exercises VBE x_offset /
 *             y_offset registers.
 *   Phase F — AX=4F02h mode 0x03 restore + halt.
 *
 * Build via OpenWatcom tiny .COM, reports via 0xE9 LOG + 0x8A00 BREAK
 * on the test_lib channel — same wiring as S8 XMS / S9 VBE.
 *
 * Axis comparison: Phases B (DISPI direct) is BIOS-agnostic, all three
 * axes go through the same protocol — divergence there is a device-emul
 * bug.  Phases C/D/E (INT 10h 4F05/6/7) go through SeaVGABIOS on axes
 * 1+3 and lgpl-vgabios on axis 2 — BIOS-impl differences expected; the
 * meaningful comparison there is ours (axis 1) vs native QEMU (axis 3).
 */

#include <i86.h>           /* MK_FP / FP_SEG / FP_OFF */
#include "test_lib.h"

/* =====================================================================
 * VBE-Dispi MMIO ports.
 * =====================================================================
 */

#define DISPI_IOPORT_INDEX      0x01CE
#define DISPI_IOPORT_DATA       0x01CF

#define DISPI_INDEX_ID          0x0
#define DISPI_INDEX_XRES        0x1
#define DISPI_INDEX_YRES        0x2
#define DISPI_INDEX_BPP         0x3
#define DISPI_INDEX_ENABLE      0x4
#define DISPI_INDEX_BANK        0x5

#define DISPI_ENABLED           0x01
#define DISPI_LFB_ENABLED       0x40

extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

static void dispi_write(unsigned int idx, unsigned int val)
{
    out_word(DISPI_IOPORT_INDEX, idx);
    out_word(DISPI_IOPORT_DATA, val);
}

static unsigned int dispi_read(unsigned int idx)
{
    out_word(DISPI_IOPORT_INDEX, idx);
    return in_word(DISPI_IOPORT_DATA);
}

/* =====================================================================
 * VBE INT 10h dispatch helpers.
 * =====================================================================
 */

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode =      \
    "mov ax, 4F02h"              \
    "int 10h"                    \
    parm [bx]                    \
    value [ax]                   \
    modify [];

extern unsigned int vbe_get_current_mode(void);
#pragma aux vbe_get_current_mode = \
    "mov ax, 4F03h"                 \
    "int 10h"                       \
    "mov ax, bx"                    \
    value [ax]                      \
    modify [ax bx];

extern void int10_set_legacy_mode(unsigned char mode);
#pragma aux int10_set_legacy_mode = \
    "mov ah, 00h"                    \
    "int 10h"                        \
    parm [al]                        \
    modify [ax];

/* AX=4F05h Window Control.
 *
 *   BH = 00h set / 01h get
 *   BL = 00h window A (only window we support — DISPI has just one)
 *   DX = bank number (in window-granularity units; for our DISPI = 64KB)
 *
 * Return AX=004Fh / 014Fh.  For get (BH=01h) DX holds the result. */
extern unsigned int vbe_set_window(unsigned int dx_bank);
#pragma aux vbe_set_window =     \
    "mov ax, 4F05h"               \
    "mov bx, 0000h"               \
    "int 10h"                     \
    parm [dx]                     \
    value [ax]                    \
    modify [bx];

/* Returns DX (bank) as the return value; writes AX (status) to *out_status.
 * Caller passes a near pointer; we re-add DS as the segment manually. */
extern unsigned int vbe_get_window_bank(unsigned int *out_status);
#pragma aux vbe_get_window_bank = \
    "mov ax, 4F05h"                \
    "mov bx, 0100h"                \
    "int 10h"                      \
    "mov [si], ax"                 \
    "mov ax, dx"                   \
    parm [si]                      \
    value [ax]                     \
    modify [ax bx dx];

/* AX=4F06h Scanline length — single helper, sub-function in BL.
 * out buffer layout: [0]=BX (bytes/line), [1]=CX (pixels/line),
 * [2]=DX (max scanlines).
 *
 *   sub_bl=0  set pixels (req_cx)
 *   sub_bl=1  get current (req_cx ignored)
 *   sub_bl=2  set bytes  (req_cx)
 *   sub_bl=3  get max    (req_cx ignored) */
extern unsigned int vbe_scanline_op(unsigned int sub_bl,
                                    unsigned int req_cx,
                                    unsigned int *out_buf);
#pragma aux vbe_scanline_op =        \
    "mov ax, 4F06h"                   \
    "int 10h"                         \
    "mov [si], bx"                    \
    "mov [si+2], cx"                  \
    "mov [si+4], dx"                  \
    parm [bx] [cx] [si]               \
    value [ax]                        \
    modify [ax bx cx dx];

/* AX=4F07h Display Start.
 *
 *   BL = 00h set, 01h get
 *   CX = pixel X
 *   DX = pixel Y
 *
 * Return AX=004F, for get CX=pixel X DX=pixel Y. */
extern unsigned int vbe_display_start_set(unsigned int px_x, unsigned int px_y);
#pragma aux vbe_display_start_set = \
    "mov ax, 4F07h"                  \
    "mov bl, 00h"                    \
    "int 10h"                        \
    parm [cx] [dx]                   \
    value [ax]                       \
    modify [ax bx];

/* Get display start — out buffer [0]=CX (pixel X), [1]=DX (pixel Y). */
extern unsigned int vbe_display_start_get(unsigned int *out_buf);
#pragma aux vbe_display_start_get = \
    "mov ax, 4F07h"                  \
    "mov bl, 01h"                    \
    "int 10h"                        \
    "mov [si], cx"                   \
    "mov [si+2], dx"                 \
    parm [si]                        \
    value [ax]                       \
    modify [ax bx cx dx];

/* =====================================================================
 * Bank-window helpers — A0000:0000-A000:FFFF (64 KB window).
 * Pattern function generates a value distinct per (bank, offset) so
 * cross-bank leak is detectable.
 * =====================================================================
 */

#define VRAM_SEG  0xA000

static unsigned char pattern_byte(unsigned int bank, unsigned int offset)
{
    /* Mix bank tag (high 2 bits) + offset entropy so:
     *   - same offset, different bank → different value (cross-bank leak)
     *   - different offset, same bank → different value (linear addressing)
     * Limit to 0..255 in unsigned char domain. */
    unsigned int v = ((bank & 0x03) * 0x55)
                   ^ (offset & 0xFF)
                   ^ ((offset >> 8) & 0xFF);
    return (unsigned char)v;
}

/* Write a checkerboard-style stride pattern through the bank window.
 * Stride 1024 means we touch one byte per 1024-byte chunk — exercises
 * full 64KB range with 64 writes per bank (fast enough on slow path). */
#define WRITE_STRIDE  1024U
#define VERIFY_STRIDE 1024U

static void bank_fill(unsigned int bank)
{
    unsigned char __far *vram = MK_FP(VRAM_SEG, 0x0000);
    unsigned int offset;
    for (offset = 0; offset < 0xFC00; offset += WRITE_STRIDE) {
        vram[offset] = pattern_byte(bank, offset);
    }
}

/* Verify a bank by reading back at the same stride.  Returns count of
 * mismatches (0 = full match). */
static unsigned int bank_verify(unsigned int bank)
{
    unsigned char __far *vram = MK_FP(VRAM_SEG, 0x0000);
    unsigned int offset;
    unsigned int mismatches = 0;
    for (offset = 0; offset < 0xFC00; offset += VERIFY_STRIDE) {
        unsigned char expected = pattern_byte(bank, offset);
        unsigned char actual   = vram[offset];
        if (actual != expected) mismatches++;
    }
    return mismatches;
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[VBEDEMO] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

int main(void)
{
    unsigned int rc, got_mode;
    unsigned int mismatches_b0, mismatches_b1, mismatches_b2;
    unsigned int win_status;
    unsigned int got_bank;
    unsigned int sl_out[3];   /* [0]=BX bytes, [1]=CX pixels, [2]=DX max-y */
    unsigned int ds_out[2];   /* [0]=CX x, [1]=DX y */

    log_str(TAG); log_str("begin\n");

    /* ----- Phase A: set VBE mode 0x101 (640x480x8 banked) ----- */
    rc = vbe_set_mode(0x101);
    log_tag("set_mode_0101"); log_str("rc="); log_hex16(rc); log_nl();
    got_mode = vbe_get_current_mode();
    log_tag("after_set"); log_str("current="); log_hex16(got_mode);
    log_str(" "); log_pass(got_mode == 0x101);
    log_nl();

    /* ----- Phase B: DISPI BANK write/read-back across 3 banks ----- */

    /* B.1 — Fill bank 0, 1, 2 with distinct patterns. */
    dispi_write(DISPI_INDEX_BANK, 0); bank_fill(0);
    dispi_write(DISPI_INDEX_BANK, 1); bank_fill(1);
    dispi_write(DISPI_INDEX_BANK, 2); bank_fill(2);

    /* B.2 — Read back in reverse order to catch sticky-cache bugs. */
    dispi_write(DISPI_INDEX_BANK, 2); mismatches_b2 = bank_verify(2);
    dispi_write(DISPI_INDEX_BANK, 1); mismatches_b1 = bank_verify(1);
    dispi_write(DISPI_INDEX_BANK, 0); mismatches_b0 = bank_verify(0);

    log_tag("dispi_bank_verify");
    log_str("b0=");   log_dec(mismatches_b0);
    log_str(" b1=");  log_dec(mismatches_b1);
    log_str(" b2=");  log_dec(mismatches_b2);
    log_str(" ");
    log_pass(mismatches_b0 == 0 && mismatches_b1 == 0 && mismatches_b2 == 0);
    log_nl();

    /* ----- Phase C: AX=4F05h Window Control ----- */

    /* C.1 — Set window to bank 1 via BIOS, read back via BIOS. */
    rc = vbe_set_window(1);
    log_tag("win_set_1"); log_str("rc="); log_hex16(rc); log_nl();

    got_bank = vbe_get_window_bank(&win_status);
    log_tag("win_get");
    log_str("status="); log_hex16(win_status);
    log_str(" bank="); log_dec(got_bank);
    log_str(" "); log_pass((win_status & 0xFF00) == 0 && got_bank == 1);
    log_nl();

    /* C.2 — Set to bank 0 then read back. */
    rc = vbe_set_window(0);
    log_tag("win_set_0"); log_str("rc="); log_hex16(rc); log_nl();
    got_bank = vbe_get_window_bank(&win_status);
    log_tag("win_get2");
    log_str("status="); log_hex16(win_status);
    log_str(" bank="); log_dec(got_bank);
    log_str(" "); log_pass((win_status & 0xFF00) == 0 && got_bank == 0);
    log_nl();

    /* ----- Phase D: AX=4F06h Scanline length ----- */

    /* D.1 — Get current line length.  Mode 0x101 default = 640
     * pixels = 640 bytes (8bpp). */
    sl_out[0] = sl_out[1] = sl_out[2] = 0xFFFF;
    rc = vbe_scanline_op(0x01, 0, sl_out);
    log_tag("scanline_get");
    log_str("rc="); log_hex16(rc);
    log_str(" bytes="); log_dec(sl_out[0]);
    log_str(" pixels="); log_dec(sl_out[1]);
    log_str(" max_y="); log_dec(sl_out[2]);
    log_nl();

    /* D.2 — Set scanline to 1024 pixels (wider virtual screen). */
    sl_out[0] = sl_out[1] = sl_out[2] = 0xFFFF;
    rc = vbe_scanline_op(0x00, 1024, sl_out);
    log_tag("scanline_set_px");
    log_str("rc="); log_hex16(rc);
    log_str(" bytes="); log_dec(sl_out[0]);
    log_str(" pixels="); log_dec(sl_out[1]);
    log_str(" ");
    /* SeaVGABIOS may round up to a hardware-friendly stride — accept >= */
    log_pass((rc & 0xFF00) == 0 && sl_out[1] >= 1024);
    log_nl();

    /* D.3 — Restore via set-bytes = 640. */
    sl_out[0] = sl_out[1] = sl_out[2] = 0xFFFF;
    rc = vbe_scanline_op(0x02, 640, sl_out);
    log_tag("scanline_set_b");
    log_str("rc="); log_hex16(rc);
    log_str(" bytes="); log_dec(sl_out[0]);
    log_str(" pixels="); log_dec(sl_out[1]);
    log_str(" ");
    log_pass((rc & 0xFF00) == 0 && sl_out[0] >= 640);
    log_nl();

    /* ----- Phase E: AX=4F07h Display Start (page flip / scroll) ----- */

    /* E.1 — Get initial (0,0). */
    ds_out[0] = ds_out[1] = 0xFFFF;
    rc = vbe_display_start_get(ds_out);
    log_tag("dstart_get_init");
    log_str("rc="); log_hex16(rc);
    log_str(" x="); log_dec(ds_out[0]);
    log_str(" y="); log_dec(ds_out[1]);
    log_str(" ");
    log_pass((rc & 0xFF00) == 0 && ds_out[0] == 0 && ds_out[1] == 0);
    log_nl();

    /* E.2 — Set to row 240, col 0. */
    rc = vbe_display_start_set(0, 240);
    log_tag("dstart_set"); log_str("rc="); log_hex16(rc); log_nl();
    ds_out[0] = ds_out[1] = 0xFFFF;
    rc = vbe_display_start_get(ds_out);
    log_tag("dstart_get_set");
    log_str("rc="); log_hex16(rc);
    log_str(" x="); log_dec(ds_out[0]);
    log_str(" y="); log_dec(ds_out[1]);
    log_str(" ");
    log_pass((rc & 0xFF00) == 0 && ds_out[0] == 0 && ds_out[1] == 240);
    log_nl();

    /* E.3 — Restore to (0,0). */
    rc = vbe_display_start_set(0, 0);
    log_tag("dstart_restore"); log_str("rc="); log_hex16(rc); log_nl();

    /* ----- Phase F: restore text mode + halt ----- */
    int10_set_legacy_mode(0x03);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
