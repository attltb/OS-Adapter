/*
 * machine.c — guest emulated-machine bring-up (DESIGN-LINUX-KVM-PIVOT §5.3).
 *
 * The guest-side device-model init sequence, kept in its own unit so the VMM
 * entry (src/vmm_main.c) builds the emulated PC from one source.  Pure guest
 * emulation (KEEP); host I/O backends attach later
 * (§5.4 / phase 4).
 */
#include "vm.h"
#include "guest/machine.h"

#include "guest/ioport.h"
#include "guest/debug/guest_debug_port.h"
#include "guest/debug/unittester.h"
#include "guest/mmio.h"
#include "guest/pic/pic.h"
#include "guest/kbd/i8042.h"
#include "guest/cmos/cmos.h"
#include "guest/disk/ata.h"
#include "guest/dma/dma.h"
#include "guest/disk/fdc.h"
#include "guest/pit/pit.h"
#include "guest/extfpuirq.h"
#include "guest/port/com.h"
#include "guest/port/lpt.h"
#include "guest/port/superio.h"
#include "guest/fw_cfg/fw_cfg.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"
#include "guest/virtio/virtio.h"
#include "guest/ivshmem/ivshmem.h"
#include "guest/pci/i440fx.h"
#include "guest/pci/i845.h"
#include "guest/chipset/shadow.h"
#include "guest/chipset/sis471.h"
#include "guest/pci/piix3.h"
#include "guest/pci/piix3_ide.h"
#include "guest/pci/piix3_usb.h"
#include "guest/pci/usb2_card.h"
#include "guest/sound/ct5880.h"
#include "guest/irq/ioapic.h"
#include "guest/irq/lapic.h"
#include "guest/irq/vapic.h"
#include "guest/pci/piix4_acpi.h"
#include "guest/vga/vga_device.h"
#include "guest/net/ne2k.h"
#include "guest/sound/audio.h"
#include "guest/debug/freeze.h"
#include "guest/sound/cdda.h"
#include "guest/sound/sb16.h"
#include "guest/sound/gus.h"
#include "guest/vga/voodoo.h"
#include "guest/glidept/glidept.h"
#include "guest/vga/banshee.h"      /* vga_card_is_banshee — the 3D add-on stays off */
#include "guest/sound/emu8k.h"
#include "guest/sound/midi_mt32.h"
#include "guest/sound/midi_sc55.h"
#include "guest/vga/ddc.h"
#include "guest/vga/vga_state.h"     /* VBE_DISPI_*_MAX — card_max_mode */
#include "guest/vga/vga_card1.h"
#include "config/devcfg.h"
#include "guest/sound/midi_fluid.h"
#include "guest/sound/pcspk.h"
#include "guest/smm.h"
#include "guest/bios/init.h"
#include "config/setup_cfg.h"
#include "tools/serial.h"

/* ================================================================== */
/* Machine definition — see machine.h                                  */
/* ================================================================== */

/* THE table.  Everything the rest of the tree asks about "this machine"
 * resolves here, so a new machine is a row rather than another conditional
 * scattered across cmos.c / bios/init.c / piix3.c. */
