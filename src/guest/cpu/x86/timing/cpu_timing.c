/* cpu_timing.c — picks the timing model for the part and hands it
 * instructions as descriptors (§p6-desc).  See cpu_timing.h. */
#include "guest/cpu/x86/timing/cpu_timing.h"
#include "guest/cpu/x86/timing/timing_model.h"
#include "tools/serial.h"

static const cpu_timing_model_t *g_model = &cpu_timing_p6;

void cpu_timing_select(UINT8 cpu_model)
{
    /* ★Pentium 4: no timing axis has the part (DESIGN-P4-CLASS §5 C6) — the PII's P6 model
     *   until a better source; CPU Speed (auto) = Max for that class. */
    g_model = (cpu_model == 2) ? &cpu_timing_486 : &cpu_timing_p6;   /* 486DX2 · the P6 parts (+ P4) */
    g_model->select(cpu_model == 1);
    serial_printf("[cpu-timing] %a model (%a)\n", g_model->name,
                  cpu_model == 3 ? "Pentium 4 — P6 stand-in" : cpu_model == 2 ? "486DX2" : cpu_model == 1 ? "Pentium Pro" : "Pentium II");
}

const char *cpu_timing_name(void) { return g_model->name; }

void cpu_timing_block_start(void) { g_model->block_start(); }

void cpu_timing_desc(const UINT8 *ib, UINT32 npfx, BOOLEAN is32, cpu_tdesc_t *d) { g_model->desc(ib, npfx, is32 ? 1 : 0, d); }

UINT32 cpu_timing_run(const cpu_tdesc_t *d) { return (UINT32)g_model->run(d); }

UINT32 cpu_timing_event(cpu_timing_ev_t ev)
{
    return ((unsigned)ev < CPU_EV_N) ? g_model->events[ev] : 0u;
}

UINT32 cpu_timing_exit_extra(void) { return (UINT32)g_model->exit_extra(); }

UINT32 cpu_timing_block_end(void) { return (UINT32)g_model->block_end(); }

void cpu_timing_save(void)    { g_model->save(); }
void cpu_timing_restore(void) { g_model->restore(); }
