/*
 * i845.c — Intel 82845 MCH (Device 0, 8086:1A30) and its AGP bridge (Device 1, 8086:1A31).
 * DESIGN-P4-CLASS §7 P1.  Register facts: «Intel 82845 MCH for DDR Datasheet» 298604-001
 * (docs/ref/datasheets/Intel-82845-MCH-DDR-298604-001.txt) — Table 8 (Device 0) · Table 10 (Device 1).
 *
 * What the emulation does with it:
 *   PAM0-6  90-96h   → the chipset-neutral shadow engine, same nibble layout as the 440FX's 59-5Fh
 *   SMRAM   9Dh      → smm_update_overlay — the same bits as the 440FX's 72h (D_OPEN b6 · D_CLS b5 ·
 *                       D_LCK b4 · G_SMRAME b3 · C_BASE_SEG 010)
 *   ESMRAMC 9Eh      → stored; H_SMRAM (FEDA0000 remap) and TSEG are not implemented — said once if enabled
 *   APBASE  10h + APSIZE B4h + AGPM 51h b1 (APEN) + ATTBASE B8h → the graphics aperture and its GART:
 *                       CPU accesses through an MMIO region, device DMA through i845_agp_translate()
 *   the rest (DRB/DRA/DRT/DRC · TOM · AGPCMD/AGPCTRL · ERR*) is storage the firmware programs and reads back.
 */
#include "guest/pci/i845.h"
#include "guest/chipset/shadow.h"
#include "guest/pci/pci_emu.h"
#include "guest/mmio.h"
#include "guest/smm.h"
#include "guest/command.h"      /* mem_read32 / mem_write* — the GTT and aperture pages live in guest RAM */
#include "vm.h"
#include "tools/serial.h"

static pci_device_t *g_mch, *g_agp;

/* ---- PAM (§3.5.21 · Table 9) — PAM0 high nibble = F0000-FFFFF, PAM1-6 two nibbles each ---- */
static void pam_update(pci_device_t *d, UINT8 reg)
{
    UINT8 v = d->config[reg];
    if (reg == 0x90) {
        shadow_set(0, (v >> 4) & 0x03);
    } else {
        int idx = ((reg - 0x91) * 2) + 1;
        shadow_set(idx,     (v >> 0) & 0x03);
        shadow_set(idx + 1, (v >> 4) & 0x03);
    }
}

/* ---- the graphics aperture (§3.5.10 APBASE · §3.5.29 APSIZE · §3.5.14 AGPM) ---- */
static int    g_ap_handle = -1;
static UINT32 g_ap_base, g_ap_size;

static UINT32 ap_size(void)
{
    UINT32 sz = g_mch->config[0xB4] & 0x3Fu, ones = 0;
    for (UINT32 b = 0; b < 6; b++) ones += (sz >> b) & 1u;
    return (256u << 20) >> ones;                   /* 000000 = 256 MB … 111111 = 4 MB */
}
/* APBASE bits 27:22 behave as hardwired 0 where APSIZE has 0 (bits 21:4 always 0 · b3 prefetchable). */
static void apbase_fix(void)
{
    UINT8 *c = g_mch->config;
    UINT32 v = pci_cfg_read32(c, PCI_BAR0);
    UINT32 keep = 0xF0000000u | ((UINT32)(c[0xB4] & 0x3Fu) << 22);
    pci_cfg_write32(c, PCI_BAR0, (v & keep) | 0x08u);
}

/* §bar32 — what a sizing probe of APBASE reads back: bits 31:28 always, 27:22 where APSIZE has 1 (apbase_fix).
 * Asked before POST (machine.c's window check) APSIZE still holds its reset value 00h (256 MB) — but our SeaBIOS
 * writes 30h (64 MB, the period Award default) before it sizes the BARs (pciinit.c i845 · [OS-Adapter]), so the
 * probe answers as after that. */
static UINT32 apbase_probe(const pci_device_t *d, UINT8 off)
{
    UINT8 apsize = d->config[0xB4] & 0x3Fu;
    if (!apsize) apsize = 0x30;
    return off == PCI_BAR0 ? (0xF0000000u | ((UINT32)apsize << 22)) : 0;
}

