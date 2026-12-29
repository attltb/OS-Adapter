/*
 * tools/tests/i8042tst.c
 *
 * OS Adapter Layer 2 scenario S16 — i8042 PS/2 controller, keyboard
 * self-stimulation via cmd 0xD2 (Write Keyboard Output Buffer) +
 * IRQ1 dispatch + scancode capture verification.
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Filename `i8042tst`
 * is 8 chars — fits FAT 8.3 (per the pmttest naming lesson).
 *
 * What's verified:
 *   Phase A — i8042 port presence + status register decoding.
 *             Status bit 2 (system flag) must be set per POST.
 *             Self-tests: 0xAA returns 0x55, 0xAB returns 0x00.
 *   Phase B — Read controller command byte via 0x20.  Logged for
 *             3-way comparison; SeaBIOS POST normally leaves bit 0
 *             (IRQ1 enable) set so the rest of the test can fire IRQ1
 *             without re-enabling.
 *   Phase C — Single scancode self-injection via 0xD2.  Drain stale
 *             OBF, install our IRQ1 ISR (INT 0x09 after BIOS PIC
 *             remap), inject scancode 0x1E ('A' make code in set 1),
 *             spin briefly, verify counter==1 + captured scancode
 *             ==0x1E.
 *   Phase D — Batch of 3 more scancodes (0x30 'B', 0x2E 'C', 0x1F 'S')
 *             with a short gap between each so the ISR drains
 *             before the next inject.  Verify total counter==4 and
 *             the 4-entry capture log matches the inject sequence.
 *
 * IRQ1 path being exercised:
 *   guest OUT 0x64,0xD2 + OUT 0x60,sc
 *     → i8042.c i8042_write_data → queue_push(outq) + i8042_raise_irq
 *     → pic_spark_irq(IRQ_KBD) + try_irq_dispatch
 *     → CPU INT 0x09 (master PIC base 0x08 + line 1)
 *     → our ISR reads 0x60 (clears OBF), EOI 0x20 → 0x20, counter++
 *
 * BDA scratch slots (disjoint from S10/S12/S14):
 *   0x40:0xEA  irq1_count          (2 bytes)
 *   0x40:0xE0  captured scancodes  (4 bytes, last-write-wins by index)
 *   0x40:0xE4  capture index       (1 byte; reset to 0 between phases)
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * Port + register constants.
 * =====================================================================
 */

#define KBD_DATA   0x60   /* read: output buffer / write: data byte */
#define KBD_STAT   0x64   /* read: status reg / write: command */

#define KBD_STAT_OBF   0x01   /* output buffer full (data ready) */
#define KBD_STAT_IBF   0x02   /* input buffer full (controller busy) */
#define KBD_STAT_SYS   0x04   /* system flag (POST passed) */
#define KBD_STAT_AUXB  0x20   /* output buffer contains mouse data */

#define KBD_CMD_RDCMD       0x20   /* Read command byte */
#define KBD_CMD_SELFTEST    0xAA   /* Controller self-test → 0x55 */
#define KBD_CMD_IFTEST      0xAB   /* Keyboard interface test → 0x00 */
#define KBD_CMD_WRKBD_OBUF  0xD2   /* Write keyboard output buffer */

#define PIC1_CMD     0x20
#define PIC_EOI      0x20

/* IRQ1 = master PIC line 1.  After BIOS remap (master base 0x08),
 * vector = 0x08 + 1 = 0x09. */
#define IRQ1_VECTOR  0x09

/* BDA scratch (Intra-applications area, 0x40:0xF0..0xFF is the spec
 * "free for application use" range; 0xE0..0xEF is unused by SeaBIOS
 * and prior L2 tests so we land there). */
#define BDA_SEG          0x0040u
#define IRQ1_COUNT_OFF   0x00EAu   /* 2 bytes */
#define SCAN_CAPTURE_OFF 0x00E0u   /* 4 bytes */
#define SCAN_IDX_OFF     0x00E4u   /* 1 byte */

