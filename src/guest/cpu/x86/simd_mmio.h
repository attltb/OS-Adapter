/* §simd-mmio — an x87 / MMX / SSE memory instruction whose operand is on a trapped page (MMIO), which the
 * hypervisor's own instruction emulator cannot do (KVM: KVM_INTERNAL_ERROR_EMULATION · WHPX: WHvEmulatorTryMmioEmulation
 * fails).  The guest's instruction is run natively on the host against the guest's FPU image (FXSAVE layout) with its
 * memory operand re-pointed at a host buffer — x87 rounding / stack / tags / status, MMX's TOS-and-tags side effect and
 * SSE semantics are the CPU's, not ours — and only the operand goes to the device.
 *
 * Shared by the backends (kvm.c · host/win/whpx.c): they hand over the instruction bytes, the registers and the FXSAVE
 * image, and a memory callback (linear address → RAM or the device entry).  Linux 11-30 (kvm.c) · moved here 12-01. */
#ifndef SIMD_MMIO_H
#define SIMD_MMIO_H
#include <efi.h>

typedef struct {
    const UINT8 *ib; UINT32 il;            /* instruction bytes at CS:RIP (up to 15) */
    UINT64 gpr[8];                         /* rax rcx rdx rbx rsp rbp rsi rdi */
    UINT64 rip, rflags, cr0;
    BOOLEAN cs_db;                         /* CS.D (default operand/address size 32) */
    UINT64 seg_base[6]; UINT16 seg_sel[6]; /* es cs ss ds fs gs */
} simd_mmio_in_t;

/* linear address → n bytes in/out (page-bounded pieces are the callback's business).  FALSE = no translation. */
typedef BOOLEAN (*simd_mmio_mem_fn)(void *ctx, UINT32 lin, UINT8 *buf, UINT32 n, BOOLEAN wr);

typedef struct { int dir; int sz; UINT32 lin; UINT32 len; UINT64 new_rip; } simd_mmio_out_t;   /* dir 1 load · 2 store */

/* TRUE = done: gfx (512-byte FXSAVE image, in/out) updated, the store (if any) made, o->new_rip = the next instruction.
 * FALSE = not ours (decoder · class · a pending unmasked exception · a translation) — nothing was changed. */
BOOLEAN simd_mmio_exec(const simd_mmio_in_t *in, UINT8 *gfx, simd_mmio_mem_fn mem, void *ctx, simd_mmio_out_t *o);

/* One page-bounded piece at a guest-physical address: RAM (hva != NULL) straight, anything else through the device
 * entry a decoded MMIO exit takes, in ≤4-byte cycles, low first. */
void simd_mmio_piece(UINT64 gpa, UINT8 *hva, UINT8 *buf, UINT32 n, BOOLEAN wr);

/* §int-mmio — a plain integer MOV (88 89 8A 8B · C6 C7 /0 · A0–A3) to / from a trapped page, for a hypervisor emulator that
 * refused it (WHPX: a segment whose linear address wraps past 4 GB).  gpr_out = the registers after it.  FALSE = not ours. */
BOOLEAN int_mmio_exec(const simd_mmio_in_t *in, simd_mmio_mem_fn mem, void *ctx, simd_mmio_out_t *o, UINT64 gpr_out[8]);

#endif
