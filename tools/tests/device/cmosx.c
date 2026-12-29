/*
 * tools/tests/cmosx.c
 *
 * OS Adapter Layer 2 scenario S45 — CMOS extended surface beyond S13.
 * Covers three CMOS / RTC behaviours:
 *
 *   0x1A HDD1 ext type        — uninstalled-drive readback (== 0x00)
 *   0x24-0x2C HDD1 geometry    — uninstalled-drive readback (9 bytes == 0)
 *   Status B AIE bit 5         — alarm match IRQ8 generation
 *
 * The "save/restore" ■구현 row in the same section is NOT exercised
 * here — cmos_save_to_disk is invoked only from the Setup UI; no
 * guest-observable trigger.  Deferred to a snapshot-based round.
 *
 * Phase A — Read 0x1A; verify == 0x00 (default HDD1 not present).
 * Phase B — Read 0x24..0x2C (9 bytes); verify all == 0x00.
 * Phase C — AIE alarm:
 *           1. Mask + reset IRQ8 counter, install ISR
 *           2. Write seconds/min/hour alarm regs all to 0xC0 (don't-care)
 *              → alarm matches every second per MC146818 datasheet
 *           3. Read Status C to clear any pending flags
 *           4. Enable AIE bit only in Status B (clear PIE/UIE/SET)
 *           5. Unmask IRQ8 at PIC2 line 0
 *           6. Spin ~3 seconds; expect IRQ8 to fire several times
 *           7. Cleanup: disable AIE, restore Status B, mask IRQ8
 *
 * 3-way comparison: CMOS RAM bytes 0x1A/0x24-0x2C should match across
 * axes for the same HDD topology (all axes see 1 primary master, no
 * primary slave → HDD1 fields 0).  AIE behavior should match — alarm
 * fires per 1-second update tick.  IRQ count itself may vary slightly
 * (~3 vs ~2-3) depending on exact timing of spin start relative to
 * the 1-Hz update boundary; we just require count >= 1 + AF set.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * CMOS / RTC ports
 * =====================================================================
 */

#define CMOS_INDEX  0x70
#define CMOS_DATA   0x71

/* NMI mask (bit 7 of index port) — OR in to every access. */
#define CMOS_NMI_MASK   0x80

/* RTC time/alarm registers */
#define RTC_SECONDS         0x00
#define RTC_SECONDS_ALARM   0x01
#define RTC_MINUTES         0x02
#define RTC_MINUTES_ALARM   0x03
#define RTC_HOURS           0x04
#define RTC_HOURS_ALARM     0x05

#define RTC_STATUS_A        0x0A
#define RTC_STATUS_B        0x0B
#define RTC_STATUS_C        0x0C
#define RTC_STATUS_D        0x0D

/* Status B bits */
#define RTC_B_DSE   0x01
#define RTC_B_24H   0x02
#define RTC_B_DM    0x04   /* Data Mode (0=BCD, 1=binary) */
#define RTC_B_SQWE  0x08
#define RTC_B_UIE   0x10
#define RTC_B_AIE   0x20
#define RTC_B_PIE   0x40
#define RTC_B_SET   0x80

/* Status C bits */
#define RTC_C_UF    0x10
#define RTC_C_AF    0x20
#define RTC_C_PF    0x40
#define RTC_C_IRQF  0x80

/* IRQ8 = slave PIC line 0.  After BIOS PIC remap (slave base 0x70),
 * vector = 0x70 + 0 = 0x70. */
#define IRQ8_VECTOR     0x70

#define PIC1_CMD    0x20
#define PIC2_CMD    0xA0
#define PIC1_DATA   0x21
#define PIC2_DATA   0xA1
#define PIC_EOI     0x20

/* BDA scratch — disjoint from S10/S12/S14/S16/S17/S41/S43/S44 */
#define BDA_SEG          0x0040u
#define IRQ8_COUNT_OFF   0x00FCu  /* 2 bytes */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

/* =====================================================================
 * IVT install — same pattern as S10/S16/S43/S44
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
 * IRQ8 ISR — read Status C to ack AF + clear IRQ at controller side,
 * EOI both PICs, increment BDA counter.
 * =====================================================================
 */

void __interrupt __far rtc_irq8_isr(void)
{
    unsigned int __far *counter = MK_FP(BDA_SEG, IRQ8_COUNT_OFF);

    /* Read Status C to clear AF/PF/UF/IRQF — critical, otherwise IRQ
     * stays asserted at the RTC and refires immediately. */
    out_byte(CMOS_INDEX, CMOS_NMI_MASK | RTC_STATUS_C);
    (void)in_byte(CMOS_DATA);

    /* EOI slave + master (IRQ8 = slave line 0, master line 2 cascade). */
    out_byte(PIC2_CMD, PIC_EOI);
    out_byte(PIC1_CMD, PIC_EOI);

    (*counter)++;
}

static unsigned int irq8_count_read(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ8_COUNT_OFF);
    return *p;
}

static void irq8_count_reset(void)
{
    unsigned int __far *p = MK_FP(BDA_SEG, IRQ8_COUNT_OFF);
    *p = 0;
}

