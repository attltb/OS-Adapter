/* cpu_timing.h — guest cycle cost of instructions, per CPU model.
 * Design: docs/cpu/DESIGN-PACER.md §5.1.
 *
 * ★The table is chosen by the part (cpu_model), not hard-coded: today P6
 *   (Pentium Pro · Pentium II); a later era adds a model, not a column.
 * ★Costs are a property of a BLOCK, not of an instruction — the P6 model
 *   schedules decoders and ports across neighbours.  So the caller walks a
 *   block in order: block_start → insn per instruction → block_end.
 * ★Translate-time only (the JIT's first pass).  Runtime events (faults, REP
 *   iterations, interrupts) and bus/device costs are other layers (§5.2–5.3). */
#ifndef GUEST_CPU_X86_CPU_TIMING_H
#define GUEST_CPU_X86_CPU_TIMING_H

#include <efi.h>

void        cpu_timing_select(UINT8 cpu_model);   /* setup_cfg cpu_model: 0 = Pentium II, 1 = Pentium Pro */
const char *cpu_timing_name(void);

/* ★Runtime events (DESIGN-PACER §5.2) — what an instruction costs beyond its
 * static slot when the event actually happens.  Charged where the event runs
 * (delivery code, far-transfer handlers, the REP bulk helpers), per model.
 * Values and split: 86Box cpu.c timing_* (+ x86_int's flat 70 for hardware
 * interrupts/exceptions, x86_ops_rep.h for REP iterations). */
typedef enum {
    CPU_EV_INT_HW = 0,     /* hardware interrupt / exception delivery (86Box x86_int: 70) */
    CPU_EV_INT_SW,         /* INT n / INT3 / INTO (timing_int) */
    CPU_EV_INT_RM,         /* + real-mode vectoring, software (timing_int_rm) */
    CPU_EV_INT_PM,         /* + protected-mode gate, same ring (timing_int_pm) */
    CPU_EV_INT_PM_OUTER,   /* + protected-mode gate, ring change incl. from V86 (timing_int_pm_outer) */
    CPU_EV_IRET_RM, CPU_EV_IRET_PM, CPU_EV_IRET_PM_OUTER, CPU_EV_IRET_V86,
    CPU_EV_CALLF_RM, CPU_EV_CALLF_PM, CPU_EV_CALLF_GATE, CPU_EV_CALLF_GATE_INNER,
    CPU_EV_RETF_RM, CPU_EV_RETF_PM, CPU_EV_RETF_PM_OUTER,
    CPU_EV_JMPF_RM, CPU_EV_JMPF_PM, CPU_EV_JMPF_GATE,
    /* per REP iteration (bus/device time of INS/OUTS is §5.3, separate) */
    CPU_EV_REP_INS, CPU_EV_REP_OUTS, CPU_EV_REP_MOVS, CPU_EV_REP_STOS,
    CPU_EV_REP_LODS, CPU_EV_REP_CMPS, CPU_EV_REP_SCAS,
    CPU_EV_N
} cpu_timing_ev_t;
UINT32 cpu_timing_event(cpu_timing_ev_t ev);

void   cpu_timing_block_start(void);
/* ★§p6-desc — an instruction's descriptor: what the model reads off its bytes, once (DESIGN-JIT-EMIT-C §9).  The
 * translator keeps it in the instruction record; an in-block loop body re-schedules from it without decoding again. */
typedef struct cpu_tdesc {
    const void *ins;        /* the model's per-opcode entry (P6: macro_op_t) */
    UINT32 fpu;             /* FPU dependency bits (model-defined) */
    UINT8  ts;              /* decode clocks the prefixes add */
    UINT8  cplx;            /* takes the complex decoder */
    UINT8  req, mod;        /* integer register masks — read · written */
    UINT8  streg;           /* ST(i) of the R/M field */
    UINT8  pad_[3];
} cpu_tdesc_t;
/* `ib` the instruction's bytes (15 are read), `npfx` its legacy prefix bytes (66 67 F0 F2 F3 and segment — the
 * translator has walked them), `is32` the code segment's default size. */
void   cpu_timing_desc(const UINT8 *ib, UINT32 npfx, BOOLEAN is32, cpu_tdesc_t *d);
/* Schedules one instruction; returns the cycles it added to the block (0 is normal — it may have paired with the
 * previous one). */
UINT32 cpu_timing_run(const cpu_tdesc_t *d);
/* Leaving the block right after the last instruction given to cpu_timing_insn
 * (taken branch, side exit) costs this much on top of the sum so far. */
UINT32 cpu_timing_exit_extra(void);
/* Falling off the block's end: the cycles still pending in the model (the
 * last decode group), flushed now. */
UINT32 cpu_timing_block_end(void);
/* The model's whole state, one level: save before counting something on the side (an in-block loop body
 * re-walked from a fresh block_start), restore after — the block's own schedule goes on unchanged. */
void   cpu_timing_save(void);
void   cpu_timing_restore(void);

#endif
