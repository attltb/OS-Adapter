// Initialize the VGA console and possibly show a boot splash image.
//
// Copyright (C) 2009-2010  coresystems GmbH
// Copyright (C) 2010  Kevin O'Connor <kevin@koconnor.net>
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "bregs.h" // struct bregs
#include "config.h" // CONFIG_*
#include "farptr.h" // FLATPTR_TO_SEG
#include "hw/pci.h" // pci_config_readb, pci_bdf_to_*
#include "hw/pci_regs.h" // PCI_INTERRUPT_LINE
#include "hw/pcidevice.h" // foreachpci, struct pci_device
#include "malloc.h" // free
#include "output.h" // dprintf
#include "romfile.h" // romfile_loadfile
#include "stacks.h" // call16_int
#include "std/vbe.h" // struct vbe_info
#include "string.h" // memset
#include "util.h" // enable_bootsplash


/****************************************************************
 * Helper functions
 ****************************************************************/

// Call int10 vga handler.
static void
call16_int10(struct bregs *br)
{
    br->flags = F_IF;
    start_preempt();
    call16_int(0x10, br);
    finish_preempt();
}


/****************************************************************
 * VGA text / graphics console
 ****************************************************************/

/* OS Adapter R4 — System Configurations PCI listing.
 *
 * The page above it (box, headings, column header) is rendered by the
 * hypervisor and blitted by os_adapter_display_sysconfig_page(); the device
 * rows are filled in here, because the IRQ column needs PCI_INTERRUPT_LINE
 * and that is only valid after pci_bios_init_devices() has walked the device
 * tree — long after the hypervisor rendered the page.
 *
 * Shape = Award 4.51PG (p65up5, NDKN0218.AWD — its strings and screen, 11-20):
 * rows from 19, bridges (class 06) not listed, its class names, IRQ right-
 * aligned to col 77 with "14/15" for a legacy-mode IDE controller.  Cells are
 * written directly to 0xB8000 (we run in flat32) at attr 0x07.  Columns: keep
 * in sync with src/ui/sysconfig_screen.c (heading row 17). */
#define PCILIST_VRAM        ((volatile u8 *)0xB8000)
#define PCILIST_FIRST_ROW   19
#define PCILIST_MAX_ROWS    6
#define PCILIST_ATTR        0x07
#define SYSCFG_BOX_BOTTOM   13      /* sysconfig_screen.c ROW_BOX_BOT */

/* §sysconfig-600pg — the page's trailer (sysconfig_screen.c): which Award listing.
 * No trailer = the 4.51PG listing at row 19. */
#define SYSCFG_FMT_451PG    0
#define SYSCFG_FMT_600PG    1
static u8 sc_fmt = SYSCFG_FMT_451PG, sc_first_row = PCILIST_FIRST_ROW, sc_acpi_irq;

/* Award 6.00PG's class names (GA-8IRX F9 _EN_CODE.BIN, in its order). */
static const char *os_adapter_pci_class_label_600(u8 cls, u8 subcls, u8 progif)
{
    static const char * const names[] = {
        "Unknown PCI Device", "Mass Storage Cntrlr", "Network Cntrlr", "Display Cntrlr",
        "Multimedia Device", "Memory Controller", "Bridge Device", "Simple COMM. Cntrlr",
        "Base Sys. Peripherals", "Input Device", "Docking Stations", "Processors",
        "Serial Bus Cntrlr", "Wireless Cntrlr", "Intelligent I/O Cntrlr", "Satellite Comm. Cntrlr",
        "En/Decryption Cntrlr", "Data acquistion Cntrlr",
    };
    if (cls == 0x01 && subcls == 0x00) return "SCSI Bus Cntrlr";
    if (cls == 0x01 && subcls == 0x01) return "IDE Cntrlr";
    if (cls == 0x01 && subcls == 0x04) return "RAID Cntrlr";
    if (cls == 0x0C && subcls == 0x00) return "IEEE 1394 Host Cntrlr";
    if (cls == 0x0C && subcls == 0x03) return progif >= 0x20 ? "USB 2.0 Host Cntrlr" : "USB 1.1 Host Cntrlr";
    if (cls == 0x0C && subcls == 0x05) return "SMBus Cntrlr";
    if (cls == 0x06 && subcls == 0x07) return "PCI/CardBus bridge";
    if (cls < sizeof(names) / sizeof(names[0])) return names[cls];
    return names[0];
}

