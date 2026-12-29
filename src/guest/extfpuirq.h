#ifndef EXTFPUIRQ_H
#define EXTFPUIRQ_H

/*
 * External FPU IRQ (#FERR) — port 0xF0 → IRQ 13 clear.
 * Reference: Bochs iodev/extfpuirq.cc
 */

void extfpuirq_init(void);

#endif /* EXTFPUIRQ_H */
