/*
 * tools/tests/test_lib.h
 *
 * Shared scaffolding for OS Adapter Layer 2 in-guest test .COMs.
 *
 * Wire protocol identical to src/guest/debug/guest_debug_port.h:
 *
 *   outb(0xE9, ch)            — LOG_CHAR — host appends to host.log /
 *                               bochs.log / build/native-dos.log.
 *   outw(0x8A00, 0x8AE0)      — BREAK   — halt; host treats as test end.
 *
 * Build model: OpenWatcom 16-bit tiny .COM (wcc -ms + wlink format dos
 * com).  Helpers compile into test_lib.obj and link with each test's
 * own .obj; pragma-aux helpers (out_byte / out_word / read_ds) inline
 * at every call site so test_lib.obj only carries the non-asm bodies
 * (log_str / log_hex8 / ...).
 *
 * Convention for the log lines themselves:
 *
 *   [<TESTTAG>] <key>=<value> [...]                       — one per check
 *   [<TESTTAG>] begin                                     — first line
 *   [<TESTTAG>] end                                       — last line before halt
 *
 * Each test picks its own TESTTAG (e.g. "[XMSTEST]") so the host-side
 * diff can grep-filter to just one test's output.
 */

#ifndef TOOLS_TESTS_TEST_LIB_H
#define TOOLS_TESTS_TEST_LIB_H

/* ---------------------------------------------------------------------
 * Inlined port I/O — pragma aux expands at every call site, no extern
 * symbol emitted.  Safe to include from multiple .c files.
 * --------------------------------------------------------------------- */

extern void out_byte(unsigned int port, unsigned char val);
#pragma aux out_byte = \
    "out dx, al"        \
    parm [dx] [al]      \
    modify exact [];

extern void out_word(unsigned int port, unsigned int val);
/* modify [dx ax] (NOT `exact []`): mark the parm regs clobbered so the compiler
 * re-materialises the port/value on every call.  With `exact []` Watcom believed
 * DX survived out_word and cached it across an intervening codebuf CALL (which
 * clobbers DX) — so a second OUT after the call went to a stale port.  See the
 * sweep VERIFY markers bracketing the codebuf call in testcpu_engine.h. */
#pragma aux out_word = \
    "out dx, ax"        \
    parm [dx] [ax]      \
    modify [dx ax];

/* Read a 16-bit value from a port.  Used to read the unified-COM run-mode config
 * word from the iodebug port (0x8A00) at the entry break — the host puts it there
 * via `chk-cmd testcpu-cfg`. */
extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [ax];

/* Read DS at runtime.  Needed in tiny model when interfacing with APIs
 * (XMS Func 0Bh move struct, real-mode far-pointer ABIs) that expect a
 * 32-bit segment:offset value — `FP_SEG(&local)` returns 0 on a near
 * pointer cast, so the caller must supply the segment explicitly. */
extern unsigned int read_ds(void);
#pragma aux read_ds = "mov ax, ds" value [ax] modify exact [ax];

/* Mask/unmask hardware interrupts (real-mode CPL0 — always permitted).  Used to
 * run the instruction-correctness suite with IF=0 so a guest timer IRQ pending
 * at snapshot-resume is not delivered into the BIOS (whose handler path the
 * JIT doesn't yet fully cover) — IRQ delivery is a separate concern from
 * the instruction semantics this oracle checks. */
extern void irq_off(void);
#pragma aux irq_off = "cli" modify exact [];
extern void irq_on(void);
#pragma aux irq_on = "sti" modify exact [];

/* ---------------------------------------------------------------------
 * Debug-port constants — must match src/guest/debug/guest_debug_port.h.
 * --------------------------------------------------------------------- */

#define DBG_E9             0x00E9
#define DBG_IODEBUG        0x8A00
#define DBG_BREAK_CMD      0x8AE0
#define DBG_TSC_PAUSE_CMD  0x8AE3   /* freeze virtual time (PIT/RTC stop firing) */
/* ★읽기 «선택자» — 0x8AF0+n 을 쓰면 다음 읽기가 n 번 워드를 돌려준다.
 *   n=0 실행 구성(기본) · n=1~4 폼 필터 8 바이트.  guest_debug_port.h 와 짝. */
#define DBG_SEL_CMD        0x8AF0
#define DBG_TSC_RESUME_CMD 0x8AE4   /* unfreeze — must balance pause */
/* ★★testcpu_arm — 오라클 모드 무장.  VMM 은 «첫 BREAK» 에서 KVM_TESTCPU_*
 * 노브를 읽어 JIT 레그(CKSUM=2 = jit test-mode)로 바꾼다 (vmm_test.c checkpoint_break).
 * 표 구동 COM 은 main 머리에서 BREAK 를 보내지만, 자기검사형 COM(`*sem`·smcflag)은 끝의
 * halt_guest 에서야 보낸다 — 이것 없이는 그 «JIT 레그» 가 HV 빌드에서 **끝까지 HV 로 돈다**
 * (HV↔HV 대조 = 판정 없음).  ∴ 자기검사형은 이것을 `begin` 앞에 부른다. */
