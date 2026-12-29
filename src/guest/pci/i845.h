/* i845.h — Intel 82845 MCH + AGP bridge (DESIGN-P4-CLASS §7 P1). */
#ifndef I845_H
#define I845_H
#include <efi.h>
struct pci_device;
/* MCH at 00:00.0 · its AGP bridge at 00:<agp_dev>.0 (silicon: 01h — the P1 test board, which still
 * carries the PIIX3 there, moves it). */
void i845_init(UINT8 agp_dev);
struct pci_device *i845_agp_bridge(void);
/* GART — an address in the graphics aperture → guest physical (FALSE: outside / no valid GTT entry). */
BOOLEAN i845_agp_translate(UINT32 addr, UINT32 *phys);
#endif
