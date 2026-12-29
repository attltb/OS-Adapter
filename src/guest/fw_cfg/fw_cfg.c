/*
 * fw_cfg.c — QEMU fw_cfg device, classic (non-DMA) protocol.
 *
 * See fw_cfg.h for the contract.  The protocol itself is trivial:
 *   outw(key,  0x510)   — select an entry, reset read position
 *   inb (     0x511)    — return the next byte of the selected entry
 *
 * Selecting an unknown key sets cur=NULL; subsequent inb returns 0xFF.
 * Reading past the end of an entry also returns 0xFF.  Both behaviors
 * match QEMU's fw_cfg device so SeaBIOS sees the same shape it expects.
 */

#include <efi.h>
#include <stdio.h>     /* snprintf — §usb-msc boot path */
#include "generated_config.h"
#include "guest/ioport.h"
#include "guest/fw_cfg/fw_cfg.h"
#include "guest/acpi/acpi_build.h"
#include "guest/machine.h"   /* machine_get — ACPI is a machine property */
#include "guest/command.h"
#include "guest/disk/disk_internal.h"
#include "config/boot_cfg.h"
#include "guest/disk/topology.h"
#include "guest/pci/usb2_card.h"   /* §7A E1 — card port boot paths */
#include "guest/virtio/virtio.h"    /* §virtio-blk — boot path */
#include "guest/pci/pci_emu.h"
#include "tools/serial.h"
#include "ui/sysconfig.h"      /* sysconfig_page — the System Configurations page */
#include "config/setup_cfg.h"   /* §usb-ctl — usb_controller */
#include "guest/irq/vapic.h"    /* §vapic — vapic_rom */

/* ---- ports ---------------------------------------------------------- */

#define PORT_FW_CFG_CTL    0x0510   /* selector, 16-bit write */
#define PORT_FW_CFG_DATA   0x0511   /* data, 8-bit read       */

/* ---- selector keys (subset SeaBIOS actually uses) ------------------- */

#define FW_CFG_ID              0x0001   /* 32-bit feature bitmap        */
#define FW_CFG_NB_CPUS         0x0005   /* u16 LE                       */
#define FW_CFG_NUMA            0x000D   /* u64 LE count + per-cpu/node  */
#define FW_CFG_BOOT_MENU       0x000E   /* u16 LE (legacy romfile)      */
#define FW_CFG_MAX_CPUS        0x000F   /* u16 LE                       */
#define FW_CFG_FILE_DIR        0x0019   /* u32 BE count + entries       */

#define FW_CFG_ARCH_LOCAL      0x8000
#define FW_CFG_ACPI_TABLES     (FW_CFG_ARCH_LOCAL + 0)   /* u16 LE count */
#define FW_CFG_SMBIOS_ENTRIES  (FW_CFG_ARCH_LOCAL + 1)   /* u16 LE count */
#define FW_CFG_IRQ0_OVERRIDE   (FW_CFG_ARCH_LOCAL + 2)   /* u8  (legacy) */
#define FW_CFG_E820_TABLE      (FW_CFG_ARCH_LOCAL + 3)   /* u32 LE count */

/* File-based entries (QEMU extension).  Files are identified by name in
 * FW_CFG_FILE_DIR; each file also gets its own selector starting from
 * FW_CFG_FILE_FIRST. */
#define FW_CFG_FILE_FIRST      0x0020

/* ---- per-entry storage --------------------------------------------- */

static UINT8 buf_id[4];
static UINT8 buf_nb_cpus[2];
static UINT8 buf_max_cpus[2];
static UINT8 buf_numa[8];           /* u64 count = 0 */
static UINT8 buf_boot_menu[2];      /* romfile byte slot, default 0 */
static UINT8 buf_acpi_tables[2];    /* u16 count = 0 */
static UINT8 buf_smbios[2];         /* u16 count = 0 */
static UINT8 buf_irq0_override[1];  /* romfile byte slot, default 0 */
static UINT8 buf_e820[4];           /* u32 count = 0 */
static UINT8 buf_usb_ctl[1];       /* §usb-ctl — opt/osa/usb (1 = turn the UHCI function on) */

