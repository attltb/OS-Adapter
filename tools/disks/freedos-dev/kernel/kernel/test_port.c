/****************************************************************/
/*                                                              */
/*                         test_port.c                          */
/*                                                              */
/*  OS Adapter guest test primitives — implementation.            */
/*  See test_port.h for API + wire protocol notes.              */
/*                                                              */
/*  Depends only on OpenWatcom inline asm (#pragma aux); no     */
/*  FreeDOS kernel internals, so this file is self-contained    */
/*  and safe to call from any stage after the kernel enters     */
/*  C code.                                                     */
/****************************************************************/

#include "portab.h"
#include "test_port.h"

/* --- Port I/O via OpenWatcom #pragma aux ------------------ */

static void out_byte(unsigned int port, unsigned char val);
#pragma aux out_byte = \
    "out dx, al"        \
    parm [dx] [al]      \
    modify exact [];

static void out_word(unsigned int port, unsigned int val);
#pragma aux out_word = \
    "out dx, ax"        \
    parm [dx] [ax]      \
    modify exact [];

/* --- Primitives ------------------------------------------- */

void tp_log_char(unsigned char c)
{
    out_byte(0x00E9, c);
}

void tp_break(void)
{
    out_word(0x8A00, 0x8AE0);
}

void tp_snapshot_now(void)
{
    out_word(0x8A00, 0x8AE1);
}

/* --- Logging helpers -------------------------------------- */

void tp_log_str(const char *s)
{
    if (s == 0) return;
    while (*s) {
        tp_log_char((unsigned char)*s);
        ++s;
    }
}

STATIC CONST char hex_digits[] = "0123456789ABCDEF";

void tp_log_hex8(unsigned char v)
{
    tp_log_char((unsigned char)hex_digits[(v >> 4) & 0x0F]);
    tp_log_char((unsigned char)hex_digits[v & 0x0F]);
}

void tp_log_hex16(unsigned int v)
{
    tp_log_hex8((unsigned char)(v >> 8));
    tp_log_hex8((unsigned char)(v & 0xFF));
}

void tp_log_hex32(unsigned long v)
{
    tp_log_hex16((unsigned int)(v >> 16));
    tp_log_hex16((unsigned int)(v & 0xFFFF));
}

void tp_log_dec(int v)
{
    char buf[8];
    int  i;
    int  neg = 0;

    if (v < 0) { neg = 1; v = -v; }
    i = 0;
    do {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0 && i < (int)sizeof(buf));
    if (neg) tp_log_char('-');
    while (i > 0) tp_log_char((unsigned char)buf[--i]);
}

/* --- Test framework state --------------------------------- */
/* Single-flight: tests run sequentially, one at a time.      */

STATIC CONST char *tp_cur_name = 0;
STATIC int         tp_cur_failures = 0;

/* Pending-restore ring for tp_install_isr/tp_restore_isr pairing.
 * 8 slots is plenty — a single L1 test rarely hooks more than one or
 * two vectors (INT 08h for PIT, INT 09h for i8042, etc).  Install
 * without matching restore at tp_test_end() is recorded as FAIL.   */
#define TP_MAX_ISR_SLOTS 8
typedef struct {
    unsigned int vec;     /* vector number, 0xFF when slot empty */
    unsigned int seg;     /* saved original handler segment */
    unsigned int off;     /* saved original handler offset */
} tp_isr_slot_t;
STATIC tp_isr_slot_t tp_isr_slots[TP_MAX_ISR_SLOTS];

STATIC void tp_isr_slots_clear(void)
{
    int i;
    for (i = 0; i < TP_MAX_ISR_SLOTS; i++)
        tp_isr_slots[i].vec = 0xFF;
}

void tp_test_begin(const char *name)
{
    tp_cur_name = name;
    tp_cur_failures = 0;
    tp_isr_slots_clear();
    tp_log_str("[TEST BEGIN] ");
    tp_log_str(name != 0 ? name : "(null)");
    tp_log_char('\n');
    /* BEFORE snapshot — host dumps canonical state to log. */
    tp_snapshot_now();
}

