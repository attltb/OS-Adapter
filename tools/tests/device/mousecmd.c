/*
 * tools/tests/mousecmd.c
 *
 * OS Adapter Layer 2 scenario S42 — PS/2 mouse device commands routed
 * through the i8042 controller's aux channel (controller cmd 0xD4
 * prefix + data byte to 0x60).  Covers seven
 * PS/2 mouse commands:
 *
 *   Reset/Stream/Remote/Wrap 모드     — 0xFF / 0xEA / 0xF0 / 0xEE+0xEC
 *   Sample rate (10-200 cps)         — 0xF3 + rate byte
 *   Resolution (1-8 counts/mm)       — 0xE8 + 0..3 byte
 *   Scaling 1:1 / 2:1                — 0xE6 / 0xE7
 *   IntelliMouse wheel (3-phase)     — F3 200, F3 100, F3 80 → F2 returns 0x03
 *   3-버튼 상태 추적                  — 0xE9 status byte bits 0/1/2 readback
 *   Data reporting enable/disable    — 0xF4 / 0xF5
 *
 * Verification mechanism: 0xE9 Status Request returns a 3-byte
 * (status / resolution / sample-rate) readback after ACK.  Each
 * state-changing command is followed by 0xE9 to confirm the change
 * landed in mouse_state.  IntelliMouse detect is verified by
 * follow-up 0xF2 Get Device ID returning 0x03 (wheel mode) instead
 * of 0x00 (standard).
 *
 * Same masking trick as S41 kbdcmd: mask IRQ1 + IRQ12 at PIC1/PIC2
 * and status-poll OBF (+ AUXB bit for mouse-side reads).  No ISR
 * install — simpler than S17 auxtest.  S17 already exercised the
 * IRQ12 path; this one focuses on the device command surface.
 *
 * Setup (Phase A): force-write controller command byte 0x47 + send
 * cmd 0xA8 (enable aux clock).  Inherited from S17 auxtest design —
 * write-only setup avoids the cmd-byte readback hang QEMU/Bochs
 * exhibit when POST timer still pending.
 *
 * Memory placement-dependent fields: none.  All bytes are stable
 * protocol responses (ACK / readback / status) that should be
 * byte-identical across ours / Bochs / native QEMU.  Sample rate
 * readback for 200 may vary across emulators due to IntelliMouse
 * magic seq state carry — we explicitly reset between phases.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port layout.
 * =====================================================================
 */

#define KBD_DATA   0x60
#define KBD_STAT   0x64

#define KBD_STAT_OBF   0x01
#define KBD_STAT_IBF   0x02
#define KBD_STAT_AUXB  0x20  /* OBF byte came from aux (mouse) */

#define KBD_CMD_WRCMDB    0x60   /* Write command byte (next data) */
#define KBD_CMD_MOUSE_EN  0xA8   /* Enable aux clock */
#define KBD_CMD_TOMOUSE   0xD4   /* Next OUT 0x60 goes to mouse device */

#define CMD_BYTE_VAL      0x47   /* IRQ1 + IRQ12 + SYS + xlat enabled */

#define PIC1_CMD    0x20
#define PIC1_DATA   0x21
#define PIC2_CMD    0xA0
#define PIC2_DATA   0xA1

#define MOUSE_ACK   0xFA
#define MOUSE_BAT   0xAA

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * Helpers
 * =====================================================================
 */

static void pic1_mask(unsigned char irq)
{
    unsigned char m = in_byte(PIC1_DATA);
    m |= (unsigned char)(1u << irq);
    out_byte(PIC1_DATA, m);
}

static void pic2_mask(unsigned char line)
{
    unsigned char m = in_byte(PIC2_DATA);
    m |= (unsigned char)(1u << line);
    out_byte(PIC2_DATA, m);
}

static void pic1_unmask(unsigned char irq)
{
    unsigned char m = in_byte(PIC1_DATA);
    m &= (unsigned char)~(1u << irq);
    out_byte(PIC1_DATA, m);
}