static const char *os_adapter_pci_class_label(u8 cls, u8 subcls)
{
    static const char * const names[] = {
        "Unknown PCI device", "Mass storage controller", "Network controller",
        "Display controller", "Multimedia device", "Memory controller",
        "Bridge device", "Simple COMM. controller", "Base system peripherals",
        "Input device", "Docking stations", "Processors", "Serial bus controller",
    };
    if (cls == 0x01 && subcls == 0x01) return "IDE Controller";
    if (cls < sizeof(names) / sizeof(names[0])) return names[cls];
    return names[0];
}

static void os_adapter_place_dec(char *buf, int col, u32 val)
{
    char tmp[8]; int t = 0;
    if (val == 0) tmp[t++] = '0';
    while (val && t < (int)sizeof(tmp)) { tmp[t++] = '0' + (val % 10); val /= 10; }
    while (t > 0 && col < 80) buf[col++] = tmp[--t];
}

static void os_adapter_place_hex4(char *buf, int col, u16 val)
{
    for (int i = 3; i >= 0 && col < 80; i--, col++) {
        u8 nib = (val >> (i * 4)) & 0xF;
        buf[col] = (char)(nib < 10 ? '0' + nib : 'A' + (nib - 10));
    }
}

static void os_adapter_place_str(char *buf, int col, const char *s, int max)
{
    while (*s && max > 0 && col < 80) { buf[col++] = *s++; max--; }
}

/* Copy the hypervisor-rendered page to the text buffer.  Absent file = nothing
 * to show (a plain SeaBIOS boot, or a snapshot load that already set up the
 * screen), which is not an error — leave whatever is there alone. */
static int os_adapter_display_sysconfig_page(void)
{
    int size = 0;
    u8 *page = romfile_loadfile("opt/osa/sysconfig", &size);
    if (!page)
        return 0;

    volatile u8 *vram = PCILIST_VRAM;
    for (int i = 0; i < size && i < 80 * 25 * 2; i++)
        vram[i] = page[i];
    if (size >= 80 * 25 * 2 + 4 && page[80 * 25 * 2] == 0xA6) {       /* the trailer */
        sc_fmt       = page[80 * 25 * 2 + 1];
        sc_first_row = page[80 * 25 * 2 + 2];
        sc_acpi_irq  = page[80 * 25 * 2 + 3];
        if (sc_first_row < 14 || sc_first_row > 24) sc_first_row = PCILIST_FIRST_ROW;
    }

    free(page);
    return 1;
}

/* Right-align `s` so its last character lands on `endcol`. */
static void os_adapter_place_right(char *buf, int endcol, const char *s)
{
    int n = 0;
    while (s[n]) n++;
    os_adapter_place_str(buf, endcol - n + 1, s, n);
}

/* 6.00PG: a row past the bottom scrolls the page up a line (INT 10h AH=06), the way
 * the real BIOS's teletype does.  Returns the screen row to write. */
static int os_adapter_row_600(int row_idx)
{
    while (sc_first_row + row_idx > 24 && sc_first_row > 0) {
        struct bregs br;
        memset(&br, 0, sizeof(br));
        br.ax = 0x0601;                 /* scroll up one line */
        br.bh = PCILIST_ATTR;
        br.cx = 0x0000;
        br.dx = 0x184F;                 /* (24, 79) */
        call16_int10(&br);
        sc_first_row--;
    }
    return sc_first_row + row_idx;
}

/* Lists the devices; returns the number of rows written.  *any = whether the
 * machine has a PCI bus at all (FALSE on an ISA board). */
