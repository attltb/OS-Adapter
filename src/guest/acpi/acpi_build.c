/*
 * acpi_build.c — Build minimal ACPI 1.0b tables (RSDP / RSDT / FADT /
 * FACS / MADT / DSDT-stub) and a romfile-loader script, expose them
 * through fw_cfg as etc/acpi/rsdp, etc/acpi/tables, etc/table-loader.
 *
 * Algorithm follows Bochs rombios32.c (LGPL).  Adapted for our env:
 *   - byte-packed assembly into module-local buffers (no segmented
 *     pointers, no AmlCode include — DSDT body is a Phase B-2 task)
 *   - cross-table pointers materialise at SeaBIOS load time via
 *     romfile_loader ADD_POINTER, not by hard-coding GPAs here
 *   - checksums computed by the loader too (ADD_CHECKSUM)
 *
 * What guests see:
 *   - RSDP in F-segment (zone=FSEG → 0xE0000-0xFFFFF), patched so
 *     rsdt_addr points at the RSDT inside the tables blob
 *   - RSDT with two entries (FADT, MADT) plus internal FADT->FACS and
 *     FADT->DSDT pointers, all patched in place
 *   - FADT exposing PIIX4 PM block at 0x600 and SMI port 0xB2, the
 *     same surface our piix4_acpi.c serves
 *   - MADT with one Processor Local APIC entry (UP system).  The APIC
 *     board (i845 · has_lapic) adds the I/O APIC, the IRQ0 → GSI2 and
 *     SCI overrides and the LINT1 NMI; elsewhere there is no I/O APIC
 *     and the guest stays on the dual 8259 pair
 *   - DSDT is a header-only stub (Phase B-2 replaces it with real AML)
 */

#include "guest/acpi/acpi_build.h"
#include "guest/pci/piix4_acpi.h"   /* PIIX4_SCI_IRQ */
#include "tools/serial.h"

#include <string.h>

/* Compiled DSDT.  See Makefile DSDT_AML_H rule. */
#include "dsdt_aml.h"
#include "dsdt_i845_aml.h"          /* P4 — the i845 board (dsdt_i845.dsl) */
#include "guest/machine.h"

/* ============================================================ */
/* ACPI 1.0b data structures (from Bochs rombios32.c)            */
/* ============================================================ */

#define ACPI_TABLE_HEADER_DEF       \
    UINT8  signature[4];             \
    UINT32 length;                   \
    UINT8  revision;                 \
    UINT8  checksum;                 \
    UINT8  oem_id[6];                \
    UINT8  oem_table_id[8];          \
    UINT32 oem_revision;             \
    UINT8  asl_compiler_id[4];       \
    UINT32 asl_compiler_revision

typedef struct __attribute__((packed)) {
    UINT8  signature[8];     /* "RSD PTR " */
    UINT8  checksum;
    UINT8  oem_id[6];
    UINT8  revision;         /* 0 for ACPI 1.0 */
    UINT32 rsdt_physical_address;
} rsdp_descriptor_t;

typedef struct __attribute__((packed)) {
    ACPI_TABLE_HEADER_DEF;
    UINT32 entry[2];          /* FADT, MADT */
} rsdt_descriptor_t;

typedef struct __attribute__((packed)) {
    UINT8  signature[4];      /* "FACS" */
    UINT32 length;
    UINT32 hardware_signature;
    UINT32 firmware_waking_vector;
    UINT32 global_lock;
    UINT32 flags;
    UINT8  reserved[40];
} facs_descriptor_t;

typedef struct __attribute__((packed)) {
    ACPI_TABLE_HEADER_DEF;
    UINT32 firmware_ctrl;     /* FACS */
    UINT32 dsdt;              /* DSDT */
    UINT8  model;
    UINT8  reserved1;
    UINT16 sci_int;
    UINT32 smi_cmd;
    UINT8  acpi_enable;
    UINT8  acpi_disable;
    UINT8  s4bios_req;
    UINT8  reserved2;
    UINT32 pm1a_evt_blk;
    UINT32 pm1b_evt_blk;
    UINT32 pm1a_cnt_blk;
    UINT32 pm1b_cnt_blk;
    UINT32 pm2_cnt_blk;
    UINT32 pm_tmr_blk;
    UINT32 gpe0_blk;
    UINT32 gpe1_blk;
    UINT8  pm1_evt_len;
    UINT8  pm1_cnt_len;
    UINT8  pm2_cnt_len;
    UINT8  pm_tmr_len;
    UINT8  gpe0_blk_len;
    UINT8  gpe1_blk_len;
    UINT8  gpe1_base;
    UINT8  reserved3;
    UINT16 plvl2_lat;
    UINT16 plvl3_lat;
    UINT16 flush_size;
    UINT16 flush_stride;
    UINT8  duty_offset;
    UINT8  duty_width;
    UINT8  day_alrm;
    UINT8  mon_alrm;
    UINT8  century;
    UINT8  reserved4;
    UINT8  reserved4a;
    UINT8  reserved4b;
    UINT32 flags;
} fadt_descriptor_t;