/* =====================================================================
 * CMOS helpers — NMI-masked access (bit 7 of index)
 * =====================================================================
 */

static unsigned char cmos_read(unsigned char reg)
{
    out_byte(CMOS_INDEX, CMOS_NMI_MASK | reg);
    return in_byte(CMOS_DATA);
}

static void cmos_write(unsigned char reg, unsigned char val)
{
    out_byte(CMOS_INDEX, CMOS_NMI_MASK | reg);
    out_byte(CMOS_DATA, val);
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[CMOSX] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * Phases
 * =====================================================================
 */

static void phase_a_hdd1_ext_type(void)
{
    unsigned char v = cmos_read(0x1A);
    log_tag("hdd1_ext_type"); log_str("="); log_hex8(v);
    log_str(" "); log_pass(v == 0x00); log_nl();
}

static void phase_b_hdd1_geometry(void)
{
    unsigned char vals[9];
    int i;
    int all_zero = 1;

    for (i = 0; i < 9; i++) {
        vals[i] = cmos_read((unsigned char)(0x24 + i));
        if (vals[i] != 0x00) all_zero = 0;
    }

    log_tag("hdd1_geom"); log_str("=");
    for (i = 0; i < 9; i++) {
        log_hex8(vals[i]);
        if (i < 8) log_char(' ');
    }
    log_str(" "); log_pass(all_zero); log_nl();
}

static void phase_c_aie_alarm(void)
{
    unsigned char saved_b, status_c;
    unsigned long saved_isr;
    unsigned char saved_pic2;
    unsigned long spin;
    unsigned int  count;

    /* Save Status B for restoration */
    saved_b = cmos_read(RTC_STATUS_B);

    /* Install ISR.  Mask IRQ8 first so any pre-existing pending IRQ
     * stays latched (won't fire before we're ready). */
    saved_pic2 = in_byte(PIC2_DATA);
    out_byte(PIC2_DATA, saved_pic2 | 0x01);   /* mask IRQ8 (slave line 0) */
    /* Also ensure master cascade (line 2) is unmasked so slave can
     * reach the CPU once we unmask line 0. */
    out_byte(PIC1_DATA, in_byte(PIC1_DATA) & ~0x04);

    irq8_count_reset();
    saved_isr = install_ivt_cs(IRQ8_VECTOR, (unsigned int)rtc_irq8_isr);

    /* Set alarm registers to don't-care (top 2 bits set) — per
     * MC146818 datasheet, any byte with bits 7-6 != 0 matches any
     * current time value.  Together they make the alarm fire every
     * second-boundary update tick. */
    cmos_write(RTC_SECONDS_ALARM, 0xC0);
    cmos_write(RTC_MINUTES_ALARM, 0xC0);
    cmos_write(RTC_HOURS_ALARM,   0xC0);

    /* Clear any pending Status C flags */
    (void)cmos_read(RTC_STATUS_C);

    /* Enable AIE only — clear PIE/UIE/SET, keep 24h + DM as-is. */
    {
        unsigned char b = (saved_b & ~(RTC_B_PIE | RTC_B_UIE | RTC_B_SET))
                            | RTC_B_AIE;
        cmos_write(RTC_STATUS_B, b);
    }

    /* Unmask IRQ8 → alarm fires next 1-Hz update tick. */
    out_byte(PIC2_DATA, in_byte(PIC2_DATA) & ~0x01);

    /* Spin ~3 seconds.  Without a real sleep, use the BDA timer tick
     * counter at 0x40:6C — increments at 18.2 Hz.  3 sec ≈ 55 ticks. */
    {
        unsigned long __far *bda_tick = MK_FP(0x0040, 0x006C);
        unsigned long start = *bda_tick;
        spin = 0x4000000UL;
        while (spin--) {
            if ((unsigned long)(*bda_tick - start) >= 55UL) break;
            if (irq8_count_read() >= 2) break;   /* short-circuit when alarm fires twice */
        }
    }

    /* Disable AIE before reading count to avoid race with one more
     * fire while we cleanup. */
    cmos_write(RTC_STATUS_B, saved_b & ~(RTC_B_AIE | RTC_B_PIE | RTC_B_UIE));

    /* Status C should show AF=1 if an alarm fired since last read.
     * But the ISR reads Status C every fire, so AF is cleared.  We
     * read it again to capture the LATEST state. */
    status_c = cmos_read(RTC_STATUS_C);

    count = irq8_count_read();
    log_tag("aie_irq_count"); log_str("="); log_dec(count);
    log_str(" "); log_pass(count >= 1); log_nl();

    log_tag("aie_status_c_final"); log_str("="); log_hex8(status_c);
    log_nl();   /* No PASS on this — purely informational */

    /* Cleanup: mask IRQ8, restore Status B, restore ISR + PIC2 mask */
    out_byte(PIC2_DATA, in_byte(PIC2_DATA) | 0x01);
    cmos_write(RTC_STATUS_B, saved_b);
    restore_ivt(IRQ8_VECTOR, saved_isr);
    out_byte(PIC2_DATA, saved_pic2);
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    phase_a_hdd1_ext_type();
    phase_b_hdd1_geometry();
    phase_c_aie_alarm();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
