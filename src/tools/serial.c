#include "tools/serial.h"
#include "config/setup_cfg.h"
#include <stdlib.h>                     /* getenv */
/* No <ioport.h> here: the COM1 raw-port transmit moved behind the serial_hw_*
 * backend seam (§5.1 serial TRANSFORM) so this file stays platform-neutral. */

/* ================================================================== */
/* Log ring buffer                                                     */
/* ================================================================== */

static char   log_buf[SERIAL_LOG_SIZE];
static UINT8  log_src_buf[SERIAL_LOG_SIZE];   /* parallel source tags */
static UINT32 log_head;        /* Next write position */
static UINT32 log_total;       /* Total bytes written (saturates at UINT32_MAX) */

static void log_putc(char c, log_src_t src)
{
    UINT32 idx = log_head & (SERIAL_LOG_SIZE - 1);
    log_buf[idx]     = c;
    log_src_buf[idx] = (UINT8)src;
    log_head++;
    if (log_total < 0xFFFFFFFF)
        log_total++;
}

void serial_log_get(const char **out_buf, const UINT8 **out_src,
                    UINT32 *out_head, UINT32 *out_used)
{
    *out_buf  = log_buf;
    *out_src  = log_src_buf;
    *out_head = log_head;
    *out_used = (log_total < SERIAL_LOG_SIZE) ? log_total : SERIAL_LOG_SIZE;
}

void serial_log_clear(void)
{
    log_head  = 0;
    log_total = 0;
}

/* ================================================================== */
/* Init: 115200 baud, 8 data bits, no parity, 1 stop bit (8N1)       */
/* ================================================================== */

void serial_init(void)
{
    serial_hw_init();               /* COM1 UART bring-up — backend (§5.1) */
}

/* ================================================================== */
/* Output                                                             */
/* ================================================================== */

/* Route one byte through the per-port filter + sink policy.
 *
 * Per-port filter: bytes from guest debug ports 0xE9 / 0x402 are
 * silently dropped when the corresponding Setup toggle is off.
 * Hypervisor self output (LOG_SRC_HV) is never port-filtered.
 *
 * Sink policy: whatever survives the filter goes to COM1 hardware,
 * the in-memory log ring, or both, per Setup > Diagnostics > Debug
 * Output > Output Target.
 *
 * Before setup_cfg_init() runs (very early boot), setup_cfg_get()
 * returns NULL — fall back to "both ports enabled, both sinks" so
 * early traces aren't lost. */
/* ---- Consecutive-identical-line suppression -------------------------
 *
 * ★This exists to make our log and 86Box's THE SAME KIND OF ARTEFACT.
 *
 * 86Box has always collapsed repeats (86box.c pclog_ex: keeps the previous
 * formatted line, counts identical ones, and emits `*** N repeats ***` when the
 * line changes).  We emitted every line.  Two consequences, both measured
 * 2026-08-12 while diffing the same Award POST on both axes:
 *   · line counts are not comparable at all — the oracle's 1.65M lines covered
 *     MORE guest activity than our 5.0M, because one of its lines stood for
 *     98,370 of ours;
 *   · a tool that reads the oracle's log without expanding the marker silently
 *     loses those events, i.e. the comparison quietly measures a different
 *     stream than the one the guest ran.
 * So both axes now speak the same representation, byte-identical marker
 * included, and tools/io-axis-diff.py expands it on BOTH sides.
 *
 * Bonus, and the reason this sits at the byte funnel rather than in
 * debug_printf: a polling loop no longer drags the whole line through the COM1
 * sink thousands of times, which is what made instrumented runs on the
 * appliance axis crawl (that sink is an emulated UART, one byte at a time).
 *
 * Not locked, deliberately: this is the same funnel two threads could already
 * interleave inside today (observed as spliced lines in IO traces).  Line
 * buffering does not add a race, and taking a lock here would nest inside the
 * one debug_printf already holds.
 */
#define SERIAL_LINE_MAX 512
static char    line_cur[SERIAL_LINE_MAX];
static UINT32  line_len;
static log_src_t line_src;
static char    line_prev[SERIAL_LINE_MAX];
static UINT32  line_prev_len;
static UINT32  line_repeats;
static BOOLEAN line_suppress = TRUE;

void serial_log_repeat_suppress(BOOLEAN on) { line_suppress = on; }

/* Bulk bracket (serial.h §BULK).  A depth counter, not a flag: the repeat
 * marker is emitted from inside serial_line_flush, which a class trace reaches
 * through this same path, and a nested begin must not clear an outer one. */
