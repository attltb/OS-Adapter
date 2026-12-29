#ifndef SYSCONFIG_H
#define SYSCONFIG_H

#include <efi.h>

/*
 * sysconfig — host CPU/cache fact readers + R4 System Configurations
 * resolver.
 *
 * Each "auto" entry in setup_cfg.[sysconfig] is filled at table-paint
 * time by the matching auto_* function below.  Verbatim entries skip
 * the helpers entirely; the resolver just copies them out.
 *
 * The auto_cpu_brand getter is also used by boot.c::boot_emit_upper_layout
 * for the R2 vintage POST upper layout, so the two screens stay in sync.
 *
 * All getters return the length written to `out` (NUL excluded) and
 * always NUL-terminate.  Caps below 16 may truncate the longer fields.
 */

/* Host CPU brand string from CPUID 0x80000002..04, with vintage trim
 * (drop "(R)"/"(TM)"/"(C)", drop " with <X> Graphics" tail, drop
 * trailing " CPU"/" Processor", collapse internal whitespace runs).
 * Returns 0 if CPUID doesn't expose the extended brand leaves.
 * boot.c uses this for the R2 upper layout CPU row. */
UINT32 sysconfig_auto_cpu_brand(char *out, UINT32 cap);

/* ================================================================== */
/* R4 System Configurations resolver                                   */
/* ================================================================== */

/* Each field corresponds to one row in the [sysconfig] section of
 * /SETUP.INI.  The ordering is reused as the cell-paint order in the
 * R4 table builder. */
typedef enum {
    SYSCFG_CPU_TYPE = 0,
    SYSCFG_CPU_CLOCK_MHZ,
    SYSCFG_CACHE_MEMORY,
    SYSCFG_EDO_DRAM_ROWS,
    SYSCFG_SERIAL_PORTS,
    SYSCFG_PARALLEL_PORTS,
    SYSCFG_FIELD_COUNT,
} sysconfig_field_t;

/* Resolve a [sysconfig] field for table display.  Reads the configured
 * value from the setup_cfg singleton; if the value is "auto" (case-
 * insensitive), substitutes the host-derived live value.  Verbatim
 * strings are copied as-is.  Returns the length written (NUL excluded);
 * `out` is always NUL-terminated when cap > 0.
 *
 * "auto" reads the emulated machine: CPUID (CPU, cache), the 440FX DRB map
 * (EDO rows), the COM/LPT decode (ports). */
UINT32 sysconfig_resolve(sysconfig_field_t field, char *out, UINT32 cap);

/* The "Cache Memory" size in KB (L2 if the part has one, else L1). */
UINT32 sysconfig_cache_kb(void);
/* The guest part's signature (CPUID.1 EAX · a 486's reset EDX) — 6.00PG «CPU ID/ucode ID» */
UINT32 sysconfig_cpu_signature(void);

/* ================================================================== */
/* R4 table painter                                                    */
/* ================================================================== */

/* Render the System Configurations table into a host-side 80x25 char/attr
 * page.  Called from vmm_main() just before vcpu_session().
 *
 * Nothing is written to guest VRAM.  The page goes out as the fw_cfg file
 * "opt/osa/sysconfig" and SeaBIOS puts it on screen (bootsplash.c), which
 * keeps the VRAM layout the VGA layer's business — painting it here directly
 * is what silently broke the table when text moved into the plane-interleaved
 * store.  SeaBIOS fills in the PCI rows after PCI init, then the guest OS
 * boots on top of it.
 *
 * Cells use attribute 0x07 (light gray on black) so DOS INT 10h
 * teletype output that overwrites the table inherits a normal display
 * color — the BIOS preserves the existing attribute byte on AH=0x0E
 * writes. */
/* Render the System Configurations page into the host-side buffer.  Nothing is
 * written to guest VRAM — SeaBIOS puts the page on screen (fw_cfg file
 * "opt/osa/sysconfig"), so the layout of VRAM stays the VGA layer's business. */
void sysconfig_paint_screen(void);

/* The rendered 80x25 char/attr page, for fw_cfg to publish. */
const UINT8 *sysconfig_page(UINT32 *len);

#endif /* SYSCONFIG_H */
