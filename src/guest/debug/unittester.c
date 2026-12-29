/*
 * unittester.c — 86Box Unit Tester device.  See unittester.h for why.
 *
 * Protocol source: "86Box Unit Tester device specification v1.0.0"
 * (GreaseMonkey + 86Box contributors, CC0 1.0 / Public Domain).  This is an
 * independent implementation written against that specification, with the
 * 86Box reference implementation consulted for the details the prose leaves
 * to the implementation (status-bit transitions, when a command completes,
 * how out-of-range pixels are fed to the CRC).  Behaviour must stay
 * byte-identical to 86Box's or the two axes stop being comparable, which is
 * the entire reason this device exists.
 *
 * Wire summary:
 *   port 0x80 <- '8','6','B','o','x',lo,hi   arm + map at IOBASE (0xFFFF=hide)
 *   IOBASE+0  W: command   R: status  bit0 data-ready, bit1 wants-write,
 *                                     bit2 idle, bit3 unknown-command
 *   IOBASE+1  W: command data         R: command result bytes
 */

#include "tools/debug/config.h"

#include "guest/debug/unittester.h"
#include "guest/ioport.h"
#include "guest/vga/vga_device.h"     /* vga_render_try_lock / _unlock */
#include "guest/vga/render.h"         /* vga_renddbg_dump — §renddbg */
#include "render/render_ctx.h"        /* guest_surface */
#include "config/setup_cfg.h"
#include "tools/serial.h"
#include "tools/crc32.h"

#include <stdlib.h>                   /* calloc */

/* ================================================================== */
/* Protocol constants                                                  */
/* ================================================================== */

#define UT_TRIGGER_PORT      0x0080
#define UT_IOBASE_HIDDEN     0xFFFF

/* Status bits (IOBASE+0 read). */
#define UT_ST_DATA_READY     0x01
#define UT_ST_AWAITING_WRITE 0x02
#define UT_ST_IDLE           0x04
#define UT_ST_UNKNOWN_CMD    0x08

/* Commands (IOBASE+0 write). */
#define UT_CMD_NOOP          0x00
#define UT_CMD_CAPTURE       0x01
#define UT_CMD_READ_RECT     0x02
#define UT_CMD_VERIFY_RECT   0x03
#define UT_CMD_EXIT          0x04

/* FSM1 = the '86Box' literal; FSM2 = the two IOBASE bytes that follow it. */
enum { F1_WANT_8 = 0, F1_WANT_6, F1_WANT_B, F1_WANT_o, F1_WANT_x };
enum { F2_IDLE = 0, F2_WANT_LO, F2_WANT_HI };

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static struct {
    BOOLEAN enabled;

    UINT8   fsm1;
    UINT8   fsm2;
    UINT16  fsm2_iobase;
    UINT16  iobase;

    UINT8   status;
    UINT8   cmd;

    UINT32  write_offs, write_len;
    UINT32  read_offs,  read_len;

    /* 0x01 capture results — the geometry the guest reads back. */
    UINT8   snap_monitor;
    UINT16  img_w,  img_h;
    UINT16  over_w, over_h;
    UINT16  img_xoffs, img_yoffs;

    /* 0x02 / 0x03 rectangle request. */
    UINT16  rect_w, rect_h;
    INT16   rect_x, rect_y;
    UINT32  rect_crc;

    UINT8   exit_code;
} ut;

/* Snapshot copy.  The spec makes reads observe a *snapshot*, not the live
 * screen, so a guest can walk a megabyte of pixels over thousands of port
 * reads while the emulated display keeps running underneath.  Allocated on
 * first capture (7.3 MB) rather than at init — nothing pays for it unless
 * the knob is on and a guest actually asks. */
static UINT32 *snap_pixels;
#define SNAP_W GUEST_SURFACE_W
#define SNAP_H GUEST_SURFACE_H

/* ================================================================== */
/* Pixel access                                                        */
/* ================================================================== */

/*
 * Byte `offs` of the requested rectangle, as the guest sees it.
 *
 * Both surfaces are 32bpp 0x00RRGGBB, so byte index 0/1/2 of a pixel is
 * B/G/R exactly as the spec's "8:8:8:8 B:G:R:X" demands — the shift below is
 * the same expression 86Box uses.  Out-of-range pixels read as 0x00 with an
 * X byte of 0xFF, which is how a guest can tell "outside the image" from
 * "black", and those synthetic bytes are fed to the CRC too.
 */
