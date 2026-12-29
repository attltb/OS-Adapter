#ifndef PCI_EMU_H
#define PCI_EMU_H

#include <efi.h>

/*
 * Virtual PCI bus emulation — Configuration Mechanism #1.
 *
 * Provides a PCI config space framework where each device module
 * registers its own device via pci_add_device() and receives
 * write callbacks when the guest modifies config registers.
 *
 * I/O port handlers for 0xCF8 (CONFIG_ADDRESS) and 0xCFC-0xCFF
 * (CONFIG_DATA) are registered by pci_emu_init().
 *
 * References:
 *   PCI Local Bus Specification 2.1, Section 3.7
 *   Intel 82441FX (i440FX) datasheet
 *   Intel 82371SB (PIIX3) datasheet
 *   Bochs iodev/devices.cc, iodev/pci.cc
 */

/* Maximum virtual PCI devices */
#define PCI_MAX_DEVICES   32   /* P0: an i845/ICH2 board fills more than 16 (DESIGN-P4-CLASS §7) */

/* Config space size per device (bytes) */
#define PCI_CONFIG_SIZE   256

/* ================================================================== */
/* PCI config space standard offsets                                   */
/* ================================================================== */

#define PCI_VENDOR_ID       0x00
#define PCI_DEVICE_ID       0x02
#define PCI_COMMAND         0x04
#define PCI_STATUS          0x06
#define PCI_REVISION_ID     0x08
#define PCI_CLASS_PROG      0x09
#define PCI_CLASS_DEVICE    0x0A
#define PCI_CACHE_LINE      0x0C
#define PCI_LATENCY_TIMER   0x0D
#define PCI_HEADER_TYPE     0x0E
#define PCI_BIST            0x0F
#define PCI_BAR0            0x10
#define PCI_BAR1            0x14
#define PCI_BAR2            0x18
#define PCI_BAR3            0x1C
#define PCI_BAR4            0x20
#define PCI_BAR5            0x24
#define PCI_SUBSYSTEM_VENDOR 0x2C
#define PCI_SUBSYSTEM_ID    0x2E
#define PCI_ROM_ADDRESS     0x30
#define PCI_INTERRUPT_LINE  0x3C
#define PCI_INTERRUPT_PIN   0x3D
#define PCI_MIN_GNT         0x3E
#define PCI_MAX_LAT         0x3F

/* Command register bits */
#define PCI_CMD_IO          0x0001
#define PCI_CMD_MEMORY      0x0002
#define PCI_CMD_BUS_MASTER  0x0004

/* Interrupt pin values */
#define PCI_PIN_NONE  0
#define PCI_PIN_INTA  1
#define PCI_PIN_INTB  2
#define PCI_PIN_INTC  3
#define PCI_PIN_INTD  4

/* ================================================================== */
/* Device type and callbacks                                           */
/* ================================================================== */

typedef struct pci_device pci_device_t;

/*
 * Config write callback — invoked when the guest writes to a writable
 * config register and the value actually changes.
 *
 * dev:     the device being written to
 * reg:     config space byte offset (0x00-0xFF)
 * old_val: previous byte value
 * new_val: new byte value (already stored in dev->config[reg])
 */
typedef void (*pci_config_write_cb)(pci_device_t *dev, UINT8 reg,
                                    UINT8 old_val, UINT8 new_val);

struct pci_device {
    UINT8  bus;
    UINT8  dev;
    UINT8  func;

    /* §func-present — a registered function that does not ANSWER yet.
     *
     * Real multi-function parts hide functions behind a chipset enable, and
     * the guest is supposed to see all-1s until it is flipped: PIIX3 ships
     * with its USB function off and the BIOS turns it on through function 0's
     * CR 0x6A bit 4 (86Box intel_piix.c: `max_func = 1 + !!(val & 0x10)`).
     * Modelling that as "not registered yet" would be wrong — the device
     * exists, it just does not decode — and it would also move the PCI
     * inventory hash around mid-run.  So presence is a flag, not a lifetime. */
    BOOLEAN present;

    UINT8  config[PCI_CONFIG_SIZE];

    /*
     * Writable mask: per-byte bitmask.  A 1-bit means the guest can
     * write that bit.  Bits that are 0 in the mask are preserved on
     * write (read-only or reserved).  Default: all zeros (read-only).
     */
    UINT8  writable[PCI_CONFIG_SIZE];