/* ---- File-based entries (bootorder, etc.) --------------------------
 *
 * SeaBIOS reads "bootorder" to override the legacy CMOS boot order
 * with per-device priority.  Each line is an OpenFirmware device
 * path; SeaBIOS glob-matches its enumerated devices against these
 * lines to assign boot priority.
 *
 * The payload is rebuilt at fw_cfg_init time from the priority list
 * in /BOOT.INI (see boot_cfg.h).  That file is seeded at image build
 * time by tools/make-machine-dir.sh from the experiment ini's [boot]
 * priority key, then owned by the guest instance for the rest of its
 * life.  A future settings UI writes /BOOT.INI directly.
 *
 * Capacity: BOOT_CFG_MAX_ENTRIES × (~40 B per OFW path + 1 B newline)
 * with room to spare.  SeaBIOS loadBootOrder reads via fw_cfg byte
 * stream, no upper limit imposed by the protocol. */
#define BOOT_ORDER_BUF_MAX  512
static char  buf_bootorder[BOOT_ORDER_BUF_MAX];
static UINT32 buf_bootorder_len;

/* Map a legacy BIOS drive number to the SeaBIOS OpenFirmware path it
 * enumerates, derived from the live emu_disk slot rather than a fixed
 * table — IDE positions come from topology, so the path for bios_id
 * 0x81 (HDD.1) or 0xE0 (CD.0) depends on what IDE slot topology put
 * that drive in.  Returns NULL (with reason logged) if the id has no
 * attached drive. */
/* ★§bootorder-ich2 (2026-11-29) — the i845 board's IDE is 00:1F.1 and its LPC/ISA bridge 00:1F.0, not PIIX3's 00:01.x.
 *   The paths below were PIIX3's only (P3b fixed the USB ones): on i845 no BOOT.INI priority matched what SeaBIOS
 *   searches («/pci@i0cf8/*@1f,1/drive@0/disk@0»), so it booted in its own default order — a Debian install on the
 *   hard disk with «priority = 0x80, 0xE0» came back up in the installer CD. */
static BOOLEAN ich2_board(void) { return machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2; }