static UINT8 snap_byte(UINT64 offs)
{
    UINT32 idx = (UINT32)(offs & 3);

    if (ut.rect_w == 0)
        return (idx == 3) ? 0xFF : 0x00;

    INT64 x = (INT64)((offs >> 2) % ut.rect_w) + ut.rect_x;
    INT64 y = (INT64)((offs >> 2) / ut.rect_w) + ut.rect_y;

    if (x < 0 || y < 0 || x >= (INT64)ut.over_w || y >= (INT64)ut.over_h)
        return (idx == 3) ? 0xFF : 0x00;

    if (!snap_pixels)
        return (idx == 3) ? 0xFF : 0x00;

    UINT32 px = snap_pixels[(UINTN)y * SNAP_W + (UINTN)x] & 0x00FFFFFFu;
    return (UINT8)(px >> (idx * 8));
}

/*
 * Copy guest_surface into the snapshot buffer.
 *
 * Source is guest_surface — the guest raster at its own resolution with no
 * hypervisor chrome, cursor or scaling — because that is what 86Box's
 * monitor buffer holds and what our own screenshot path already captures
 * (tools/screenshot.c).  Anything else would compare our UI against their
 * hardware.
 *
 * used is the overscanned raster and the active image is inset inside it by
 * the border (vga_device.c), so the offsets reported below are real rather
 * than always (0,0).  Rect coordinates from the guest are image-relative,
 * which is what keeps a test portable across axes whose borders differ.
 *
 * The copy is of the PUBLISHED frame (guest_present_peek), not guest_surface:
 * since §raster the latter is the slot being drawn — below the beam it still
 * holds a frame from a few rotations back, so a capture taken mid-frame mixed
 * two frames (vgastart §order flaked at 1/256 shots after the Cirrus SVGA arm
 * went line-split).  The published slot is not re-used for drawing until the
 * next publish, so a copy over which guest_present_seq() did not move is one
 * whole frame; if it moved, copy again (bounded).  A test that wants a stable
 * CRC must still quiesce its drawing and let a frame elapse first.
 */
static void snap_capture(void)
{
    UINT32 seq0 = 0;
    surface_t pub = guest_present_peek(&seq0);
    const surface_t *src = &pub;
    UINT32 w = src->used.w, h = src->used.h;

    if (w > SNAP_W) w = SNAP_W;
    if (h > SNAP_H) h = SNAP_H;

    if (!snap_pixels && w && h) {
        snap_pixels = calloc((UINTN)SNAP_W * SNAP_H, sizeof(UINT32));
        if (!snap_pixels) {
            serial_printf("[ut] snapshot buffer allocation failed\n");
            return;
        }
    }
    if (!snap_pixels || !src->pixels)
        return;

    for (int attempt = 0; attempt < 4; attempt++) {
        for (UINT32 y = 0; y < h; y++) {
            const UINT32 *s = src->pixels + (UINTN)(src->used.y + y) * src->stride
                            + src->used.x;
            UINT32       *d = snap_pixels + (UINTN)y * SNAP_W;
            for (UINT32 x = 0; x < w; x++)
                d[x] = s[x];
        }
        if (!seq0 || guest_present_seq() == seq0) break;
        pub = guest_present_peek(&seq0); src = &pub;
        w = src->used.w; h = src->used.h;
        if (w > SNAP_W) w = SNAP_W;
        if (h > SNAP_H) h = SNAP_H;
        if (!src->pixels) return;
    }

    /* used is the whole raster the CRT scans; the active image is the part
     * of it driven by video memory, inset by the overscan border.  The
     * protocol wants both, plus where the image starts -- which is exactly
     * the split vga_active_image() reports. */
    rect_t img;
    vga_active_image(&img);

    ut.over_w = (UINT16)w;
    ut.over_h = (UINT16)h;
    if (img.w && img.h && img.x + img.w <= w && img.y + img.h <= h) {
        ut.img_w = (UINT16)img.w;
        ut.img_h = (UINT16)img.h;
        ut.img_xoffs = (UINT16)img.x;
        ut.img_yoffs = (UINT16)img.y;
    } else {
        ut.img_w = (UINT16)w;
        ut.img_h = (UINT16)h;
        ut.img_xoffs = ut.img_yoffs = 0;
    }

    /* §renddbg — the capture is the only instant at which the scan-out's
     * latched numbers provably describe the image a scenario is about to
     * compare, so this is where they are printed (render.h). */
    vga_renddbg_dump("capture");
}

