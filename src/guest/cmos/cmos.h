#ifndef DEV_CMOS_H
#define DEV_CMOS_H

#include <efi.h>
#include "guest/cmos_spec.h"

/* ================================================================== */
/* Virtual CMOS/RTC (ports 0x70-0x71)                                 */
/*                                                                     */
/* RTC time/date registers (0x00-0x09 + century 0x32) are simulated   */
/* on the TSC axis: cmos_init() seeds the base from host hardware     */
/* once, and every subsequent read computes the current value from    */
/* (tsc_now() − base_tsc).  This means the virtual clock freezes       */
/* during tsc_pause windows (debug_printf, checkpoint) so device-      */
/* local time stays consistent with PIT/VGA which are on the same     */
/* axis.                                                               */
/*                                                                     */
/* Status registers (0x0A-0x0D) live in a small control-register      */
/* file; general CMOS RAM (0x0E-0x7F) is backed by a local array.     */
/* No UEFI dependency — works at any point in the run.                  */
/*                                                                     */
/* Hardware register constants are in guest/cmos_spec.h.              */
/* ================================================================== */

/* Initialize CMOS state */
void cmos_init(void);

/* §rtc-owed — a device call holds the vCPU thread (TRUE … FALSE): periodic ticks missed meanwhile are made up */
void rtc_cpu_stall(BOOLEAN on);

/* Register CMOS ports with the I/O dispatcher */
void cmos_ioport_init(void);

/* ================================================================== */
/* RTC date/time accessors (for the Setup utility's Main tab)          */
/*                                                                     */
/* All values are in calendar form, not BCD/12h-AM/PM.  `year` is the  */
/* full year (e.g. 2026), not year-in-century.                         */
/* ================================================================== */

void cmos_get_datetime(UINT16 *year, UINT8 *month, UINT8 *day,
                       UINT8 *hour, UINT8 *minute, UINT8 *second);

/* Replace the RTC seed.  Re-anchors base_tsc to "now" so the virtual    *
 * clock continues from this moment forward.  `year` is the full year   *
 * (e.g. 2026); the day-of-week is derived from the date via Zeller.    */
void cmos_set_datetime(UINT16 year, UINT8 month, UINT8 day,
                       UINT8 hour, UINT8 minute, UINT8 second);

/* Factory snapshot datetime — install-time target stored as absolute     *
 * fields (NOT offset) at /CMOS.DEFAULTS.INI [cmos] year/month/day/...    *
 * Lazy-loaded on first call.  Returns TRUE and fills out params on       *
 * success; FALSE if the file is missing or malformed.                    *
 *                                                                         *
 * Use case: Load Setup Defaults reverts vCMOS to install-time target     *
 * (e.g. 1995-01-01) by reading absolute time here and feeding it into    *
 * cmos_set_datetime() — which recomputes the live offset against the     *
 * current host wall.  Storing absolute time (not the install-time        *
 * offset) is essential because Load Defaults is invoked LATER when host  *
 * wall has advanced. */
BOOLEAN cmos_factory_get_datetime(UINT16 *year, UINT8 *month, UINT8 *day,
                                  UINT8 *hour, UINT8 *minute, UINT8 *second);

/* ================================================================== */
/* CMOS RAM accessors (for save/load to metadata partition)            */
/* ================================================================== */

/* Return pointer to the internal CMOS RAM array (128 bytes, regs 0x00-0x7F).
 * Registers 0x00-0x0D are RTC — those slots are unused by runtime reads
 * (the TSC-axis simulator owns time + status), but the 128-byte layout
 * is preserved so on-disk cmos_data_t.standard stays binary-compatible. */
const UINT8 *cmos_get_ram(void);

/* Overwrite the internal CMOS RAM array from a 128-byte source buffer.
 * Typically called at startup to restore saved CMOS state. */
void cmos_set_ram(const UINT8 *src);

/* Save CMOS RAM to the metadata partition (sector 1, cmos_data_t).
 * Returns TRUE on success. */
BOOLEAN cmos_save_to_disk(void);

/* Load CMOS RAM from the metadata partition (sector 1, cmos_data_t).
 * Returns TRUE on success; on failure, CMOS RAM is unchanged. */
BOOLEAN cmos_load_from_disk(void);

/* Reset CMOS fields that describe detected hardware (floppy 0x10,
 * HDD type 0x12 + per-drive geometry 0x19-0x2C, equipment bit 0).
 * Intended to run AFTER cmos_load_from_disk() and BEFORE disk attach
 * pass — the saved-on-disk copy reflects yesterday's hardware and
 * must be re-derived from the current attach pass.  Settings that
 * the user cares about (boot order, RTC alarm, etc.) are left intact. */
void cmos_reset_detected_hw(void);

/* Mark a floppy drive as present in CMOS 0x10 + sync equipment byte.
 *   drv_idx  0 = drive A, 1 = drive B
 *   type     CMOS floppy type code (1=360K, 2=1.2M, 3=720K, 4=1.44M, 5=2.88M).
 * Called by fdc_dev_attach when a real FDD is bound. */
void cmos_set_floppy(UINT8 drv_idx, UINT8 type);

