#ifndef TOOLS_DEBUG_GUEST_DEBUG_PORT_H
#define TOOLS_DEBUG_GUEST_DEBUG_PORT_H

#include <efi.h>
#include "tools/debug/config.h"

/*
 * guest_debug_port — in-guest debug hypercall port (LOG + BREAK).
 *
 * A minimal channel from guest code (e.g., instrumented FreeDOS
 * sources) to the host-side debug infrastructure.  Port numbers and
 * wire format match what Bochs's iodebug/e9-hack devices already
 * accept, so a single probe compiled into the guest works unchanged
 * on both emulators.
 *
 * v1 primitive set is LOG + BREAK only.  Everything else
 * (TEST_BEGIN, ASSERT, CHECKPOINT, ABORT, ...) is a guest-side C
 * library layered on top of these two — not in the port itself.
 *
 * Wire format (identical on Bochs and us):
 *   outb(0xE9,   ch)       — LOG_CHAR: append ch to host log sink.
 *   inb (0xE9)       == 0xE9    — probe: "LOG channel alive?"
 *   outw(0x8A00, 0x8AE0)   — BREAK: halt, hand to external debugger.
 *   inw (0x8A00)     == 0x8A00  — probe: "BREAK channel alive?"
 *
 * QEMU debugcon (port 0x402) — additional channel for the guest ROM
 * (SeaBIOS) which uses QEMU's debugcon convention:
 *   outb(0x402,  ch)       — append ch to host log sink (serial_putc).
 *   inb (0x402)      == 0xE9    — QEMU_DEBUGCON_READBACK presence probe.
 * SeaBIOS probes once at qemu_debug_preinit() and disables output if
 * the readback differs.  Implemented on our side only (Bochs has no
 * equivalent — uses 0xE9 for the same purpose).
 *
 * Requirements:
 *   Bochs:  build with --enable-debugger (--enable-magic-break) AND
 *           bochsrc `port_e9_hack: enabled=1`.  brun.sh handles both.
 *   Us:     DEBUG_MODE >= 1.  Release builds (DEBUG_MODE == 0) leave
 *           the ports unregistered and this header compiles to nothing.
 */

#define DBG_PORT_E9             0x00E9
#define DBG_PORT_IODEBUG        0x8A00
#define DBG_PORT_VERIFY_UNDEF   0x8A02   /* sweep: form's undefined-flag mask (data, not a cmd) */
#define DBG_PORT_SPARK          0x8A03   /* virtual-IRQ spark request (data, not a cmd) */
#define DBG_PORT_DEBUGCON       0x0402
#define DBG_DEBUGCON_READBACK   0xE9

/* Word-wide command written to 0x8A00 to request BREAK. */
#define DBG_IODEBUG_CMD_BREAK   0x8AE0

/* Word-wide command written to 0x8A00 to request a canonical-state
 * snapshot dump to the serial log (no halt).  Handled by
 * test_snapshot_dump() in tools/debug/test_snapshot.c.  Bochs leaves
 * 0x8AE1 unassigned; on that runner the write currently logs as an
 * unknown iodebug command — acceptable until we add a Bochs-side
 * shim.  OS Adapter extension, not upstream. */
#define DBG_IODEBUG_CMD_SNAPSHOT 0x8AE1

/* CD media swap test hooks — DEBUG_MODE only.  Used by S28 swap
 * scenario to trigger eject/insert from the guest .COM without going
 * through the host-side picker UI.  0x8AC0/0x8AC1 are in a clear
 * range w.r.t. Bochs upstream iodebug (0x8A0X/0x8AE*).  OS Adapter
 * extension. */
#define DBG_IODEBUG_CMD_CD_EJECT_SLOT0   0x8AC0
#define DBG_IODEBUG_CMD_CD_INSERT_SLOT0  0x8AC1

/* Audio capture dump — write the audio_capture ring buffer (filled
 * by audio_tick on every BSP timer tick) to /AUDIO.WAV on the meta
 * partition as a RIFF/WAVE file.  Tests that exercise sound paths
 * (S31+) issue this just before halting; qrun.sh's cleanup extracts
 * the file to build/qsession/<name>/audio.wav for off-host analysis
 * by tools/audio-analyze.py.  OS Adapter extension. */
#define DBG_IODEBUG_CMD_AUDIO_DUMP       0x8AE2