/* ================================================================== */
/* IOBASE mapping                                                      */
/* ================================================================== */

static UINT8 ut_read(UINT16 port);
static void  ut_write(UINT16 port, UINT8 val);

static void ut_map(UINT16 base)
{
    if (ut.iobase != UT_IOBASE_HIDDEN) {
        ioport_set_read8 (ut.iobase + 0, NULL);
        ioport_set_write8(ut.iobase + 0, NULL);
        ioport_set_read8 (ut.iobase + 1, NULL);
        ioport_set_write8(ut.iobase + 1, NULL);
    }
    ut.iobase = base;
    if (ut.iobase != UT_IOBASE_HIDDEN) {
        ioport_set_read8 (ut.iobase + 0, ut_read);
        ioport_set_write8(ut.iobase + 0, ut_write);
        ioport_set_read8 (ut.iobase + 1, ut_read);
        ioport_set_write8(ut.iobase + 1, ut_write);
    }
    serial_printf("[ut] IOBASE -> %04x\n", (INT64)base);
}

/* ================================================================== */
/* Command port / data port                                            */
/* ================================================================== */

static void ut_cmd_begin(UINT8 cmd)
{
    ut.write_offs = ut.write_len = 0;
    ut.read_offs  = ut.read_len  = 0;

    switch (cmd) {
    case UT_CMD_NOOP:
        ut.cmd = UT_CMD_NOOP;
        ut.status = UT_ST_IDLE;
        break;
    case UT_CMD_CAPTURE:
    case UT_CMD_EXIT:
        ut.cmd = cmd;
        ut.status = UT_ST_AWAITING_WRITE;
        ut.write_len = 1;
        break;
    case UT_CMD_READ_RECT:
    case UT_CMD_VERIFY_RECT:
        ut.cmd = cmd;
        ut.status = UT_ST_AWAITING_WRITE;
        ut.write_len = 8;
        break;
    default:
        ut.cmd = UT_CMD_NOOP;
        ut.status = UT_ST_IDLE | UT_ST_UNKNOWN_CMD;
        break;
    }
}

