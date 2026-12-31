#ifndef SERIAL_H
#define SERIAL_H

#include <efi.h>
#include "va_w64.h"

/* COM1 ports */
#define SERIAL_COM1_BASE  0x3F8
#define SERIAL_COM1_DATA  (SERIAL_COM1_BASE + 0)  /* Data register */
#define SERIAL_COM1_IER   (SERIAL_COM1_BASE + 1)  /* Interrupt Enable */
#define SERIAL_COM1_FCR   (SERIAL_COM1_BASE + 2)  /* FIFO Control */
#define SERIAL_COM1_LCR   (SERIAL_COM1_BASE + 3)  /* Line Control */
#define SERIAL_COM1_MCR   (SERIAL_COM1_BASE + 4)  /* Modem Control */
#define SERIAL_COM1_LSR   (SERIAL_COM1_BASE + 5)  /* Line Status */

/* LSR bits */
#define LSR_THRE  (1 << 5)  /* Transmit Holding Register Empty */

/* Initialize COM1: 115200 baud, 8N1 */
void serial_init(void);

/*
 * COM1 hardware-transmit backend seam (§5.1 serial TRANSFORM).
 *
 * The log ring + per-port filter + sink policy in serial.c are platform-neutral,
 * but the COM1 *hardware* sink is not: bare metal pokes the 16550 via raw I/O
 * ports (privileged `in`/`out`), which fault in Linux userspace.  So the hardware
 * transmit lives behind these two hooks:
 *   - bare metal (src/serial_hw_port.c): init the UART; poll LSR, then outb the byte.
 *   - Linux/KVM                        : write to the host tty (/dev/ttyS*) / stdio.
 * serial_init() calls serial_hw_init(); the COM1 sink in serial_putc_src() calls
 * serial_hw_tx().  The in-memory ring sink never touches ports, so it is unchanged.
 */
void serial_hw_init(void);
void serial_hw_tx(char c);
/* TRUE where that output is shown nowhere: a computer started with OS Adapter (kernel console = ttynull).
 * Setup offers no «Stdout» there, and a stored `com1` keeps the in-memory log too.
 * Also while the guest has the serial port that was our stdout (host/com_host.c). */
BOOLEAN serial_hw_tx_nowhere(void);
void    serial_hw_tx_set_nowhere(BOOLEAN on);

/*
 * Line-assembly lock — backend seam, and NOT the guest-device lock.
 *
 * The suppression layer in serial.c assembles one line at a time in file-scope
 * state (line_cur/line_len/line_src/line_bulk/bulk_depth/line_prev*).  The VMM is
 * multi-threaded (lock.h: vCPU thread services VMEXITs while timerfd / input /
 * audio_tick workers run), and every one of those threads can reach debug_printf.
 * Unserialized, a second writer appends into a half-built line and the flush emits
 * the splice as one record.
 *
 * ★It does not merely lose lines, it MANUFACTURES them.  Measured 2026-08-13 over
 * an 8.2M-line class-IO capture (win95-kor-realbios-gui, license -> COA):
 *
 *     [IO ] [f000:cdc[IO ] [128:535] outb(70, 80)     <- two lines spliced
 *
 * 135 such records.  A port histogram over that log reported accesses to 0x0700
 * and 0x0780 that no guest ever made — they are `outb(70, 80)` and `outb(70, 0)`
 * with the splice seam swallowed, and they land at plausible-looking addresses.
 * That is the same shape as the fb14/5ede garbage-address hunt, so an axis diff
 * built on this log invents device gaps to chase.  Silent corruption of the
 * evidence channel is worse than a slow one.
 *
 * Why not lock_acquire(): that is the coarse guest-device mutex, it is always
 * off (the per-device locks replaced it), and it guards device state rather
 * than the log.  The
 * debug_printf call site has always taken it — which is precisely why the
 * corruption was invisible: with the lock disabled that bracket is a no-op.
 * Instrumentation must not be hostage to a device-race knob, so this is its own
 * always-on lock, held only for the duration of one line.
 *
 * Must be recursive: serial_putc_src takes it per character while debug_printf
 * already holds it across the whole line, and serial_line_flush re-enters through
 * serial_emit_repeats.
 */
