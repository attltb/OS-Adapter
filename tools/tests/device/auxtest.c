/*
 * tools/tests/auxtest.c
 *
 * OS Adapter Layer 2 scenario S17 — i8042 PS/2 aux channel.  Self-injects
 * mouse-side bytes through controller command 0xD3 (Write Aux Output
 * Buffer) + IRQ12 dispatch + scancode capture by a guest ISR.
 *
 * Filename `auxtest` is 7 chars — FAT 8.3 fit (per the pmttest naming
 * lesson).
 *
 * Design lesson carried from S16:
 *   S16's native-QEMU axis stalled because the test read back the
 *   controller command byte via cmd 0x20 before continuing, and
 *   QEMU's `pckbd.c` kbd_throttle_timer defers OBF set for
 *   controller-command responses when the timer is pending from
 *   SeaBIOS-POST kbd activity.  Symptom: cmd_byte readback timed
 *   out, test bailed before exercising Phase C/D.
 *
 *   S17 avoids the issue: force-write the command byte (cmd 0x60 +
 *   data 0x47) instead of reading it.  Writes don't need OBF
 *   responses.  Same trick lets us send 0xA8 (enable aux clock)
 *   unconditionally.  Phase A is now setup-only with no readback,
 *   so all three axes should reach Phase B/C.
 *
 * What's verified:
 *   Phase A — Force-enable IRQ1 + IRQ12 + sys + xlat via cmd 0x60
 *             + data 0x47.  Send cmd 0xA8 (enable aux clock) for
 *             redundancy.  Both are write-only (no OBF wait).
 *   Phase B — Install IRQ12 ISR at vector 0x74 (slave PIC base
 *             0x70 + line 4).  Inject one aux byte 0xFA via 0xD3,
 *             verify counter==1 and captured[0]==0xFA.
 *   Phase C — Batch of three more aux bytes (0xAA / 0x55 / 0x33)
 *             with short spins between.  Verify total counter==4
 *             and the 4-byte capture log matches.
 *
 * IRQ12 path being exercised:
 *   guest OUT 0x64,0xD3 + OUT 0x60,b
 *     → i8042.c i8042_write_data → mouse_enq → auxq push + auxb=TRUE
 *       + i8042_raise_irq12
 *     → pic_spark_irq(IRQ_MOUSE)  (slave PIC line 4)
 *     → CPU INT 0x74 (slave PIC base 0x70 + line 4)
 *     → our ISR reads 0x60 (clears auxb + OBF), EOI slave 0xA0,
 *       EOI master 0x20, counter++
 *
 * BDA scratch slots (disjoint from S10/S12/S14/S16):
 *   0x40:0xE6  irq12_count         (2 bytes)
 *   0x40:0xF2  captured aux bytes  (4 bytes)
 *   0x40:0xF6  capture index       (1 byte)
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port + register constants.
 * =====================================================================
 */

#define KBD_DATA   0x60
#define KBD_STAT   0x64

#define KBD_STAT_OBF   0x01
#define KBD_STAT_IBF   0x02
#define KBD_STAT_AUXB  0x20

#define KBD_CMD_WRCMDB      0x60   /* Write command byte (next data) */
#define KBD_CMD_MOUSE_EN    0xA8   /* Enable aux (mouse) clock */
#define KBD_CMD_WRAUX_OBUF  0xD3   /* Write aux output buffer */

/* Command byte we force: bits 0 (IRQ1) + 1 (IRQ12) + 2 (SYS) + 6 (xlat).
 * Bits 4/5 (kbd/aux clock disable) cleared so both channels active. */
#define CMD_BYTE_VAL        0x47

#define PIC1_CMD     0x20
#define PIC2_CMD     0xA0
#define PIC_EOI      0x20

/* IRQ12 = slave PIC line 4.  After BIOS remap (slave base 0x70),
 * vector = 0x70 + 4 = 0x74. */
#define IRQ12_VECTOR 0x74

#define BDA_SEG           0x0040u
#define IRQ12_COUNT_OFF   0x00E6u   /* 2 bytes */
#define AUX_CAPTURE_OFF   0x00F2u   /* 4 bytes */
#define AUX_IDX_OFF       0x00F6u   /* 1 byte */

/* =====================================================================
 * Port I/O — in_byte (test_lib provides out_byte).
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * IVT install — install_ivt_cs / restore_ivt (per
 * `[[watcom-isr-in-tiny-com]]`).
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
 * IRQ12 ISR — read 0x60 (clears AUXB + OBF + drops IRQ12 line at the
 * controller), record byte at capture index, increment counter, EOI
 * slave THEN master (PIC cascade).  Body uses MK_FP-based __far ptr
 * access only — see `[[watcom-isr-in-tiny-com]]` for the DS=0
 * prologue issue.
 * =====================================================================
 */