static UINT32 bulk_depth;
void serial_bulk_begin(void) { bulk_depth++; }
void serial_bulk_end(void)   { if (bulk_depth) bulk_depth--; }

/* The raw sinks — everything below the suppression layer. */
static void serial_emit_raw(log_src_t src, char c)
{
    const setup_cfg_t *cfg = setup_cfg_get();
    debug_output_t mode = cfg ? cfg->debug_output : DEBUG_OUTPUT_BOTH;

    /* The bulk sink is a THIRD sink, not a variant of COM1 — when a backend has
     * one installed a class trace goes there and NOWHERE else.  Two reasons it
     * must sit above the debug_output switch rather than inside it:
     *   · `debug_output = log` means "the console keeps quiet", which is a
     *     reasonable thing to ask for WHILE tracing; routing bulk under the
     *     COM1 arm would make that setting silently discard the trace instead.
     *   · the ring is 128 KB and a trace wraps it in well under a second
     *     (measured 15k lines/s), so copying every byte into it buys nothing
     *     and costs a call per character.
     * No sink installed → returns FALSE and everything below behaves as before. */
    if (bulk_depth && serial_hw_bulk_tx(c))
        return;

    if (mode != DEBUG_OUTPUT_LOG)
        serial_hw_tx(c);            /* COM1 hardware sink — backend (§5.1) */
    if (mode != DEBUG_OUTPUT_COM1 || serial_hw_tx_nowhere())
        log_putc(c, src);           /* in-memory ring — platform-neutral */
}

static void serial_emit_str(log_src_t src, const char *s)
{
    while (*s) serial_emit_raw(src, *s++);
}

/* `*** N repeats ***` — the wording, spacing and placement are 86Box's, so the
 * two logs can be read (and expanded) by one rule.
 *
 * ★It must land in the SAME stream as the lines it counts.  The marker is emitted
 * when the next DIFFERENT line arrives, and that line can be a console line while
 * the run it closes was a class trace — the count would then go to the console and
 * the trace file would read as N distinct lines that are not there.  So the run
 * remembers which sink it belongs to (`line_bulk`) and the marker is forced back
 * onto it. */
static BOOLEAN line_bulk;        /* the buffered line came from a class trace */

static void serial_emit_repeats(log_src_t src)
{
    char num[12];
    int  n = 0;
    UINT32 v = line_repeats;
    if (v == 0) return;
    do { num[n++] = (char)('0' + (v % 10)); v /= 10; } while (v && n < 11);
    if (line_bulk) serial_bulk_begin();
    serial_emit_str(src, "*** ");
    while (n) serial_emit_raw(src, num[--n]);
    serial_emit_str(src, " repeats ***\n");
    if (line_bulk) serial_bulk_end();
    line_repeats = 0;
}

/* Same TEXT is not the same LINE if it came from the other sink — folding across
 * the boundary would move a console line into the trace file (or lose it). */
static BOOLEAN line_prev_bulk;

static BOOLEAN line_same_as_prev(void)
{
    if (line_len != line_prev_len) return FALSE;
    if (line_bulk != line_prev_bulk) return FALSE;
    for (UINT32 i = 0; i < line_len; i++)
        if (line_cur[i] != line_prev[i]) return FALSE;
    return TRUE;
}

static void serial_line_flush(void)
{
    if (line_len == 0) return;
    if (line_suppress && line_same_as_prev()) {
        line_repeats++;
        line_len = 0;
        return;
    }
    serial_emit_repeats(line_src);
    for (UINT32 i = 0; i < line_len; i++)
        serial_emit_raw(line_src, line_cur[i]);
    line_prev_len  = line_len;
    line_prev_bulk = line_bulk;
    for (UINT32 i = 0; i < line_len; i++)
        line_prev[i] = line_cur[i];
    line_len = 0;
}

/* Push out a pending `*** N repeats ***` (end of run, before a capture, or when
 * a reader is about to look at the ring).  86Box's marker only lands when the
 * NEXT different line arrives; this is the seam that lets us not inherit that. */
/* ★★게스트 E9 줄은 «통째로» 만든 뒤 넘긴다 (2026-09-12).
 *
 * 게스트는 한 글자씩 OUT 하고, 그 사이에 호스트 `[jit]` 통계 줄이 얼마든지 끼어든다.  아래
 * 「다른 writer 가 끼어들면 있던 것을 flush」규칙은 그때 게스트 줄을 **둘로 쪼갠다** —
 * `[testcpu] iret cksum=` + `[jit] …` + `0556e358`.  캠페인 판정기가 그 줄을 못 읽어
 * tcpuiret·tcpufpu·tcpufpx·tcpuretv 가 **거짓 FAIL** 로 찍혔다 (`JIT_STATS=1` 판).
 * ∴ E9 는 자기 버퍼에 모아 개행에서 한 줄로 넘긴다 — 호스트 줄은 종전대로 즉시 나간다. */