    /*
     * Write-1-to-clear mask: per-byte bitmask.  A 1-bit means "the guest
     * writing 1 to this bit CLEARS it; writing 0 leaves it alone".  That is
     * how PCI reports sticky conditions — the standard Status register
     * (0x06) and chipset error registers (e.g. i440FX ERRSTS 0x91) both use
     * it — and a plain writable mask cannot express it: with the bit in
     * `writable` a write of 1 would SET it, which is the exact opposite.
     * W1C bits must NOT also appear in `writable`.  Default: all zeros.
     */
    UINT8  w1c[PCI_CONFIG_SIZE];

    /* Optional write callback (NULL = no side effects) */
    pci_config_write_cb write_cb;

    /* §bar32 — optional: what the BIOS's sizing probe (all ones written to the BAR dword at `off`) reads back,
     * for a BAR whose size the write callback decides rather than `writable` (the i845 APBASE: APSIZE).
     * NULL = `writable`.  Read only by pci_mem32_demand — never by the guest's own accesses. */
    UINT32 (*bar_probe)(const struct pci_device *d, UINT8 off);

    /* Opaque pointer for the device module */
    void  *opaque;
    /* §pci-loaded — called at the end of the PCI snapshot load, after this function's config
     * space (BARs · Command) is back.  For a device whose host-side state follows a BAR (an
     * MMIO window it registers): its own module loads BEFORE the PCI module (snapshot_register
     * prepends — later registration, earlier load), so it cannot read the BAR there, and the
     * load does not ring write_cb (see pci_emu_snap_load).  NULL = nothing to re-derive. */
    void (*on_config_loaded)(struct pci_device *dev);
    /* §pci-bridge (P0) — the PCI-PCI bridge this function sits behind (NULL = bus 0).
     * Its bus number is not ours to fix: it is the bridge's Secondary Bus Number as the
     * firmware wrote it, so `bus` is unused (0xFF) for a bridged function — read
     * pci_dev_bus().  A bridge whose secondary bus is still 0 forwards nothing. */
    pci_device_t *parent;
};

/* ================================================================== */
/* Device registration                                                 */
/* ================================================================== */

/*
 * Add a virtual PCI device at the given BDF (bus/device/function).
 * Returns a pointer to the device structure, or NULL if full.
 * Config space is zeroed; the caller must fill in vendor/device IDs,
 * class code, BARs, etc.
 */
pci_device_t *pci_add_device(UINT8 bus, UINT8 dev, UINT8 func);

/*
 * Find a previously registered device by BDF.
 * Returns NULL if not found.
 */
pci_device_t *pci_find_device(UINT8 bus, UINT8 dev, UINT8 func);
/* §pci-bridge (P0) */
#define PCI_PRIMARY_BUS      0x18
#define PCI_SECONDARY_BUS    0x19
#define PCI_SUBORDINATE_BUS  0x1A
#define PCI_BRIDGE_CONTROL   0x3E
#define PCI_BRIDGE_CTL_VGA   0x08
/* A function behind `bridge` (dev / func on the bridge's secondary bus). */
pci_device_t *pci_add_device_behind(pci_device_t *bridge, UINT8 dev, UINT8 func);
/* A PCI-to-PCI bridge on bus 0: header type 1 with the standard bus-number, window and
 * bridge-control registers writable (PCI-to-PCI Bridge Architecture 1.1 §3.2).  The
 * windows are stored for the firmware's read-back but not enforced — devices behind the
 * bridge decode their own BARs (positive decode on one level). */
pci_device_t *pci_add_bridge(UINT8 dev, UINT8 func, UINT16 vendor, UINT16 device);
/* The bus number the guest sees this function on. */
UINT8 pci_dev_bus(const pci_device_t *d);
/* Index in the registry (stable for a machine — registration order). */
UINTN pci_device_index(const pci_device_t *d);

/*
 * Make a registered function answer (or stop answering) config cycles.
 * A hidden function reads back all-1s exactly like an empty slot; it stays
 * in the inventory hash either way, because the hardware is there.
 * Default after pci_add_device(): present.
 */
void pci_set_present(pci_device_t *dev, BOOLEAN on);

/*
 * Hardware-identity hash of the registered PCI inventory — combines
 * BDF + vendor_id + device_id of every registered device.  Used by
 * the snapshot engine as a load-time guard so a snapshot taken with
 * one device set (e.g. NIC enabled) can't be applied with a different
 * one (NIC disabled, vendor_id flipped to 0xFFFF).  Mutable config
 * bytes are excluded — only the identity tuple counts.
 */
UINT32 pci_inventory_hash(void);

/*
 * Live inventory walk.  For host-side surfaces (the Setup UI's PCI page)
 * that must report what the machine ACTUALLY has rather than a list typed
 * out next to it: a hand-kept list is right only until someone moves a
 * device, and nothing reports the drift -- measured 2026-08-09, the Setup
 * inventory still showed the SVGA at 00:02.0 a day after it moved to
 * 00:09.0.  Read-only; index is registration order, not device number.
 */
