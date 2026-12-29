/*
 * tools/tests/fwcfg.c
 *
 * OS Adapter Layer 2 scenario S48 — fw_cfg device + ACPI table publish
 * surface.  Covers five table-publish behaviours (fw_cfg → SeaBIOS):
 *
 *   RSDP / RSDT / FADT / FACS / MADT 헤더 인코더
 *   DSDT AML (3569 B)
 *   fw_cfg etc/acpi/{rsdp,tables,dsdt} + etc/table-loader publish
 *   SeaBIOS romfile_loader_execute 통과
 *   자체 ACPI walker (RSDP → RSDT → FADT → FACS)
 *
 * Verification strategy:
 *   Phase A — fw_cfg signature.  Select key 0x0000, read 4 bytes,
 *             expect "QEMU".  Confirms fw_cfg device alive + classic
 *             non-DMA protocol works.
 *   Phase B — FW_CFG_FILE_DIR enumeration.  Select key 0x0019, read
 *             u32 BE entry count + verify the four etc/acpi/* file
 *             entries are present by name.  Confirms ACPI tables
 *             registered for SeaBIOS pickup.
 *   Phase C — read etc/acpi/rsdp via fw_cfg.  Verify the bytes
 *             retrieved start with "RSD PTR " signature.  Confirms
 *             our acpi_build.c encoded the RSDP correctly.
 *   Phase D — read etc/table-loader, check it's non-empty + first
 *             command opcode is one of the romfile_loader_cmd values
 *             (ALLOCATE=1, ADD_POINTER=2, ADD_CHECKSUM=3).
 *   Phase E — memory RSDP scan.  Confirm SeaBIOS executed the loader
 *             script and placed RSDP in F-segment, walkable by our
 *             pm_s3_enter ACPI walker.
 *
 * 3-axis expectations:
 *   ours + native QEMU: Phases A-E all PASS.  Both have fw_cfg.
 *   Bochs: Phases A-D expected divergence — Bochs's BIOS-bochs-latest
 *          publishes ACPI tables directly, no fw_cfg device.  Phase E
 *          still PASSes (RSDP is published by Bochs's own mechanism).
 *
 * Filename `fwcfg` is 5 chars — FAT 8.3 fit.
 */

#include <i86.h>
#include "test_lib.h"

/* =====================================================================
 * fw_cfg ports + selector keys
 * =====================================================================
 */

#define PORT_FW_CFG_CTL    0x0510
#define PORT_FW_CFG_DATA   0x0511

#define FW_CFG_SIGNATURE   0x0000
#define FW_CFG_FILE_DIR    0x0019
#define FW_CFG_FILE_FIRST  0x0020

/* =====================================================================
 * Port helpers
 * =====================================================================
 */

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];

static void fw_cfg_select(unsigned int key)
{
    out_word(PORT_FW_CFG_CTL, key);
}

static unsigned char fw_cfg_read_byte(void)
{
    return in_byte(PORT_FW_CFG_DATA);
}

/* Read u32 big-endian (network byte order — fw_cfg convention for
 * file dir count + per-entry size). */
static unsigned long fw_cfg_read_u32_be(void)
{
    unsigned long v;
    v  = ((unsigned long)fw_cfg_read_byte()) << 24;
    v |= ((unsigned long)fw_cfg_read_byte()) << 16;
    v |= ((unsigned long)fw_cfg_read_byte()) << 8;
    v |= ((unsigned long)fw_cfg_read_byte());
    return v;
}

static unsigned int fw_cfg_read_u16_be(void)
{
    unsigned int v;
    v  = ((unsigned int)fw_cfg_read_byte()) << 8;
    v |= ((unsigned int)fw_cfg_read_byte());
    return v;
}

/* =====================================================================
 * Reporting
 * =====================================================================
 */

#define TAG "[FWCFG] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* =====================================================================
 * RSDP scan helper (same as S47)
 * =====================================================================
 */

