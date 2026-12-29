/*
 * GSI layer — see gsi.h.  Listeners: the 8259 pair always; the I/O APIC (A1) where the board has one.
 *
 * ISA line n → IOAPIC pin n, except IRQ0 (8254 counter 0), which the ICH2 wires to pin 2 (290687 table 5-18 —
 * pin 0 is the 8259's own INTR, the MADT's IRQ0 → GSI2 override).  The edge verbs reach the IOAPIC as one
 * edge; `restore` does not reach it at all (its input levels come back in its own snapshot module).
 */
#include "guest/irq/gsi.h"
#include "guest/irq/ioapic.h"
#include "guest/pic/pic.h"

static UINT8 pin_of(UINT8 gsi) { return gsi == 0 ? IOAPIC_PIN_IRQ0 : gsi; }

void gsi_raise(UINT8 gsi)          { pic_raise_irq(gsi);          if (ioapic_present()) ioapic_set_level(pin_of(gsi), TRUE); }
void gsi_lower(UINT8 gsi)          { pic_lower_irq(gsi);          if (ioapic_present()) ioapic_set_level(pin_of(gsi), FALSE); }
void gsi_spark(UINT8 gsi)          { pic_spark_irq(gsi);          if (ioapic_present()) ioapic_edge(pin_of(gsi)); }
void gsi_spark_coalesce(UINT8 gsi) { pic_spark_irq_coalesce(gsi); if (ioapic_present()) ioapic_edge(pin_of(gsi)); }
void gsi_spark_restore(UINT8 gsi)  { pic_spark_irq_restore(gsi); }
void gsi_revoke(UINT8 gsi)         { pic_clear_pending_irq(gsi);  if (ioapic_present()) ioapic_set_level(pin_of(gsi), FALSE); }

void gsi_pirq_level(UINT8 pirq, BOOLEAN level)
{
    if (ioapic_present() && pirq < 8) ioapic_set_level((UINT8)(16 + pirq), level);
}