/* TSC pause / resume — freeze (and unfreeze) virtual time for the duration.
 * While paused, tsc_now() is stationary, so the guest-clock device timers
 * (PIT IRQ0, RTC) never fire — no virtual-timer IRQ is generated.  Used by
 * long compute-bound test COMs (the TESTCPU protected-mode engines) that run
 * thousands of intercepted faults with interrupts disabled: without this the
 * unserviced virtual-timer IRQ backlog stalls the hypervisor's tick catch-up.
 * Refcounted in tsc.c, so begin/end must balance (the COM emits RESUME before
 * it exits).  Not for tests of timer/IRQ behaviour itself.  OS Adapter extension. */
#define DBG_IODEBUG_CMD_TSC_PAUSE        0x8AE3
#define DBG_IODEBUG_CMD_TSC_RESUME       0x8AE4

/* Verify-region markers (TESTCPU sweep): the lite COM brackets the instruction-
 * under-test codebuf call with START/END writes.  In the marker-bounded sweep the
 * differential snapshots full state at START, runs the region under the JIT
 * to END, then replays the same region under HV and compares the WHOLE machine
 * state (regs + all dirtied memory) once per case — instead of per instruction, so
 * the harness scaffolding outside the markers isn't compared.  Inert outside that
 * sweep (the handler just notes them).  OS Adapter extension. */
#define DBG_IODEBUG_CMD_VERIFY_START     0x8AE5
#define DBG_IODEBUG_CMD_VERIFY_END       0x8AE6
/* §perf-phase — 성능 케이스 벤치의 국면 경계: 켜진 JIT_STATS 대상을 지금 찍는다 (jit.c jit_stats_phase). */
#define DBG_IODEBUG_CMD_PERF_PHASE       0x8AE7

/* ★★읽기 «선택자» (2026-08-31) — iodebug 포트가 돌려줄 워드를 고른다.
 *   0x8AF0 + n 을 쓰면 다음 읽기부터 n 번 워드가 나온다.
 *     n=0  실행 구성 (bit15 sweep · bits14..0 count)  ← 기본값, 종전과 동일
 *     n=1~4  **폼 필터** 8 바이트 (워드당 2 바이트, NUL 패딩).  첫 바이트가 0 이면
 *            필터 없음 = 전 폼.
 * ★왜 선택자인가: 이 포트는 이미 「게스트가 쓰고 → 읽는다」 모델이고, 읽기 값이
 *   래치 하나다.  포트를 새로 파는 것보다 그 모델을 한 칸 넓히는 것이 싸다. */
#define DBG_IODEBUG_CMD_SEL_BASE         0x8AF0
#define DBG_IODEBUG_SEL_MAX              4
void dbg_set_testcpu_only(const char *tag);   /* 폼 필터 (NULL/"" = 없음) */

/* Set the config word the guest reads from the iodebug port (0x8A00): bit15 =
 * sweep/checksum mode, bits14..0 = per-form case count (0 = default).  Set by
 * `chk-cmd testcpu-cfg` so a single unified TESTCPU .COM picks its run mode at the
 * entry break instead of being a separate sweep-vs-checksum binary. */
#if DEBUG_MODE >= 1
void dbg_set_testcpu_cfg(UINT16 v);
#endif

#if DEBUG_MODE >= 1
void guest_debug_port_init(void);
#else
static inline void guest_debug_port_init(void) {}
#endif

/* Virtual-IRQ spark (port 0x8A03, word write) — the guest asks the host to
 * raise a PIC interrupt line as if a (virtual) device had: the IRQ-delivery
 * oracle's controllable interrupt source.  Encoding:
 *   bits 3..0  IRQ line (0-15)
 *   bits 15..8 delay code: 0 = spark NOW (synchronous with the OUT);
 *              k = spark after k×100 µs of HOST time (raw TSC — immune to
 *              DBG_TSC_PAUSE, which freezes only guest-virtual time), landing
 *              at an arbitrary later instruction boundary.
 * Only the PIC line is raised (pic_spark_irq) — eligibility, vectoring, frame
 * push and EOI all run through the normal delivery stacks of whichever leg is
 * executing (VM-native VINTR/EVENTINJ, or the JIT's boundary
 * delivery), which is exactly the surface under test.  Delayed requests sit
 * in a small queue that the **timer wheel's edge** matures (guest_debug_port.c
 * §spark): no per-hop/per-step polling anywhere — the PIC
 * spark rings the universal doorbell like any device IRQ.  OS Adapter extension. */

#endif /* TOOLS_DEBUG_GUEST_DEBUG_PORT_H */