/* GART: aperture offset → guest physical (GTT at ATTBASE: one 32-bit entry a 4 KB page, b0 = valid). */
BOOLEAN i845_agp_translate(UINT32 addr, UINT32 *phys)
{
    if (!g_mch || g_ap_handle < 0 || addr < g_ap_base || addr - g_ap_base >= g_ap_size) return FALSE;
    UINT32 off = addr - g_ap_base;
    UINT32 gtt = pci_cfg_read32(g_mch->config, 0xB8) & 0xFFFFF000u;
    UINT32 e   = mem_read32(gtt + (off >> 12) * 4u);
    if (!(e & 1u)) return FALSE;
    *phys = (e & 0xFFFFF000u) | (off & 0xFFFu);
    return TRUE;
}

static UINT32 JIT_ABI ap_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    UINT32 r = 0;
    for (UINT32 i = 0; i < size; i++) {
        UINT32 p;
        r |= (UINT32)(i845_agp_translate(g_ap_base + addr + i, &p) ? mem_read8(p) : 0xFFu) << (8u * i);
    }
    return r;
}
static void JIT_ABI ap_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    for (UINT32 i = 0; i < size; i++) {
        UINT32 p;
        if (i845_agp_translate(g_ap_base + addr + i, &p)) mem_write8(p, (UINT8)(val >> (8u * i)));
    }
}

/* The aperture decodes when memory decode is on, APEN is set and APBASE has been placed. */
static void aperture_update(void)
{
    const UINT8 *c = g_mch->config;
    UINT32 base = pci_cfg_read32(c, PCI_BAR0) & 0xFFC00000u;
    UINT32 size = ap_size();
    BOOLEAN on  = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && (c[0x51] & 0x02u) && base
                  && (UINT64)base + size <= 0x100000000ULL && base >= g_guest_ram_size;
    if (on && g_ap_handle >= 0 && base == g_ap_base && size == g_ap_size) return;
    if (g_ap_handle >= 0) { mmio_unregister(g_ap_handle); g_ap_handle = -1; }
    if (!on) return;
    g_ap_base = base; g_ap_size = size;
    g_ap_handle = mmio_register(base, size, 0, NULL, ap_read, ap_write);
    serial_printf("[i845] AGP aperture @%x · %d MB · GTT @%x\n", (UINT64)base, (UINT64)(size >> 20),
                  (UINT64)(pci_cfg_read32(c, 0xB8) & 0xFFFFF000u));
}

/* ---- Device 0 config writes ---- */
static void mch_write(pci_device_t *d, UINT8 reg, UINT8 old_val, UINT8 new_val)
{
    (void)new_val;
    if (reg >= 0x90 && reg <= 0x96) pam_update(d, reg);
    if (reg == 0x9D) {                                        /* SMRAM — D_LCK sticks and closes D_OPEN */
        UINT8 cur = d->config[0x9D];
        if (old_val & SMRAM_D_LCK) { cur |= SMRAM_D_LCK; cur &= (UINT8)~SMRAM_D_OPEN; d->config[0x9D] = cur; }
        smm_update_overlay(d->config[0x9D]);
        serial_printf("[i845] SMRAM = %x\n", (UINT64)d->config[0x9D]);
    }
    if (reg == 0x9E) {                                        /* ESMRAMC — RO once D_LCK; H_SMRAM / TSEG not modelled */
        if (d->config[0x9D] & SMRAM_D_LCK) d->config[0x9E] = (UINT8)((old_val & 0x87u) | (d->config[0x9E] & 0x40u) | 0x38u);
        static BOOLEAN said;
        if (!said && (d->config[0x9E] & 0x81u)) {
            said = TRUE;
            serial_printf("[i845] ESMRAMC = %x — H_SMRAM / TSEG enabled, not modelled (A/B segment only)\n", (UINT64)d->config[0x9E]);
        }
    }
    /* GART owner's writes (rare — the OS's GART miniport): ATTBASE (last byte) · AGPCMD A8h-ABh (b8 AGP_EN) · AGPCTRL B0h */
    if (reg == 0xBB || reg == 0xA9 || reg == 0xB0)
        serial_printf("[i845] %a = %x\n", (UINT64)(UINTN)(reg == 0xBB ? "ATTBASE" : reg == 0xA9 ? "AGPCMD" : "AGPCTRL"),
                      (UINT64)pci_cfg_read32(d->config, reg == 0xBB ? 0xB8 : reg == 0xA9 ? 0xA8 : 0xB0));
    if ((reg >= 0x10 && reg <= 0x13) || reg == 0xB4) apbase_fix();
    if ((reg >= 0x10 && reg <= 0x13) || reg == 0xB4 || reg == 0x51 || reg == PCI_COMMAND || (reg >= 0xB8 && reg <= 0xBB))
        aperture_update();
}