static int os_adapter_display_pci_listing(int *any)
{
    volatile u8 *vram = PCILIST_VRAM;
    struct pci_device *pci;
    int row_idx = 0;
    *any = 0;

    foreachpci(pci) {
        if (pci->vendor == 0xFFFF) continue;        /* disabled slot */
        *any = 1;
        if (sc_fmt != SYSCFG_FMT_600PG && row_idx >= PCILIST_MAX_ROWS) continue;

        u8 bus    = pci_bdf_to_bus(pci->bdf);
        u8 dev    = pci_bdf_to_dev(pci->bdf);
        u8 fn     = pci_bdf_to_fn(pci->bdf);
        u8 cls    = (pci->class >> 8) & 0xFF;
        u8 subcls = pci->class & 0xFF;
        if (cls == 0x06 && !(sc_fmt == SYSCFG_FMT_600PG && subcls == 0x07))
            continue;                               /* Award lists no bridges (6.00PG: but CardBus) */
        u8 irq    = pci_config_readb(pci->bdf, PCI_INTERRUPT_LINE);

        char buf[80];
        for (int i = 0; i < 80; i++) buf[i] = ' ';

        if (sc_fmt == SYSCFG_FMT_600PG) {
            /* GA-8IRX header "Bus  Dev  Fun  Vendor Device  SVID  SSID Class  Device Class  IRQ":
             * numbers right-aligned to their heading's end · hex from its start (★estimate —
             * the 86Box 6.00PG boards have the older header; same rule read off theirs) */
            char d[4];
            int k;
            k = 0; if (bus >= 100) d[k++] = '0' + bus / 100; if (bus >= 10) d[k++] = '0' + bus / 10 % 10; d[k++] = '0' + bus % 10; d[k] = 0;
            os_adapter_place_right(buf, 2, d);
            k = 0; if (dev >= 10) d[k++] = '0' + dev / 10; d[k++] = '0' + dev % 10; d[k] = 0;
            os_adapter_place_right(buf, 7, d);
            d[0] = '0' + fn; d[1] = 0;
            os_adapter_place_right(buf, 12, d);
            os_adapter_place_hex4(buf, 15, pci->vendor);
            os_adapter_place_hex4(buf, 22, pci->device);
            os_adapter_place_hex4(buf, 30, pci_config_readw(pci->bdf, PCI_SUBSYSTEM_VENDOR_ID));
            os_adapter_place_hex4(buf, 36, pci_config_readw(pci->bdf, PCI_SUBSYSTEM_ID));
            os_adapter_place_hex4(buf, 41, pci->class);
            os_adapter_place_str (buf, 48, os_adapter_pci_class_label_600(cls, subcls,
                                       pci_config_readb(pci->bdf, PCI_CLASS_PROG)), 26);
            /* 86Box 6.00PG: a legacy IDE controller shows 14 */
            if (cls == 0x01 && subcls == 0x01 && (irq == 0 || irq == 0xFF)) irq = 14;
        } else {
            os_adapter_place_dec (buf,  3, bus);
            os_adapter_place_dec (buf, 12, dev);
            os_adapter_place_dec (buf, 22, fn);
            os_adapter_place_hex4(buf, 31, pci->vendor);
            os_adapter_place_hex4(buf, 43, pci->device);
            os_adapter_place_str (buf, 52, os_adapter_pci_class_label(cls, subcls), 23);
        }

        /* IRQ: a legacy-mode IDE controller has no interrupt line of its own
         * (INT_PIN 0) but answers on the ISA pair — Award prints "14/15" (a
         * native-PCI driver that programs INT_LINE gets its number instead).
         * Anything else unassigned is "NA". */
        if (cls == 0x01 && subcls == 0x01 && (irq == 0 || irq == 0xFF)) {
            os_adapter_place_right(buf, 77, "14/15");
        } else if (irq == 0 || irq == 0xFF) {
            os_adapter_place_right(buf, 77, "NA");
        } else {
            char num[4] = { 0 };
            if (irq >= 10) { num[0] = '0' + irq / 10; num[1] = '0' + irq % 10; }
            else           { num[0] = '0' + irq; }
            os_adapter_place_right(buf, 77, num);
        }

        u32 base = (sc_fmt == SYSCFG_FMT_600PG ? os_adapter_row_600(row_idx)
                                               : PCILIST_FIRST_ROW + row_idx) * 80 * 2;
        for (int c = 0; c < 80; c++) {
            vram[base + c * 2 + 0] = buf[c];
            vram[base + c * 2 + 1] = PCILIST_ATTR;
        }
        row_idx++;
    }
    /* 6.00PG closes the list with the ACPI controller (no bus address · the SCI) */
    if (*any && sc_fmt == SYSCFG_FMT_600PG && sc_acpi_irq) {
        char buf[80];
        for (int i = 0; i < 80; i++) buf[i] = ' ';
        os_adapter_place_str(buf, 48, "ACPI Controller", 26);
        char num[4] = { 0 };
        if (sc_acpi_irq >= 10) { num[0] = '0' + sc_acpi_irq / 10; num[1] = '0' + sc_acpi_irq % 10; }
        else                   { num[0] = '0' + sc_acpi_irq; }
        os_adapter_place_right(buf, 77, num);
        u32 base = os_adapter_row_600(row_idx) * 80 * 2;
        for (int c = 0; c < 80; c++) { vram[base + c * 2] = buf[c]; vram[base + c * 2 + 1] = PCILIST_ATTR; }
        row_idx++;
    }
    return row_idx;
}