static void pic2_unmask(unsigned char line)
{
    unsigned char m = in_byte(PIC2_DATA);
    m &= (unsigned char)~(1u << line);
    out_byte(PIC2_DATA, m);
}

static int kbd_wait_ibf_clear(void)
{
    unsigned long spin = 0x10000UL;
    while (spin--) {
        if ((in_byte(KBD_STAT) & KBD_STAT_IBF) == 0)
            return 1;
    }
    return 0;
}

/* Drain stale OBF (either kbd or aux side). */
static void kbd_drain(void)
{
    unsigned long spin = 0x100UL;
    while (spin--) {
        if ((in_byte(KBD_STAT) & KBD_STAT_OBF) == 0) return;
        (void)in_byte(KBD_DATA);
    }
}

/* Read one byte from 0x60 once OBF is set.  Returns 0xFF on timeout
 * — impossible as any legitimate ACK/state byte so it doubles as a
 * sentinel. */
static unsigned char read_one_byte(void)
{
    unsigned long spin = 0x200000UL;
    while (spin--) {
        if (in_byte(KBD_STAT) & KBD_STAT_OBF)
            return in_byte(KBD_DATA);
    }
    return 0xFF;
}

/* Send one byte to the mouse device through 0xD4 prefix + 0x60 data.
 * Returns the first response byte from 0x60 (typically the ACK). */
static unsigned char mouse_send_and_ack(unsigned char b)
{
    if (!kbd_wait_ibf_clear()) return 0xFF;
    out_byte(KBD_STAT, KBD_CMD_TOMOUSE);
    if (!kbd_wait_ibf_clear()) return 0xFF;
    out_byte(KBD_DATA, b);
    return read_one_byte();
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[MOUSECMD] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

static void log_ack(const char *key, unsigned char ack)
{
    log_tag(key);
    log_str("ack=");
    log_hex8(ack);
    log_str(" ");
    log_pass(ack == MOUSE_ACK);
    log_nl();
}

/* Send 0xE9 Status Request, read 3 response bytes (status/res/rate),
 * store into out[0..2].  Returns 1 on success (first byte is ACK),
 * 0 otherwise. */
static int mouse_status_request(unsigned char *out)
{
    unsigned char ack;
    ack = mouse_send_and_ack(0xE9);
    if (ack != MOUSE_ACK) return 0;
    out[0] = read_one_byte();
    out[1] = read_one_byte();
    out[2] = read_one_byte();
    return 1;
}

/* Send 0xFF Reset, expect FA AA 00.  Returns 1 if all three match. */
static int mouse_reset(void)
{
    unsigned char ack, bat, id;
    ack = mouse_send_and_ack(0xFF);
    bat = read_one_byte();
    id  = read_one_byte();
    log_tag("reset"); log_str("ack="); log_hex8(ack);
    log_str(" bat="); log_hex8(bat);
    log_str(" id="); log_hex8(id);
    log_str(" ");
    log_pass(ack == MOUSE_ACK && bat == MOUSE_BAT && id == 0x00);
    log_nl();
    return (ack == MOUSE_ACK && bat == MOUSE_BAT && id == 0x00);
}

/* =====================================================================
 * Phases
 * =====================================================================
 */

static void phase_a_setup(void)
{
    /* Force-write controller command byte (no readback hang).
     * cmd 0x60 + data byte. */
    kbd_wait_ibf_clear();
    out_byte(KBD_STAT, KBD_CMD_WRCMDB);
    kbd_wait_ibf_clear();
    out_byte(KBD_DATA, CMD_BYTE_VAL);

    /* Enable aux (mouse) clock — write-only, no OBF expected. */
    kbd_wait_ibf_clear();
    out_byte(KBD_STAT, KBD_CMD_MOUSE_EN);

    kbd_drain();
    log_tag("setup"); log_str("cmd_byte="); log_hex8(CMD_BYTE_VAL); log_nl();
}

static void phase_b_initial_status(void)
{
    /* Post-reset baseline: status=0x00, res=0x02 (= 4 cpmm), rate=100 */
    unsigned char s[3];

    if (!mouse_reset()) return;

    if (!mouse_status_request(s)) {
        log_tag("init_status"); log_str("FAIL no ACK\n");
        return;
    }
    log_tag("init_status"); log_str("status=");
    log_hex8(s[0]); log_str(" res="); log_hex8(s[1]);
    log_str(" rate="); log_hex8(s[2]); log_str(" ");
    log_pass(s[0] == 0x00 && s[1] == 0x02 && s[2] == 100);
    log_nl();
}

static void phase_c_modes(void)
{
    unsigned char ack, echo;
    unsigned char s[3];

    /* Stream mode (default after reset, but exercise explicitly) */
    ack = mouse_send_and_ack(0xEA);
    log_ack("stream_mode", ack);
    mouse_status_request(s);
    log_tag("stream_check"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x40) == 0);   /* bit 6 = remote mode flag */
    log_nl();

    /* Remote mode */
    ack = mouse_send_and_ack(0xF0);
    log_ack("remote_mode", ack);
    mouse_status_request(s);
    log_tag("remote_check"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x40) != 0);
    log_nl();

    /* Wrap mode: send 0xEE, echo back a non-FF non-EC byte */
    ack = mouse_send_and_ack(0xEE);
    log_ack("wrap_mode", ack);
    echo = mouse_send_and_ack(0x33);   /* non-special → should echo */
    log_tag("wrap_echo"); log_str("sent=33 got=");
    log_hex8(echo); log_str(" ");
    log_pass(echo == 0x33);
    log_nl();

    /* Exit wrap via 0xEC.  Wrap mode treats 0xEC specially: ACK,
     * then drop out of wrap to saved mode. */
    ack = mouse_send_and_ack(0xEC);
    log_ack("wrap_exit", ack);
}