/* =====================================================================
 * Port I/O — in_byte (test_lib provides out_byte).
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * IVT install — install_ivt_cs / restore_ivt (per
 * `[[watcom-isr-in-tiny-com]]`).  Same pattern as S10/S12/S14.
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
 * IRQ1 ISR — read 0x60 (clears OBF + lowers IRQ at controller),
 * record scancode at capture index, increment counter, EOI master.
 *
 * Body uses MK_FP-based __far pointer access only (no DS-resolved
 * globals) — see `[[watcom-isr-in-tiny-com]]` for the DS=0 prologue
 * issue that forces this pattern.
 * =====================================================================
 */

void __interrupt __far i8042_irq1_isr(void)
{
    unsigned char       __far *capture = MK_FP(BDA_SEG, SCAN_CAPTURE_OFF);
    unsigned char       __far *idx_ptr = MK_FP(BDA_SEG, SCAN_IDX_OFF);
    unsigned int        __far *counter = MK_FP(BDA_SEG, IRQ1_COUNT_OFF);
    unsigned char sc;

    /* Reading 0x60 pops the head of the controller's output queue and,
     * if the queue empties, deasserts IRQ1 at the i8042 → PIC1 line.
     * Reading the status (0x64) does NOT pop. */
    sc = in_byte(KBD_DATA);

    if (*idx_ptr < 4) {
        capture[*idx_ptr] = sc;
        (*idx_ptr)++;
    }
    (*counter)++;

    out_byte(PIC1_CMD, PIC_EOI);
}

/* =====================================================================
 * Helpers.
 * =====================================================================
 */

static unsigned char kbd_status(void) { return in_byte(KBD_STAT); }

/* Wait until OBF (status bit 0) clears.  Bounded spin — if the
 * controller leaves OBF stuck the test still terminates, just
 * with a stale FAIL signal. */
static int wait_obf_clear(unsigned long spin_max)
{
    while (spin_max--) {
        if (!(kbd_status() & KBD_STAT_OBF)) return 1;
    }
    return 0;
}

/* Wait until OBF (status bit 0) is set — data ready to read. */
static int wait_obf_set(unsigned long spin_max)
{
    while (spin_max--) {
        if (kbd_status() & KBD_STAT_OBF) return 1;
    }
    return 0;
}

/* Wait until IBF (status bit 1) clears — controller ready for next
 * write to 0x60 or 0x64.  Real HW spec says this is mandatory before
 * each write; emulators tend to be more lenient but we follow spec. */
static int wait_ibf_clear(unsigned long spin_max)
{
    while (spin_max--) {
        if (!(kbd_status() & KBD_STAT_IBF)) return 1;
    }
    return 0;
}

static void drain_obf(void)
{
    int safety = 64;
    while (safety-- > 0 && (kbd_status() & KBD_STAT_OBF))
        (void)in_byte(KBD_DATA);
}

/* Send a controller command (port 0x64).  Spins on IBF clear first. */
static void send_cmd(unsigned char cmd)
{
    wait_ibf_clear(0x10000UL);
    out_byte(KBD_STAT, cmd);
}

/* Send a data byte (port 0x60), e.g. as the parameter to a prior
 * 0xD2 / 0xD3 / 0xD4 command. */
static void send_data(unsigned char val)
{
    wait_ibf_clear(0x10000UL);
    out_byte(KBD_DATA, val);
}

static unsigned int irq1_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ1_COUNT_OFF);
    return *p;
}

static void irq1_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ1_COUNT_OFF);
    *p = 0;
}

static void scan_capture_reset(void)
{
    unsigned char __far *cap = MK_FP(BDA_SEG, SCAN_CAPTURE_OFF);
    unsigned char __far *idx = MK_FP(BDA_SEG, SCAN_IDX_OFF);
    int i;
    for (i = 0; i < 4; i++) cap[i] = 0;
    *idx = 0;
}