typedef struct __attribute__((packed)) {
    ACPI_TABLE_HEADER_DEF;
    UINT32 local_apic_address;
    UINT32 flags;             /* bit0 = PCAT_COMPAT (dual 8259 present) */
} madt_header_t;

typedef struct __attribute__((packed)) {
    UINT8  type;              /* 0 = Processor Local APIC */
    UINT8  length;            /* sizeof = 8 */
    UINT8  processor_id;
    UINT8  local_apic_id;
    UINT32 flags;             /* bit0 = enabled */
} madt_lapic_entry_t;

/* ============================================================ */
/* Layout inside etc/acpi/tables                                 */
/*                                                               */
/* DSDT lives in a separate fw_cfg file (etc/acpi/dsdt) — see    */
/* table-loader script below.  IASL emits its own valid header    */
/* checksum, the loader's ADD_CHECKSUM still leaves it valid     */
/* because checksum(valid) == 0.                                  */
/* ============================================================ */

typedef struct __attribute__((packed)) {
    rsdt_descriptor_t  rsdt;
    fadt_descriptor_t  fadt;
    facs_descriptor_t  facs;
    struct __attribute__((packed)) {
        madt_header_t      hdr;
        madt_lapic_entry_t cpu0;
        /* A (DESIGN-P4-CLASS §6) — the APIC board only (i845): the MADT's length stops after cpu0 elsewhere,
         * so the other machines' tables stay byte-for-byte what they were. */
        struct __attribute__((packed)) { UINT8 type, length, id, rsvd; UINT32 address, gsi_base; } ioapic;
        struct __attribute__((packed)) { UINT8 type, length, bus, source; UINT32 gsi; UINT16 flags; } iso0, iso9;
        struct __attribute__((packed)) { UINT8 type, length, processor_id; UINT16 flags; UINT8 lint; } nmi;
    } madt;
} tables_blob_t;

#define OFFSET_OF(member) ((UINT32)__builtin_offsetof(tables_blob_t, member))

#define RSDT_OFF   OFFSET_OF(rsdt)
#define FADT_OFF   OFFSET_OF(fadt)
#define FACS_OFF   OFFSET_OF(facs)
#define MADT_OFF   OFFSET_OF(madt)

/* ============================================================ */
/* romfile_loader script — must match SeaBIOS romfile_loader.h   */
/* ============================================================ */

#define LOADER_FILESZ              56
#define LOADER_CMD_ALLOCATE        0x1
#define LOADER_CMD_ADD_POINTER     0x2
#define LOADER_CMD_ADD_CHECKSUM    0x3
#define LOADER_ZONE_HIGH           0x1
#define LOADER_ZONE_FSEG           0x2

typedef struct __attribute__((packed)) {
    UINT32 command;
    union {
        struct __attribute__((packed)) {
            char   file[LOADER_FILESZ];
            UINT32 align;
            UINT8  zone;
        } alloc;
        struct __attribute__((packed)) {
            char   dest_file[LOADER_FILESZ];
            char   src_file[LOADER_FILESZ];
            UINT32 offset;
            UINT8  size;
        } pointer;
        struct __attribute__((packed)) {
            char   file[LOADER_FILESZ];
            UINT32 offset;
            UINT32 start;
            UINT32 length;
        } cksum;
        char pad[124];
    };
} loader_entry_t;

/* ============================================================ */
/* PIIX4 surface constants — must match piix4_acpi.c             */
/* ============================================================ */