UINTN pci_device_total(void);
/* §s3-carry — a config write through the guest's CF8/CFC path (off · size 1/2/4 within one dword). */
void pci_cfg_replay(pci_device_t *d, UINT8 off, UINT32 val, UINT32 size);
const pci_device_t *pci_device_at(UINTN idx);

/* §bar32 (DESIGN-PARAVIRT-DEVICES §8.7.3 의 3 · 사용자 12-03) — the PCI memory space below 4 GB.
 * pci_mem32_window: bytes our SeaBIOS (third_party/seabios pciinit.c) hands out = 0xE0000000 (RAM ≤ 3 GB) … 0xFEC00000.
 * pci_mem32_demand: the bytes of that window the fitted, answering functions take, packed by SeaBIOS's rules
 *   (pciinit.c pci_bios_check_devices · pci_bios_init_root_regions_mem): memory BARs and expansion ROMs, each aligned
 *   to its size · a bridge's memory / prefetchable window = its children's sum rounded up to max(2 MB, the largest
 *   child) · at the root the two regions follow each other, each aligned to its largest entry.  `skip` (may be NULL)
 *   is left out — the Setup asks «what is left for this one».  A 64-bit BAR of 4 GB or more = «more than the window». */
UINT64 pci_mem32_window(void);
UINT64 pci_mem32_demand(const pci_device_t *skip);

/* ================================================================== */
/* Writable mask helpers                                               */
/* ================================================================== */

/* Set writable bits for a single byte at offset reg. */
/* Mark bits of `reg` as write-1-to-clear (see pci_device_t::w1c). */
static inline void pci_set_w1c(pci_device_t *d, UINT8 reg, UINT8 mask)
{
    d->w1c[reg] = mask;
}

static inline void pci_set_writable(pci_device_t *d, UINT8 reg, UINT8 mask)
{
    d->writable[reg] = mask;
}

/* Set writable bits for a contiguous range of bytes. */
static inline void pci_set_writable_range(pci_device_t *d, UINT8 start,
                                          UINT8 count, UINT8 mask)
{
    for (UINT16 i = start; i < (UINT16)start + count; i++)
        d->writable[i] = mask;
}

/* ================================================================== */
/* Config space read/write helpers                                     */
/* ================================================================== */

static inline void pci_cfg_write16(UINT8 *cfg, UINT8 off, UINT16 val)
{
    cfg[off]     = (UINT8)val;
    cfg[off + 1] = (UINT8)(val >> 8);
}

static inline void pci_cfg_write32(UINT8 *cfg, UINT8 off, UINT32 val)
{
    cfg[off]     = (UINT8)val;
    cfg[off + 1] = (UINT8)(val >> 8);
    cfg[off + 2] = (UINT8)(val >> 16);
    cfg[off + 3] = (UINT8)(val >> 24);
}

static inline UINT16 pci_cfg_read16(const UINT8 *cfg, UINT8 off)
{
    return (UINT16)cfg[off] | ((UINT16)cfg[off + 1] << 8);
}

static inline UINT32 pci_cfg_read32(const UINT8 *cfg, UINT8 off)
{
    return (UINT32)cfg[off]
         | ((UINT32)cfg[off + 1] << 8)
         | ((UINT32)cfg[off + 2] << 16)
         | ((UINT32)cfg[off + 3] << 24);
}

/* ================================================================== */
/* PCI I/O BAR dispatch                                                */
/*                                                                     */
/* PCI devices register their I/O BAR handlers here.  When a guest    */
/* I/O access is not handled by a fixed ISA handler, ioport_dispatch  */
/* delegates to pci_io_dispatch() which handles the full I/O request   */
/* (all sizes, string I/O included).                                   */
/* ================================================================== */

/* I/O handler signatures (same shape as ioport.h types, redefined
 * here to avoid circular include). */
typedef UINT8  (*pci_io_read8_fn )(UINT16 port);
typedef void   (*pci_io_write8_fn)(UINT16 port, UINT8  val);
typedef UINT16 (*pci_io_read16_fn )(UINT16 port);
typedef void   (*pci_io_write16_fn)(UINT16 port, UINT16 val);
typedef UINT32 (*pci_io_read32_fn )(UINT16 port);
typedef void   (*pci_io_write32_fn)(UINT16 port, UINT32 val);

/* Forward-declare ioport_io_t to avoid including ioport.h */
typedef struct ioport_io ioport_io_t;

