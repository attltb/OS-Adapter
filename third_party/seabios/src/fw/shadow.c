// Support for enabling/disabling BIOS ram shadowing.
//
// Copyright (C) 2008-2010  Kevin O'Connor <kevin@koconnor.net>
// Copyright (C) 2006 Fabrice Bellard
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "config.h" // CONFIG_*
#include "dev-q35.h" // PCI_VENDOR_ID_INTEL
#include "dev-piix.h" // I440FX_PAM0
#include "hw/pci.h" // pci_config_writeb
#include "hw/pci_ids.h" // PCI_VENDOR_ID_INTEL
#include "hw/pci_regs.h" // PCI_VENDOR_ID
#include "malloc.h" // rom_get_last
#include "output.h" // dprintf
#include "paravirt.h" // runningOnXen
#include "string.h" // memset
#include "util.h" // make_bios_writable
#include "x86.h" // wbinvd

// On the emulators, the bios at 0xf0000 is also at 0xffff0000
#define BIOS_SRC_OFFSET 0xfff00000

union pamdata_u {
    u8 data8[8];
    u32 data32[2];
};

// Enable shadowing and copy bios.
static void
__make_bios_writable_intel(u16 bdf, u32 pam0)
{
    // Read in current PAM settings from pci config space
    union pamdata_u pamdata;
    pamdata.data32[0] = pci_ioconfig_readl(bdf, ALIGN_DOWN(pam0, 4));
    pamdata.data32[1] = pci_ioconfig_readl(bdf, ALIGN_DOWN(pam0, 4) + 4);
    u8 *pam = &pamdata.data8[pam0 & 0x03];

    // Make ram from 0xc0000-0xf0000 writable
    int i;
    for (i=0; i<6; i++)
        pam[i + 1] = 0x33;

    // Make ram from 0xf0000-0x100000 writable
    int ram_present = pam[0] & 0x10;
    pam[0] = 0x30;

    // Write PAM settings back to pci config space
    pci_ioconfig_writel(bdf, ALIGN_DOWN(pam0, 4), pamdata.data32[0]);
    pci_ioconfig_writel(bdf, ALIGN_DOWN(pam0, 4) + 4, pamdata.data32[1]);

    if (!ram_present)
        // Copy bios.
        memcpy(VSYMBOL(code32flat_start)
               , VSYMBOL(code32flat_start) + BIOS_SRC_OFFSET
               , SYMBOL(code32flat_end) - SYMBOL(code32flat_start));
}

static void
make_bios_writable_intel(u16 bdf, u32 pam0)
{
    int reg = pci_ioconfig_readb(bdf, pam0);
    if (!(reg & 0x10)) {
        // QEMU doesn't fully implement the piix shadow capabilities -
        // if ram isn't backing the bios segment when shadowing is
        // disabled, the code itself won't be in memory.  So, run the
        // code from the high-memory flash location.
        u32 pos = (u32)__make_bios_writable_intel + BIOS_SRC_OFFSET;
        void (*func)(u16 bdf, u32 pam0) = (void*)pos;
        func(bdf, pam0);
        return;
    }
    // Ram already present - just enable writes
    __make_bios_writable_intel(bdf, pam0);
}

/* ★OS Adapter (§s3-carry) — the lock's bounds, kept from POST.  s3_resume locks again (make_bios_readonly), but
 * rom_get_last/rom_get_max read the POST-time allocator (RomEnd · RomBase → ZoneLow), which is gone by then: RomBase
 * points at memory the OS owns, so the resume lock read range_end 0 → rommax FFFFF800 and write-protected E8000-EFFFF,
 * where SeaVGABIOS keeps its int 10h extra stack — XP's video re-POST on wake then lost every push there (pushf/popf
 * → TF → #DB in V86 → STOP 0xE9 · HV_ONLY p4/xp-hd 12-07).  The F segment is shadow RAM, so these survive S3 as the
 * rest of this BIOS's run-time data does (on a reboot the BIOS image comes back with them 0). */
u32 LockRomLast VARFSEG, LockRomMax VARFSEG;

