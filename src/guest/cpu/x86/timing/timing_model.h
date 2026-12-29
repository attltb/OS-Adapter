/* timing_model.h — what a per-CPU timing model provides (docs/cpu/DESIGN-PACER.md §5.1).
 *
 * The scheduling core is 86Box's codegen_timing_t, so its models port without
 * rewriting their logic; one change: decoding an instruction is split from
 * scheduling it (DESIGN-JIT-EMIT-C §9).  desc() turns the bytes into a
 * descriptor once (a pure function of the bytes and CS.D); run() schedules it
 * and returns the cycles it added.  Per block block_start() … block_end().
 * Leaving the block after an instruction costs the cycles so far +
 * exit_extra(); only falling off its end pays block_end()'s flush — the old
 * dynarec's split, measured on the Cosmo calibration loop: 0 + 2 + 3 + 1 = 6
 * cycles a turn, 86Box's own 6.0. */
#ifndef GUEST_CPU_X86_TIMING_MODEL_H
#define GUEST_CPU_X86_TIMING_MODEL_H

#include <stdint.h>
#include "guest/cpu/x86/timing/cpu_timing.h"

typedef struct cpu_timing_model {
    const char *name;
    void (*select)(int variant);          /* the part within the family (P6: 1 = Pentium Pro) */
    void (*desc)(const uint8_t *ib, uint32_t npfx, int is32, cpu_tdesc_t *d);   /* bytes → descriptor (`npfx` legacy prefixes already walked) */
    int  (*run)(const cpu_tdesc_t *d);    /* schedule one instruction — the cycles it added */
    void (*block_start)(void);
    int  (*block_end)(void);
    int  (*exit_extra)(void);             /* leaving the block here costs this much more (86Box jump_cycles) */
    void (*save)(void);                   /* 상태 한 벌을 떠 둔다 (한 단계) */
    void (*restore)(void);                /* 떠 둔 상태로 되돌린다 */
    const uint16_t *events;               /* [CPU_EV_N] runtime event costs (cpu_timing.h) */
} cpu_timing_model_t;

extern const cpu_timing_model_t cpu_timing_p6;
extern const cpu_timing_model_t cpu_timing_486;   /* timing_486.c — 86Box codegen_timing_486 */

#endif