void serial_log_lock(void);
void serial_log_unlock(void);

/*
 * BULK sink — the class-trace flood, split off the console link (§5.1 too).
 *
 * A class trace is instrumentation, not the program talking, and the two have
 * volumes three orders of magnitude apart.  Measured 2026-08-12 with
 * `DBG_CLASSES=IO` on experiments/win95-kor-realbios-precd.ini: the COM1 sink
 * on the appliance is the host tty, which is the appliance kernel's
 * `console=ttyS0,115200` (appliance/grub.cfg) — an emulated 16550.  115200 baud
 * over our 34-byte average line is **339 lines/s**, and we measured ~360.  The
 * trace was not slow because of how much it says; it was pinned to a serial wire.
 * Same window, the oracle wrote 5.5M lines in 45 s (~122,000 lines/s) because
 * 86Box's log sink is `fopen`+`fprintf` on a plain file (86box.c:383,415) with no
 * link in between.  ∴ the trace must not go through COM1 at all.
 *
 * It cannot simply MOVE, though: `qrun status` / `qrun wait` and the SeaBIOS
 * banner watchdog read the boot markers off the same stdout, so relocating
 * everything would break verified tooling.  The split is therefore by KIND, not
 * by knob — debug_printf brackets its own emission with serial_bulk_begin/end,
 * and only those bytes are offered to the bulk sink.  The console keeps saying
 * exactly what it said before.
 *
 * serial_hw_bulk_tx returns FALSE when no bulk sink is installed, and the byte
 * falls back to COM1 — so a backend that does not implement one behaves as it
 * always did.
 */
void    serial_bulk_begin(void);
void    serial_bulk_end(void);
BOOLEAN serial_hw_bulk_tx(char c);
void    serial_hw_bulk_close(void);   /* 재-exec 직전: 버퍼를 비우고 닫는다 (reset.c) */

/* Log source tag for the in-memory ring buffer.  COM1 hardware stream
 * is untagged (just raw chars).  Default for serial_putc / serial_print*
 * is LOG_SRC_HV — guest debug port writers explicitly pass their own. */
typedef enum {
    LOG_SRC_HV   = 0,   /* hypervisor self */
    LOG_SRC_E9   = 1,   /* guest port 0xE9 (Bochs e9-hack) */
    LOG_SRC_402  = 2,   /* guest port 0x402 (QEMU debugcon, SeaBIOS) */
    LOG_SRC_CON_IN  = 3, /* debug-console typed command echo (ui_console) */
    LOG_SRC_CON_OUT = 4, /* debug-console command output (ui_console) */
    LOG_SRC_MACRO   = 5, /* Tools ▶ Input & Output Macro — the engine and the rules' log() (tools/macro.c) */
    LOG_SRC_KERNEL  = 6, /* bare metal: the Linux kernel's messages (host/kmsg.c) */
    /* future: LOG_SRC_COM1..4 when UART 16550 guest noted */
} log_src_t;

/* Write one character (blocks until TX buffer ready) — tagged LOG_SRC_HV */
void serial_putc(char c);

/* Same, but tagged with explicit source for the in-memory ring */
void serial_putc_src(log_src_t src, char c);

/* Write a null-terminated string */
void serial_print(const char *s);

/* Same, tagged with explicit source for the in-memory ring (per-byte tag). */
void serial_print_src(log_src_t src, const char *s);

/* Printf-like: print a hex number (variable width, no leading zeros) */
void serial_print_hex(UINT64 val);

/* Fixed-width hex output (with leading zeros, no "0x" prefix) */
void serial_print_hex8(UINT8 val);
void serial_print_hex16(UINT16 val);
void serial_print_hex32(UINT32 val);