static void phase_d_sample_rate(void)
{
    unsigned char ack1, ack2;
    unsigned char s[3];
    static const unsigned char rates[3] = { 10, 60, 200 };
    int i;

    if (!mouse_reset()) return;

    for (i = 0; i < 3; i++) {
        ack1 = mouse_send_and_ack(0xF3);
        log_ack("rate_cmd", ack1);
        ack2 = mouse_send_and_ack(rates[i]);
        log_tag("rate_data"); log_str("set=");
        log_hex8(rates[i]); log_str(" ack="); log_hex8(ack2);
        log_str(" "); log_pass(ack2 == MOUSE_ACK); log_nl();

        mouse_status_request(s);
        log_tag("rate_check"); log_str("set=");
        log_hex8(rates[i]); log_str(" read=");
        log_hex8(s[2]); log_str(" ");
        log_pass(s[2] == rates[i]);
        log_nl();
    }
}

static void phase_e_resolution(void)
{
    unsigned char ack1, ack2;
    unsigned char s[3];
    int i;

    if (!mouse_reset()) return;

    for (i = 0; i < 4; i++) {
        ack1 = mouse_send_and_ack(0xE8);
        log_ack("res_cmd", ack1);
        ack2 = mouse_send_and_ack((unsigned char)i);
        log_tag("res_data"); log_str("set=");
        log_hex8((unsigned char)i); log_str(" ack="); log_hex8(ack2);
        log_str(" "); log_pass(ack2 == MOUSE_ACK); log_nl();

        mouse_status_request(s);
        log_tag("res_check"); log_str("set=");
        log_hex8((unsigned char)i); log_str(" read=");
        log_hex8(s[1]); log_str(" ");
        log_pass(s[1] == (unsigned char)i);
        log_nl();
    }
}