#define E9_LINE_MAX 512u
static char   e9_line[E9_LINE_MAX];
static UINT32 e9_len;
static BOOLEAN e9_replaying;     /* 모인 줄을 종전 경로로 넣는 중 — 다시 안 모은다 */
static void serial_putc_src_locked(log_src_t src, char c);
static void serial_e9_putc_locked(char c)
{
    if (e9_len < E9_LINE_MAX) e9_line[e9_len++] = c;
    if (c != '\n' && e9_len < E9_LINE_MAX) return;
    /* 한 줄이 찼다 — 종전 경로로 «연달아» 넣는다.  사이에 다른 writer 가 못 낀다 (락 안). */
    e9_replaying = TRUE;
    for (UINT32 i = 0; i < e9_len; i++) serial_putc_src_locked(LOG_SRC_E9, e9_line[i]);
    e9_replaying = FALSE;
    e9_len = 0;
}


void serial_log_flush(void)
{
    serial_log_lock();
    if (e9_len) {                    /* 개행 없이 끝난 게스트 줄 — 잃지 않는다 */
        e9_replaying = TRUE;
        for (UINT32 i = 0; i < e9_len; i++) serial_putc_src_locked(LOG_SRC_E9, e9_line[i]);
        e9_replaying = FALSE; e9_len = 0;
    }
    serial_line_flush();
    serial_emit_repeats(line_src);
    serial_log_unlock();
}

/* Body of serial_putc_src, run with the line-assembly lock held (serial.h).
 * Every writer funnels through here, so this is where the shared line state is
 * either consistent or spliced. */
static void serial_putc_src_locked(log_src_t src, char c)
{
    if (!line_suppress) {           /* stream straight through */
        serial_emit_raw(src, c);
        return;
    }
    if (src == LOG_SRC_E9 && !e9_replaying) { serial_e9_putc_locked(c); return; }

    /* A different writer mid-line: flush what we have rather than splicing two
     * sources into one comparable "line".  Sink counts as writer identity — a
     * class trace and a console line must not share one buffered line either. */
    BOOLEAN is_bulk = (bulk_depth != 0);
    if (line_len && (src != line_src || is_bulk != line_bulk))
        serial_line_flush();

    if (line_len == 0) {
        line_src  = src;
        line_bulk = is_bulk;
    }
    if (line_len < SERIAL_LINE_MAX)
        line_cur[line_len++] = c;

    if (c == '\n' || line_len == SERIAL_LINE_MAX)
        serial_line_flush();
}

void serial_putc_src(log_src_t src, char c)
{
    const setup_cfg_t *cfg = setup_cfg_get();

    /* Gate before the lock: these drop the byte outright and touch no shared
     * state, so there is nothing to serialize. */
    if (cfg) {
        if (src == LOG_SRC_E9  && !cfg->dbgport_e9_enabled)  return;
        if (src == LOG_SRC_402 && !cfg->dbgport_402_enabled) return;
    }

    serial_log_lock();
    serial_putc_src_locked(src, c);
    serial_log_unlock();
}

void serial_putc(char c) { serial_putc_src(LOG_SRC_HV, c); }

void serial_print(const char *s)
{
    while (*s) {
        if (*s == '\n')
            serial_putc('\r');
        serial_putc(*s++);
    }
}

void serial_print_src(log_src_t src, const char *s)
{
    while (*s) {
        if (*s == '\n')
            serial_putc_src(src, '\r');
        serial_putc_src(src, *s++);
    }
}

void serial_print_hex(UINT64 val)
{
    serial_print("0x");
    /* Skip leading zeros but always print at least one digit */
    BOOLEAN started = FALSE;
    for (int i = 60; i >= 0; i -= 4) {
        UINT8 nibble = (UINT8)((val >> i) & 0xF);
        if (nibble || started || i == 0) {
            serial_putc(nibble < 10 ? '0' + nibble : 'A' + nibble - 10);
            started = TRUE;
        }
    }
}

/* Fixed-width hex helpers -- match printf_screen_hex8/16/32 format */

static void serial_hex_fixed(UINT64 val, int digits)
{
    for (int i = (digits - 1) * 4; i >= 0; i -= 4) {
        UINT8 nibble = (UINT8)((val >> i) & 0xF);
        serial_putc(nibble < 10 ? '0' + nibble : 'A' + nibble - 10);
    }
}

