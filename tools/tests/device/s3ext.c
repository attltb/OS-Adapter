/*
 * tools/tests/s3ext.c
 *
 * OS Adapter Layer 2 scenario S47 — ACPI S3 extended surface beyond
 * S22 s3test.  Covers three S3 behaviours:
 *
 *   _S3 Package (SLP_TYP=1)                              — DSDT presence
 *   _PTS / _WAK stub                                     — DSDT stubs (added in this round)
 *   FACS.FirmwareWakingVector → real-mode vCPU redirect   — FWV resume path
 *
 * Split verification model:
 *
 *   - Host-side: acpi_build.c scans DSDT bytes after table generation
 *     and logs `[ACPI-DSDT] _S3=1 _S4=1 _S5=1 _PTS=1 _WAK=1`.  Acts
 *     as the host-axis proof of DSDT content.  Independent of guest
 *     reachability — host has direct access to dsdt_aml[].
 *
 *   - Guest-side: this .COM scans the F-segment (0xE0000..0xFFFFF) for
 *     the RSDP signature, verifies its presence + the RSDT pointer it
 *     contains points at a table with signature "RSDT" (when reachable
 *     in real-mode 1MB segmentation).  If the RSDT linear address is
 *     > 0x100000, we skip the deeper walk (high-memory unreal-mode
 *     access is outside .COM scope; the host-side scan covers the
 *     content check).
 *
 *   - FWV redirect path: pm_s3_enter on ours-axis walks RSDP → FADT →
 *     FACS → reads FWV → vCPU redirect.  Already verified end-to-end
 *     via the DEBUG_MODE Ctrl+Alt+F8 hotkey (see s3.h dev helpers).
 *     This .COM does NOT re-verify the redirect from guest land
 *     (FACS at >1MB makes the FWV write impractical from real-mode
 *     DOS).  The dev-hotkey + host log "[S3] enter" / "[S3] FWV..."
 *     stays as the evidence.
 *
 * The remaining two ■구현 rows (host PM1a direct outw, host wake
 * trampoline) require real-hardware sleep and stay ■구현.
 */

#include <i86.h>
#include "test_lib.h"

/* ACPI signatures (little-endian 4-byte) */
#define SIG_RSDP_LO  0x20445352UL    /* "RSD " */
#define SIG_RSDP_HI  0x20525450UL    /* "PTR " */
#define SIG_RSDT     0x54445352UL    /* "RSDT" */

/* =====================================================================
 * Memory access — real-mode FAR pointer only.  >1MB addrs unreachable.
 * =====================================================================
 */

static unsigned long lin_peek32(unsigned long lin)
{
    unsigned int seg = (unsigned int)((lin >> 4) & 0xFFFF);
    unsigned int off = (unsigned int)(lin & 0xF);
    unsigned long __far *p = MK_FP(seg, off);
    return *p;
}

#define TAG "[S3EXT] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * Find RSDP in F-segment (0xE0000..0xFFFF0)
 * =====================================================================
 */

static unsigned long find_rsdp(void)
{
    unsigned long lseg;
    unsigned int  off;

    for (lseg = 0xE000UL; lseg <= 0xFF00UL; lseg += 0x100UL) {
        unsigned int seg = (unsigned int)lseg;
        for (off = 0; off <= 0xFFF0; off += 0x10) {
            unsigned long __far *p = MK_FP(seg, off);
            if (p[0] == SIG_RSDP_LO && p[1] == SIG_RSDP_HI) {
                return ((unsigned long)seg << 4) + off;
            }
            if (off == 0xFFF0) break;
        }
    }
    return 0;
}

int main(void)
{
    unsigned long rsdp_lin, rsdt_lin;
    unsigned char rsdp_rev, rsdp_chksum;

    log_str(TAG); log_str("begin\n");

    /* ----- Find RSDP ------------------------------------------------ */
    rsdp_lin = find_rsdp();
    log_tag("rsdp_lin"); log_hex32(rsdp_lin);
    log_str(" "); log_pass(rsdp_lin != 0); log_nl();
    if (!rsdp_lin) goto done;

    /* RSDP layout (ACPI 1.0): signature[8] + checksum[1] + oem_id[6] +
     * revision[1] + rsdt_phys[4] */
    rsdp_chksum = (unsigned char)((lin_peek32(rsdp_lin + 8) >> 0) & 0xFF);
    rsdp_rev    = (unsigned char)((lin_peek32(rsdp_lin + 12) >> 24) & 0xFF);
    rsdt_lin    = lin_peek32(rsdp_lin + 16);

    log_tag("rsdp_chksum_present"); log_str("="); log_hex8(rsdp_chksum); log_nl();
    log_tag("rsdp_revision"); log_str("="); log_hex8(rsdp_rev); log_nl();
    log_tag("rsdt_lin"); log_hex32(rsdt_lin); log_nl();

    /* ----- If RSDT is below 1MB, verify its signature.  Otherwise log
     * and rely on host-side verification.
     */
    if (rsdt_lin < 0x100000UL) {
        unsigned long sig = lin_peek32(rsdt_lin);
        log_tag("rsdt_sig"); log_hex32(sig);
        log_str(" "); log_pass(sig == SIG_RSDT); log_nl();
    } else {
        log_tag("rsdt_high_mem"); log_str("=1 ");
        log_str("(>=1MB, host-side verification via [ACPI-DSDT] log)");
        log_nl();
    }

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