/* All input bytes for the current command have arrived — run it. */
static void ut_cmd_run(void)
{
    ut.status &= (UINT8)~UT_ST_AWAITING_WRITE;

    switch (ut.cmd) {
    case UT_CMD_EXIT:
        /* Guest-reachable process exit.  This is why the device is gated:
         * it is exactly the "headless run reports a verdict" primitive a
         * test harness wants, and exactly what a shipping build must not
         * hand to arbitrary guest code. */
        serial_printf("[ut] exit requested, code=%02x\n", (INT64)ut.exit_code);
        if (ut.exit_code > 0x7F)
            ut.exit_code = 0x7F;
        exit(ut.exit_code);
        break;

    case UT_CMD_CAPTURE:
        ut.img_w = ut.img_h = ut.over_w = ut.over_h = 0;
        ut.img_xoffs = ut.img_yoffs = 0;
        /* Monitor 0 (or any monitor we do not have) clears the snapshot.
         * We are single-headed, so only 0x01 captures anything. */
        if (ut.snap_monitor == 0x01)
            snap_capture();
        else
            ut.snap_monitor = 0x00;
        serial_printf("[ut] snapshot %dx%d\n", (INT64)ut.img_w, (INT64)ut.img_h);
        ut.status = UT_ST_DATA_READY;
        ut.read_len = 12;
        break;

    case UT_CMD_READ_RECT:
    case UT_CMD_VERIFY_RECT: {
        /* Coordinates are IMAGE-relative: (0,0) is the first pixel the video
         * memory drives, not the first pixel of the border.  The device adds the
         * inset, so a guest that wants the image never has to know the border
         * exists — which is what makes one request mean the same picture on two
         * axes whose borders differ.
         *
         * This is the reference's contract, read off the source rather than
         * inferred: 86Box unittester.c, in the READ_RECT / VERIFY_RECT command
         * arm, does
         *
         *     // Offset the X,Y offsets by the overscan offsets.
         *     unittester.read_snap_xoffs += (int16_t) unittester.snap_img_xoffs;
         *     unittester.read_snap_yoffs += (int16_t) unittester.snap_img_yoffs;
         *
         * before it reads a single pixel, and its log line subtracts them back
         * out to print what the guest asked for.
         *
         * The comment that stood here said the opposite — that the reference
         * "adds only the offsets the guest itself supplied" — and on that basis
         * this addition was removed and callers were told to pass dims[4],dims[5]
         * themselves.  Against the reference that DOUBLE-applies the inset.
         * Measured: with our border off and the oracle's on, vgafuzz case 04A is
         * pixel-identical on both axes at the image origin (48D5937C from both
         * READ_RECT dumps) while the reported crcs were 48D5937C against
         * EBBF4412 — the oracle had hashed a rectangle 9 across and 7 down from
         * its own image.  Our own numbers could not show this, because with
         * overscan off our inset is 0 and both readings coincide. */
        ut.rect_x += (INT16)ut.img_xoffs;
        ut.rect_y += (INT16)ut.img_yoffs;
        /* w*h*4 overflows 32 bits for absurd requests (65535 x 65535), and
         * such a request is legal — nearly all of it reads out of range. */
        UINT64 len = (UINT64)ut.rect_w * (UINT64)ut.rect_h * 4u;

        if (ut.cmd == UT_CMD_VERIFY_RECT) {
            UINT32 crc = 0xFFFFFFFFu;
            for (UINT64 i = 0; i < len; i++) {
                UINT8 b = snap_byte(i);
                crc ^= b;
                for (UINT32 j = 0; j < 8; j++)
                    crc = (crc >> 1) ^ (0xEDB88320u & (UINT32)(-(INT32)(crc & 1u)));
            }
            ut.rect_crc = crc ^ 0xFFFFFFFFu;
            /* Report the coordinates the GUEST asked for — the inset back out
             * again, as the reference's own log line does.  A trace that showed
             * the post-inset value would make a scenario's request unrecognisable
             * in the log it is being debugged from. */
            serial_printf("[ut] verify %dx%d @(%d,%d) crc=%08x\n",
                          (INT64)ut.rect_w, (INT64)ut.rect_h,
                          (INT64)(ut.rect_x - (INT16)ut.img_xoffs),
                          (INT64)(ut.rect_y - (INT16)ut.img_yoffs),
                          (INT64)ut.rect_crc);
            ut.read_len = 4;
            ut.status = UT_ST_DATA_READY;
        } else if (len >= 1) {
            ut.read_len = (UINT32)((len > 0xFFFFFFFFull) ? 0xFFFFFFFFull : len);
            ut.status = UT_ST_DATA_READY;
        } else {
            ut.cmd = UT_CMD_NOOP;
            ut.status = UT_ST_IDLE;
        }
        break;
    }

    default:
        ut.cmd = UT_CMD_NOOP;
        ut.status = UT_ST_IDLE;
        break;
    }
}

static void ut_data_write(UINT8 val)
{
    if (!(ut.status & UT_ST_AWAITING_WRITE))
        return;

    switch (ut.cmd) {
    case UT_CMD_EXIT:
        if (ut.write_offs == 0) ut.exit_code = val;
        break;
    case UT_CMD_CAPTURE:
        if (ut.write_offs == 0) ut.snap_monitor = val;
        break;
    case UT_CMD_READ_RECT:
    case UT_CMD_VERIFY_RECT:
        switch (ut.write_offs) {
        case 0: ut.rect_w = val;                                break;
        case 1: ut.rect_w |= (UINT16)((UINT16)val << 8);        break;
        case 2: ut.rect_h = val;                                break;
        case 3: ut.rect_h |= (UINT16)((UINT16)val << 8);        break;
        case 4: ut.rect_x = (INT16)val;                         break;
        case 5: ut.rect_x = (INT16)((UINT16)ut.rect_x | ((UINT16)val << 8)); break;
        case 6: ut.rect_y = (INT16)val;                         break;
        case 7: ut.rect_y = (INT16)((UINT16)ut.rect_y | ((UINT16)val << 8)); break;
        default: break;
        }
        break;
    default:
        break;
    }

    if (++ut.write_offs >= ut.write_len)
        ut_cmd_run();
}

