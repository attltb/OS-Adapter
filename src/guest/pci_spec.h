#ifndef PCI_SPEC_H
#define PCI_SPEC_H

/*
 * PCI Configuration Mechanism #1 port specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 */

#define PORT_PCI_CMD                0x0CF8  /* PCI config address */
#define PORT_PCI_DATA               0x0CFC  /* PCI config data */
#define PORT_PCI_REBOOT             0x0CF9  /* PCI reset control */

#endif /* PCI_SPEC_H */
