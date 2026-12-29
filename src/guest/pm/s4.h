#ifndef GUEST_PM_S4_H
#define GUEST_PM_S4_H

#include <efi.h>

/*
 * pm/s4 — ACPI S4 (Hibernate) entry.
 *
 * Triggered by piix4_acpi when the guest writes SLP_TYP=2 + SLP_EN=1
 * (per our DSDT _S4 Package).  Saves the full snapshot to the
 * hibernate slot and powers off the host.  On the next cold boot,
 * the VMM at startup finds the hibernate slot, restores it, and continues vmrun
 * from the instruction immediately after the guest's outw — so the
 * guest OS sees a normal wake from S4.
 *
 * Cross-session limits noted in project_snapshot_engine_state apply:
 * fn pointers, opl3 chip self-refs, smm.saved_hpa, ne2k_pci all reuse
 * same-session addresses.  Same-binary + same-firmware reload tends
 * to keep ImageBase stable, so the first attempt skips runtime fixup
 * and observes whether resume actually works in dev.  A fixup pass
 * gets added if/when the assumption breaks.
 */

EFI_STATUS pm_s4_enter(void);

#endif /* GUEST_PM_S4_H */