static void
make_bios_readonly_intel(u16 bdf, u32 pam0)
{
    // Flush any pending writes before locking memory.
    wbinvd();

    // Read in current PAM settings from pci config space
    union pamdata_u pamdata;
    pamdata.data32[0] = pci_config_readl(bdf, ALIGN_DOWN(pam0, 4));
    pamdata.data32[1] = pci_config_readl(bdf, ALIGN_DOWN(pam0, 4) + 4);
    u8 *pam = &pamdata.data8[pam0 & 0x03];

    // Write protect roms from 0xc0000-0xf0000
    u32 romlast = BUILD_BIOS_ADDR, rommax = BUILD_BIOS_ADDR;
    if (LockRomMax) {                       /* S3 resume: lock as POST did */
        romlast = LockRomLast;
        rommax = LockRomMax;
    } else {
        if (CONFIG_WRITABLE_UPPERMEMORY)
            romlast = rom_get_last();
        if (CONFIG_MALLOC_UPPERMEMORY)
            rommax = rom_get_max();
        LockRomLast = romlast;              /* F segment still writable here — the PAM write below locks it */
        LockRomMax = rommax;
    }
    int i;
    for (i=0; i<6; i++) {
        u32 mem = BUILD_ROM_START + i * 32*1024;
        if (romlast < mem + 16*1024 || rommax < mem + 32*1024) {
            if (romlast >= mem && rommax >= mem + 16*1024)
                pam[i + 1] = 0x31;
            break;
        }
        pam[i + 1] = 0x11;
    }

    // Write protect 0xf0000-0x100000
    pam[0] = 0x10;
    /* ★OS Adapter (§s3-carry) — what the lock decided (the S3 resume path locks again · s3_resume) */
    dprintf(1, "lock shadow: romlast %x rommax %x pam %02x %02x %02x %02x %02x %02x %02x\n", romlast, rommax
            , pam[0], pam[1], pam[2], pam[3], pam[4], pam[5], pam[6]);

    // Write PAM settings back to pci config space
    pci_config_writel(bdf, ALIGN_DOWN(pam0, 4), pamdata.data32[0]);
    pci_config_writel(bdf, ALIGN_DOWN(pam0, 4) + 4, pamdata.data32[1]);
}

static int ShadowBDF = -1;

/* ★OS Adapter — the 486 Class product board (docs/device/DESIGN-486-CLASS.md §4):
 * no PCI, the shadow RAM belongs to a SiS 85C471 behind index/data ports
 * 22h/23h.  Register 52h: bits 0-5 = shadow C0000..E8000 in 32 KB steps (F0000
 * and F8000 always), bit 7 = reads from DRAM, bit 6 = writes PROTECTED.  At
 * power-on 52h = 0, i.e. the F segment reads ROM and writes DRAM (86Box
 * sis_85c4xx).  Each access to 23h resets the index, so every one is preceded
 * by its own index write. */
static int ShadowSiS471;

static inline u8 sis471_read(u8 reg)        { outb(reg, 0x22); return inb(0x23); }
static inline void sis471_write(u8 reg, u8 v){ outb(reg, 0x22); outb(v, 0x23); }

static int
sis471_present(void)
{
    /* Nothing decodes 22h/23h on the PCI boards — the read floats to 0xFF;
     * the 471's reg 61h powers up 09h. */
    return sis471_read(0x61) == 0x09;
}

static void
__make_bios_writable_sis471(void)
{
    /* All of C0000-FFFFF shadowed, reads still from the bus, writes to DRAM;
     * fill the DRAM from the flash image at its high alias (the 256 KB image
     * maps C0000-FFFFF exactly), then read from DRAM.  The image, not the
     * window: below E0000 the window shows the floating ISA bus, and this
     * BIOS's own 32-bit code lives there too (code32flat — the Intel path
     * copies it from the same alias). */
    sis471_write(0x52, 0x3f);
    volatile u32 *p;
    for (p = (u32*)BUILD_ROM_START; p < (u32*)0x100000; p++)
        *p = *(volatile u32*)((u32)p + BIOS_SRC_OFFSET);
    sis471_write(0x52, 0xbf);
}

static void
make_bios_writable_sis471(void)
{
    /* At power-on the 471 shows E0000-FFFFF from the ROM, so code linked there
     * runs in place.  Code linked below E0000 is not visible yet — run it from
     * the flash alias then, as make_bios_writable_intel does. */
    if ((u32)__make_bios_writable_sis471 >= 0xe0000) {
        __make_bios_writable_sis471();
        return;
    }
    u32 pos = (u32)__make_bios_writable_sis471 + BIOS_SRC_OFFSET;
    void (*func)(void) = (void*)pos;
    func();
}

// Make the 0xc0000-0x100000 area read/writable.
void
make_bios_writable(void)
{
    if (!CONFIG_QEMU || runningOnXen())
        return;

    dprintf(3, "enabling shadow ram\n");

    // At this point, statically allocated variables can't be written,
    // so do this search manually.
    int bdf;
    pci_ioconfig_foreachbdf(bdf, 0) {
        u32 vendev = pci_ioconfig_readl(bdf, PCI_VENDOR_ID);
        u16 vendor = vendev & 0xffff, device = vendev >> 16;
        if (vendor == PCI_VENDOR_ID_INTEL
            && device == PCI_DEVICE_ID_INTEL_82441) {
            make_bios_writable_intel(bdf, I440FX_PAM0);
            code_mutable_preinit();
            ShadowBDF = bdf;
            return;
        }
        /* [OS-Adapter] the 82845 MCH keeps PAM0-6 at 90-96h, as Q35 does */
        if (vendor == PCI_VENDOR_ID_INTEL
            && (device == PCI_DEVICE_ID_INTEL_Q35_MCH || device == PCI_DEVICE_ID_INTEL_82845_MCH)) {
            make_bios_writable_intel(bdf, Q35_HOST_BRIDGE_PAM0);
            code_mutable_preinit();
            ShadowBDF = bdf;
            return;
        }
    }
    if (sis471_present()) {
        /* The 471 decodes System Control Port A (92h) only once reg 72h bit 0 is
         * set (86Box port_92_add) — and this BIOS opens A20 through 92h alone
         * (x86.h set_a20), so turn the port on before anything relocates above
         * 1 MB. */
        sis471_write(0x72, sis471_read(0x72) | 0x01);
        /* POST's own 16->32 transition (romlayout.S transition32) already tried
         * 92h before it existed; open the gate now. */
        outb(inb(PORT_A20) | A20_ENABLE_BIT, PORT_A20);
        make_bios_writable_sis471();
        code_mutable_preinit();
        ShadowSiS471 = 1;
        return;
    }
    dprintf(1, "Unable to unlock ram - bridge not found\n");
}