/* ---- Device 1: the AGP bridge (Table 10) — a type-1 header on top of pci_add_bridge ---- */
static pci_device_t *agp_bridge_init(UINT8 dev)
{
    pci_device_t *b = pci_add_bridge(dev, 0, 0x8086, 0x1A31);
    if (!b) return NULL;
    UINT8 *c = b->config;
    c[PCI_REVISION_ID] = 0x03;
    pci_cfg_write16(c, PCI_STATUS, 0x00A0);                  /* 66 MHz capable · fast back-to-back */
    pci_set_writable(b, PCI_COMMAND, 0x03);                  /* I/O · memory (no bus master on the bridge) */
    pci_set_writable(b, PCI_COMMAND + 1, 0x01);              /* SERR# */
    pci_set_writable(b, PCI_PRIMARY_BUS, 0x00);              /* PBUSN1 RO 00 */
    c[0x1C] = 0xF0; c[0x1D] = 0x00;                          /* 16-bit I/O only (low nibbles 0) */
    pci_cfg_write16(c, 0x1E, 0x02A0);                        /* SSTS1 */
    c[0x20] = 0xF0; c[0x21] = 0xFF; c[0x22] = 0x00; c[0x23] = 0x00;   /* MBASE1 FFF0 · MLIMIT1 0000 */
    c[0x24] = 0xF0; c[0x25] = 0xFF; c[0x26] = 0x00; c[0x27] = 0x00;   /* PMBASE1 FFF0 · PMLIMIT1 0000 — 32-bit only */
    for (UINT8 r = 0x28; r < 0x34; r++) pci_set_writable(b, r, 0x00);   /* no upper halves */
    pci_set_writable(b, PCI_INTERRUPT_LINE, 0x00);           /* 3Ch reserved on Device 1 */
    pci_set_writable(b, PCI_BRIDGE_CONTROL, 0x0E);           /* VGA_EN b3 · ISA_EN b2 · SERR_EN b1 */
    pci_set_writable(b, PCI_BRIDGE_CONTROL + 1, 0x00);
    pci_set_writable(b, 0x40, 0x01);                         /* ERRCMD1 */
    return b;
}