/* Maximum number of I/O BARs across all PCI devices */
#define PCI_MAX_IO_BARS  16

/*
 * Register an I/O BAR for a PCI device — creates the BAR entry but
 * installs no handlers.  Each (size, direction) is registered
 * independently via the per-size setters below; unregistered
 * (size, direction) is unclaimed (reads = all 1s, writes dropped).
 *
 * bar_num: BAR index (0-5) within this device's config space.
 * size:    I/O port range size in bytes.
 *
 * The actual base address is read from the device's config space BAR
 * register at dispatch time, so BAR changes are automatically reflected.
 */
void pci_register_io_bar(pci_device_t *dev, UINT8 bar_num, UINT16 size);

/* Per-(size, direction) handler setters.  Same semantics as the
 * ioport.h set_readN/writeN functions — no cross-size decomposition
 * at dispatch; devices that want, say, word access must register a
 * write16 explicitly (possibly internally sequencing two byte writes). */
void pci_bar_set_read8 (pci_device_t *dev, UINT8 bar_num, pci_io_read8_fn  fn);
void pci_bar_set_write8(pci_device_t *dev, UINT8 bar_num, pci_io_write8_fn fn);
void pci_bar_set_read16 (pci_device_t *dev, UINT8 bar_num, pci_io_read16_fn  fn);
void pci_bar_set_write16(pci_device_t *dev, UINT8 bar_num, pci_io_write16_fn fn);
void pci_bar_set_read32 (pci_device_t *dev, UINT8 bar_num, pci_io_read32_fn  fn);
void pci_bar_set_write32(pci_device_t *dev, UINT8 bar_num, pci_io_write32_fn fn);

/*
 * Set a per-BAR decode enable flag.  When disabled, the BAR's ports
 * return 0xFF regardless of the BAR address.  Used for IDE channel
 * enable/disable (PIIX3 timing register bit 15) and similar.
 */
void pci_set_bar_decode(pci_device_t *dev, UINT8 bar_num, BOOLEAN enabled);

/*
 * Check if a port is claimed by an active PCI I/O BAR.
 * Called from ioport_dispatch() to decide whether to delegate to PCI.
 */
BOOLEAN pci_io_port_claimed(UINT16 port);

/* ================================================================== */
/* PCI option ROM (expansion ROM BAR, config offset 0x30)              */
/* ================================================================== */

/* ROM BAR bit definitions (PCI 2.3 §6.2.5.2) */
#define PCI_ROM_ADDRESS_ENABLE  0x01U
#define PCI_ROM_ADDRESS_MASK    (~0x7FFU)   /* bits 31:11 = address */

/*
 * Register a PCI expansion ROM on a device.
 *
 * dev:      PCI device (must be header type 0)
 * rom_data: host pointer to the ROM image.  Must remain valid for the
 *           lifetime of the emulation and be 4KB-aligned so its HPA
 *           (= VA under UEFI identity mapping) is page-aligned.
 * rom_size: size in bytes.  Must be a power of two, >= 2048, and <=
 *           PCI_OPTION_ROM_MAX_SIZE (256KB).
 *
 * Configures config offset 0x30 (PCI_ROM_ADDRESS) with writable-mask
 * semantics matching PCI 2.3 size probing: bit 0 (ENABLE) is writable,
 * bits below log2(rom_size) stay 0 (reporting size), bits above are
 * writable address bits.  When the guest sets ENABLE, the ROM image is
 * mapped read-only / executable at the BAR's base address via
 * vm_remap_page() into the PCI MMIO window NPT/EPT PT (0xFEA00000-
 * 0xFEBFFFFF).  Clearing ENABLE or changing base unmaps.
 *
 * Only one ROM per device; further calls on the same device are no-ops.
 */
void pci_register_option_rom(pci_device_t *dev, const void *rom_data,
                             UINT32 rom_size);

/*
 * Dispatch a full I/O request (any size, including string I/O) via PCI.
 * Called from ioport_dispatch() when the port has no ISA handler.
 * Handles RAX/memory updates internally, just like ioport_dispatch does
 * for ISA devices.
 */
void pci_io_dispatch(const ioport_io_t *io);

/* ================================================================== */
/* Init                                                                */
/* ================================================================== */

/*
 * Initialize PCI bus emulation: register 0xCF8/0xCFC I/O port handlers.
 * Does NOT register any devices — each chipset/device module calls
 * pci_add_device() in its own init function.
 */
void pci_emu_init(void);

/*
 * Temporary: register the standard i440FX device set with basic writable
 * masks.  Will be removed once each device has its own module.
 */
void pci_register_default_devices(void);

#endif /* PCI_EMU_H */
