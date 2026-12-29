/*
 * osa_blkring.h — 86Box block-start execution trace ring (BLKRING equivalent).
 *
 * Permanent debug infra mirroring the OS-Adapter guest-side blkring: records
 * the guest LINEAR start address (CS.base + EIP) of every code block the CPU
 * dispatches, plus the CS selector and the first opcode dword (for identifying
 * a routine by its bytes independent of where Windows loaded it).  Used to
 * compare the exact code path 86Box's guest takes against our side's.
 *
 * Zero cost until armed.  Arm via the `blkarm` monitor command (fill-once from
 * that point) or the OSA86_BLKRING=1 env (armed at startup); dump via the
 * `blkdump <file>` monitor command.  Capacity via OSA86_BLKRING_N (default 4M
 * entries = 48 MB); each entry is {cs, lin, op} little-endian u32 triplets.
 */
#ifndef OSA_BLKRING_H
#define OSA_BLKRING_H

#include <stdint.h>

/* Record one block start.  No-op unless armed.  (Param names avoid 86Box's
 * `cs`/`op` CPU-state macros.) */
void osa_blkring_rec(uint32_t csv, uint32_t linv, uint32_t opv);

/* Reset + start a fill-once capture. */
void osa_blkring_arm(void);

/* External freeze trigger: begin the post-trigger countdown now (if armed and
 * not already triggered).  Call from a device event — e.g. the first graphics
 * fill write — so the ring freezes holding that event and the code before it. */
void osa_blkring_trigger(const char *why);

/* Write captured entries to `fn` and stop capturing. */
void osa_blkring_dump(const char *fn);

#endif /* OSA_BLKRING_H */