static UINT8 ut_data_read(void)
{
    UINT8 out = 0xFF;

    if (!(ut.status & UT_ST_DATA_READY))
        return 0xFF;

    switch (ut.cmd) {
    case UT_CMD_CAPTURE: {
        const UINT16 f[6] = { ut.img_w, ut.img_h, ut.over_w, ut.over_h,
                              ut.img_xoffs, ut.img_yoffs };
        if (ut.read_offs < 12)
            out = (UINT8)(f[ut.read_offs >> 1] >> ((ut.read_offs & 1) * 8));
        break;
    }
    case UT_CMD_READ_RECT:
        out = snap_byte(ut.read_offs);
        break;
    case UT_CMD_VERIFY_RECT:
        out = (UINT8)(ut.rect_crc >> (8 * ut.read_offs));
        break;
    default:
        break;
    }

    if (++ut.read_offs >= ut.read_len) {
        ut.cmd = UT_CMD_NOOP;
        ut.status = UT_ST_IDLE;
    }
    return out;
}

static void ut_write(UINT16 port, UINT8 val)
{
    if (port == (UINT16)(ut.iobase + 0)) ut_cmd_begin(val);
    else if (port == (UINT16)(ut.iobase + 1)) ut_data_write(val);
}

static UINT8 ut_read(UINT16 port)
{
    if (port == (UINT16)(ut.iobase + 0)) return ut.status;
    if (port == (UINT16)(ut.iobase + 1)) return ut_data_read();
    return 0xFF;
}

/* ================================================================== */
/* Port 0x80 activation trigger                                        */
/* ================================================================== */

/*
 * Port 0x80 is the classic I/O-delay / POST-code port, so this handler sees
 * a lot of unrelated traffic; the two state machines are built to survive
 * that.  FSM2 (collecting the IOBASE bytes) is advanced BEFORE FSM1 (matching
 * the literal), so the 'x' that arms FSM2 does not also feed it.
 *
 * 0x80 already has an owner: it is the DMA controller's spare page register
 * (guest/dma/dma.c), readable and writable by the guest.  86Box can stack two
 * handlers on a port; we hold exactly one, so we take the slot and forward
 * every write to whoever held it before us.  Without that, arming this device
 * would silently turn a working DMA page register into a write-only one.
 */
static ioport_write8_fn ut_prev_trigger;

static void ut_trigger_write(UINT16 port, UINT8 val)
{
    if (ut_prev_trigger)
        ut_prev_trigger(port, val);

    switch (ut.fsm2) {
    case F2_WANT_LO:
        ut.fsm2_iobase = val;
        ut.fsm2 = F2_WANT_HI;
        break;
    case F2_WANT_HI:
        ut.fsm2_iobase |= (UINT16)((UINT16)val << 8);
        ut_map(ut.fsm2_iobase);
        ut.fsm2 = F2_IDLE;
        break;
    default:
        break;
    }

    /* A stray '8' restarts the match rather than aborting it, so a run of
     * POST codes ending in '8' cannot swallow a following real sequence. */
    switch (val) {
    case '8': ut.fsm1 = F1_WANT_6; break;
    case '6': ut.fsm1 = (ut.fsm1 == F1_WANT_6) ? F1_WANT_B : F1_WANT_8; break;
    case 'B': ut.fsm1 = (ut.fsm1 == F1_WANT_B) ? F1_WANT_o : F1_WANT_8; break;
    case 'o': ut.fsm1 = (ut.fsm1 == F1_WANT_o) ? F1_WANT_x : F1_WANT_8; break;
    case 'x':
        if (ut.fsm1 == F1_WANT_x)
            ut.fsm2 = F2_WANT_LO;
        ut.fsm1 = F1_WANT_8;
        break;
    default:  ut.fsm1 = F1_WANT_8; break;
    }
}

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

void unittester_init(void)
{
    const setup_cfg_t *cfg = setup_cfg_get();

    ut.enabled = cfg && cfg->unittester_enabled;
    ut.iobase  = UT_IOBASE_HIDDEN;
    ut.fsm1    = F1_WANT_8;
    ut.fsm2    = F2_IDLE;
    ut.status  = UT_ST_IDLE;
    ut.cmd     = UT_CMD_NOOP;

    if (!ut.enabled)
        return;

    /* Must run after every device that claims 0x80 (see guest/machine.c), so
     * the handler we capture here is the real one to chain to. */
    ut_prev_trigger = ioport_get_write8(UT_TRIGGER_PORT);
    ioport_set_write8(UT_TRIGGER_PORT, ut_trigger_write);
    serial_printf("[ut] 86Box Unit Tester armed (trigger port 0x%02x, chaining %s)\n",
                  (INT64)UT_TRIGGER_PORT, ut_prev_trigger ? "yes" : "no");
}
