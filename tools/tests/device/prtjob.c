/*
 * tools/tests/device/prtjob.c
 *
 * The ESC/P 2 printer on LPT1 — docs/device/DESIGN-SERIAL-LPT.md §8.
 * Run with experiments/ini/ports/prtjob.ini (lpt1 = dot_matrix).
 *
 * Two jobs, so both ways a job ends are exercised:
 *   job 1 (port handshake, as a Windows/DOS driver does it):
 *     page 1 — text · ESC * 24-pin bit image · ESC ( U / ESC ( v paper moves ·
 *              ESC . run-length raster · FF
 *     page 2 — text · FF
 *     then >5 s of silence → the printer closes PRINT<n>.PDF on its own.
 *   job 2 (INT 17h, then DOS's PRN device on top of it):
 *     two text lines and no FF → >5 s idle → the half-printed page goes out
 *     and the job closes.
 * The host checks the PDFs (PRINTOUT/ in the run's machine folder); this side
 * only logs what the port said back.
 *
 * Build name is 6 chars (`prtjob`) — DOS 8.3.
 */

#include <i86.h>
#include <dos.h>
#include "test_lib.h"

#define TAG "[PRTJOB] "

static unsigned int g_base;
static unsigned int g_timeouts;

static unsigned int bda_word(unsigned int off)
{
    unsigned int __far *p = (unsigned int __far *)MK_FP(0x0040, off);
    return *p;
}

static unsigned long ticks(void)
{
    unsigned long __far *p = (unsigned long __far *)MK_FP(0x0040, 0x006C);
    return *p;
}

/* SPP handshake: wait for not-BUSY (status bit 7 = 1), data, STROBE pulse. */
static void put(unsigned char b)
{
    unsigned int spin = 0;
    while (!(in_byte(g_base + 1) & 0x80)) {
        if (++spin == 0) { g_timeouts++; break; }
    }
    out_byte(g_base, b);
    out_byte(g_base + 2, 0x0D);     /* SELECT IN · nINIT high · STROBE */
    out_byte(g_base + 2, 0x0C);
}

static void puts_lpt(const char *s)
{
    while (*s) put((unsigned char)*s++);
}

static void put16(unsigned int v)
{
    put((unsigned char)(v & 0xFF));
    put((unsigned char)(v >> 8));
}

static void bios_putc(unsigned char c, unsigned char *st)
{
    union REGS r;
    r.h.ah = 0x00;
    r.h.al = c;
    r.x.dx = 0;
    int86(0x17, &r, &r);
    *st = r.h.ah;
}

int main(void)
{
    unsigned int i, x;
    unsigned char st;
    unsigned long t0;

    log_str(TAG "begin");
    log_nl();

    g_base = bda_word(0x0008);
    log_str(TAG "base=");
    log_hex16(g_base);
    log_nl();
    if (!g_base) {
        log_str(TAG "end no-lpt");
        log_nl();
        halt_guest();
        return 0;
    }

    /* INIT pulse, then the printer's status as it idles. */
    out_byte(g_base + 2, 0x08);
    out_byte(g_base + 2, 0x0C);
    log_str(TAG "status=");
    log_hex8(in_byte(g_base + 1));
    log_nl();

    /* ---- job 1, page 1 ------------------------------------------------ */
    put(0x1B); put('@');
    puts_lpt("OS Adapter - ESC/P 2 printer test, page 1\r\n");
    put(0x1B); put('E');
    puts_lpt("Bold line.\r\n");
    put(0x1B); put('F');
    put(0x1B); put('4');
    puts_lpt("Italic line.\r\n");
    put(0x1B); put('5');
    puts_lpt("\r\nESC * 39 (24-pin 180 dpi) - a 2 inch ramp:\r\n");

    /* ESC * 39 n: 360 columns x 3 bytes — a triangle */
    put(0x1B); put('*'); put(39); put16(360);
    for (x = 0; x < 360; x++) {
        unsigned int h = (x * 24u) / 360u + 1;          /* dots from the bottom */
        unsigned long col = (h >= 24) ? 0xFFFFFFUL : (((1UL << h) - 1) & 0xFFFFFFUL);
        put((unsigned char)(col >> 16));
        put((unsigned char)(col >> 8));
        put((unsigned char)col);
    }
    puts_lpt("\r\n");

    /* unit 1/360", then 1/2 inch down */
    put(0x1B); put('('); put('U'); put16(1); put(10);
    put(0x1B); put('('); put('v'); put16(2); put16(180);
    puts_lpt("ESC . 1 (run-length raster, 360 dpi) - a 2 x 1/3 inch box with a diagonal:\r\n");

    /* ESC . 1 10 10 120 720: 120 rows of 720 dots = 90 bytes a row */
    put(0x1B); put('.'); put(1); put(10); put(10); put(120); put16(720);
    for (i = 0; i < 120; i++) {
        if (i < 3 || i >= 117) {                        /* top/bottom edge: one run */
            put((unsigned char)(257 - 90)); put(0xFF);
        } else {
            unsigned int d = (i * 720u) / 120u;         /* diagonal dot column */
            unsigned int k;
            put(89);                                    /* 90 literal bytes */
            for (k = 0; k < 90; k++) {
                unsigned char b = 0;
                if (k == 0)  b |= 0xE0;
                if (k == 89) b |= 0x07;
                if (k == d / 8) b |= (unsigned char)(0x80 >> (d % 8));
                put(b);
            }
        }
    }
    puts_lpt("\r\nAfter the raster.\r\n\f");

    /* ---- job 1, page 2 ------------------------------------------------ */
    puts_lpt("Page 2 of job 1.\r\n\f");

    log_str(TAG "job1 sent timeouts=");
    log_dec(g_timeouts);
    log_nl();

    /* >5 s idle: the printer ends job 1 by itself. */
    t0 = ticks();
    while (ticks() - t0 < 18UL * 7) { }

    /* ---- job 2: INT 17h, no form feed --------------------------------- */
    {
        static const char line[] = "Job 2 via INT 17h, no form feed.\r\n";
        unsigned char worst = 0;
        for (i = 0; line[i]; i++) {
            bios_putc((unsigned char)line[i], &st);
            if (st & 0x29) worst = st;                  /* timeout · I/O error · out of paper */
        }
        log_str(TAG "int17 worst=");
        log_hex8(worst);
        log_str(" last=");
        log_hex8(st);
        log_nl();
    }

    /* ---- job 2, DOS's PRN (handle 4) — what COPY x PRN / ECHO > PRN do ---- */
    {
        static const char line[] = "Job 2 line 2 via DOS PRN.\r\n";
        union REGS r;
        struct SREGS sr;
        segread(&sr);
        r.h.ah = 0x40;
        r.x.bx = 4;
        r.x.cx = sizeof line - 1;
        r.x.dx = (unsigned int)line;
        int86x(0x21, &r, &r, &sr);
        log_str(TAG "prn cf=");
        log_dec(r.x.cflag ? 1 : 0);
        log_str(" ax=");
        log_hex16(r.x.ax);
        log_nl();
    }

    /* >5 s idle again: job 2 ends by itself too, so the result does not hang on
     * how the harness takes the VMM down (its watchdog _exit()s). */
    t0 = ticks();
    while (ticks() - t0 < 18UL * 7) { }

    log_str(TAG "end");
    log_nl();
    halt_guest();
    return 0;
}