#define PIIX4_PM_BASE     0x0600     /* set by SeaBIOS pciinit.c   */
#define PIIX4_PM1_EVT_OFF 0x00       /* 4 B (STS u16 + EN u16)      */
#define PIIX4_PM1_CNT_OFF 0x04       /* 2 B                          */
#define PIIX4_PM_TMR_OFF  0x08       /* 4 B                          */
#define SMI_CMD_PORT      0x00B2     /* PIIX3 APM_CNT                */
/* SCI line — owned by the PM device (guest/pci/piix4_acpi.h).  Kept as one
 * number so the table we hand the guest and the line we actually ring cannot
 * drift apart; they did, and the SCI landed on IRQ 10. */
#define SCI_IRQ           PIIX4_SCI_IRQ

/* FADT flags (ACPI 1.0): WBINVD | PROC_C1 | SLP_BUTTON | FIX_RTC.
 * PWR_BUTTON (b4) is clear: the power button is the fixed-feature one (PM1 PWRBTN_STS/EN) — what piix4_acpi forwards a
 * host press through, and what the period boards have.  Set, it said «a control-method button» with no PNP0C0C in the
 * DSDT — no power button at all: XP never enabled PWRBTN_EN, so a host press only reached the 4 s fallback, and an S3
 * wake had no wake source — XP took it as unattended and kept the display off until the first input (p4/xp-hd 12-08). */
#define FADT_FLAGS  ((1U << 0) | (1U << 2) | (1U << 5) | (1U << 6))

/* ============================================================ */
/* Module storage                                                */
/* ============================================================ */

static rsdp_descriptor_t  g_rsdp;
static tables_blob_t      g_tables;

#define LOADER_CMDS_MAX  16
static loader_entry_t     g_loader[LOADER_CMDS_MAX];
static UINT32             g_loader_used;

/* ============================================================ */
/* Helpers                                                       */
/* ============================================================ */

static void put_le16(void *p, UINT16 v) { ((UINT8 *)p)[0] = (UINT8)v; ((UINT8 *)p)[1] = (UINT8)(v >> 8); }
static void put_le32(void *p, UINT32 v)
{
    UINT8 *b = p;
    b[0] = (UINT8)v; b[1] = (UINT8)(v >> 8);
    b[2] = (UINT8)(v >> 16); b[3] = (UINT8)(v >> 24);
}

static void fill_oem(UINT8 *oem_id, UINT8 *oem_table_id)
{
    /* "UDOS  " / "UDOSACPI" — stable identifier across runs. */
    memcpy(oem_id, "UDOS  ", 6);
    memcpy(oem_table_id, "UDOSACPI", 8);
}

static void init_table_header(void *table, const char sig[4],
                              UINT32 length, UINT8 revision)
{
    UINT8 *b = (UINT8 *)table;
    /* signature[4] */
    memcpy(b, sig, 4);
    /* length */
    put_le32(b + 4, length);
    /* revision */
    b[8] = revision;
    /* checksum — patched by loader */
    b[9] = 0;
    /* oem_id[6], oem_table_id[8] */
    fill_oem(b + 10, b + 16);
    /* oem_revision, asl_compiler_id, asl_compiler_revision */
    put_le32(b + 24, 1);                    /* oem_revision */
    memcpy(b + 28, "UDOS", 4);              /* asl_compiler_id */
    put_le32(b + 32, 1);                    /* asl_compiler_revision */
}

/* ============================================================ */
/* Loader script builders                                        */
/* ============================================================ */

static loader_entry_t *next_cmd(void)
{
    if (g_loader_used >= LOADER_CMDS_MAX)
        return NULL;
    loader_entry_t *e = &g_loader[g_loader_used++];
    memset(e, 0, sizeof(*e));
    return e;
}

static void emit_allocate(const char *file, UINT32 align, UINT8 zone)
{
    loader_entry_t *e = next_cmd();
    if (!e) return;
    put_le32(&e->command, LOADER_CMD_ALLOCATE);
    /* memcpy without trailing NUL guard — file[] is fixed-width and
     * pre-zeroed by next_cmd, so a string ≤ FILESZ-1 lays out cleanly. */
    UINTN n = 0;
    while (file[n] && n < LOADER_FILESZ - 1) { e->alloc.file[n] = file[n]; n++; }
    put_le32(&e->alloc.align, align);
    e->alloc.zone = zone;
}