static const machine_def_t g_machines[] = {
    [MACHINE_90S] = {
        .id                  = MACHINE_90S,
        .name                = "90s",
        .system_rom          = MACHINE_ROM_SEABIOS,
        .bus                 = MACHINE_BUS_PCI,
        .chipset             = MACHINE_CHIPSET_I440FX_PIIX3,
        .firmware_owns_nvram = FALSE,
        .smi_gate            = MACHINE_SMI_GATE_PIIX4_APMC,
        .has_piix4_acpi      = TRUE,
        .drb_mirrors_installed_rows = FALSE,  /* plain R/W — SeaBIOS's axis */
        .has_w83877_superio         = FALSE,  /* legacy COM/LPT addresses */
        .ide_bmiba_decodes_16bit    = FALSE,  /* SeaBIOS sizes over 32 bits */
        .ide_enabled_at_por         = TRUE,   /* SeaBIOS never writes IDETIM */
        .rom_flash                  = TRUE,
    },
    [MACHINE_P65UP5] = {
        .id                  = MACHINE_P65UP5,
        .name                = "p65up5",
        .system_rom          = MACHINE_ROM_PERIOD_AWARD,
        .bus                 = MACHINE_BUS_PCI,
        .chipset             = MACHINE_CHIPSET_I440FX_PIIX3,
        .firmware_owns_nvram = TRUE,
        .smi_gate            = MACHINE_SMI_GATE_PIIX3_SMICNTL,
        .has_piix4_acpi      = FALSE,   /* the period board never had it */
        .drb_mirrors_installed_rows = TRUE,   /* mirror the oracle's shortcut */
        .has_w83877_superio         = TRUE,   /* the period board carries one */
        .ide_bmiba_decodes_16bit    = TRUE,   /* like the period part */
        .ide_enabled_at_por         = FALSE,  /* the part boots decode-off */
        .nvram_seed                 = TRUE,   /* the resources/nvram seed (NDKN0218) */
        .rom_flash                  = TRUE,
        .cmos_bootseq_3c            = TRUE,
    },
    [MACHINE_486VLB] = {
        .id                  = MACHINE_486VLB,
        .name                = "486vlb",
        .system_rom          = MACHINE_ROM_SEABIOS,
        .bus                 = MACHINE_BUS_ISA_VLB,
        .chipset             = MACHINE_CHIPSET_SIS471,
        .firmware_owns_nvram = FALSE,     /* our seeder — SeaBIOS reads RAM size there */
        .smi_gate            = MACHINE_SMI_GATE_PIIX4_APMC,   /* never consulted: no PIIX */
        .has_piix4_acpi      = FALSE,     /* no ACPI on a 1992 board */
        .drb_mirrors_installed_rows = FALSE,
        .has_w83877_superio         = FALSE,
        .ide_bmiba_decodes_16bit    = FALSE,
        .ide_enabled_at_por         = FALSE,
        .nvram_seed                 = FALSE,
        .rom_flash                  = FALSE,  /* EPROM board */
        .cmos_bootseq_3c            = FALSE,
        .speed_auto_realtime        = TRUE,
        .max_floor_part_clock       = TRUE,
    },
    [MACHINE_VLI486SV2G] = {
        .id                  = MACHINE_VLI486SV2G,
        .name                = "vli486sv2g",
        .system_rom          = MACHINE_ROM_PERIOD_AWARD,
        .bus                 = MACHINE_BUS_ISA_VLB,
        .chipset             = MACHINE_CHIPSET_SIS471,
        .firmware_owns_nvram = TRUE,
        /* No PCI south bridge: the soft-SMI port and SMRAM are the 471's own
         * (sis471.c); the PIIX gates below are never consulted. */
        .smi_gate            = MACHINE_SMI_GATE_PIIX3_SMICNTL,
        .has_piix4_acpi      = FALSE,
        .drb_mirrors_installed_rows = FALSE,
        .has_w83877_superio         = FALSE,  /* 86Box: no SIO device on this board */
        .ide_bmiba_decodes_16bit    = FALSE,  /* no PCI IDE */
        .ide_enabled_at_por         = FALSE,
        .nvram_seed                 = TRUE,   /* the resources/nvram seed (0402.001) */
        .rom_flash                  = FALSE,  /* EPROM */
        .post_needs_jit             = TRUE,
        .speed_auto_realtime        = TRUE,
        .max_floor_part_clock       = TRUE,
    },
    [MACHINE_I845] = {
        .id                  = MACHINE_I845,
        .name                = "i845",
        .system_rom          = MACHINE_ROM_SEABIOS,
        .bus                 = MACHINE_BUS_PCI,
        .chipset             = MACHINE_CHIPSET_I845_ICH2,
        .firmware_owns_nvram = FALSE,
        .smi_gate            = MACHINE_SMI_GATE_PIIX4_APMC,
        .has_piix4_acpi      = TRUE,
        .has_lapic           = TRUE,
        .drb_mirrors_installed_rows = FALSE,
        .has_w83877_superio         = FALSE,
        .ide_bmiba_decodes_16bit    = FALSE,
        .ide_enabled_at_por         = TRUE,
        .rom_flash                  = TRUE,
        .engine_auto_hybrid         = TRUE,   /* XP-era: Hybrid by default (DESIGN-HYBRID §4 · 2026-12-06 user) */
    },
};
#define MACHINE_COUNT  (sizeof g_machines / sizeof g_machines[0])

/* ASCII case-fold — ini values are matched case-insensitively everywhere else
 * (config/ini.h::ini_streq_ci), and this table must not be the exception. */