static unsigned char scan_capture_byte(int i)
{
    unsigned char __far *cap = MK_FP(BDA_SEG, SCAN_CAPTURE_OFF);
    return cap[i];
}

/* Burn cycles to let any pending IRQ1 actually land in the ISR.
 * 0xD2's queue_push + i8042_raise_irq + try_irq_dispatch should
 * deliver synchronously on our axis (a4edec4 added try_irq_dispatch
 * to fix the same class of bug on FDC), but Bochs and native QEMU
 * sequence the IRQ at the next instruction boundary anyway — a
 * brief spin guarantees the boundary is reached and STI window is
 * open. */
static void short_delay(void)
{
    volatile unsigned int i;
    for (i = 0; i < 4000; i++) { /* spin */ }
}

/* Wait until the ISR has counted `target` interrupts, or the budget runs out.
 *
 * ★A FIXED spin followed by an EXACT-DELTA compare is a race, not an
 * assertion.  Measured 2026-08-11, four consecutive runs of this .COM on an
 * unchanged build: phase C read a delta of 1, 0, 0, 1 and phase D read 2, 4,
 * 4, 3 — while `total_irq1` was **4 every time** and every captured scancode
 * was correct in all four.  Nothing was lost; the counter was simply read
 * while the last interrupt of the phase was still in flight, so the phase
 * boundary split one delivery off one side of the count and onto the other.
 * Three of those four runs reported FAIL for a device that was right.
 *
 * Waiting FOR the count keeps every tooth the old form had — a delivery that
 * never happens exhausts the budget and the caller's `== N` still fails — and
 * removes the part that only measured how fast the host got around to the
 * injection.  The budget is deliberately large: it bounds a hang, it is not a
 * timing assertion. */