static void phase_f_scaling(void)
{
    unsigned char ack;
    unsigned char s[3];

    if (!mouse_reset()) return;

    /* Set scaling 1:1 (explicitly — default after reset) */
    ack = mouse_send_and_ack(0xE6);
    log_ack("scale_1_1", ack);
    mouse_status_request(s);
    log_tag("scale_1_1_check"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x10) == 0);     /* bit 4 = scaling 2:1 flag */
    log_nl();

    /* Set scaling 2:1 */
    ack = mouse_send_and_ack(0xE7);
    log_ack("scale_2_1", ack);
    mouse_status_request(s);
    log_tag("scale_2_1_check"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x10) != 0);
    log_nl();
}

static void phase_g_intellimouse(void)
{
    unsigned char ack, id_ack, id_byte;

    if (!mouse_reset()) return;

    /* Magic sequence: F3 200, F3 100, F3 80 */
    ack = mouse_send_and_ack(0xF3); log_ack("im_rate1_cmd", ack);
    ack = mouse_send_and_ack(200);   log_ack("im_rate1_val", ack);
    ack = mouse_send_and_ack(0xF3); log_ack("im_rate2_cmd", ack);
    ack = mouse_send_and_ack(100);   log_ack("im_rate2_val", ack);
    ack = mouse_send_and_ack(0xF3); log_ack("im_rate3_cmd", ack);
    ack = mouse_send_and_ack(80);    log_ack("im_rate3_val", ack);

    /* Get Device ID — should return 0x03 (wheel mode active) */
    id_ack  = mouse_send_and_ack(0xF2);
    id_byte = read_one_byte();
    log_tag("im_dev_id"); log_str("ack="); log_hex8(id_ack);
    log_str(" id="); log_hex8(id_byte); log_str(" ");
    log_pass(id_ack == MOUSE_ACK && id_byte == 0x03);
    log_nl();

    /* Reset to standard mode for the next phases (avoid carry-over) */
    mouse_reset();
}

static void phase_h_data_reporting(void)
{
    unsigned char ack;
    unsigned char s[3];

    if (!mouse_reset()) return;

    /* Enable */
    ack = mouse_send_and_ack(0xF4);
    log_ack("dr_enable", ack);
    mouse_status_request(s);
    log_tag("dr_enable_check"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x20) != 0);   /* bit 5 = data reporting on */
    log_nl();

    /* Disable */
    ack = mouse_send_and_ack(0xF5);
    log_ack("dr_disable", ack);
    mouse_status_request(s);
    log_tag("dr_disable_check"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x20) == 0);
    log_nl();
}

static void phase_i_buttons(void)
{
    /* No host mouse activity → all button bits clear in status byte.
     * Verifies the structural mapping (status bits 0/1/2 = R/M/L).
     *
     * Note: we can't trigger an actual button press from the guest
     * without host input — interactive verification requires a real
     * mouse event.  Structural check is the L1-level surface that
     * this S42 round can cover. */
    unsigned char s[3];

    if (!mouse_reset()) return;

    mouse_status_request(s);
    log_tag("buttons"); log_str("status=");
    log_hex8(s[0]); log_str(" ");
    log_pass((s[0] & 0x07) == 0);    /* bits 0/1/2 = R/M/L all clear */
    log_nl();
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    /* Mask IRQ1 + IRQ12 so the BIOS INT 9 / INT 74h handlers don't
     * snatch our response bytes. */
    pic1_mask(1);
    pic1_mask(2);   /* slave PIC cascade — also masks IRQ8..15 path */
    pic2_mask(4);

    phase_a_setup();
    phase_b_initial_status();
    phase_c_modes();
    phase_d_sample_rate();
    phase_e_resolution();
    phase_f_scaling();
    phase_g_intellimouse();
    phase_h_data_reporting();
    phase_i_buttons();

    log_tag("final_stat"); log_str("byte=");
    log_hex8(in_byte(KBD_STAT)); log_nl();

    pic2_unmask(4);
    pic1_unmask(2);
    pic1_unmask(1);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