static const char *bios_id_to_ofw_path(UINT8 bios_id)
{
    static char buf[64];

    /* Floppies: IDE doesn't apply; FDC drive index = topo_index. */
    if (bios_id < 0x04) {
        emu_disk_t *d = disk_find(bios_id);
        if (!d || d->kind != EMU_DISK_FDD) return NULL;
        /* PIIX3 has a single FDC at 0x3F0.  SeaBIOS enumerates its
         * drives as floppy@0 and floppy@1. */
        int n = 0;
        const char *prefix = machine_get()->bus != MACHINE_BUS_PCI ? "/isa/fdc@03f0/floppy@"   /* ISA board — SeaBIOS boot.c (ours) */
                           : ich2_board() ? "/pci@i0cf8/isa@1f/fdc@03f0/floppy@"           /* ICH2 LPC = 00:1F.0 */
                           : "/pci@i0cf8/isa@1/fdc@03f0/floppy@";
        while (prefix[n]) { buf[n] = prefix[n]; n++; }
        buf[n++] = (char)('0' + (d->topo_index & 3));
        buf[n]   = '\0';
        return buf;
    }

    /* HDD / CD: IDE path derived from topology.<kind>[index].ide.
     * Both IDE channels sit under the same PCI device (PIIX3 IDE at
     * function 1,1); `drive@<ch>` selects the channel and `disk@<unit>`
     * selects master/slave.  The asterisk matches any vendor string
     * the firmware prepends. */
    emu_disk_t *d = disk_find(bios_id);
    if (!d) return NULL;

    const topology_t *t = topology_get();
    if (!t) return NULL;

    ide_position_t pos;
    if (d->kind == EMU_DISK_HDD)      pos = t->hdd[d->topo_index].ide;
    else if (d->kind == EMU_DISK_CD)  pos = t->cd [d->topo_index].ide;
    else return NULL;

    /* §usb-msc — a disk on a USB root port boots as SeaBIOS names it there
     * (boot.c bootprio_find_usb: /pci@i0cf8/usb@<dev>,<fn>/storage@<port on that
     * controller + 1>/…).  PIIX3 = one controller 00:01.2 · ICH2 = USB #1 00:1F.2
     * (ports 1-2) and USB #2 00:1F.4 (ports 3-4) — P3b. */
    if (TOPO_POS_IS_USB(pos)) {
        int port = TOPO_POS_USB_INDEX(pos);
        BOOLEAN ich2 = ich2_board();
        if (port >= 4) {
            /* §7A E1·E3 — a USB 2.0 card port.  The disk there is high speed (§usb-hs), so the
             * firmware's EHCI driver keeps it: function 2, root port n + 1, behind the hub bridge
             * 1E on the ICH2 board — /pci@i0cf8/pci-bridge@1e/usb@<slot>,2/storage@<n + 1>/… */
            UINT8 slot = usb2_card_slot();
            if (slot == 0xFF) return NULL;
            int n = port - 4;
            snprintf(buf, sizeof buf, "/pci@i0cf8%s/usb@%x,2/storage@%u/*@0/*@0,0",
                     ich2 ? "/pci-bridge@1e" : "", (unsigned)slot, (unsigned)(n + 1));
            return buf;
        }
        snprintf(buf, sizeof buf, "/pci@i0cf8/usb@%s/storage@%u/*@0/*@0,0",
                 ich2 ? (port < 2 ? "1f,2" : "1f,4") : "1,2",
                 (unsigned)(ich2 ? (port & 1) + 1 : port + 1));
        return buf;
    }
    /* §virtio-blk — a virtio-blk PCI device boots as SeaBIOS names a PCI device (boot.c bootprio_find_pci_device →
     * build_pci_path "*"): /pci@i0cf8/*@<dev> · behind the ICH2 hub bridge 1E it is /pci@i0cf8/pci-bridge@1e/*@<dev>. */
    if (TOPO_POS_IS_VIRTIO(pos)) {
        const struct pci_device *p = virtio_blk_pci(TOPO_POS_VIRTIO_INDEX(pos));
        if (!p) return NULL;
        snprintf(buf, sizeof buf, "/pci@i0cf8%s/*@%x", p->bus ? "/pci-bridge@1e" : "", (unsigned)p->dev);
        return buf;
    }
    /* §virtio-scsi — a target of the virtio-scsi controller: SeaBIOS boot.c build_scsi_path = the PCI path, then channel 0, then <target>,<lun>. */
    if (TOPO_POS_IS_VSCSI(pos)) {
        const struct pci_device *p = virtio_scsi_pci();
        if (!p) return NULL;
        snprintf(buf, sizeof buf, "/pci@i0cf8%s/*@%x/*@0/*@%x,0", p->bus ? "/pci-bridge@1e" : "", (unsigned)p->dev,
                 (unsigned)TOPO_POS_VSCSI_INDEX(pos));
        return buf;
    }
    UINT8 ch   = (UINT8)(pos >> 1);
    UINT8 unit = (UINT8)(pos & 1);

    /* Hand-assemble the path — avoid pulling in sprintf for a single
     * two-digit format. */
    int n = 0;
    if (machine_get()->bus != MACHINE_BUS_PCI) {
        /* ISA board — /isa/ide@<1f0|170>/drive@<unit> (SeaBIOS boot.c, ours) */
        const char *isa = ch ? "/isa/ide@170/drive@" : "/isa/ide@1f0/drive@";
        while (isa[n]) { buf[n] = isa[n]; n++; }
        buf[n++] = (char)('0' + unit);
        buf[n]   = '\0';
        return buf;
    }
    const char *prefix = ich2_board() ? "/pci@i0cf8/*@1f,1/drive@" : "/pci@i0cf8/*@1,1/drive@";   /* IDE = 00:1F.1 · 00:01.1 */
    while (prefix[n]) { buf[n] = prefix[n]; n++; }
    buf[n++] = (char)('0' + ch);
    buf[n++] = '/';
    buf[n++] = 'd'; buf[n++] = 'i'; buf[n++] = 's'; buf[n++] = 'k'; buf[n++] = '@';
    buf[n++] = (char)('0' + unit);
    buf[n]   = '\0';
    return buf;
}