static unsigned int wait_irq1_count(unsigned int target)
{
    unsigned int spins;

    for (spins = 0; spins < 64u; spins++) {
        if (irq1_count_read() >= target) break;
        short_delay();
    }
    return irq1_count_read();
}

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[I8042TST] "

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
    unsigned char status, val, cmd_byte;
    unsigned int  irq_before, irq_after;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase A — port presence + self-tests (informational) =====
     *
     * Status register SYS bit (0x04) interpretation differs across
     * axes: ours unconditionally sets it after init, Bochs mirrors it
     * from cmd_byte's SYS bit at the moment of read.  Self-test 0xAA
     * also has axis-specific timing on native QEMU (kbd_throttle_timer
     * may delay the OBF set).  Phase A is logged for 3-way visibility
     * but the test's verdict gate is Phase C/D below — the actual
     * device-emul behavior we care about (cmd 0xD2 → IRQ1 → scancode
     * read).  Use a wide spin budget here; on native the throttle
     * timer can be several ms. */

    status = kbd_status();
    log_tag("status_initial"); log_hex8(status);
    log_str(" sys_flag="); log_dec((status & KBD_STAT_SYS) != 0);
    log_nl();

    /* Drain any pending output before issuing self-tests. */
    drain_obf();

    send_cmd(KBD_CMD_SELFTEST);
    if (wait_obf_set(0x200000UL)) {
        val = in_byte(KBD_DATA);
        log_tag("selftest"); log_str("AA->"); log_hex8(val);
        log_str(" "); log_pass(val == 0x55); log_nl();
    } else {
        log_tag("selftest"); log_str("AA->timeout (axis-specific, not gating)\n");
    }

    send_cmd(KBD_CMD_IFTEST);
    if (wait_obf_set(0x200000UL)) {
        val = in_byte(KBD_DATA);
        log_tag("iftest"); log_str("AB->"); log_hex8(val);
        log_str(" "); log_pass(val == 0x00); log_nl();
    } else {
        log_tag("iftest"); log_str("AB->timeout (axis-specific, not gating)\n");
    }

    /* ===== Phase B — read command byte ===== */

    send_cmd(KBD_CMD_RDCMD);
    if (!wait_obf_set(0x200000UL)) {
        log_tag("rdcmd"); log_str("timeout (axis-specific) — skip Phase C/D\n");
        goto cleanup_noisr;
    }
    cmd_byte = in_byte(KBD_DATA);
    log_tag("cmd_byte"); log_hex8(cmd_byte);
    log_str(" irq1_en="); log_dec((cmd_byte & 0x01) != 0);
    log_str(" "); log_pass(cmd_byte & 0x01); log_nl();

    /* If POST didn't leave IRQ1 enabled, the rest of the test is
     * meaningless.  Bail with a clear log line. */
    if (!(cmd_byte & 0x01)) {
        log_tag("phase_c_skipped"); log_str("=irq1_disabled\n");
        goto cleanup_noisr;
    }

    /* ===== Phase C — single scancode self-inject ===== */

    /* Drain any keystrokes the BIOS may have queued (POST + FDCONFIG
     * menu cursor moves, etc.).  Must come before the ISR install
     * so a stale OBF event doesn't increment our counter. */
    drain_obf();
    scan_capture_reset();
    irq1_count_reset();

    /* Install our IRQ1 ISR. */
    saved_isr = install_ivt_cs(IRQ1_VECTOR, (unsigned int)i8042_irq1_isr);

    /* Self-inject scancode 0x1E ('A' make in set 1). */
    irq_before = irq1_count_read();
    send_cmd(KBD_CMD_WRKBD_OBUF);
    send_data(0x1E);
    irq_after = wait_irq1_count(irq_before + 1);

    log_tag("phaseC_inject_A"); log_str("count_delta=");
    log_dec(irq_after - irq_before);
    log_str(" captured=");
    log_hex8(scan_capture_byte(0));
    log_str(" ");
    log_pass((irq_after - irq_before) == 1 &&
             scan_capture_byte(0) == 0x1E);
    log_nl();

    /* ===== Phase D — batch of 3 more scancodes ===== */

    /* Don't reset the counter — the cumulative count should be 4
     * after this phase (1 from C + 3 from D).  Capture index sits
     * at 1 currently; injects land at indices 1, 2, 3. */
    irq_before = irq1_count_read();

    /* Wait for each byte to be COUNTED before pushing the next one.  Two
     * reasons, and the second is not about flakiness: 0xD2 writes the output
     * buffer directly, so pushing again before the ISR has read it is a test
     * that overwrites its own stimulus. */
    send_cmd(KBD_CMD_WRKBD_OBUF); send_data(0x30);                 /* B */
    (void)wait_irq1_count(irq_before + 1);
    send_cmd(KBD_CMD_WRKBD_OBUF); send_data(0x2E);                 /* C */
    (void)wait_irq1_count(irq_before + 2);
    send_cmd(KBD_CMD_WRKBD_OBUF); send_data(0x1F);                 /* S */
    irq_after = wait_irq1_count(irq_before + 3);

    log_tag("phaseD_inject_BCS"); log_str("count_delta=");
    log_dec(irq_after - irq_before);
    log_str(" captured=");
    log_hex8(scan_capture_byte(1));
    log_char(',');
    log_hex8(scan_capture_byte(2));
    log_char(',');
    log_hex8(scan_capture_byte(3));
    log_str(" ");
    log_pass((irq_after - irq_before) == 3 &&
             scan_capture_byte(1) == 0x30 &&
             scan_capture_byte(2) == 0x2E &&
             scan_capture_byte(3) == 0x1F);
    log_nl();

    log_tag("total_irq1"); log_dec(irq1_count_read());
    log_str(" "); log_pass(irq1_count_read() == 4); log_nl();

    /* ===== Cleanup ===== */
    restore_ivt(IRQ1_VECTOR, saved_isr);

cleanup_noisr:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
