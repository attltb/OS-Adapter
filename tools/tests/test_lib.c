/*
 * tools/tests/test_lib.c — bodies for the non-asm helpers declared in
 * test_lib.h.  Built as part of every Layer 2 .COM test target.
 */

#include "test_lib.h"

void log_char(char c)
{
    out_byte(DBG_E9, (unsigned char)c);
}

void log_str(const char *s)
{
    while (*s) { log_char(*s); s++; }
}

static void log_hex_nib(unsigned char n)
{
    log_char((char)(n < 10 ? '0' + n : 'a' + (n - 10)));
}

void log_hex8(unsigned char v)
{
    log_hex_nib((unsigned char)((v >> 4) & 0x0F));
    log_hex_nib((unsigned char)(v & 0x0F));
}

void log_hex16(unsigned int v)
{
    log_hex8((unsigned char)(v >> 8));
    log_hex8((unsigned char)v);
}

void log_hex32(unsigned long v)
{
    log_hex16((unsigned int)(v >> 16));
    log_hex16((unsigned int)v);
}

void log_dec(unsigned int v)
{
    char buf[8];
    int n = 0;
    if (v == 0) { log_char('0'); return; }
    while (v) { buf[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n--) log_char(buf[n]);
}

void log_pass(int ok)
{
    log_str(ok ? "PASS" : "FAIL");
}

void log_nl(void)
{
    log_char('\n');
}

/* ---------------------------------------------------------------------
 * 86Box Unit Tester client — see test_lib.h.
 * --------------------------------------------------------------------- */

int ut_arm(void)
{
    /* The activation literal must reach port 0x80 as an uninterrupted run:
     * an IRQ handler that does its own `out 0x80` bus delay mid-sequence
     * would reset the emulator's matcher. */
    irq_off();
    out_byte(0x80, '8');
    out_byte(0x80, '6');
    out_byte(0x80, 'B');
    out_byte(0x80, 'o');
    out_byte(0x80, 'x');
    out_byte(0x80, (unsigned char)(UT_IOBASE & 0xFF));
    out_byte(0x80, (unsigned char)(UT_IOBASE >> 8));
    irq_on();

    return in_byte(UT_IOBASE) != 0xFF;
}

void ut_settle(unsigned int frames)
{
    while (frames--) {
        /* 0x3DA bit 3 = vertical retrace.  Wait for it to clear, then set,
         * so we always cross a whole frame boundary rather than returning
         * immediately when called during a retrace. */
        unsigned int guard = 0;
        while ((in_byte(0x3DA) & 0x08) && ++guard) ;
        guard = 0;
        while (!(in_byte(0x3DA) & 0x08) && ++guard) ;
    }
}

/* Send a command byte, then `n` data bytes. Returns 0 if the device did not
 * accept the command (unknown-command bit, or it never asked for data). */
static int ut_send(unsigned char cmd, const unsigned char *data, unsigned int n)
{
    unsigned char st;

    out_byte(UT_IOBASE, cmd);
    st = in_byte(UT_IOBASE);
    if (st & UT_ST_UNKNOWN) return 0;
    if (n && !(st & UT_ST_WANTS)) return 0;

    while (n--) out_byte(UT_IOBASE + 1, *data++);
    return 1;
}

int ut_capture(unsigned char monitor, unsigned int *dims)
{
    unsigned int i;

    if (!ut_send(0x01, &monitor, 1)) return 0;
    if (!(in_byte(UT_IOBASE) & UT_ST_DATA)) return 0;

    for (i = 0; i < 6; i++) {
        unsigned int lo = in_byte(UT_IOBASE + 1);
        unsigned int hi = in_byte(UT_IOBASE + 1);
        dims[i] = lo | (hi << 8);
    }
    return 1;
}

int ut_crc(unsigned int w, unsigned int h, int x, int y, unsigned long *crc)
{
    unsigned char req[8];
    unsigned long v;
    unsigned int  i;

    req[0] = (unsigned char)w;        req[1] = (unsigned char)(w >> 8);
    req[2] = (unsigned char)h;        req[3] = (unsigned char)(h >> 8);
    req[4] = (unsigned char)x;        req[5] = (unsigned char)(((unsigned int)x) >> 8);
    req[6] = (unsigned char)y;        req[7] = (unsigned char)(((unsigned int)y) >> 8);

    if (!ut_send(0x03, req, 8)) return 0;
    if (!(in_byte(UT_IOBASE) & UT_ST_DATA)) return 0;

    v = 0;
    for (i = 0; i < 4; i++)
        v |= ((unsigned long)in_byte(UT_IOBASE + 1)) << (8 * i);
    *crc = v;
    return 1;
}

int ut_read_rect(unsigned int w, unsigned int h, int x, int y)
{
    unsigned char req[8];

    req[0] = (unsigned char)w;        req[1] = (unsigned char)(w >> 8);
    req[2] = (unsigned char)h;        req[3] = (unsigned char)(h >> 8);
    req[4] = (unsigned char)x;        req[5] = (unsigned char)(((unsigned int)x) >> 8);
    req[6] = (unsigned char)y;        req[7] = (unsigned char)(((unsigned int)y) >> 8);

    if (!ut_send(0x02, req, 8)) return 0;
    return (in_byte(UT_IOBASE) & UT_ST_DATA) != 0;
}

/* A plain loop, not `rep insb`: these .COMs build for -0 (8086) and the string
 * form needs 186+.  It costs nothing that matters — in_byte inlines to a single
 * `in al, dx`, and the port access itself dominates either way (on our axis
 * each one is a VM exit, so the loop overhead is noise beside it). */
void ut_read_bytes(unsigned char *buf, unsigned int n)
{
    while (n--)
        *buf++ = in_byte(UT_IOBASE + 1);
}

void halt_guest(void)
{
    /* ★TSC_RESUME 먼저 — 앞에서 가상 시간을 멈춘 COM 도 풀린 채 끝나게 한다 (자기검사형
     * COM(`*sem`)은 여기서 끝난다).  pause 가 없었으면 VMM 쪽은 no-op 이다
     * (tsc_pause_end 의 unbalanced 분기). */
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    for (;;) {
        /* Native-axis fallback — keep-alive while the external timeout
         * (test harness) decides to kill QEMU.  log_char with NUL keeps
         * the host log file growable as proof-of-life. */
        out_byte(DBG_E9, 0);
    }
}