/* Build buf_bootorder from the live boot_cfg priority list.  Called
 * from fw_cfg_init after boot_cfg_init has loaded /BOOT.INI.  On
 * missing/empty config, falls back to "primary master only" which is
 * the sensible post-install default. */
static void build_bootorder(void)
{
    const boot_cfg_t *c = boot_cfg_get();
    UINTN off = 0;

    if (c) {
        for (UINT8 i = 0; i < c->priority_count; i++) {
            UINT8 bid = c->priority[i];
            if (bid == BOOT_CFG_END) break;
            const char *p = bios_id_to_ofw_path(bid);
            if (!p) {
                serial_printf("[fw_cfg] bootorder: unknown BIOS id %x — skipped\n",
                              (UINT64)bid);
                continue;
            }
            if (off > 0 && off + 1 < sizeof(buf_bootorder))
                buf_bootorder[off++] = '\n';
            while (*p && off + 1 < sizeof(buf_bootorder))
                buf_bootorder[off++] = *p++;
        }
    }

    /* Fallback — boot_cfg absent, or priority list was empty/unknown.
     * Ship the universal post-install default (primary master only). */
    if (off == 0) {
        const char *fallback = machine_get()->bus != MACHINE_BUS_PCI ? "/isa/ide@1f0/drive@0"
                             : ich2_board() ? "/pci@i0cf8/*@1f,1/drive@0/disk@0" : "/pci@i0cf8/*@1,1/drive@0/disk@0";
        for (UINTN i = 0; fallback[i] && off + 1 < sizeof(buf_bootorder); i++)
            buf_bootorder[off++] = fallback[i];
    }

    buf_bootorder_len = (UINT32)off;

    serial_print("[fw_cfg] bootorder:\n");
    for (UINTN i = 0; i < off; i++) {
        if (i == 0 || buf_bootorder[i - 1] == '\n')
            serial_print("  ");
        char ch[2] = { buf_bootorder[i], 0 };
        serial_print(ch);
    }
    serial_print("\n");
}

/* FW_CFG_FILE_DIR blob: u32 BE count + array of FWCfgFile entries.
 * Each entry is 64 bytes (u32 size + u16 select + u16 reserved + 56B
 * name).  Populated at init time with bootorder + 4 ACPI files. */
#define FW_CFG_FILES_MAX  9
static UINT8 buf_file_dir[4 + FW_CFG_FILES_MAX * 64];

struct fw_cfg_entry {
    UINT16        sel;
    const UINT8  *data;
    UINT32        len;
};

/* Entry 0 of FW_CFG_FILE_FIRST is the bootorder file.  Its length is
 * computed at init time by build_bootorder() (buf_bootorder_len), so
 * this table lives in .data rather than .rodata. */
#define ENTRY(K, B) { (K), (B), (UINT32)sizeof(B) }
#define ENTRY_DYN(K, B, LEN) { (K), (B), (LEN) }