/* Populate CMOS hard-disk geometry registers for drive 0 or 1.
 * Matches what Bochs cmos.cc writes when an ata-master/slave is set
 * up via bochsrc.  Without this, hard_drive_post sees drive-type=0
 * and never calls fill_fdpt, leaving INT 41h/46h tables at all zeros
 * (breaks INT 13h AH=08h/48h geometry queries).
 *
 *   drv_idx  0 = primary master (BIOS 0x80), 1 = secondary (0x81)
 *   cyls/heads/spt = physical geometry
 *
 * CMOS 0x12 gets high nibble 0xF for drive 0, low nibble 0xF for
 * drive 1 (marks "extended type" → look at 0x19/0x1A).
 * CMOS 0x19 / 0x1A = 47 (user-definable type).
 * CMOS 0x1B-0x23 (drive 0) / 0x24-0x2C (drive 1) = geometry. */
void cmos_set_hdd(UINT8 drv_idx, UINT16 cyls, UINT8 heads, UINT8 spt);

/* Seed CMOS 0x39/0x3A — the INT 13h geometry TRANSLATION SeaBIOS reads instead
 * of running its own heuristic for ATA drives (block.c get_translation:
 * "Emulators pass in the translation info via nvram").  Keyed on the IDE
 * position (channel*2 + slave), NOT the HDD ordinal that cmos_set_hdd uses.
 * Leaving it zero means TRANSLATION_NONE, which caps INT 13h CHS reach at
 * 1024 cylinders — half of a 1 GB disk.  Full story in cmos.c. */
void cmos_set_hdd_translation(UINT8 ide_pos, UINT16 cyls, UINT8 heads, UINT8 spt);

/* Publish the ini's boot priority where a PERIOD BIOS will look for it.
 *
 * SeaBIOS takes its boot order from the fw_cfg "bootorder" file, which is a
 * QEMU/SeaBIOS invention — a real Award BIOS has never heard of it and reads
 * its own Setup fields out of CMOS instead.  So a run with BIOS_ROM= silently
 * ignored `priority` and always booted whatever Award's default was; a CD-first
 * install scenario could not boot its CD at all.
 *
 * The register was measured, not guessed: two 86Box runs differing ONLY in the
 * Award "BIOS FEATURES SETUP > Boot Sequence" field, each saved through the
 * BIOS's own Save & Exit, diffed to exactly one changed byte — CMOS 0x3C, low
 * nibble (0 = A,C / 1 = C,A / 3 = CDROM,C,A).  The upper nibble holds other
 * BIOS-features flags and is preserved.  No checksum byte moved.
 *
 *   first  the FIRST entry of boot_cfg.priority[] (a BIOS drive number:
 *          0x00 floppy / 0x80 HDD / 0xE0 first CD).  Award's field is a fixed
 *          menu, not a free list, so only the head of the list is expressible.
 *
 * ★ROM-specific: 0x3C and these encodings belong to the Award family we diff
 * against (p65up5).  A different period ROM needs the two-run diff redone. */
void cmos_set_boot_sequence(UINT8 first);

/* Recompute the AT/Award CMOS checksum: the sum of 0x10-0x2D, stored big-endian
 * at 0x2E/0x2F.  SeaBIOS never checks it so we never wrote one, which left the
 * bytes we seed self-inconsistent for any BIOS that does.
 *
 * Range and location are MEASURED, not assumed: after a real Award BIOS
 * finished writing its own CMOS, the sum of 0x10-0x2D over the resulting state
 * was 0x0604 — exactly the value it had stored at 0x2E/0x2F.
 *
 * ★What this does NOT do — and nothing can: it does not stop that BIOS printing
 * "CMOS checksum error - Defaults loaded" on a virgin NVRAM.  That is not a
 * defect and there is no trigger byte to find.  Measured 2026-08-04 by running
 * the SAME ROM on the pure 86Box axis with its nvr file deleted: it prints the
 * identical message and the identical "Press F1 to continue, DEL to enter
 * SETUP", then loads defaults — while the same 86Box with its BIOS-authored nvr
 * boots straight through.  A period BIOS does not trust an NVRAM it did not
 * author, so no checksum WE compute over bytes WE chose can satisfy it; it
 * rebuilds the layout and overwrites the AT block wholesale.  (An earlier note
 * here said this BIOS "never sums 0x10-0x2D before first touching 0x2E" — that
 * came from an incomplete trace.  A full port-I/O trace shows it slurping
 * 0x00-0x7F into a RAM shadow, 0x2E/0x2F included, and doing the arithmetic
 * there where no I/O trace can see it.)
 *
 * The consequence for design, not for this function: ini values that a period
 * BIOS owns can only be applied on the boot AFTER it has authored its NVRAM —
 * which is exactly what cmos_set_boot_sequence does for 0x3C.  Keep this
 * function anyway: a self-consistent checksum is correct on its own terms, the
 * range is confirmed, and the SeaBIOS axis is unaffected.
 *
 * Every seeder that touches 0x10-0x2D calls this itself, so the stored value is
 * correct regardless of device-attach order. */
void cmos_update_checksum(void);

/* Persist guest NVRAM writes (battery-backup).  Call on the paths that end the
 * boot — chipset reset and shutdown.  A no-op unless the guest wrote CMOS.
 *
 * Restore is the twin: once a saved image loads, the ini-driven seeders
 * (floppy/boot sequence) stand down for that boot.  First boot seeds from
 * config; every boot after that, what the guest's own BIOS Setup saved wins —
 * which is what a battery-backed RTC does on real hardware.  The HDD type
 * (cmos_set_hdd) is the exception: SeaBIOS has no Setup, so it follows the
 * attached drives every boot (only a period BIOS stands it down). */
void cmos_flush_if_dirty(void);

#endif /* DEV_CMOS_H */
