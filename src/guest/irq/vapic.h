/*
 * §vapic — TPR acceleration for 32-bit Windows XP / Server 2003 (DESIGN-P4-CLASS §6 A5 (a) · user decision 11-30).
 *
 * A port of QEMU hw/i386/vapic.c + pc-bios/optionrom/kvmvapic.S (src/guest/irq/vapic/).  XP's APIC HAL touches the
 * local APIC's TPR (FEE00080) tens of thousands of times a second; our LAPIC is in userspace, so on the HV engine every
 * touch is a VM exit.  The option ROM (fw_cfg «genroms/kvmvapic.bin», run by SeaBIOS at POST) carries small TPR
 * handlers and a TPR record in RAM.  On a TPR access we decode the guest instruction behind it and patch it into a
 * call to those handlers; from then on that instruction reads and writes the RAM record — no exit — and our LAPIC
 * reads the record wherever it needs the TPR (lapic.c §vapic-sync).  The handlers raise one exit (port 7Eh) only when a
 * lowered TPR un-masks a pending interrupt.
 *
 * Engines: the patching is done only on the HV engine (the JIT runs a TPR access as a function call — nothing to
 * gain, and patching the instruction the JIT is executing is not safe).  Patched code runs on either engine: the RAM
 * record is engine-independent.  Uniprocessor handlers only (CFG_GUEST_SMP = 1).
 *
 * Machine: a board with a local APIC (has_lapic — i845) and the knob VAPIC (default 1 · VAPIC=0 = no ROM, nothing
 * patched — the old behaviour).
 */
#ifndef GUEST_IRQ_VAPIC_H
#define GUEST_IRQ_VAPIC_H

#include <efi.h>

void         vapic_init(void);                 /* machine.c, after lapic_init */
/* §s3-carry — the state across the S3 re-exec (as a snapshot carries it): the TPR record's forced DRAM range, reporting,
 * the LAPIC's record.  XP's HAL keeps its patched TPR accesses in RAM, so the woken machine must keep serving them. */
int          vapic_s3_save(void *file);
int          vapic_s3_load(void *file);
const UINT8 *vapic_rom(UINT32 *len);           /* fw_cfg: the ROM, or NULL (len 0) when off */
/* lapic.c, on a TPR register access through the MMIO window (outside its lock).  write = the guest wrote TPR. */
void         vapic_tpr_access(BOOLEAN write);

/* hyb_meter.c — is a TPR access at this guest-physical address one the HV engine would patch away (reporting is on)?
 * The Hybrid's «what would HV cost» then counts it as RAM, not as an exit: on the HV engine each instruction exits once,
 * is patched, and from then on reads and writes the RAM record. */
BOOLEAN      vapic_tpr_patchable(UINT32 gpa);
UINT32       vapic_tpr_gpa(void);           /* 위 판정의 dword 주소 (안 하면 0xFFFFFFFF) — §hyb-tpr */

#endif /* GUEST_IRQ_VAPIC_H */