static struct fw_cfg_entry entries[] = {
    ENTRY(FW_CFG_ID,             buf_id),
    ENTRY(FW_CFG_NB_CPUS,        buf_nb_cpus),
    ENTRY(FW_CFG_MAX_CPUS,       buf_max_cpus),
    ENTRY(FW_CFG_NUMA,           buf_numa),
    ENTRY(FW_CFG_BOOT_MENU,      buf_boot_menu),
    ENTRY(FW_CFG_FILE_DIR,       buf_file_dir),
    ENTRY(FW_CFG_ACPI_TABLES,    buf_acpi_tables),
    ENTRY(FW_CFG_SMBIOS_ENTRIES, buf_smbios),
    ENTRY(FW_CFG_IRQ0_OVERRIDE,  buf_irq0_override),
    ENTRY(FW_CFG_E820_TABLE,     buf_e820),
    /* File 0: "bootorder" — length filled in at fw_cfg_init. */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 0, (const UINT8 *)buf_bootorder, 0),
    /* Files 1..4: ACPI rsdp / tables / dsdt / table-loader — pointer
     * + len set in fw_cfg_init from acpi_build_*. */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 1, NULL, 0),  /* etc/acpi/rsdp     */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 2, NULL, 0),  /* etc/acpi/tables   */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 3, NULL, 0),  /* etc/acpi/dsdt     */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 4, NULL, 0),  /* etc/table-loader  */
    /* File 5: the System Configurations text page.  The hypervisor used to
     * paint this straight into guest VRAM, which coupled it to the VRAM
     * layout — when text moved into the plane-interleaved store the writes
     * kept landing in the old one and the table silently vanished.  Now the
     * host renders it into a BUFFER and SeaBIOS puts it on screen through the
     * ordinary guest write path, next to the PCI listing it already draws. */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 5, NULL, 0),  /* opt/osa/sysconfig */
    /* File 6: the ISA video card's ROM for SeaBIOS on a board with no PCI (486
     * Class product board — DESIGN-486-CLASS §4).  SeaBIOS clears C0000 and
     * deploys VGA ROMs from PCI or from "vgaroms/" files (QEMU isapc's path);
     * length 0 everywhere else. */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 6, NULL, 0),  /* vgaroms/vgabios-isa.bin */
    /* File 7: §usb-ctl — Setup's Onboard USB for the SeaBIOS board: one byte,
     * 1 = the BIOS turns the PIIX3 UHCI function on (CR 6Ah bit 4) before it
     * enumerates the bus.  SeaBIOS fw/pciinit.c osa_usb_enable(). */
    ENTRY(FW_CFG_FILE_FIRST + 7, buf_usb_ctl),
    /* File 8: §vapic (DESIGN-P4-CLASS §6 A5 (a)) — QEMU's kvmvapic option ROM, which SeaBIOS runs from «genroms/»
     * at POST.  A board with a local APIC only (guest/irq/vapic.c); length 0 elsewhere. */
    ENTRY_DYN(FW_CFG_FILE_FIRST + 8, NULL, 0),
};

#undef ENTRY
#undef ENTRY_DYN

/* File n's slot in entries[] — the file entries are the table's last
 * FW_CFG_FILES_MAX rows, in selector order. */
#define ENTRY_IDX_FILE(n)       (sizeof(entries)/sizeof(entries[0]) - FW_CFG_FILES_MAX + (n))
#define ENTRY_IDX_BOOTORDER     ENTRY_IDX_FILE(0)
#define ENTRY_IDX_ACPI_RSDP     ENTRY_IDX_FILE(1)
#define ENTRY_IDX_ACPI_TABLES   ENTRY_IDX_FILE(2)
#define ENTRY_IDX_ACPI_DSDT     ENTRY_IDX_FILE(3)
#define ENTRY_IDX_ACPI_LOADER   ENTRY_IDX_FILE(4)
#define ENTRY_IDX_SYSCONFIG     ENTRY_IDX_FILE(5)
#define ENTRY_IDX_VGAROM        ENTRY_IDX_FILE(6)
#define ENTRY_IDX_VAPIC         ENTRY_IDX_FILE(8)

static const UINTN entry_count = sizeof(entries) / sizeof(entries[0]);

/* ---- runtime state -------------------------------------------------- */

static UINT16 sel = 0xFFFF;
static UINT32 pos = 0;
static const struct fw_cfg_entry *cur = NULL;