void
enable_vga_console(void)
{
    dprintf(1, "Turning on vga text mode console\n");
    struct bregs br;

    /* Enable VGA text mode — WITH the clear (AL=0x03).
     *
     * This used to be 0x83 (bit7 = skip the 32 KB text-plane clear) for one
     * reason only: the hypervisor pre-painted System Configurations into
     * B8000 before vCPU launch and the clear would have wiped it.  The page
     * is drawn from here now (os_adapter_display_sysconfig_page below), so
     * there is nothing to preserve — and skipping the clear actively hurts:
     * whatever the text plane happened to hold stays on screen until our
     * blit runs, which is the flicker of noise seen at guest hand-over. */
    memset(&br, 0, sizeof(br));
    br.ax = 0x0003;
    call16_int10(&br);

    /* Mode set unconditionally resets BDA cursor_pos[*] to (0,0) even
     * with NOCLEAR.  Move it to (0, 24) so subsequent teletype prints
     * (SeaBIOS "Booting from..." + guest OS bootloader) land at the
     * bottom of the pre-painted screen and scroll the table up the way
     * a real Award BIOS does, instead of overwriting the title from
     * the top.  AH=0x02 set_cursor_pos: BH=page, DH=row, DL=col. */
    memset(&br, 0, sizeof(br));
    br.ah = 0x02;
    br.dh = 24;
    br.dl = 0;
    call16_int10(&br);

    /* SeaBIOS preamble (version banner + UUID) stays suppressed: the
     * System Configurations page owns the top of the text buffer, and an
     * Award-style POST does not print one.  Debug serial path
     * (dprintf/sercon) is unaffected. */

    /* OS Adapter R4: put the System Configurations page on screen, then fill
     * in its PCI device listing.
     *
     * The page itself is rendered by the hypervisor (it knows the CPU strings,
     * the disk topology and the Setup display knobs) and handed over as the
     * fw_cfg file "opt/osa/sysconfig" — 80x25 char/attr pairs.  It used to be
     * painted straight into guest VRAM before vCPU launch, which tied the host
     * to the VRAM layout: when text moved into the plane-interleaved store the
     * host kept writing the old flat layout and the table silently disappeared.
     * Writing it from here instead means one writer, on the guest side, through
     * the ordinary path — the same one the PCI listing below already uses.
     *
     * The listing has to stay separate and stay AFTER: it needs
     * PCI_INTERRUPT_LINE, which pci_bios_init_devices() only filled in during
     * platform_hardware_setup(), long after the host rendered the page. */
    int page = os_adapter_display_sysconfig_page();
    int any = 0;
    int listed = os_adapter_display_pci_listing(&any);
    if (!page)
        return;

    /* Where the boot text goes, as Award 4.51 does it:
     *   ISA board (486 Class): no listing — right below the box (row 14).
     *   PCI board: one blank line after the last device.  The listing can run
     *   to row 24, so step there with line feeds — they scroll the table up
     *   when it fills the screen, the way the period BIOS's next lines do. */
    memset(&br, 0, sizeof(br));
    br.ah = 0x02;
    br.dh = any ? sc_first_row - 1 + listed : SYSCFG_BOX_BOTTOM + 1;
    br.dl = 0;
    call16_int10(&br);
    if (any) {
        for (int i = 0; i < 2; i++) {
            memset(&br, 0, sizeof(br));
            br.ax = 0x0e0a;                         /* teletype LF */
            call16_int10(&br);
        }
    }
}

