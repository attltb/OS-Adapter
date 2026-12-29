/*
 * External FPU IRQ (#FERR) — port 0xF0
 *
 * AT-era compatibility circuit that converts the x87 #FERR signal
 * to IRQ 13.  Writing any value to port 0xF0 clears the pending
 * FPU exception (lowers IRQ 13).
 *
 * Reference: Bochs iodev/extfpuirq.cc
 */

#include "guest/ioport.h"
#include "guest/pic/pic.h"
#include "guest/irq/gsi.h"   /* §gsi (A0) — device lines go through the GSI layer */
#include "tools/serial.h"

static void fpu_irq_write(UINT16 port, UINT8 val)
{
    (void)port;
    (void)val;
    gsi_lower(IRQ_FPU);
}

void extfpuirq_init(void)
{
    /* Port 0xF0: byte write-only per Bochs iodev/extfpuirq.cc.
     * Reads are unclaimed (→ 0xFF via bus pull-up). */
    ioport_set_write8(PORT_MATH_CLEAR, fpu_irq_write);
    serial_print("[EXTFPU] FPU IRQ clear port 0xF0 registered\n");
}