// Make the BIOS code segment area (0xf0000) read-only.
void
make_bios_readonly(void)
{
    if (!CONFIG_QEMU || runningOnXen())
        return;
    dprintf(3, "locking shadow ram\n");

    if (ShadowSiS471) {
        /* Lock as a period 471 BIOS does: ONE write-protect bit (52h bit 6) for
         * every shadowed region, so shadow only what holds ROM — the option ROMs
         * [C0000, rom_get_last) and this BIOS [rom_get_max, 1 MB) — and write-
         * protect it; the 32 KB regions in between go back to the ISA bus, where
         * EMM386 finds its page frame and upper memory.  (EMM386 needs the ROMs
         * read-only: with them writable it gives up — "Unable to set page frame
         * base address" — measured on the PCI board too.)  This needs the ISA
         * build (.config-isa, no CONFIG_MALLOC_UPPERMEMORY): with upper-memory
         * malloc this BIOS keeps run-time data at E8800-EFFFF and cannot be
         * write-protected (it hangs). */
        u32 romlast = rom_get_last(), rommax = rom_get_max();
        u8 v = 0xc0;                              /* reads DRAM, writes PROTECTED */
        int i;
        /* Nothing of this BIOS lives in [romlast, rommax) (ISA build), so make
         * it read like the empty bus: 0xFF.  Below E0000 the unshadowed regions
         * ARE the bus; from E0000 up an unshadowed region would show this
         * 128 KB image (its zero-filled low part), which EMM386 takes for a ROM
         * and keeps out of upper memory (32 KB lost — MS-DOS 6.22, 2026-11-20).
         * So those regions are shadowed too, over DRAM filled with 0xFF. */
        if (!CONFIG_MALLOC_UPPERMEMORY && rommax > romlast)
            memset((void*)romlast, 0xff, rommax - romlast);
        for (i = 0; i < 6; i++) {                 /* C0000 .. E8000 */
            u32 mem = BUILD_ROM_START + i * 32*1024;
            if (mem < romlast || mem + 32*1024 > rommax || mem >= 0xe0000)
                v |= 1 << i;
        }
        if (CONFIG_MALLOC_UPPERMEMORY)
            v &= ~0x40;   /* the PCI build's layout cannot take it — see above */
        wbinvd();
        sis471_write(0x52, v);
        dprintf(1, "SiS 471: shadow %02x (roms to %x, bios from %x)\n", v, romlast, rommax);
        return;
    }
    if (ShadowBDF < 0) {
        dprintf(1, "Unable to lock ram - bridge not found\n");
        return;
    }

    u16 device = pci_config_readw(ShadowBDF, PCI_DEVICE_ID);
    if (device == PCI_DEVICE_ID_INTEL_82441)
        make_bios_readonly_intel(ShadowBDF, I440FX_PAM0);
    else
        make_bios_readonly_intel(ShadowBDF, Q35_HOST_BRIDGE_PAM0);
}

void
qemu_reboot(void)
{
    if (!CONFIG_QEMU || runningOnXen())
        return;
    // QEMU doesn't map 0xc0000-0xfffff back to the original rom on a
    // reset, so do that manually before invoking a hard reset.
    void *flash = (void*)BIOS_SRC_OFFSET;
    u32 hrp = (u32)&HaveRunPost;
    if (readl(flash + hrp)) {
        // There isn't a pristine copy of the BIOS at 0xffff0000 to copy
        if (HaveRunPost == 3) {
            // In a reboot loop.  Try to shutdown the machine instead.
            dprintf(1, "Unable to hard-reboot machine - attempting shutdown.\n");
            apm_shutdown();
        }
        make_bios_writable();
        HaveRunPost = 3;
    } else {
        // Copy the BIOS making sure to only reset HaveRunPost at end
        make_bios_writable();
        u32 cstart = SYMBOL(code32flat_start), cend = SYMBOL(code32flat_end);
        memcpy((void*)cstart, flash + cstart, hrp - cstart);
        memcpy((void*)hrp + 4, flash + hrp + 4, cend - (hrp + 4));
        barrier();
        HaveRunPost = 0;
        barrier();
    }

    // Request a QEMU system reset.  Do the reset in this function as
    // the BIOS code was overwritten above and not all BIOS
    // functionality may be available.

    // Attempt PCI style reset
    outb(0x02, PORT_PCI_REBOOT);
    outb(0x06, PORT_PCI_REBOOT);

    // Next try triple faulting the CPU to force a reset
    asm volatile("int3");
}