#define SIG_RSDP_LO  0x20445352UL    /* "RSD " */
#define SIG_RSDP_HI  0x20525450UL    /* "PTR " */

static unsigned long find_rsdp(void)
{
    unsigned long lseg;
    unsigned int  off;
    for (lseg = 0xE000UL; lseg <= 0xFF00UL; lseg += 0x100UL) {
        unsigned int seg = (unsigned int)lseg;
        for (off = 0; off <= 0xFFF0; off += 0x10) {
            unsigned long __far *p = MK_FP(seg, off);
            if (p[0] == SIG_RSDP_LO && p[1] == SIG_RSDP_HI)
                return ((unsigned long)seg << 4) + off;
            if (off == 0xFFF0) break;
        }
    }
    return 0;
}

/* =====================================================================
 * Phases
 * =====================================================================
 */

static void phase_a_signature(void)
{
    unsigned char b[4];
    int i;

    fw_cfg_select(FW_CFG_SIGNATURE);
    for (i = 0; i < 4; i++) b[i] = fw_cfg_read_byte();

    log_tag("signature"); log_str("=");
    for (i = 0; i < 4; i++) {
        if (b[i] >= 0x20 && b[i] < 0x7F) log_char((char)b[i]);
        else log_char('?');
    }
    log_str(" ");
    log_pass(b[0] == 'Q' && b[1] == 'E' && b[2] == 'M' && b[3] == 'U');
    log_nl();
}

/* Enumerate FILE_DIR.  Look for the 4 etc/acpi/* + etc/table-loader
 * file entries.  Each entry layout (per QEMU fw_cfg spec):
 *   u32 BE  size
 *   u16 BE  select key
 *   u16 BE  reserved
 *   char    name[56]
 * = 64 bytes total per entry.
 */

static int name_matches(const unsigned char *name, const char *target)
{
    int i;
    for (i = 0; i < 56; i++) {
        if (target[i] == 0) {
            return name[i] == 0;
        }
        if (name[i] != (unsigned char)target[i]) return 0;
    }
    return 1;
}

/* select keys discovered during phase B — used by C and D.  0 = not
 * found yet. */
static unsigned int g_rsdp_key   = 0;
static unsigned int g_tables_key = 0;
static unsigned int g_dsdt_key   = 0;
static unsigned int g_loader_key = 0;
static unsigned long g_rsdp_size = 0;

static void phase_b_file_dir(void)
{
    unsigned long count;
    unsigned long i;
    int           found_rsdp = 0, found_tables = 0, found_dsdt = 0, found_loader = 0;
    unsigned char name[56];
    unsigned long size;
    unsigned int  select, reserved;

    fw_cfg_select(FW_CFG_FILE_DIR);
    count = fw_cfg_read_u32_be();
    log_tag("file_dir_count"); log_dec((unsigned int)count); log_nl();

    if (count == 0 || count > 200) {
        log_tag("file_dir"); log_str("FAIL (count out of range)\n");
        return;
    }

    for (i = 0; i < count; i++) {
        unsigned int j;
        size     = fw_cfg_read_u32_be();
        select   = fw_cfg_read_u16_be();
        reserved = fw_cfg_read_u16_be();
        (void)reserved;
        for (j = 0; j < 56; j++) name[j] = fw_cfg_read_byte();

        if (name_matches(name, "etc/acpi/rsdp")) {
            found_rsdp = 1;
            g_rsdp_key = select;
            g_rsdp_size = size;
            log_tag("file_etc_acpi_rsdp"); log_str("size=");
            log_dec((unsigned int)size); log_str(" select=");
            log_hex16(select); log_nl();
        }
        if (name_matches(name, "etc/acpi/tables")) {
            found_tables = 1;
            g_tables_key = select;
            log_tag("file_etc_acpi_tables"); log_str("size=");
            log_dec((unsigned int)size); log_str(" select=");
            log_hex16(select); log_nl();
        }
        if (name_matches(name, "etc/acpi/dsdt")) {
            found_dsdt = 1;
            g_dsdt_key = select;
            log_tag("file_etc_acpi_dsdt"); log_str("size=");
            log_dec((unsigned int)size); log_str(" select=");
            log_hex16(select); log_nl();
        }
        if (name_matches(name, "etc/table-loader")) {
            found_loader = 1;
            g_loader_key = select;
            log_tag("file_etc_table_loader"); log_str("size=");
            log_dec((unsigned int)size); log_str(" select=");
            log_hex16(select); log_nl();
        }
    }

    /* dsdt may be embedded in etc/acpi/tables on native QEMU (it
     * packs RSDT/FADT/FACS/DSDT/MADT into a single tables file).
     * Don't require dsdt as a separate file for native compatibility.
     * Our impl publishes them separately; both are spec-compliant. */
    log_tag("all_acpi_files");
    log_str("rsdp="); log_dec(found_rsdp);
    log_str(" tables="); log_dec(found_tables);
    log_str(" dsdt="); log_dec(found_dsdt);
    log_str(" loader="); log_dec(found_loader);
    log_str(" ");
    log_pass(found_rsdp && found_tables && found_loader);   /* dsdt optional */
    log_nl();
}