void tp_test_end(void)
{
    int i;
    int leaked_isr = 0;

    /* Any ISR installed but not restored is a leak by construction. */
    for (i = 0; i < TP_MAX_ISR_SLOTS; i++) {
        if (tp_isr_slots[i].vec != 0xFF) {
            ++tp_cur_failures;
            ++leaked_isr;
            tp_log_str("[ASSERT FAIL] ");
            tp_log_str(tp_cur_name != 0 ? tp_cur_name : "(null)");
            tp_log_str(": unrestored ISR vec=0x");
            tp_log_hex8((unsigned char)tp_isr_slots[i].vec);
            tp_log_char('\n');
        }
    }

    tp_log_str("[TEST END] ");
    tp_log_str(tp_cur_name != 0 ? tp_cur_name : "(null)");
    if (tp_cur_failures == 0) {
        tp_log_str(": PASS\n");
        /* AFTER snapshot — only when PASS: no point diffing against
         * a run whose verdict we already distrust.                  */
        tp_snapshot_now();
    } else {
        tp_log_str(": FAIL (");
        tp_log_dec(tp_cur_failures);
        tp_log_str(" assertion(s))\n");
    }
    tp_cur_name = 0;
    tp_cur_failures = 0;
    (void)leaked_isr;
}

void tp_assert(int cond, const char *label)
{
    if (cond) return;
    ++tp_cur_failures;
    tp_log_str("[ASSERT FAIL] ");
    tp_log_str(tp_cur_name != 0 ? tp_cur_name : "(null)");
    tp_log_str(": ");
    tp_log_str(label != 0 ? label : "(null)");
    tp_log_char('\n');
}

void tp_allow_delta(const char *cat, unsigned int off, unsigned int len)
{
    tp_log_str("[TP ALLOW] test=");
    tp_log_str(tp_cur_name != 0 ? tp_cur_name : "(null)");
    tp_log_str(" cat=");
    tp_log_str(cat != 0 ? cat : "(null)");
    tp_log_str(" off=0x");
    tp_log_hex16((unsigned int)off);
    tp_log_str(" len=");
    tp_log_dec((int)len);
    tp_log_char('\n');
}

/* --- IVT access (far pointers at 0000:vec*4) ---------------- */

void tp_install_isr(unsigned int vec,
                    unsigned int handler_seg,
                    unsigned int handler_off)
{
    unsigned int __far *ivt = (unsigned int __far *)0;  /* seg=0, off=0 */
    unsigned int slot;

    /* Find a free slot. */
    for (slot = 0; slot < TP_MAX_ISR_SLOTS; slot++) {
        if (tp_isr_slots[slot].vec == 0xFF) break;
    }
    if (slot == TP_MAX_ISR_SLOTS) {
        tp_log_str("[ASSERT FAIL] tp_install_isr: slot overflow\n");
        ++tp_cur_failures;
        return;
    }
    tp_isr_slots[slot].vec = vec;
    tp_isr_slots[slot].off = ivt[(vec * 2) + 0];
    tp_isr_slots[slot].seg = ivt[(vec * 2) + 1];

    disable();
    ivt[(vec * 2) + 0] = handler_off;
    ivt[(vec * 2) + 1] = handler_seg;
    enable();
}

void tp_restore_isr(unsigned int vec)
{
    unsigned int __far *ivt = (unsigned int __far *)0;
    int i;
    for (i = 0; i < TP_MAX_ISR_SLOTS; i++) {
        if (tp_isr_slots[i].vec == vec) {
            disable();
            ivt[(vec * 2) + 0] = tp_isr_slots[i].off;
            ivt[(vec * 2) + 1] = tp_isr_slots[i].seg;
            enable();
            tp_isr_slots[i].vec = 0xFF;
            return;
        }
    }
    tp_log_str("[ASSERT FAIL] tp_restore_isr: vec not installed 0x");
    tp_log_hex8((unsigned char)vec);
    tp_log_char('\n');
    ++tp_cur_failures;
}

void tp_abort(const char *msg)
{
    tp_log_str("[ABORT] ");
    tp_log_str(msg != 0 ? msg : "(null)");
    tp_log_char('\n');
    tp_break();
    for (;;) { /* do not return — harness is out of trust */ }
}

void tp_checkpoint(const char *name)
{
    tp_log_str("[CHK] ");
    tp_log_str(name != 0 ? name : "(null)");
    tp_log_char('\n');
}