static int
find_videomode(struct vbe_info *vesa_info, struct vbe_mode_info *mode_info
               , int width, int height, int bpp_req)
{
    dprintf(3, "Finding vesa mode with dimensions %d/%d\n", width, height);
    u16 *videomodes = SEGOFF_TO_FLATPTR(vesa_info->video_mode);
    for (;; videomodes++) {
        u16 videomode = *videomodes;
        if (videomode == 0xffff) {
            dprintf(1, "Unable to find vesa video mode dimensions %d/%d\n"
                    , width, height);
            return -1;
        }
        struct bregs br;
        memset(&br, 0, sizeof(br));
        br.ax = 0x4f01;
        br.cx = videomode;
        br.di = FLATPTR_TO_OFFSET(mode_info);
        br.es = FLATPTR_TO_SEG(mode_info);
        call16_int10(&br);
        if (br.ax != 0x4f) {
            dprintf(1, "get_mode failed.\n");
            continue;
        }
        if (mode_info->xres != width
            || mode_info->yres != height)
            continue;
        u8 depth = mode_info->bits_per_pixel;
        if (bpp_req == 0) {
            if ((depth != 16 && depth != 24 && depth != 32)
                || mode_info->green_size == 5)
                continue;
        } else {
            if (depth != bpp_req)
                continue;
        }
        return videomode;
    }
}

static int BootsplashActive;