void i845_init(UINT8 agp_dev)
{
    pci_device_t *d = pci_add_device(0, 0, 0);
    if (!d) return;
    g_mch = d;
    UINT8 *c = d->config;
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x8086);
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x1A30);
    pci_cfg_write16(c, PCI_COMMAND, 0x0006);                 /* memory · bus master */
    pci_cfg_write16(c, PCI_STATUS, 0x0090);                  /* capability list · fast back-to-back */
    c[PCI_REVISION_ID] = 0x03;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0600);            /* host bridge */
    pci_cfg_write32(c, PCI_BAR0, 0x00000008u);               /* APBASE: prefetchable, placed by the firmware */
    c[0x34] = 0xA0;                                          /* CAPPTR → AGP capability */
    pci_cfg_write32(c, 0xA0, 0x00200002u);                   /* ACAPID: AGP 2.0, cap ID 02, next 0 */
    pci_cfg_write32(c, 0xA4, 0x1F000216u);                   /* AGPSTAT: RQ 32 · SBA · 4X/1X (rate bits 2·0) */
    pci_cfg_write32(c, 0x78, 0x00000010u);                   /* DRT */
    c[0x9D] = 0x02;                                          /* SMRAM: C_BASE_SEG = 010 (A0000) */
    c[0x9E] = 0x38;                                          /* ESMRAMC: SM_CACHE · SM_L1 · SM_L2 hardwired */
    pci_cfg_write16(c, 0xC4, 0x0100);                        /* TOM (16 MB) — the firmware raises it */
    pci_cfg_write32(c, 0xE4, 0xF104A009u);                   /* CAPID */
    /* DRB (§3.5.15): cumulative, 32 MB units — the whole installed memory in row 0. */
    {
        UINT32 rows = (UINT32)(g_guest_ram_size >> 25);
        if (!rows) rows = 1;
        for (UINT32 i = 0; i < 8; i++) c[0x60 + i] = (UINT8)rows;
    }

    pci_set_writable(d, PCI_COMMAND, 0x02);                  /* memory (aperture) */
    pci_set_writable(d, PCI_COMMAND + 1, 0x01);              /* SERR# */
    pci_set_w1c(d, PCI_STATUS + 1, 0xF9);                    /* error bits */
    pci_set_writable_range(d, PCI_BAR0, 4, 0xFF);            /* APBASE — apbase_fix applies APSIZE */
    d->bar_probe = apbase_probe;                             /* §bar32: the probe reads APSIZE's mask */
    pci_set_writable_range(d, 0x2C, 4, 0xFF);                /* SVID / SID (write-once on silicon) */
    pci_set_writable(d, 0x51, 0x02);                         /* AGPM: APEN */
    pci_set_writable_range(d, 0x60, 8, 0xFF);                /* DRB */
    pci_set_writable_range(d, 0x70, 4, 0xFF);                /* DRA */
    pci_set_writable_range(d, 0x78, 4, 0xFF);                /* DRT */
    pci_set_writable_range(d, 0x7C, 4, 0xFF);                /* DRC */
    pci_set_writable_range(d, 0x90, 7, 0x33);                /* PAM0-6 (PAM0 low nibble reserved — the shadow ignores it) */
    pci_set_writable(d, 0x97, 0x80);                         /* FDHC: 15-16 MB hole */
    pci_set_writable(d, 0x9D, 0x7F);                         /* SMRAM: D_OPEN · D_CLS · D_LCK · G_SMRAME (C_BASE RO) */
    pci_set_writable(d, 0x9E, 0x87);                         /* ESMRAMC: H_SMRAME · TSEG */
    pci_set_w1c(d, 0x9E, 0x40);                              /* E_SMERR */
    pci_set_writable_range(d, 0xA8, 4, 0xFF);                /* AGPCMD */
    pci_set_writable_range(d, 0xB0, 4, 0xFF);                /* AGPCTRL */
    pci_set_writable(d, 0xB4, 0x3F);                         /* APSIZE */
    pci_set_writable_range(d, 0xB8, 4, 0xFF);                /* ATTBASE */
    c[0xB8] = 0x00;
    pci_set_writable(d, 0xBC, 0xFF); pci_set_writable(d, 0xBD, 0xFF);   /* AMTT · LPTT */
    pci_set_writable_range(d, 0xC4, 2, 0xFF);                /* TOM */
    pci_set_writable_range(d, 0xC6, 2, 0xFF);                /* MCHCFG */
    pci_set_w1c(d, 0xC8, 0xFF); pci_set_w1c(d, 0xC9, 0xFF);  /* ERRSTS */
    pci_set_writable_range(d, 0xCA, 6, 0xFF);                /* ERRCMD · SMICMD · SCICMD */
    pci_set_writable_range(d, 0xDE, 2, 0xFF);                /* SKPD */
    d->write_cb = mch_write;

    g_agp = agp_bridge_init(agp_dev);
    serial_printf("[i845] 82845 MCH 00:00.0 + AGP bridge 00:%x.0\n", (UINT64)agp_dev);
}

pci_device_t *i845_agp_bridge(void) { return g_agp; }