#define testcpu_arm() out_word(DBG_IODEBUG, DBG_BREAK_CMD)
#define DBG_VERIFY_START_CMD 0x8AE5 /* sweep: bracket the instruction-under-test... */
#define DBG_VERIFY_END_CMD   0x8AE6 /* ...so the differential compares the region once */
#define DBG_PERF_PHASE_CMD   0x8AE7 /* perf-case bench phase boundary: VMM prints JIT_STATS deltas now */
#define DBG_VERIFY_UNDEF_PORT 0x8A02 /* sweep: form's undef-flag mask, written before START */
#define DBG_SPARK_PORT        0x8A03 /* virtual-IRQ spark: outw (delay<<8)|irq — delay 0 = raise
                                      * the PIC line NOW, k = after k x 100us HOST time (immune
                                      * to TSC_PAUSE).  Line only; delivery runs the normal
                                      * stack of whichever leg executes (the surface under test) */

/* ---------------------------------------------------------------------
 * LOG helpers — each writes through OUT 0xE9, byte at a time.  Slow
 * (one VMEXIT per char) but trivial and identical on all three axes.
 * --------------------------------------------------------------------- */

void log_char(char c);
void log_str(const char *s);
void log_hex8(unsigned char v);
void log_hex16(unsigned int v);
void log_hex32(unsigned long v);
void log_dec(unsigned int v);
void log_pass(int ok);    /* "PASS" if true, "FAIL" if false */
void log_nl(void);

/* ---------------------------------------------------------------------
 * Final halt.  BREAK port handles the stop on our hypervisor and Bochs
 * (port_e9_hack + iodebug).  Native QEMU has no equivalent — the BREAK
 * write goes to the dead-ioport sink and we fall into a HLT-equivalent
 * keep-alive loop that the host's external timeout kills.
 * --------------------------------------------------------------------- */

void halt_guest(void);

/* ---------------------------------------------------------------------
 * 86Box Unit Tester client.
 *
 * Asks the EMULATOR what it is drawing: image dimensions, or a CRC-32 of
 * any rectangle of the screen.  86Box implements this device natively and
 * we implement the same protocol (src/guest/debug/unittester.c), so a test
 * using these helpers produces a directly comparable number on both axes
 * instead of a screenshot someone has to look at.
 *
 * Spec: 86Box doc/specifications/86box-unit-tester.md (CC0).
 * Our side is opt-in: experiments ini needs `unittester = on` under [debug].
 *
 * Capture ordering matters: our renderer runs on its own ~60 Hz timer, so
 * the guest must let a frame elapse after its last screen write before
 * ut_capture(), or the snapshot predates the drawing.  ut_settle() does
 * that by waiting out vertical retraces.
 * --------------------------------------------------------------------- */

#define UT_IOBASE       0x0210   /* PC/XT expansion-unit port; dead on both axes */
#define UT_IOBASE_HIDE  0xFFFF

/* Status bits at UT_IOBASE+0. */
#define UT_ST_DATA      0x01
#define UT_ST_WANTS     0x02
#define UT_ST_IDLE      0x04
#define UT_ST_UNKNOWN   0x08

/* Arm the device at UT_IOBASE.  Returns 1 if it answered, 0 if absent
 * (status reads back 0xFF) — a test should skip rather than fail then, so
 * the same binary still runs where the device is off. */
int  ut_arm(void);

/* Wait out `frames` vertical retraces so the renderer has published the
 * guest's drawing before a capture. */
void ut_settle(unsigned int frames);

/* Capture the screen. dims[] receives image w,h / overscan w,h / image
 * x,y offset (6 values, spec order).  Returns 1 on success. */
int  ut_capture(unsigned char monitor, unsigned int *dims);

/* CRC-32 of a rectangle of the last capture.  Offsets are IMAGE-relative:
 * (0,0) is the first pixel video memory drives, and the DEVICE adds whatever
 * border sits in front of it — 86Box's unittester.c does that addition in the
 * READ_RECT / VERIFY_RECT arm before reading a pixel, and ours now does too.
 * So pass 0,0 for "the whole picture" and let the borders differ.
 *
 * DO NOT pass the capture's reported offsets (dims[4], dims[5]) to mean the
 * image origin.  That was written here once and it double-applies the inset on
 * the axis that HAS a border: measured, vgafuzz case 04A is pixel-identical on
 * both axes at the image origin and its two reported crcs were 48D5937C against
 * EBBF4412, the oracle having hashed from 9 across and 7 down inside its own
 * picture.  Every other scenario passed 0,0 and was unaffected.
 * Returns 1 on success. */
int  ut_crc(unsigned int w, unsigned int h, int x, int y, unsigned long *crc);

/* Raw pixel read of a rectangle — VERIFY_RECT's sibling command (READ_RECT,
 * 0x02).  Same 8-byte request as ut_crc, but the reply is w*h*4 bytes of BGRX
 * instead of a 4-byte hash, so it cannot come back in one buffer: begin the
 * read, then pull it in chunks.  Coordinates are image-relative, exactly as for
 * ut_crc.
 *
 * This is what turns a frame into a FILE rather than a number.  A CRC can only
 * say the two axes differ; the pixels say HOW — and they are the very bytes the
 * CRC was computed over, so the picture and the hash can never disagree about
 * what was on screen.  The device has always implemented this; only the client
 * was missing, which is why every "what does it actually look like" question
 * used to cost a screenshot round-trip. */
int  ut_read_rect(unsigned int w, unsigned int h, int x, int y);
void ut_read_bytes(unsigned char *buf, unsigned int n);


#endif /* TOOLS_TESTS_TEST_LIB_H */