void __interrupt __far aux_irq12_isr(void)
{
    unsigned char       __far *capture = MK_FP(BDA_SEG, AUX_CAPTURE_OFF);
    unsigned char       __far *idx_ptr = MK_FP(BDA_SEG, AUX_IDX_OFF);
    unsigned int        __far *counter = MK_FP(BDA_SEG, IRQ12_COUNT_OFF);
    unsigned char b;

    /* Reading 0x60 pops the head of the controller's aux output
     * queue (auxb=TRUE selects mouse-side); when the queue empties
     * the controller deasserts IRQ12 toward PIC2.  Reading status
     * (0x64) does NOT pop. */
    b = in_byte(KBD_DATA);

    if (*idx_ptr < 4) {
        capture[*idx_ptr] = b;
        (*idx_ptr)++;
    }
    (*counter)++;

    /* Cascade EOI: slave first (the originating controller), then
     * master (the cascade-line-2 acceptor).  Reversed order is
     * tolerated by 8259A but lets a spurious-IRQ window open on
     * the master cascade for a few cycles — slave-first is
     * canonical AT-era practice (cf. SeaBIOS BdsDxe). */
    out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);
}

/* =====================================================================
 * Helpers.
 * =====================================================================
 */

static unsigned char kbd_status(void) { return in_byte(KBD_STAT); }

static int wait_ibf_clear(unsigned long spin_max)
{
    while (spin_max--) {
        if (!(kbd_status() & KBD_STAT_IBF)) return 1;
    }
    return 0;
}

static void send_cmd(unsigned char cmd)
{
    wait_ibf_clear(0x10000UL);
    out_byte(KBD_STAT, cmd);
}

static void send_data(unsigned char val)
{
    wait_ibf_clear(0x10000UL);
    out_byte(KBD_DATA, val);
}

static unsigned int irq12_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ12_COUNT_OFF);
    return *p;
}

static void irq12_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ12_COUNT_OFF);
    *p = 0;
}

static void aux_capture_reset(void)
{
    unsigned char __far *cap = MK_FP(BDA_SEG, AUX_CAPTURE_OFF);
    unsigned char __far *idx = MK_FP(BDA_SEG, AUX_IDX_OFF);
    int i;
    for (i = 0; i < 4; i++) cap[i] = 0;
    *idx = 0;
}

static unsigned char aux_capture_byte(int i)
{
    unsigned char __far *cap = MK_FP(BDA_SEG, AUX_CAPTURE_OFF);
    return cap[i];
}

/* Allow the injected IRQ12 to land before reading back counters.
 * Same shape as S16's short_delay — see that file for rationale on
 * STI window + instruction boundary. */
static void short_delay(void)
{
    volatile unsigned int i;
    for (i = 0; i < 4000; i++) { /* spin */ }
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[AUXTEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    unsigned long saved_isr;
    unsigned int  irq_before, irq_after;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — force-enable aux + IRQ12 (write-only) =====
     *
     * Write command byte = 0x47 (IRQ1 + IRQ12 + SYS + xlat, both
     * clocks enabled).  Forced rather than read-then-modify so this
     * sequence works on native QEMU too, whose kbd_throttle_timer
     * defers OBF for controller-command responses (see S16 lesson).
     * Then 0xA8 (enable aux clock) as a redundant explicit enable —
     * BIOS POST sometimes leaves the aux clock disabled even when
     * cmd_byte's bit 5 says otherwise on Bochs and ours. */
    send_cmd(KBD_CMD_WRCMDB);
    send_data(CMD_BYTE_VAL);
    send_cmd(KBD_CMD_MOUSE_EN);
    log_tag("cmd_byte_forced"); log_hex8(CMD_BYTE_VAL); log_str("\n");

    /* ===== Phase B — single aux byte self-inject ===== */

    aux_capture_reset();
    irq12_count_reset();

    saved_isr = install_ivt_cs(IRQ12_VECTOR, (unsigned int)aux_irq12_isr);

    irq_before = irq12_count_read();
    send_cmd(KBD_CMD_WRAUX_OBUF);
    send_data(0xFA);
    short_delay();
    irq_after = irq12_count_read();

    log_tag("phaseB_inject_FA"); log_str("count_delta=");
    log_dec(irq_after - irq_before);
    log_str(" captured=");
    log_hex8(aux_capture_byte(0));
    log_str(" ");
    log_pass((irq_after - irq_before) == 1 &&
             aux_capture_byte(0) == 0xFA);
    log_nl();

    /* ===== Phase C — batch inject 3 more aux bytes ===== */

    irq_before = irq12_count_read();

    send_cmd(KBD_CMD_WRAUX_OBUF); send_data(0xAA); short_delay();
    send_cmd(KBD_CMD_WRAUX_OBUF); send_data(0x55); short_delay();
    send_cmd(KBD_CMD_WRAUX_OBUF); send_data(0x33); short_delay();

    irq_after = irq12_count_read();

    log_tag("phaseC_inject_AA55_33"); log_str("count_delta=");
    log_dec(irq_after - irq_before);
    log_str(" captured=");
    log_hex8(aux_capture_byte(1));
    log_char(',');
    log_hex8(aux_capture_byte(2));
    log_char(',');
    log_hex8(aux_capture_byte(3));
    log_str(" ");
    log_pass((irq_after - irq_before) == 3 &&
             aux_capture_byte(1) == 0xAA &&
             aux_capture_byte(2) == 0x55 &&
             aux_capture_byte(3) == 0x33);
    log_nl();

    log_tag("total_irq12"); log_dec(irq12_count_read());
    log_str(" "); log_pass(irq12_count_read() == 4); log_nl();

    /* ===== Cleanup ===== */
    restore_ivt(IRQ12_VECTOR, saved_isr);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
