#ifndef PIT_SPEC_H
#define PIT_SPEC_H

/*
 * Intel 8253/8254 PIT (Programmable Interval Timer) specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 */

/* I/O ports */
#define PORT_PIT_COUNTER0           0x0040  /* System timer */
#define PORT_PIT_COUNTER1           0x0041  /* RAM refresh */
#define PORT_PIT_COUNTER2           0x0042  /* Speaker/beeper */
#define PORT_PIT_MODE               0x0043  /* PIT mode/command */

/* Convenience aliases */
#define PIT_CH0_DATA                PORT_PIT_COUNTER0
#define PIT_CMD                     PORT_PIT_MODE

/* Input clock: 1.193182 MHz */
#define PIT_FREQ                    1193182ULL

#endif /* PIT_SPEC_H */