static const struct fw_cfg_entry *find_entry(UINT16 key)
{
    for (UINTN i = 0; i < entry_count; i++) {
        if (entries[i].sel == key)
            return &entries[i];
    }
    return NULL;
}

/* ---- I/O port handlers --------------------------------------------- */

static UINT8 fw_cfg_data_read(UINT16 port)
{
    (void)port;
    /* QEMU's fw_cfg returns 0 for unselected / past-end reads.  Match
     * that — 0xFF would set every unknown u16/u32 field to 0xFFFF /
     * 0xFFFFFFFF, which SeaBIOS interprets as "feature enabled" /
     * "huge count" and either flips behaviors (NOGRAPHIC -> sercon)
     * or loops over phantom entries. */
    if (!cur || pos >= cur->len)
        return 0;
    return cur->data[pos++];
}

static void fw_cfg_data_write(UINT16 port, UINT8 val)
{
    /* QEMU: data port is read-only.  Writes silently ignored. */
    (void)port; (void)val;
}


static void select_key(UINT16 key)
{
    sel = key;
    pos = 0;
    cur = find_entry(key);
    if (!cur) {
        serial_print("[FWCFG] miss selector 0x");
        serial_print_hex16(key);
        serial_print("\n");
    }
}

static UINT16 fw_cfg_ctl_read16(UINT16 port) { (void)port; return sel; }

static void fw_cfg_ctl_write16(UINT16 port, UINT16 val)
{
    (void)port;
    select_key(val);
}

static UINT8 fw_cfg_ctl_read8(UINT16 port)
{
    (void)port;
    return (UINT8)(sel & 0xFF);
}

static void fw_cfg_ctl_write8(UINT16 port, UINT8 val)
{
    /* SeaBIOS only uses 16-bit writes for selection.  Byte writes
     * would corrupt the selector — silently drop, matching QEMU. */
    (void)port; (void)val;
}

/* ---- byte-pack helpers --------------------------------------------- */

static void put_le16(UINT8 *b, UINT16 v)
{
    b[0] = (UINT8)v;
    b[1] = (UINT8)(v >> 8);
}

static void put_le32(UINT8 *b, UINT32 v)
{
    b[0] = (UINT8)v;
    b[1] = (UINT8)(v >> 8);
    b[2] = (UINT8)(v >> 16);
    b[3] = (UINT8)(v >> 24);
}

static void put_be16(UINT8 *b, UINT16 v)
{
    b[0] = (UINT8)(v >> 8);
    b[1] = (UINT8)v;
}

static void put_be32(UINT8 *b, UINT32 v)
{
    b[0] = (UINT8)(v >> 24);
    b[1] = (UINT8)(v >> 16);
    b[2] = (UINT8)(v >>  8);
    b[3] = (UINT8)v;
}

/* ---- reload (boot_cfg-dependent slice) ---------------------------- */

/* Re-read /BOOT.INI and rebuild the dynamic portion of fw_cfg that
 * depends on it: bootorder buffer, the bootorder entry's length, and
 * the FILE_DIR record's file size.  Used by fw_cfg_init (first boot).
 * The static portion (sig, ID, NB_CPUS, FILE_DIR layout, IO port
 * handlers) lives in fw_cfg_init below and runs once. */
/* Called by the painter once the page exists.  Sets both the entry length and
 * the size field in the file directory — SeaBIOS reads the directory to find
 * the file, so a stale zero there hides a page that is actually present. */
void fw_cfg_sysconfig_publish(UINT32 len)
{
    entries[ENTRY_IDX_SYSCONFIG].len = len;
    /* File record 5 in the directory: u32 BE size at offset 0. */
    put_be32(buf_file_dir + 4 + 5 * 64, len);
}