static void phase_c_rsdp_content(void)
{
    unsigned char buf[20];   /* RSDP ACPI 1.0 size = 20 bytes */
    int i;

    if (g_rsdp_key == 0) {
        log_tag("rsdp_content"); log_str("SKIP (etc/acpi/rsdp not found)\n");
        return;
    }

    fw_cfg_select(g_rsdp_key);
    for (i = 0; i < 20; i++) buf[i] = fw_cfg_read_byte();

    log_tag("rsdp_signature"); log_str("=");
    for (i = 0; i < 8; i++) {
        if (buf[i] >= 0x20 && buf[i] < 0x7F) log_char((char)buf[i]);
        else log_char('?');
    }
    log_str(" ");
    log_pass(buf[0] == 'R' && buf[1] == 'S' && buf[2] == 'D' && buf[3] == ' ' &&
             buf[4] == 'P' && buf[5] == 'T' && buf[6] == 'R' && buf[7] == ' ');
    log_nl();

    log_tag("rsdp_revision"); log_str("="); log_hex8(buf[15]); log_nl();
}

static void phase_d_table_loader(void)
{
    /* Read first 4 bytes — the first command's opcode (u32 LE).
     * Valid opcodes: 1=ALLOCATE, 2=ADD_POINTER, 3=ADD_CHECKSUM
     * (per QEMU fw_cfg spec).  Native QEMU may have additional
     * opcodes 4=WRITE_POINTER, etc. — allow up to 4. */
    unsigned char buf[4];
    unsigned long opcode;
    int i;

    if (g_loader_key == 0) {
        log_tag("loader_content"); log_str("SKIP (etc/table-loader not found)\n");
        return;
    }

    fw_cfg_select(g_loader_key);
    for (i = 0; i < 4; i++) buf[i] = fw_cfg_read_byte();
    opcode = ((unsigned long)buf[0])
           | ((unsigned long)buf[1] << 8)
           | ((unsigned long)buf[2] << 16)
           | ((unsigned long)buf[3] << 24);

    log_tag("loader_first_opcode"); log_hex32(opcode);
    log_str(" "); log_pass(opcode >= 1 && opcode <= 4); log_nl();
}

static void phase_e_rsdp_in_memory(void)
{
    unsigned long rsdp = find_rsdp();
    log_tag("rsdp_in_fseg"); log_hex32(rsdp);
    log_str(" "); log_pass(rsdp != 0); log_nl();
}

/* =====================================================================
 * main
 * =====================================================================
 */

int main(void)
{
    log_str(TAG); log_str("begin\n");

    phase_a_signature();
    phase_b_file_dir();
    phase_c_rsdp_content();
    phase_d_table_loader();
    phase_e_rsdp_in_memory();

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
