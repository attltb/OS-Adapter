#ifndef BIOS_SYSFLASH_H
#define BIOS_SYSFLASH_H

#include <efi.h>

/*
 * SST 29EE010 — the system BIOS flash part (128 KB).
 *
 * Why this exists: the system ROM on the boards we emulate is not a mask ROM,
 * it is a flash chip the BIOS writes back to.  A period Award BIOS stores two
 * things there that it rebuilds on every POST:
 *
 *   chip 0x1C000 (guest 0xFC000 / 0xFFFFC000)  DMI / SMBIOS tables
 *   chip 0x1D000 (guest 0xFD000 / 0xFFFFD000)  ESCD ("ACFG" — PnP config)
 *
 * Without a writable part those writes go nowhere, the BIOS reads the pristine
 * 0xFF back, and POST ends with "ERROR -- Can't Write ESCD".  Both windows are
 * erased (0xFF) in the shipped ROM image and populated only at run time, which
 * is why the ROM file alone never showed them.
 *
 * How the BIOS reaches us (measured on the p65up5 NDKN0218 Award ROM, 2026-08-04
 * by disassembling the decompressed image — see resources/nvram/README.md for
 * how to obtain it):
 *
 *   F000:721A  enters protected mode and loads DS from its own GDT at F000:71EC
 *              sel 0x10 base 0xFFFE0000 | sel 0x18 base 0xFFFF0000 (data, r/w)
 *   F000:7454  mov byte [0x5555],0xAA / [0x2AAA],0x55 / [0x5555],0xA0
 *              then copies BX = 0x80 = 128 bytes to DS:SI    (JEDEC page program)
 *   F000:73CE  DQ6 toggle-bit poll
 *   F000:739D  byte-for-byte compare; mismatch retries 10x then fails
 *
 * So the accesses arrive at the HIGH alias, not through the PAM window — which
 * is why nothing showed up in a PAM trace.  Addresses are decoded on both
 * aliases here.
 *
 * Reference model: 86Box src/mem/sst_flash.c (sst_flash_29ee010_device, the part
 * its p65up5 machine registers).  Same command set, same 128-byte page, same
 * software-data-protection default.
 */

/* Bind the flash to its array — the 128 KB the guest sees at 0xE0000-0xFFFFF and
 * at 0xFFFE0000-0xFFFFFFFF.  `array` is the host pointer to that region inside
 * the ROM buffer; the model programs it in place, so the guest's read paths
 * (EPT fast path, PAM rom_hpa, JIT himap) all observe the result with no
 * extra plumbing.  Call once from bios_init after the image is copied. */
void sysflash_init(UINT8 *array, UINT32 size);

/* Decode a guest write.  TRUE = the address is inside the part and the cycle was
 * consumed (which for a non-command write means "ignored", exactly as a real
 * protected chip does).  FALSE = not our address; caller keeps its old
 * behaviour. */
BOOLEAN sysflash_write(UINT32 gpa, UINT8 val);
/* «이 gpa 가 플래시 백업인가» — 블록 캐시의 스탬프-없는 캐시 자격 (jit.c 히트 경로). */
BOOLEAN sysflash_covers(UINT32 gpa);

/* Software-ID reads (JEDEC 0x90).  TRUE = *out was filled.  Normal reads are
 * NOT claimed — they come from the array through the ordinary mappings. */
BOOLEAN sysflash_read(UINT32 gpa, UINT8 *out);

/* Persistence (/SYSFLASH.BIN on the metadata partition).  Load overlays a saved
 * array over the freshly-copied ROM image; it refuses a file whose recorded ROM
 * fingerprint differs, so a saved ESCD can never be pasted onto a different
 * BIOS.  Flush is settle-driven like the CMOS battery — see sysflash_tick_1hz. */
BOOLEAN sysflash_load_from_disk(void);
void    sysflash_flush_if_dirty(void);

/* Drive the write-back settle counter.  Called once per second from the RTC
 * tick, the same BSP-timer context the CMOS battery write-back uses. */
void sysflash_tick_1hz(void);

#endif /* BIOS_SYSFLASH_H */