void fw_cfg_reload(void)
{
    EFI_STATUS st = boot_cfg_init();
    if (EFI_ERROR(st))
        serial_printf("[fw_cfg] boot_cfg reload failed (0x%lx) — "
                      "keeping previous bootorder\n", (UINT64)st);

    build_bootorder();
    entries[ENTRY_IDX_BOOTORDER].len = buf_bootorder_len;
    put_be32(buf_file_dir + 4 + 0 * 64, buf_bootorder_len); /* file 0 size */
}

/* ---- init ----------------------------------------------------------- */

void fw_cfg_init(void)
{
    /* ID feature bitmap: bit0 = traditional protocol present.
     * Bit1 (DMA) intentionally unset. */
    put_le32(buf_id, 0x00000001);

    put_le16(buf_nb_cpus,  CFG_GUEST_SMP);
    put_le16(buf_max_cpus, CFG_GUEST_SMP);

    /* Build ACPI tables + romfile-loader script — must run before we
     * register the per-file fw_cfg entries below.
     *
     * ACPI is a MACHINE property (machine.h::has_piix4_acpi): a board with no
     * PM function publishes no tables.  The four entries stay in the directory
     * with LENGTH ZERO — the same shape SYSCONFIG uses below — so only the
     * payload is absent.  Measured 2026-08-12: the period ROM never reads
     * fw_cfg at all (0 accesses to 0x510/0x511 in 955k logged I/O lines), so
     * this is not about that firmware getting the wrong tables; it is about the
     * machine telling ONE story instead of describing a PM device it lacks. */
    const BOOLEAN has_acpi = machine_get()->has_piix4_acpi;
    if (has_acpi)
        acpi_build_init();

    UINT32 rsdp_len, tables_len, dsdt_len, loader_len;
    entries[ENTRY_IDX_ACPI_RSDP].data   = acpi_build_rsdp(&rsdp_len);
    entries[ENTRY_IDX_ACPI_RSDP].len    = has_acpi ? rsdp_len : 0;
    entries[ENTRY_IDX_ACPI_TABLES].data = acpi_build_tables(&tables_len);
    entries[ENTRY_IDX_ACPI_TABLES].len  = has_acpi ? tables_len : 0;
    entries[ENTRY_IDX_ACPI_DSDT].data   = acpi_build_dsdt(&dsdt_len);
    entries[ENTRY_IDX_ACPI_DSDT].len    = has_acpi ? dsdt_len : 0;
    entries[ENTRY_IDX_ACPI_LOADER].data = acpi_build_loader(&loader_len);
    entries[ENTRY_IDX_ACPI_LOADER].len  = has_acpi ? loader_len : 0;

    /* The System Configurations page (80x25 char/attr pairs), rendered into a
     * buffer by the host and put on screen by SeaBIOS.  Published with length
     * ZERO here and given its real length only if the host actually paints one
     * — a snapshot load skips the paint, and blitting a blank page over the
     * restored screen is exactly the hazard the old VRAM pre-paint had. */
    entries[ENTRY_IDX_SYSCONFIG].data = sysconfig_page(NULL);
    entries[ENTRY_IDX_SYSCONFIG].len  = 0;

    /* FILE_DIR: layout per QEMU fw_cfg spec —
     *   u32 BE count, then per-file: u32 BE size, u16 BE select,
     *   u16 BE reserved, char name[56].  bootorder size filled by
     *   fw_cfg_reload below; ACPI sizes filled here. */
    put_be32(buf_file_dir + 0, FW_CFG_FILES_MAX);

    static const struct {
        UINT16 selector;
        const char *name;
    } files[FW_CFG_FILES_MAX] = {
        { FW_CFG_FILE_FIRST + 0, "bootorder"        },
        { FW_CFG_FILE_FIRST + 1, "etc/acpi/rsdp"    },
        { FW_CFG_FILE_FIRST + 2, "etc/acpi/tables"  },
        { FW_CFG_FILE_FIRST + 3, "etc/acpi/dsdt"    },
        { FW_CFG_FILE_FIRST + 4, "etc/table-loader" },
        { FW_CFG_FILE_FIRST + 5, "opt/osa/sysconfig" },
        { FW_CFG_FILE_FIRST + 6, "vgaroms/vgabios-isa.bin" },
        { FW_CFG_FILE_FIRST + 7, "opt/osa/usb"      },
        { FW_CFG_FILE_FIRST + 8, "genroms/kvmvapic.bin" },
    };

    /* Per QemuCfgFile: u32 BE size (off 0), u16 BE select (off 4),
     * u16 reserved (off 6), char name[56] (off 8). */
    for (UINTN i = 0; i < FW_CFG_FILES_MAX; i++) {
        UINT8 *rec = buf_file_dir + 4 + i * 64;
        put_be16(rec + 4, files[i].selector);
        for (UINTN k = 0; files[i].name[k] && k < 56; k++)
            rec[8 + k] = (UINT8)files[i].name[k];
        /* size (offset 0): filled below for ACPI files; bootorder by
         * fw_cfg_reload. */
    }

    /* ACPI file sizes — bootorder size set by fw_cfg_reload. */
    put_be32(buf_file_dir + 4 + 1 * 64, rsdp_len);
    put_be32(buf_file_dir + 4 + 2 * 64, tables_len);
    put_be32(buf_file_dir + 4 + 3 * 64, dsdt_len);
    put_be32(buf_file_dir + 4 + 4 * 64, loader_len);

    /* §usb-ctl — Onboard USB.  A PCI board only (the PIIX3 is where the
     * function lives); the period-ROM board never reads fw_cfg. */
    {
        const setup_cfg_t *sc = setup_cfg_get();
        buf_usb_ctl[0] = (UINT8)(machine_get()->bus == MACHINE_BUS_PCI && sc && sc->usb_controller);
        put_be32(buf_file_dir + 4 + 7 * 64, (UINT32)sizeof(buf_usb_ctl));
    }

    /* §vapic — the kvmvapic ROM (length 0 on a board without a local APIC or with VAPIC=0). */
    {
        UINT32 vlen;
        entries[ENTRY_IDX_VAPIC].data = vapic_rom(&vlen);
        entries[ENTRY_IDX_VAPIC].len  = vlen;
        put_be32(buf_file_dir + 4 + 8 * 64, vlen);
    }

    /* Build bootorder + populate FILE_DIR[0] file size from /BOOT.INI. */
    fw_cfg_reload();

    /* All other buffers are .bss zero-init = count/value 0, which is
     * exactly what we want for NUMA, ACPI_TABLES, SMBIOS_ENTRIES,
     * E820_TABLE, BOOT_MENU, IRQ0_OVERRIDE. */

    /* QEMU fw_cfg (classic).  Selector port 0x510 takes byte or word
     * writes (SeaBIOS uses outw); data port 0x511 is a byte stream. */
    ioport_set_read8  (PORT_FW_CFG_CTL, fw_cfg_ctl_read8);
    ioport_set_write8 (PORT_FW_CFG_CTL, fw_cfg_ctl_write8);
    ioport_set_read16 (PORT_FW_CFG_CTL, fw_cfg_ctl_read16);
    ioport_set_write16(PORT_FW_CFG_CTL, fw_cfg_ctl_write16);

    ioport_set_read8 (PORT_FW_CFG_DATA, fw_cfg_data_read);
    ioport_set_write8(PORT_FW_CFG_DATA, fw_cfg_data_write);

    serial_print("[FWCFG] QEMU fw_cfg initialized (classic protocol, no DMA)\n");
}

/* The ISA card's ROM for SeaBIOS (file 6) — vga_device_isa_init on a SeaBIOS
 * board with no PCI.  The buffer must outlive the run. */
void fw_cfg_set_isa_vgarom(const UINT8 *rom, UINT32 len)
{
    entries[ENTRY_IDX_VGAROM].data = rom;
    entries[ENTRY_IDX_VGAROM].len  = len;
    put_be32(buf_file_dir + 4 + 6 * 64, len);
}