void serial_print_hex8(UINT8 val)   { serial_hex_fixed(val, 2); }
void serial_print_hex16(UINT16 val) { serial_hex_fixed(val, 4); }
void serial_print_hex32(UINT32 val) { serial_hex_fixed(val, 8); }

void serial_print_dec(INT64 val)
{
    if (val < 0) {
        serial_putc('-');
        val = -val;
    }
    /* Max INT64 is 19 digits */
    char buf[20];
    int pos = 0;
    do {
        buf[pos++] = '0' + (int)(val % 10);
        val /= 10;
    } while (val > 0);
    /* Print in reverse */
    while (pos > 0)
        serial_putc(buf[--pos]);
}

/* ================================================================== */
/* printf — full format syntax                                         */
/*                                                                     */
/*   %[flags][width][.precision][length]conv                           */
/*                                                                     */
/*   flags    -  left-align                                            */
/*            +  emit '+' for non-negative signed                      */
/*            (space)  emit ' ' for non-negative signed                */
/*            #  alternate form: 0x prefix on x/X, leading 0 on o      */
/*            0  zero-pad (ignored if precision given on integer, or   */
/*               if '-' flag is set)                                   */
/*   width    integer (no '*')                                         */
/*   .precision integer; for integer convs = minimum digit count, for  */
/*               %s/%a = max characters to print                       */
/*   length   l / ll / h / hh / z / j / t / L — consumed and ignored;  */
/*            on x86_64 SysV every integer vararg slot is 64-bit so    */
/*            we read INT64 / UINT64 uniformly                          */
/*   conv     d, i  signed decimal                                     */
/*            u     unsigned decimal                                   */
/*            o     unsigned octal                                     */
/*            x, X  unsigned hex (lower / upper)                       */
/*            b     unsigned binary (extension)                        */
/*            c     character                                          */
/*            s, a  string (a = UEFI/EDK2 ASCII alias for s)           */
/*            p     pointer (auto 0x prefix, hex)                      */
/*            %     literal '%'                                        */
/* ================================================================== */

typedef struct {
    int     width;
    int     precision;     /* -1 = unspecified */
    UINT8   flag_minus;
    UINT8   flag_plus;
    UINT8   flag_space;
    UINT8   flag_hash;
    UINT8   flag_zero;
} fmt_spec_t;

static const char *parse_spec(const char *fmt, fmt_spec_t *s)
{
    s->width = 0;
    s->precision = -1;
    s->flag_minus = s->flag_plus = s->flag_space = s->flag_hash = s->flag_zero = 0;

    for (;;) {
        switch (*fmt) {
        case '-': s->flag_minus = 1; fmt++; continue;
        case '+': s->flag_plus  = 1; fmt++; continue;
        case ' ': s->flag_space = 1; fmt++; continue;
        case '#': s->flag_hash  = 1; fmt++; continue;
        case '0': s->flag_zero  = 1; fmt++; continue;
        }
        break;
    }
    while (*fmt >= '0' && *fmt <= '9')
        s->width = s->width * 10 + (*fmt++ - '0');
    if (*fmt == '.') {
        fmt++;
        s->precision = 0;
        while (*fmt >= '0' && *fmt <= '9')
            s->precision = s->precision * 10 + (*fmt++ - '0');
    }
    while (*fmt == 'l' || *fmt == 'h' || *fmt == 'z' ||
           *fmt == 'j' || *fmt == 't' || *fmt == 'L')
        fmt++;
    return fmt;
}

/* Forward-ordered digit string for unsigned val.  Returns digit count
 * (≥ 1; '0' for val==0).  Buffer must be ≥ 64 bytes (binary worst case). */
