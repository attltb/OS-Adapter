#ifndef BIOS_INIT_H
#define BIOS_INIT_H

#include <efi.h>

/*
 * bios_init — load the embedded SeaBIOS image into the guest address
 * space.  All host-side BIOS handlers (INT 10/13/14/15/16/17/19/1A,
 * POST, IVT setup, F-segment fixed tables, call16 nested-VMRUN
 * dispatch) are gone; SeaBIOS owns all of that now.  This function is
 * the only thing the bios/ directory still publishes.
 *
 * The 256KB image is mapped at two aliases:
 *   0xE0000  – 0xFFFFF      (last 128KB, low shadow with reset vector)
 *   0xFFFC0000 – 0xFFFFFFFF  (full 256KB, high alias for 32-bit POST)
 * Both back the same host buffer; no extra RAM is consumed.  See
 * init.c for the rationale.
 */
void bios_init(void);

/* Can this build boot machine `id`'s period ROM — a ROM File picked in Setup,
 * or the blob embedded for that machine?  The blob is always
 * generated and is a zero-length stub when the gitignored 86Box rom set is
 * absent, so this is a build fact, answerable before any init runs.  The
 * machine resolver asks it (guest/machine.c): a machine whose ROM we do not
 * carry must degrade as a whole, not just in its firmware. */
BOOLEAN bios_period_rom_available(UINT8 machine_id);
BOOLEAN bios_period_rom_builtin(UINT8 machine_id);   /* this build carries it (the dev box's) */

/* The running machine's period ROM's own name — «Award Modular BIOS v4.51G» as
 * the ROM image spells it (§post-period header, 2026-11-24).  FALSE when the
 * machine boots SeaBIOS, or the name is not readable in the image (a compressed
 * ROM — p65up5's — or an unknown one): the caller says something general. */
BOOLEAN bios_period_rom_name(char *out, UINTN cap);

#endif /* BIOS_INIT_H */