static char fold(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

BOOLEAN machine_lookup(const char *name, UINT8 *id_out)
{
    if (!name) return FALSE;
    for (UINTN i = 0; i < MACHINE_COUNT; i++) {
        const char *a = g_machines[i].name, *b = name;
        while (*a && *b && fold(*a) == fold(*b)) { a++; b++; }
        if (!*a && !*b) {
            if (id_out) *id_out = (UINT8)i;
            return TRUE;
        }
    }
    return FALSE;
}

const char *machine_id_name(UINT8 id)
{
    return (id < MACHINE_COUNT) ? g_machines[id].name : "?";
}

const machine_def_t *machine_def(UINT8 id)
{
    return (id < MACHINE_COUNT) ? &g_machines[id] : NULL;
}

BOOLEAN machine_available(UINT8 id)
{
    const machine_def_t *m = machine_def(id);
    return m && (m->system_rom != MACHINE_ROM_PERIOD_AWARD || bios_period_rom_available(id));
}

const machine_def_t *machine_get(void)
{
    static const machine_def_t *cached;
    if (cached) return cached;

    const setup_cfg_t *scfg = setup_cfg_get();
    UINT8 id = scfg ? scfg->machine : (UINT8)MACHINE_90S;
    if (id >= MACHINE_COUNT) id = (UINT8)MACHINE_90S;
    const machine_def_t *m = &g_machines[id];

    /* A machine whose ROM this build does not carry cannot be stood up, and
     * standing up PART of it is worse than not having it: the instrument
     * machine's NVRAM rule hands SeaBIOS a virgin CMOS, and its SMI gate is
     * one SeaBIOS never arms (it would hang in early SMM setup).  So the
     * degrade is whole-machine, and loud — the entire point of the axis is
     * knowing which machine is in play. */
    if (m->system_rom == MACHINE_ROM_PERIOD_AWARD && !bios_period_rom_available(id)) {
        serial_printf("[MACHINE] '%a' requested but its system ROM is not "
                      "here (no ROM File picked in Machine > Board & BIOS, and none embedded) — running "
                      "'%a' instead\n", m->name, g_machines[MACHINE_90S].name);
        m = &g_machines[MACHINE_90S];
    }

    /* Only latch once the ini has actually been loaded; caching the default
     * because we were asked too early would make the ini unreadable for the
     * rest of the run. */
    if (scfg) cached = m;
    return m;
}

/* §host-mon — the largest picture a card shows, for a host monitor fitted to it (ddc_init): the DISPI
 * cards their DISPI limit (vga_state.h), the Voodoo3 its 2048 × 1536, the period cards 1280 × 1024
 * (their dot clocks: 135 MHz — 1600 × 1200 @ 60 needs 162). */
static void card_max_mode(UINT32 card, UINT16 *w, UINT16 *h)
{
    const setup_cfg_t *c = setup_cfg_get();
    UINT8 v = c ? devcfg_video_card_n(&c->devs, card) : VIDEO_CARD_STD;
    *w = 1280; *h = 1024;
    if (machine_get()->bus != MACHINE_BUS_PCI) return;
    switch (v) {
    case VIDEO_CARD_STD:
    case VIDEO_CARD_BOCHS_DISPLAY: *w = VBE_DISPI_STD_MAX_XRES; *h = VBE_DISPI_STD_MAX_YRES; break;
    case VIDEO_CARD_VIRTIO_VGA:
    case VIDEO_CARD_VMWARE_SVGA:   *w = VBE_DISPI_MAX_XRES; *h = VBE_DISPI_MAX_YRES; break;
    case VIDEO_CARD_VOODOO3:       *w = 2048; *h = 1536; break;
    default: break;
    }
}

/* P2 — the ICH2 hub-to-PCI bridge 00:1E.0 (82801BA 244Eh · subtractive decode: class 06/04/01) and the bus the
 * add-in PCI slots are on.  NULL on the i440FX boards (slots on bus 0). */
static pci_device_t *g_slot_parent;
void ich2_hub_bridge_init(void)
{
    pci_device_t *b = pci_add_bridge(0x1E, 0, 0x8086, 0x244E);
    if (!b) return;
    b->config[PCI_REVISION_ID] = 0x05;
    b->config[PCI_CLASS_PROG]  = 0x01;            /* subtractive decode */
    g_slot_parent = b;
}
pci_device_t *machine_pci_slot_parent(void) { return g_slot_parent; }

int machine_pci_slots(void) { return machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2 ? 6 : 5; }
UINT8 machine_pci_slot_dev(int slot)
{
    if (slot < 1 || slot > machine_pci_slots()) return 0xFF;
    return machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2 ? (UINT8)(slot - 1)    /* GA-8IRX PCI1-6 = 00h-05h */
                                                                : (UINT8)(0x08 + slot);  /* board_slots.inc 09h-0Dh */
}

/* The first free add-in slot, from the end (a card that does not care goes where nothing else wanted) — the USB 2.0
 * card (§7A E1) and the paravirt devices (DESIGN-PARAVIRT-DEVICES).  0xFF = none left. */
UINT8 machine_pci_free_slot(void)
{
    pci_device_t *parent = machine_pci_slot_parent();
    for (int slot = machine_pci_slots(); slot >= 2; slot--) {       /* slot 1 on the 90s board is the video card's */
        UINT8 dev = machine_pci_slot_dev(slot);
        BOOLEAN used = FALSE;
        for (UINTN i = 0; i < pci_device_total(); i++) {
            const pci_device_t *d = pci_device_at(i);
            if (d->dev == dev && d->parent == parent && (parent || d->bus == 0)) { used = TRUE; break; }
        }
        if (!used) return dev;
    }
    return 0xFF;
}

void guest_machine_init(void)
{
    /* Initialize I/O and MMIO dispatch */
    ioport_init();
    guest_debug_port_init();   /* 0xE9 LOG + 0x8A00 BREAK — DEBUG_MODE >= 1 only */
    mmio_init();
    pic_init();
    pic_ioport_init();
    i8042_emu_init();
    i8042_ioport_init();
    cmos_init();                  /* Hard-coded defaults (battery-dead state) */
    cmos_load_from_disk();        /* Overwrite with saved data if available */
    cmos_reset_detected_hw();     /* Clear detected-HW fields (floppy/HDD type + geometry) —
                                   * disk_attach_to_controllers re-populates from current attach pass. */
    cmos_ioport_init();
    ata_dev_init();
    ata_dev_ioport_init();
    { /* 'CPUX' — hw_state 가 자리를 못 주는 CPU 상태(MSR·SMM).  장치가 아니라
       * CPU 상태지만 교환 포맷에서는 TLV 모듈이라 여기서 등재한다. */
      void cpux_snap_register(void); cpux_snap_register(); }
    dma_dev_init();
    /* After dma_dev_init: the Unit Tester's activation trigger shares port
     * 0x80 with the DMA spare page register and chains to whatever it finds
     * there, so it has to install last.  Off unless [debug] unittester=on. */
    unittester_init();
    fdc_dev_init();
    fdc_dev_ioport_init();
    pit_dev_init();
    extfpuirq_init();
    {   /* COM/LPT.  The ini names the CHASSIS, and an absent key means the
         * chassis we actually build (docs/device/DESIGN-SERIAL-LPT.md §4.1).
         *
         * ★Order matters twice here.  The ports have to exist before the super
         * I/O can point them anywhere, and the super I/O has to claim
         * 0x3F0/0x3F1 before... no — the FDC has ALREADY claimed those, above.
         * fdc_dev_ioport_init asks machine_get() and stands down from those
         * two ports on a board that carries the chip, so this stays a plain
         * "ports, then the chip that addresses them" sequence. */
        const setup_cfg_t *scfg = setup_cfg_get();
        com_dev_init(scfg && scfg->serial_enabled);
        lpt_dev_init(scfg && scfg->parallel_enabled);
        if (machine_get()->has_w83877_superio)
            superio_w83877_init();
    }
    fw_cfg_init();                /* internally calls fw_cfg_reload → boot_cfg_init */
    const BOOLEAN pci_bus = machine_get()->bus == MACHINE_BUS_PCI;
    if (pci_bus) {
        pci_emu_init();
        pci_irq_init();
        shadow_init();            /* the C0000-FFFFF window; the chipset routes it */
        if (machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2) {
            /* P1-P2 (DESIGN-P4-CLASS §7): MCH 00:00 + AGP bridge 00:01 · ICH2 — hub-to-PCI bridge 1E.0 (the
             * add-in slots sit behind it: machine_pci_slot_parent), LPC 1F.0, IDE 1F.1, SMBus 1F.3 with the
             * PM block at the LPC's PMBASE.  USB 1F.2/1F.4 = P3. */
            i845_init(0x01);
            pci_irq_use_i845_wiring();            /* P4: board_i845.inc */
            ich2_hub_bridge_init();
            ioapic_init();                        /* A1: the ICH2's I/O APIC (decode off until GEN_CNTL APIC_EN) */
            lapic_init();                         /* A2: the P4's local APIC (FEE00000 · enabled at reset) */
            vapic_init();                         /* A5 (a) §vapic: kvmvapic port 7Eh (the ROM is fw_cfg's) */
            ich2_lpc_init();
            ich2_ide_init();
            ich2_usb_init();
            piix4_acpi_init_ich2();
        } else {
            i440fx_init();
            piix3_init();
            piix3_ide_init();
            piix3_usb_init();
            /* 00:01.3 exists only on machines whose south bridge carries it.  Absent,
             * the whole ACPI surface (PM1 block, PM timer, SCI, SMBus/SPD) is simply
             * not on the bus — which is the state the period BIOS was written for. */
            if (machine_get()->has_piix4_acpi)
                piix4_acpi_init();
        }
        /* §dual-head (docs/device/DESIGN-DUAL-HEAD.md) — `video2` fitted: the second
         * card, set up before either card claims a port so both go through the
         * router (vga_route.c). */
        const BOOLEAN video2 = setup_cfg_get() && devcfg_video2_present(&setup_cfg_get()->devs);
        if (video2) vga_card_set_dual(TRUE);
        vga_device_pci_init();
        if (video2) c1_vga_device_pci_init();
        /* NIC: registered unconditionally; setup_cfg policy controls guest
         * visibility via PCI vendor_id (0xFFFF when disabled). */
        ne2k_pci_init();
        /* §7B S2 — the i845 board's on-board sound (GA-8IRX: CT5880 + STAC9708T at hub-bus 0Ah), before the USB
         * card takes «the first free slot from the end». */
        if (machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2 && (!setup_cfg_get() || setup_cfg_get()->onboard_audio))
            ct5880_init();
        virtio_rng_init();        /* §virtio (DESIGN-PARAVIRT-DEVICES V0) — first free slot from the end, before the USB 2.0 card */
        virtio_blk_init();        /* §virtio-blk (V1) — one per `virtio_blkN` HDD position in the topology */
        virtio_scsi_init();       /* §virtio-scsi (V1e) — one controller for the `virtio_scsiN` positions */
        virtio_net_init();        /* §virtio-net (V1) — when nic1 = virtio_net (the NE2000 hides itself then) */
        ivshmem_init();           /* §v4 IVSHMEM — [ports] ivshmem = plain | doorbell */
        virtio_vhost_init();      /* §v5 vhost-user — [ports] vhost_userN = type · _socket (an outside backend serves the queues) */
        usb2_card_init();         /* §7A E1 — the USB 2.0 card, last: it takes the slot nobody else did */
        pci_register_default_devices();
    } else {
        /* ISA + VLB board (DESIGN-486-CLASS §2): no configuration space at all —
         * CF8/CFC stay open bus.  IDE is the legacy ISA pair (ata.c decodes
         * 1F0/170 itself; piix3_ide_irq answers 14/15 with no PIIX).  The VGA
         * ROM goes into the window before the shadow engine captures it. */
        /* Nothing answers in C0000-DFFFF but the cards' ROMs: the ISA bus floats
         * high there, so an unshadowed hole reads 0xFF (86Box: unmapped = 0xFF);
         * our window's ROM backing is guest RAM, which reads 0.  Fill before the
         * card ROM is placed and before the shadow engine captures the backing.
         * (EMM386's 2 KB of upper memory against the oracle's 98 KB is NOT this —
         * measured with the fill in place; DESIGN-486-CLASS «지금 상태».) */
        for (UINT32 gpa = 0xC0000u; gpa < 0xE0000u; gpa++)
            guest_pages[gpa >> GUEST_PAGE_SHIFT][gpa & (GUEST_PAGE_SIZE - 1)] = 0xFF;
        vga_device_isa_init();
        shadow_init();
        sis471_init();
    }
    {
        UINT16 mw, mh;
        UINT32 mon = setup_cfg_get() ? CARD_MON_IDX(*setup_cfg_get(), 0) : 0;
        card_max_mode(0, &mw, &mh);
        ddc_init(setup_cfg_get() ? GUEST_MON_EDID(*setup_cfg_get(), mon) : NULL, mon, mw, mh);   /* §mon-model: the monitor it is cabled to */
    }
    vga_device_init();
    if (vga_card_dual()) {
        /* Card 1 — its own surface and publish pool, then the card.  Monitor-2's EDID is
         * the same built-in monitor for now (DESIGN-DUAL-HEAD §3.1). */
        UINT16 mw, mh;
        UINT32 mon = CARD_MON_IDX(*setup_cfg_get(), 1);
        card_max_mode(1, &mw, &mh);
        c1_ddc_init(GUEST_MON_EDID(*setup_cfg_get(), mon), mon, mw, mh);
        if (EFI_ERROR(c1_render_ctx_init()))
            serial_print("[VGA] §dual-head: card 1 surfaces failed to allocate\n");
        c1_vga_device_init();
    }
    {
        devcfg_voodoo_view_t vv;
        if (setup_cfg_get()) devcfg_voodoo_view(&setup_cfg_get()->devs, &vv);
        else                 { vv.type = 0; vv.glide_pt = FALSE; }
        if (vv.glide_pt) {
            glidept_init();               /* X2 G3 — the addon3d slot holds the Glide pass-through */
        } else if (vv.type && vga_card_is_banshee()) {
            /* 86Box: a 3dfx primary card turns the 3D add-on off (DESIGN-DEVICE-OPTIONS). */
            serial_print("[VOODOO] 3D add-on ignored — the video card is a Voodoo3\n");
        } else if (vv.type) {
            voodoo_cfg_t v = { vv.type, vv.fb_mb, vv.tex_mb, vv.threads, vv.sli };
            voodoo_dev_init(&v);
        }
    }
    audio_init();
    debug_freeze_init();   /* off-BSP heartbeat watchdog (no-op when DEBUG_FREEZE off) */
    cdda_init();
    {
        const setup_cfg_t *scfg = setup_cfg_get();
        /* What is in the slots (tools/devspec.py) — no setup_cfg = the product
         * machine's defaults, as before. */
        static setup_cfg_t dflt;
        if (!scfg) { setup_cfg_set_defaults(&dflt); scfg = &dflt; }
        devcfg_sb_view_t sbv;
        devcfg_gus_view_t gv;
        devcfg_sb_view(&scfg->devs, &sbv);
        devcfg_gus_view(&scfg->devs, &gv);
        sb_card_cfg_t card = {
            .enabled     = sbv.present,
            .adlib       = sbv.adlib,
            .mpu401      = sbv.mpu401,
            .model       = (sb_model_t)sbv.model,
            .base        = sbv.base,
            .irq         = sbv.irq,
            .dma8        = sbv.dma8,
            .dma16       = sbv.dma16,
            .dsp_minor   = sbv.dsp_minor,
            .opl         = sbv.opl,
            .mpu401_base = sbv.mpu401_base,
            .mic_in      = sbv.mic_in,
            .line_in     = sbv.line_in,
        };
        sb16_init(&card);
        /* §ct5880 — the board's cables (CD_IN · Mic · Line) go to the on-board chip when no Blaster took them. */
        if (ct5880_present())
            ct5880_connect(!card.enabled, scfg ? scfg->onboard_mic_in : "auto", scfg ? scfg->onboard_line_in : "none");
        if (card.enabled && (card.model == SB_MODEL_AWE32 || card.model == SB_MODEL_AWE64))
            {   /* AWE: the ROM file picked in Devices ▶ Audio first */
                extern void emu8k_set_rom_file(const char *path);
                char rp[512] = "";
                UINT8 sdev = devcfg_dev(&scfg->devs, devcfg_slot_of_class(&scfg->devs, DEVCLS_SOUND, 0));
                for (UINT32 k = 0; k < 4 && !rp[0]; k++) {
                    UINT8 d = devcfg_dev(&scfg->devs, devcfg_slot_of_class(&scfg->devs, DEVCLS_SOUND, k));
                    if (d == DEV_SBAWE32 || d == DEV_SBAWE64) { sdev = d; break; }
                }
                if (!setup_rom_host_path(sdev, rp, sizeof rp)) rp[0] = 0;
                emu8k_set_rom_file(rp);
                emu8k_init(sbv.emu_base, sbv.emu_ram_kb);
            }
        /* Layer ③: the GM module on the MPU-401 wire.  Separate from the
         * card on purpose — see midi_fluid.h.  After sb16_init so the port
         * exists, after audio_init so a source can be registered. */
        {
            INT32 midi_model = devcfg_midi_model(&scfg->devs);
            BOOLEAN midi_on = midi_model >= 0
                              && ((card.enabled
                                   /* The Pro has no MPU-401; its MIDI socket is the DSP's SB-MIDI. */
                                   && (card.mpu401 || card.model == SB_MODEL_SBPRO2))
                                  || ct5880_present());   /* §ct5880 — the board's game/MIDI port (UART) */
            /* The ROM file picked in Devices ▶ Audio (setup_cfg [roms]) first. */
            char rp[512] = "";
            UINT8 mdev = devcfg_dev(&scfg->devs, devcfg_slot_of_class(&scfg->devs, DEVCLS_MIDI_OUT, 0));
            if (!setup_rom_host_path(mdev, rp, sizeof rp)) rp[0] = 0;
            if (midi_on && midi_model >= 5) {
                extern void midi_sc55_set_rom_file(const char *path);
                midi_sc55_set_rom_file(rp);
                midi_sc55_init((UINT8)(midi_model - 5));
            } else if (midi_on && midi_model) {
                extern void midi_mt32_set_rom_file(const char *path);
                midi_mt32_set_rom_file(rp);
                midi_mt32_init((UINT8)midi_model);
            }
            else
                midi_fluid_init(midi_on);
        }
        if (gv.present) {
            /* Overlaps are the user's jumpers to answer for, as on the real bench: warn. */
            if (card.enabled && (gv.base & 0xFF0) == (card.base & 0xFF0))
                serial_printf("[GUS] ★ base %x is also the Sound Blaster's — the GUS wins those ports\n",
                              (UINT64)gv.base);
            /* The GUS's second window (base + 100h) over the MPU-401's two ports. */
            if (card.enabled && card.mpu401 && (UINT16)(gv.base + 0x100) <= card.mpu401_base
                && card.mpu401_base < (UINT16)(gv.base + 0x110))
                serial_printf("[GUS] ★ base %x covers the MPU-401 at %x — the GUS wins those ports\n",
                              (UINT64)gv.base, (UINT64)card.mpu401_base);
            if (card.enabled && gv.irq == (card.irq ? card.irq : (card.model == SB_MODEL_SBPRO2 ? 7 : 5)))
                serial_printf("[GUS] ★ IRQ %d is also the Sound Blaster's\n", (INT64)gv.irq);
            if (card.enabled && (gv.dma == card.dma8 || gv.dma == card.dma16))
                serial_printf("[GUS] ★ DMA %d is also the Sound Blaster's — the GUS will not get it\n",
                              (INT64)gv.dma);
            gus_card_cfg_t gcard = {
                .model  = (gus_model_t)gv.model,
                .base   = gv.base,
                .irq    = gv.irq,
                .dma    = gv.dma,
                .ram_kb = gv.ram_kb,
                /* one OPL owner: the ports are the GUS's only with no FM chip on them */
                .adlib  = !(card.adlib && (card.opl || !card.enabled)),
            };
            gus_init(&gcard);
        }
        /* (auto): this computer's speaker when Host Audio prefers it and there is
         * one, else the mixer (DESIGN-SETUP-LAYOUT.md §3.3). */
        UINT8 pb = scfg ? scfg->pcspk_backend : 2;
        if (pb == 2) {
            extern int host_pcspkr_present(void);
            pb = (scfg && scfg->pcspk_prefer_host && host_pcspkr_present()) ? 0 : 1;
        }
        pcspk_init(!scfg || scfg->pcspk_enabled, (pcspk_backend_t)pb);
    }
    if (pci_bus) {
        /* Not in the slot = not brought up: no RX timer, no hold on the backend's one frame-arrived callback (it used to
         * take virtio-net's — 10 ms per ping), no snapshot module.  Only the hidden config header stays (§absent-dev). */
        const setup_cfg_t *sc = setup_cfg_get();
        if (!sc || (devcfg_nic_present(&sc->devs) && !devcfg_nic_virtio(&sc->devs))) ne2k_init();
        ne2k_apply_setup_cfg();
    } else {
        /* ISA board: the NE2000 is only there when the slot holds one (no PCI
         * vendor-id trick to hide it). */
        const setup_cfg_t *sc = setup_cfg_get();
        UINT16 nb; UINT8 ni;
        if (sc && devcfg_nic_isa(&sc->devs, &nb, &ni)) {
            ne2k_isa_init(nb, ni);
            ne2k_init();
        }
    }
    smm_init();
    machine_port_devices_sync();       /* plug the COM/LPT cables the config names */
    if (pci_bus) {
        /* §bar32 (DESIGN-PARAVIRT-DEVICES §8.7.3 의 3) — every function is fitted now (the Voodoo add-in above too):
         * the board's PCI memory must fit the 32-bit window, or SeaBIOS lifts 64-bit BARs above 4 GB (useless to a
         * 32-bit guest) or stops.  The IVSHMEM size is the user's — it goes first; anything still over is logged. */
        ivshmem_fit_window();
        UINT64 win = pci_mem32_window(), need = pci_mem32_demand(NULL);
        if (need > win)
            serial_printf("[pci] ★the board asks for %lu MB of PCI memory — the 32-bit window is %lu MB "
                          "(the BIOS will fail to place some of it)\n", need >> 20, win >> 20);
    }
}

/* Devices ▶ Serial / Parallel Port Configuration (2026-11-18): what hangs on a
 * port is a cable — on the real machine it was plugged and pulled with the power
 * on (not by the book, but routinely) — so these rows are LIVE.  Called after
 * every Setup edit of a COM/LPT slot (device or option): whatever slot differs
 * from what is plugged in now is unplugged and the new one plugged in.  A device
 * lands here as an attach factory per catalog id (the ESC/P 2 printer · a host serial port).
 * The PORT itself (Machine ▶ Integrated Peripherals) is the board's chip and
 * stays a reboot item. */
#include "guest/port/port_dev.h"
#include "guest/port/prt_escp.h"
#include "guest/port/com_pass.h"
#include <stdio.h>
static void port_unplug(UINT8 cls, int port, UINT8 dev)
{
    if (dev == DEV_DOT_MATRIX)  prt_escp_unplug(port);
    else if (dev == DEV_HOST_SERIAL) com_pass_unplug(port);
    else if (cls == DEVCLS_COM) com_detach(port);
    else                        lpt_detach(port);
}
static void port_plug(UINT8 cls, int port, const dev_slots_t *d, INT32 si)
{
    (void)cls;
    if (devcfg_dev(d, si) == DEV_DOT_MATRIX) {
        prt_escp_cfg_t pc = {
            .output  = (UINT8)devcfg_opt(d, si, DEVOPT_PRT_OUTPUT),
            .paper   = (UINT8)devcfg_opt(d, si, DEVOPT_PRT_PAPER),
            .quality = (UINT8)devcfg_opt(d, si, DEVOPT_PRT_QUALITY),
            .auto_lf = devcfg_opt(d, si, DEVOPT_PRT_AUTOLF) != 0,
        };
        const char *h = devcfg_text(d, si, DEVOPT_PRT_HOST);
        snprintf(pc.host, sizeof pc.host, "%s", h ? h : "");
        prt_escp_plug(port, &pc);
    }
    if (devcfg_dev(d, si) == DEV_HOST_SERIAL) com_pass_plug(port, devcfg_text(d, si, DEVOPT_COM_HOST));
}
void machine_port_devices_sync(void)
{
    static dev_slot_t plugged[DEVSPEC_SLOT_MAX];   /* the slot as it was plugged in */
    static BOOLEAN first = TRUE;
    const setup_cfg_t *c = setup_cfg_get();
    if (!c) return;
    const devspec_machine_t *m = devcfg_machine(&c->devs);
    int com_n = 0, lpt_n = 0;
    for (UINTN si = 0; si < m->nslots && si < DEVSPEC_SLOT_MAX; si++) {
        UINT8 cls = m->slots[si].cls;
        if (cls != DEVCLS_COM && cls != DEVCLS_LPT) continue;
        int port = cls == DEVCLS_COM ? com_n++ : lpt_n++;
        const dev_slot_t *want = &c->devs.slot[si];
        if (!first && !memcmp(want, &plugged[si], sizeof *want)) continue;
        if (!first) {
            if (want->dev != plugged[si].dev) {
                port_unplug(cls, port, plugged[si].dev);
                serial_printf("[%a%u] cable: %a -> %a\n", cls == DEVCLS_COM ? "COM" : "LPT",
                              (UINT64)(port + 1), devspec_devs[plugged[si].dev].name,
                              devspec_devs[want->dev].name);
            }
        }
        port_plug(cls, port, &c->devs, (INT32)si);   /* same device, new options = re-plug */
        plugged[si] = *want;
    }
    first = FALSE;
}