/* Printf-like: print decimal number */
void serial_print_dec(INT64 val);

/* Minimal printf: %s %d %x %c %% */
void serial_printf(const char *fmt, ...);
#define serial_printf(...) (serial_printf)(OSA_VA_W64(__VA_ARGS__))   /* §va-w64 — 윈도우 C 빌드에서만 정수 인자를 넓힌다 */
/* §engine-log (12-20 user) — the engines' repeating report lines (JIT · HV · HYBRID): only with ENGINE_LOG=1.  Not for lines
 * printed once, for why the engine switched, nor for warnings. */
int engine_log_on(void);
#define engine_log(...) do { if (engine_log_on()) serial_printf(__VA_ARGS__); } while (0)

/* va_list form — for callers that forward their own varargs (e.g.
 * debug_printf wrapping serial output in a critical section). */
void serial_vprintf(const char *fmt, __builtin_va_list ap);

/* ================================================================== */
/* Log ring buffer                                                     */
/* ================================================================== */

/*
 * All serial output is also stored in a ring buffer.
 * On non-QEMU hardware, this buffer can be read back to display
 * the log on screen or save it to disk.
 */

/* Size of the log ring buffer (must be power of 2) */
/* ★128 KB 였다.  PRESENT_LOG 을 켜면 [present] 한 줄이 ~180 B 라 링이 «부팅
 * 줄을 통째로 밀어낸다» — 2026-08-19 실기 회수에서 [evdev]·[drm]·커넥터 줄이 전부
 * evict 됐고, 계측을 켠 채로는 초기화 로그를 볼 수 없다는 뜻이었다.  512 KB 로
 * 올려 4배를 번다 (log_buf + log_src_buf + meta.c 의 스테이징 = ~1.5 MB, VMM 에서
 * 무시할 수 있는 양).  근본책은 «부팅 서두를 고정» 하는 것이지만 그건 Host Log 의
 * 라인 인덱스까지 건드리는 별건이다. */
#define SERIAL_LOG_SIZE  (512 * 1024)

/*
 * Get a snapshot of the log buffer contents.
 *
 * out_buf:  pointer to the byte ring base (read-only).
 * out_src:  pointer to the parallel source-tag ring (one log_src_t per byte,
 *           stored as UINT8).  Same indexing as out_buf.
 * out_head: current write head (next byte to be written).
 * out_used: number of valid bytes in the buffer (min(total written, LOG_SIZE)).
 *
 * To read the log in order:
 *   start = (head - used) & (LOG_SIZE - 1)
 *   for i in 0..used-1:
 *     ch  = buf[(start + i) & (LOG_SIZE - 1)]
 *     src = src_buf[(start + i) & (LOG_SIZE - 1)]
 */
void serial_log_get(const char **out_buf, const UINT8 **out_src,
                    UINT32 *out_head, UINT32 *out_used);

/* Ring buffer 를 비운다 (head/total 을 0 으로).  바이트 자체는 다음 write
 * 시 덮어쓰기로 사라짐.  Host Log 앱의 Clear 액션이 사용. */
void serial_log_clear(void);

/* ---- Consecutive-identical-line suppression (86Box pclog mirror) ----
 *
 * Identical consecutive lines collapse into one `*** N repeats ***`, the same
 * representation 86Box's log has always used — so the two axes produce the same
 * kind of artefact and one rule expands both (tools/io-axis-diff.py).  Rationale
 * and the measurement that forced it: serial.c.
 *
 * serial_log_repeat_suppress(FALSE) streams every line (LOG_REPEATS=0).
 * serial_log_flush() pushes out a pending marker — call it before reading the
 * ring or at the end of a run, since a marker otherwise waits for the next
 * different line. */
void serial_log_repeat_suppress(BOOLEAN on);
void serial_log_flush(void);

#endif /* SERIAL_H */
