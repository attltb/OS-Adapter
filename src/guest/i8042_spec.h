#ifndef I8042_SPEC_H
#define I8042_SPEC_H

/*
 * Intel 8042 PS/2 controller port specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 */

#define PORT_PS2_DATA               0x0060  /* PS/2 data */
#define PORT_PS2_CTRLB              0x0061  /* System control port B (speaker) */
#define PORT_PS2_STATUS             0x0064  /* PS/2 status/command */

#endif /* I8042_SPEC_H */
