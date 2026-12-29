/*
 * VMEXIT performance counter — exit-reason histogram + IOIO port buckets
 * + per-exit timing in nanoseconds.
 *
 * Purpose: measure hypervisor overhead during representative workloads
 * (Hocus Pocus fade-out, etc.) to validate VMEXIT-cost reductions.
 * Counters print to serial every PERF_DUMP_EVERY exits; perf_dump()
 * callable on demand (e.g., from host break / poweroff).
 *
 * Build cost when disabled: a single load + branch per VMEXIT (the
 * `if (!perf_enabled) return;` early-out).  Counters live in BSS — no
 * allocation, no UEFI dependency.
 *
 * Per-port io_handle_by_port bucket layout (matches ioio_bucket): DAC
 * (0x3C8/9), 3CX, 3DX (vsync poll), 22X (SB16), 4X (PIT), 6X (PS/2),
 * other.  Found during Hocus diagnosis that all buckets shared a
 * uniform ~9 µs/exit floor → traced to COM2 inb in checkpoint_poll_
 * external (one host PIO trap per VMEXIT → KVM → QEMU userspace).
 * Removed [[project_hocus_pocus_perf]]; per-port timing kept for
 * future regression checks.
 */

#pragma once

#include <efi.h>
#include "vm.h"

/* Print histogram every N exits (0 = never auto-print, only on demand) */
#ifndef PERF_DUMP_EVERY
#define PERF_DUMP_EVERY  (0x40000ULL)  /* 256 K exits */
#endif

/* Toggle at runtime — host can set via debug command, snapshot restore,
 * or experiment.ini key when wired up.  Off by default in production. */
extern int perf_enabled;

void perf_record_exit(vm_exit_t reason);
void perf_record_io(UINT16 port);
void perf_record_npf(BOOLEAN is_write);
void perf_record_vmrun_cycles(UINT64 cycles);                  /* HW vmrun + asm wrapper */
void perf_record_handle_cycles(vm_exit_t reason, UINT64 cyc);  /* vcpu_handle_exit total */
void perf_record_io_handle_by_port(UINT16 port, UINT64 cyc);   /* binned by port bucket */
void perf_dump(const char *tag);