static int u64_to_buf(UINT64 val, unsigned base, BOOLEAN upper, char *buf)
{
    if (val == 0) { buf[0] = '0'; return 1; }
    char tmp[64];
    const char *d = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    while (val) { tmp[n++] = d[val % base]; val /= base; }
    for (int i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    return n;
}

static void emit_pad(int n, char c)
{
    while (n-- > 0) serial_putc(c);
}

/* Emit a numeric conversion with sign + optional prefix + zero-padded
 * digit body, honoring width/precision/flags. */
static void emit_num(const fmt_spec_t *s, char sign,
                     const char *prefix, int prefix_len,
                     const char *digits, int digit_len)
{
    int sign_len = sign ? 1 : 0;

    /* Precision = minimum digits.  C99: when precision is given, '0' flag
     * is ignored.  Default precision for integers = 1. */
    int min_digits = (s->precision >= 0) ? s->precision : 1;
    int leading_zeros = (digit_len < min_digits) ? min_digits - digit_len : 0;
    /* When precision elides leading digit "0" and width zero-pads, only
     * the width's zeros count.  Standard behavior. */

    int core_len = sign_len + prefix_len + leading_zeros + digit_len;
    int pad = (s->width > core_len) ? s->width - core_len : 0;

    BOOLEAN zero_pad = s->flag_zero && s->precision < 0 && !s->flag_minus;

    if (!s->flag_minus && !zero_pad) emit_pad(pad, ' ');
    if (sign) serial_putc(sign);
    for (int i = 0; i < prefix_len; i++) serial_putc(prefix[i]);
    if (zero_pad) emit_pad(pad, '0');
    emit_pad(leading_zeros, '0');
    for (int i = 0; i < digit_len; i++) serial_putc(digits[i]);
    if (s->flag_minus) emit_pad(pad, ' ');
}

static void emit_str(const fmt_spec_t *s, const char *str)
{
    if (!str) str = "(null)";
    int len = 0;
    while (str[len]) len++;
    if (s->precision >= 0 && len > s->precision) len = s->precision;
    int pad = (s->width > len) ? s->width - len : 0;
    if (!s->flag_minus) emit_pad(pad, ' ');
    for (int i = 0; i < len; i++) serial_putc(str[i]);
    if (s->flag_minus) emit_pad(pad, ' ');
}

void serial_vprintf(const char *fmt, __builtin_va_list ap)
{
    while (*fmt) {
        if (*fmt != '%') {
            if (*fmt == '\n') serial_putc('\r');
            serial_putc(*fmt++);
            continue;
        }
        fmt++;

        fmt_spec_t s;
        fmt = parse_spec(fmt, &s);

        char digits[64];
        switch (*fmt) {
        case 'd':
        case 'i': {
            INT64 v = __builtin_va_arg(ap, INT64);
            char sign = 0;
            UINT64 uv;
            if (v < 0)              { sign = '-'; uv = (UINT64)(-v); }
            else if (s.flag_plus)   { sign = '+'; uv = (UINT64)v;    }
            else if (s.flag_space)  { sign = ' '; uv = (UINT64)v;    }
            else                    {              uv = (UINT64)v;    }
            int n = u64_to_buf(uv, 10, FALSE, digits);
            emit_num(&s, sign, "", 0, digits, n);
            break;
        }
        case 'u': {
            UINT64 uv = __builtin_va_arg(ap, UINT64);
            int n = u64_to_buf(uv, 10, FALSE, digits);
            emit_num(&s, 0, "", 0, digits, n);
            break;
        }
        case 'o': {
            UINT64 uv = __builtin_va_arg(ap, UINT64);
            int n = u64_to_buf(uv, 8, FALSE, digits);
            const char *prefix = (s.flag_hash && uv != 0) ? "0" : "";
            int plen = (s.flag_hash && uv != 0) ? 1 : 0;
            emit_num(&s, 0, prefix, plen, digits, n);
            break;
        }
        case 'x':
        case 'X': {
            UINT64 uv = __builtin_va_arg(ap, UINT64);
            BOOLEAN upper = (*fmt == 'X');
            int n = u64_to_buf(uv, 16, upper, digits);
            const char *prefix = (s.flag_hash && uv != 0)
                ? (upper ? "0X" : "0x") : "";
            int plen = (s.flag_hash && uv != 0) ? 2 : 0;
            emit_num(&s, 0, prefix, plen, digits, n);
            break;
        }
        case 'b': {
            UINT64 uv = __builtin_va_arg(ap, UINT64);
            int n = u64_to_buf(uv, 2, FALSE, digits);
            emit_num(&s, 0, "", 0, digits, n);
            break;
        }
        case 'p': {
            UINT64 uv = (UINT64)(UINTN)__builtin_va_arg(ap, void *);
            int n = u64_to_buf(uv, 16, FALSE, digits);
            /* Pointer always has 0x prefix regardless of '#' flag. */
            emit_num(&s, 0, "0x", 2, digits, n);
            break;
        }
        case 'c':
            serial_putc((char)__builtin_va_arg(ap, int));
            break;
        case 's':
        case 'a':
            emit_str(&s, __builtin_va_arg(ap, const char *));
            break;
        case '%':
            serial_putc('%');
            break;
        case '\0':
            return;
        default:
            serial_putc('%');
            serial_putc(*fmt);
            break;
        }
        fmt++;
    }
}

int engine_log_on(void)                  /* §engine-log — serial.h */
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGINE_LOG"); on = e && *e && *e != '0'; }
    return on;
}

void (serial_printf)(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    serial_vprintf(fmt, ap);
    __builtin_va_end(ap);
}