void
enable_bootsplash(void)
{
    if (!CONFIG_BOOTSPLASH)
        return;
    /* splash picture can be bmp or jpeg file */
    dprintf(3, "Checking for bootsplash\n");
    u8 type = 0; /* 0 means jpg, 1 means bmp, default is 0=jpg */
    int filesize;
    u8 *filedata = romfile_loadfile("bootsplash.jpg", &filesize);
    if (!filedata) {
        filedata = romfile_loadfile("bootsplash.bmp", &filesize);
        if (!filedata)
            return;
        type = 1;
    }
    dprintf(3, "start showing bootsplash\n");

    u8 *picture = NULL; /* data buff used to be flushed to the video buf */
    struct jpeg_decdata *jpeg = NULL;
    struct bmp_decdata *bmp = NULL;
    struct vbe_info *vesa_info = malloc_tmplow(sizeof(*vesa_info));
    struct vbe_mode_info *mode_info = malloc_tmplow(sizeof(*mode_info));
    if (!vesa_info || !mode_info) {
        warn_noalloc();
        goto done;
    }

    /* Check whether we have a VESA 2.0 compliant BIOS */
    memset(vesa_info, 0, sizeof(struct vbe_info));
    vesa_info->signature = VBE2_SIGNATURE;
    struct bregs br;
    memset(&br, 0, sizeof(br));
    br.ax = 0x4f00;
    br.di = FLATPTR_TO_OFFSET(vesa_info);
    br.es = FLATPTR_TO_SEG(vesa_info);
    call16_int10(&br);
    if (vesa_info->signature != VESA_SIGNATURE) {
        dprintf(1,"No VBE2 found.\n");
        goto done;
    }

    /* Print some debugging information about our card. */
    char *vendor = SEGOFF_TO_FLATPTR(vesa_info->oem_vendor_string);
    char *product = SEGOFF_TO_FLATPTR(vesa_info->oem_product_string);
    dprintf(3, "VESA %d.%d\nVENDOR: %s\nPRODUCT: %s\n",
            vesa_info->version>>8, vesa_info->version&0xff,
            vendor, product);

    int ret, width, height;
    int bpp_require = 0;
    if (type == 0) {
        jpeg = jpeg_alloc();
        if (!jpeg) {
            warn_noalloc();
            goto done;
        }
        /* Parse jpeg and get image size. */
        dprintf(5, "Decoding bootsplash.jpg\n");
        ret = jpeg_decode(jpeg, filedata);
        if (ret) {
            dprintf(1, "jpeg_decode failed with return code %d...\n", ret);
            goto done;
        }
        jpeg_get_size(jpeg, &width, &height);
    } else {
        bmp = bmp_alloc();
        if (!bmp) {
            warn_noalloc();
            goto done;
        }
        /* Parse bmp and get image size. */
        dprintf(5, "Decoding bootsplash.bmp\n");
        ret = bmp_decode(bmp, filedata, filesize);
        if (ret) {
            dprintf(1, "bmp_decode failed with return code %d...\n", ret);
            goto done;
        }
        bmp_get_info(bmp, &width, &height, &bpp_require);
    }

    // jpeg would use 16 or 24 bpp video mode, BMP uses 16/24/32 bpp mode.

    // Try to find a graphics mode with the corresponding dimensions.
    int videomode = find_videomode(vesa_info, mode_info, width, height,
                                       bpp_require);
    if (videomode < 0) {
        dprintf(1, "failed to find a videomode with %dx%d %dbpp (0=any).\n",
                    width, height, bpp_require);
        goto done;
    }
    void *framebuffer = (void *)mode_info->phys_base;
    int depth = mode_info->bits_per_pixel;
    dprintf(3, "mode: %04x\n", videomode);
    dprintf(3, "framebuffer: %p\n", framebuffer);
    dprintf(3, "bytes per scanline: %d\n", mode_info->bytes_per_scanline);
    dprintf(3, "bits per pixel: %d\n", depth);

    // Allocate space for image and decompress it.
    int imagesize = height * mode_info->bytes_per_scanline;
    picture = malloc_tmphigh(imagesize);
    if (!picture) {
        warn_noalloc();
        goto done;
    }

    if (type == 0) {
        dprintf(5, "Decompressing bootsplash.jpg\n");
        ret = jpeg_show(jpeg, picture, width, height, depth,
                            mode_info->bytes_per_scanline);
        if (ret) {
            dprintf(1, "jpeg_show failed with return code %d...\n", ret);
            goto done;
        }
    } else {
        dprintf(5, "Decompressing bootsplash.bmp\n");
        ret = bmp_show(bmp, picture, width, height, depth,
                           mode_info->bytes_per_scanline);
        if (ret) {
            dprintf(1, "bmp_show failed with return code %d...\n", ret);
            goto done;
        }
    }

    /* Switch to graphics mode */
    dprintf(5, "Switching to graphics mode\n");
    memset(&br, 0, sizeof(br));
    br.ax = 0x4f02;
    br.bx = videomode | VBE_MODE_LINEAR_FRAME_BUFFER;
    call16_int10(&br);
    if (br.ax != 0x4f) {
        dprintf(1, "set_mode failed.\n");
        goto done;
    }

    /* Show the picture */
    dprintf(5, "Showing bootsplash picture\n");
    iomemcpy(framebuffer, picture, imagesize);
    dprintf(5, "Bootsplash copy complete\n");
    BootsplashActive = 1;

done:
    free(filedata);
    free(picture);
    free(vesa_info);
    free(mode_info);
    free(jpeg);
    free(bmp);
    return;
}

void
disable_bootsplash(void)
{
    if (!CONFIG_BOOTSPLASH || !BootsplashActive)
        return;
    BootsplashActive = 0;
    enable_vga_console();
}
