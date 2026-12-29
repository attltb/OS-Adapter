#ifndef PIC_SPEC_H
#define PIC_SPEC_H

/*
 * Intel 8259A PIC (Programmable Interrupt Controller) port specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 */

#define PORT_PIC1_CMD               0x0020  /* Master PIC command */
#define PORT_PIC1_DATA              0x0021  /* Master PIC data */
#define PORT_PIC2_CMD               0x00A0  /* Slave PIC command */
#define PORT_PIC2_DATA              0x00A1  /* Slave PIC data */

/* ================================================================== */
/* ISA IRQ numbers                                                     */
/* ================================================================== */

#define IRQ_PIT         0   /* 8254 PIT channel 0 (system timer) */
#define IRQ_KBD         1   /* 8042 PS/2 keyboard */
#define IRQ_CASCADE     2   /* Cascade from slave PIC */
#define IRQ_COM2        3   /* Serial port 2 (COM2) */
#define IRQ_COM1        4   /* Serial port 1 (COM1) */
#define IRQ_LPT2        5   /* Parallel port 2 */
#define IRQ_FDC         6   /* Floppy disk controller */
#define IRQ_LPT1        7   /* Parallel port 1 */
#define IRQ_RTC         8   /* CMOS/RTC */
#define IRQ_ACPI        9   /* ACPI SCI (redirected from IRQ2) */
#define IRQ_OPEN10     10   /* Available */
#define IRQ_OPEN11     11   /* Available */
#define IRQ_MOUSE      12   /* 8042 PS/2 mouse */
#define IRQ_FPU        13   /* FPU exception (#FERR) */
#define IRQ_IDE_PRI    14   /* Primary IDE channel */
#define IRQ_IDE_SEC    15   /* Secondary IDE channel */

#endif /* PIC_SPEC_H */