static void emit_add_pointer(const char *dest, const char *src,
                             UINT32 offset, UINT8 size)
{
    loader_entry_t *e = next_cmd();
    if (!e) return;
    put_le32(&e->command, LOADER_CMD_ADD_POINTER);
    UINTN n;
    n = 0; while (dest[n] && n < LOADER_FILESZ - 1) { e->pointer.dest_file[n] = dest[n]; n++; }
    n = 0; while (src[n]  && n < LOADER_FILESZ - 1) { e->pointer.src_file[n]  = src[n];  n++; }
    put_le32(&e->pointer.offset, offset);
    e->pointer.size = size;
}

static void emit_add_checksum(const char *file, UINT32 offset,
                              UINT32 start, UINT32 length)
{
    loader_entry_t *e = next_cmd();
    if (!e) return;
    put_le32(&e->command, LOADER_CMD_ADD_CHECKSUM);
    UINTN n = 0; while (file[n] && n < LOADER_FILESZ - 1) { e->cksum.file[n] = file[n]; n++; }
    put_le32(&e->cksum.offset, offset);
    put_le32(&e->cksum.start, start);
    put_le32(&e->cksum.length, length);
}

/* ============================================================ */
/* Build                                                         */
/* ============================================================ */

void acpi_build_init(void)
{
    memset(&g_rsdp, 0, sizeof(g_rsdp));
    memset(&g_tables, 0, sizeof(g_tables));
    g_loader_used = 0;

    /* ---- RSDP ----------------------------------------------- */
    memcpy(g_rsdp.signature, "RSD PTR ", 8);
    memcpy(g_rsdp.oem_id, "UDOS  ", 6);
    g_rsdp.revision = 0;        /* ACPI 1.0 */
    /* rsdt_physical_address: ADD_POINTER fills in alloc(tables) plus
     * the in-file offset already stored here.  Same pattern for every
     * cross-table pointer below. */
    put_le32(&g_rsdp.rsdt_physical_address, RSDT_OFF);
    /* checksum patched by loader */

    /* ---- RSDT ----------------------------------------------- */
    init_table_header(&g_tables.rsdt, "RSDT", sizeof(g_tables.rsdt), 1);
    put_le32(&g_tables.rsdt.entry[0], FADT_OFF);
    put_le32(&g_tables.rsdt.entry[1], MADT_OFF);

    /* ---- FADT ----------------------------------------------- */
    init_table_header(&g_tables.fadt, "FACP", sizeof(g_tables.fadt), 1);
    put_le32(&g_tables.fadt.firmware_ctrl, FACS_OFF);
    /* dsdt: ADD_POINTER fills in alloc(etc/acpi/dsdt) — leave 0. */
    g_tables.fadt.model = 1;
    put_le16(&g_tables.fadt.sci_int, SCI_IRQ);
    put_le32(&g_tables.fadt.smi_cmd, SMI_CMD_PORT);
    g_tables.fadt.acpi_enable  = 0xF1;
    g_tables.fadt.acpi_disable = 0xF0;
    put_le32(&g_tables.fadt.pm1a_evt_blk, PIIX4_PM_BASE + PIIX4_PM1_EVT_OFF);
    put_le32(&g_tables.fadt.pm1a_cnt_blk, PIIX4_PM_BASE + PIIX4_PM1_CNT_OFF);
    put_le32(&g_tables.fadt.pm_tmr_blk,   PIIX4_PM_BASE + PIIX4_PM_TMR_OFF);
    g_tables.fadt.pm1_evt_len = 4;
    g_tables.fadt.pm1_cnt_len = 2;
    g_tables.fadt.pm_tmr_len  = 4;
    put_le16(&g_tables.fadt.plvl2_lat, 0xFFF);   /* C2 not supported */
    put_le16(&g_tables.fadt.plvl3_lat, 0xFFF);   /* C3 not supported */
    put_le32(&g_tables.fadt.flags, FADT_FLAGS);

    /* ---- FACS ----------------------------------------------- */
    memcpy(g_tables.facs.signature, "FACS", 4);
    put_le32(&g_tables.facs.length, sizeof(g_tables.facs));
    /* hardware_signature, firmware_waking_vector, global_lock, flags zero */

    /* ---- MADT ----------------------------------------------- */
    const BOOLEAN apic_board = machine_get()->has_lapic;
    const UINT32  madt_len = apic_board ? (UINT32)sizeof(g_tables.madt)
                                        : (UINT32)__builtin_offsetof(__typeof__(g_tables.madt), ioapic);
    init_table_header(&g_tables.madt.hdr, "APIC", madt_len, 1);
    put_le32(&g_tables.madt.hdr.local_apic_address, 0xFEE00000U);
    put_le32(&g_tables.madt.hdr.flags, 1);   /* PCAT_COMPAT — dual 8259 present */
    g_tables.madt.cpu0.type         = 0;     /* Processor Local APIC */
    g_tables.madt.cpu0.length       = sizeof(g_tables.madt.cpu0);
    g_tables.madt.cpu0.processor_id = 0;
    g_tables.madt.cpu0.local_apic_id = 0;
    put_le32(&g_tables.madt.cpu0.flags, 1);  /* enabled */
    if (apic_board) {
        /* The ICH2's I/O APIC: ID 1 (SeaBIOS programs it — ich2_isa_bridge_setup), FEC00000, GSI 0-23. */
        g_tables.madt.ioapic.type = 1;  g_tables.madt.ioapic.length = sizeof(g_tables.madt.ioapic);
        g_tables.madt.ioapic.id   = 1;
        put_le32(&g_tables.madt.ioapic.address, 0xFEC00000U);
        put_le32(&g_tables.madt.ioapic.gsi_base, 0);
        /* IRQ0 → GSI 2 (the 8254 is wired to pin 2 · 290687 table 5-18) · bus-conforming polarity/trigger. */
        g_tables.madt.iso0.type = 2;  g_tables.madt.iso0.length = sizeof(g_tables.madt.iso0);
        g_tables.madt.iso0.source = 0;
        put_le32(&g_tables.madt.iso0.gsi, 2);
        /* The SCI: IRQ 9 → GSI 9, active high (01) · level (11 << 2) — ACPI's SCI is a shareable level line. */
        g_tables.madt.iso9.type = 2;  g_tables.madt.iso9.length = sizeof(g_tables.madt.iso9);
        g_tables.madt.iso9.source = SCI_IRQ;
        put_le32(&g_tables.madt.iso9.gsi, SCI_IRQ);
        put_le16(&g_tables.madt.iso9.flags, 0x000D);
        /* LINT1 = NMI on every processor (FFh) — what SeaBIOS smp_scan programs. */
        g_tables.madt.nmi.type = 4;  g_tables.madt.nmi.length = sizeof(g_tables.madt.nmi);
        g_tables.madt.nmi.processor_id = 0xFF;
        g_tables.madt.nmi.lint = 1;
    }

    /* ============================================================ *
     * romfile_loader script.  Order matters: ALLOCATE before any   *
     * pointer/checksum that names the file; pointers before        *
     * checksums that cover the patched bytes.                       *
     * ============================================================ */

    const char *rsdp_file   = "etc/acpi/rsdp";
    const char *tables_file = "etc/acpi/tables";
    const char *dsdt_file   = "etc/acpi/dsdt";

    emit_allocate(rsdp_file,   16, LOADER_ZONE_FSEG);
    emit_allocate(tables_file, 64, LOADER_ZONE_HIGH);
    emit_allocate(dsdt_file,   64, LOADER_ZONE_HIGH);

    /* RSDP.rsdt_physical_address ← &tables[RSDT_OFF] */
    emit_add_pointer(rsdp_file, tables_file,
                     (UINT32)__builtin_offsetof(rsdp_descriptor_t, rsdt_physical_address),
                     4);

    /* RSDT.entry[0] ← &tables[FADT_OFF] */
    emit_add_pointer(tables_file, tables_file,
                     RSDT_OFF + (UINT32)__builtin_offsetof(rsdt_descriptor_t, entry[0]),
                     4);
    /* RSDT.entry[1] ← &tables[MADT_OFF] */
    emit_add_pointer(tables_file, tables_file,
                     RSDT_OFF + (UINT32)__builtin_offsetof(rsdt_descriptor_t, entry[1]),
                     4);

    /* FADT.firmware_ctrl ← &tables[FACS_OFF] */
    emit_add_pointer(tables_file, tables_file,
                     FADT_OFF + (UINT32)__builtin_offsetof(fadt_descriptor_t, firmware_ctrl),
                     4);
    /* FADT.dsdt ← alloc(etc/acpi/dsdt).  In-file value is 0 so
     * ADD_POINTER lands the absolute address of the loaded DSDT. */
    emit_add_pointer(tables_file, dsdt_file,
                     FADT_OFF + (UINT32)__builtin_offsetof(fadt_descriptor_t, dsdt),
                     4);

    /* RSDP checksum: byte at offset 8, range covers full 20 B. */
    emit_add_checksum(rsdp_file,
                      (UINT32)__builtin_offsetof(rsdp_descriptor_t, checksum),
                      0, sizeof(g_rsdp));

    /* RSDT / FADT / MADT checksums — common-header byte 9. */
    emit_add_checksum(tables_file, RSDT_OFF + 9, RSDT_OFF, sizeof(g_tables.rsdt));
    emit_add_checksum(tables_file, FADT_OFF + 9, FADT_OFF, sizeof(g_tables.fadt));
    emit_add_checksum(tables_file, MADT_OFF + 9, MADT_OFF, madt_len);
    /* DSDT: IASL already emitted a valid checksum.  ADD_CHECKSUM is a
     * subtract-by-sum, and sum(valid) == 0, so this leaves it valid —
     * harmless but kept for symmetry with the other tables. */
    /* The board's own DSDT (§acpi-dsdt-len: the i845 blob is shorter than the 440FX one — with
     * the 440FX length here SeaBIOS rejected the command «internal error … add_checksum»). */
    UINT32 dsdt_len = 0;
    const UINT8 *dsdt = acpi_build_dsdt(&dsdt_len);
    emit_add_checksum(dsdt_file, 9, 0, dsdt_len);
    /* FACS has no header checksum field — skip. */

    serial_printf("[acpi] built tables: rsdp=%uB tables=%uB dsdt=%uB loader=%u cmds\n",
                  (UINT64)sizeof(g_rsdp),
                  (UINT64)sizeof(g_tables),
                  (UINT64)dsdt_len,
                  (UINT64)g_loader_used);

    /* L2 verification anchor — scan DSDT bytes for the NameSeg keys
     * we care about (sleep state Packages + _PTS/_WAK methods).  Logs
     * a single [ACPI-DSDT] line that L2 scenarios can grep.  Pure
     * byte scan — independent of iasl semantic understanding. */
    {
        BOOLEAN s3 = FALSE, s4 = FALSE, s5 = FALSE, pts = FALSE, wak = FALSE;
        UINT32 i;
        const UINT32 SIG_S3  = 0x5F33535FU;  /* "_S3_" */
        const UINT32 SIG_S4  = 0x5F34535FU;  /* "_S4_" */
        const UINT32 SIG_S5  = 0x5F35535FU;  /* "_S5_" */
        const UINT32 SIG_PTS = 0x5354505FU;  /* "_PTS" */
        const UINT32 SIG_WAK = 0x4B41575FU;  /* "_WAK" */
        for (i = 0; i + 4 <= dsdt_len; i++) {
            UINT32 v = ((UINT32)dsdt[i])
                     | ((UINT32)dsdt[i+1] << 8)
                     | ((UINT32)dsdt[i+2] << 16)
                     | ((UINT32)dsdt[i+3] << 24);
            if (v == SIG_S3)  s3  = TRUE;
            if (v == SIG_S4)  s4  = TRUE;
            if (v == SIG_S5)  s5  = TRUE;
            if (v == SIG_PTS) pts = TRUE;
            if (v == SIG_WAK) wak = TRUE;
        }
        serial_printf("[ACPI-DSDT] _S3=%d _S4=%d _S5=%d _PTS=%d _WAK=%d\n",
                      (INT64)s3, (INT64)s4, (INT64)s5, (INT64)pts, (INT64)wak);
    }
}

const UINT8 *acpi_build_rsdp(UINT32 *out_len)
{
    if (out_len) *out_len = sizeof(g_rsdp);
    return (const UINT8 *)&g_rsdp;
}

const UINT8 *acpi_build_tables(UINT32 *out_len)
{
    if (out_len) *out_len = sizeof(g_tables);
    return (const UINT8 *)&g_tables;
}

const UINT8 *acpi_build_loader(UINT32 *out_len)
{
    if (out_len) *out_len = g_loader_used * (UINT32)sizeof(loader_entry_t);
    return (const UINT8 *)g_loader;
}

const UINT8 *acpi_build_dsdt(UINT32 *out_len)
{
    if (machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2) {
        if (out_len) *out_len = (UINT32)sizeof(dsdt_i845_aml);
        return (const UINT8 *)dsdt_i845_aml;
    }
    if (out_len) *out_len = (UINT32)sizeof(dsdt_aml);
    return (const UINT8 *)dsdt_aml;
}
