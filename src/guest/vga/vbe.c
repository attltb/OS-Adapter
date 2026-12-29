/*
 * vbe.c — Bochs VBE (DISPI) interface emulation.
 *
 * Implements the Bochs Display Interface (ports 0x01CE/0x01CF)
 * that provides VESA BIOS Extensions (VBE) functionality:
 *   - High resolution modes (up to 2560x1600)
 *   - Multiple color depths (4/8/15/16/24/32 bpp)
 *   - Linear Frame Buffer (LFB) at 0xE0000000
 *   - Bank switching for legacy VGA window access
 *   - Virtual resolution and panning
 *   - 8-bit DAC mode
 *
 * Translated from Bochs vga.cc VBE read/write handlers.
 */

#include "guest/vga/ddc.h"
#include "guest/pic/pic.h"       /* pic_debug_tick — shared trace timeline */
#include "guest/mmio.h"   /* mmio_register / mmio_is_mmio — S3 MMIO windows */
#include "guest/vga/banshee.h"
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_device.h"
#include "guest/vga/s3_accel.h"  /* §mmio-owner — the Trio64's register file */
#include "guest/vga/s3_virge_snap.h"  /* the ViRGE's two MMIO units, exchanged */
#include "guest/vga/s3d_3d.h"         /* §s3d-3d — the 3D line / triangle units */
#include "guest/ioport.h"
#include "guest/command.h"
#include "guest/pci/pci_emu.h"
#include "guest/pci/pci_irq.h"   /* §virge-irq — INTA# */
#include "tools/timer.h"          /* §virge-irq — vertical retrace tick */
#include "tools/tsc.h"            /* §vsync-lazy — tsc_per_us */
#include "tools/gtime.h"          /* §vsync-lazy — guest_now */
#include "tools/serial.h"
#include "guest/vga/vga_raster.h"   /* §str-sa-latch — vga_raster_note_edge */
#include "tools/snapshot.h"             /* §deferred-snap — snapshot_request_debug */
#include "guest/debug/trap.h"           /* §1.1 — LFB 리맵 시 TRAP=lfb 행동 */
#include "guest/debug/jitrr.h"           /* §untrap-replay — g_jrr_mode */
#include "tools/debug/debug_printf.h"   /* DBG_CLS_GEOM — bank-switch trace gate */
#include "vm.h"
#include "kvm.h"   /* §cl-blt-order — kvm_backend_coalesce_zone */
#include <stdlib.h>   /* §blt-fast — getenv / malloc for the knobs and the checker */

/* ================================================================== */
/* BPP constants                                                       */
/* ================================================================== */

#define VBE_DISPI_BPP_4     4
#define VBE_DISPI_BPP_8     8
#define VBE_DISPI_BPP_15    15
#define VBE_DISPI_BPP_16    16
#define VBE_DISPI_BPP_24    24
#define VBE_DISPI_BPP_32    32

/* ================================================================== */
/* LFB mapping — dedicated relocatable VRAM slot                       */
/* ================================================================== */
/* The 8MB VBE linear framebuffer is mapped as ONE relocatable region
 * slot at the SeaBIOS-assigned PCI BAR0 (vm_map_region), NOT as a sparse
 * per-page EPT map — 8MB=2048 pages would overflow the KVM backend's
 * fixed 128-entry high-map (docs/device/DESIGN-VBE-LFB.md, D1/D2, and
 * [[project_vbe_lfb_never_worked]]).  vbe_lfb_reeval() is the single
 * gate: it is driven from the DISPI ENABLE handler (LFB-enable toggle)
 * and from the VGA PCI write_cb (BAR0 / COMMAND.MEMORY changes), and
 * (re)maps or unmaps according to  LFB-enabled ∧ COMMAND.MEMORY ∧
 * BAR0-valid.  Byte-wise BAR-write transients are debounced by rejecting
 * bases outside the SeaBIOS 32-bit PCI window — only a settled, 8MB-
 * aligned, in-window base commits a slot. */

#define VBE_PCI_WINDOW_BASE  0xE0000000ULL   /* SeaBIOS BUILD_PCIMEM_START */
#define VBE_PCI_WINDOW_END   0xFEC00000ULL   /* SeaBIOS BUILD_PCIMEM_END (IOAPIC) */

static BOOLEAN lfb_slot_on;      /* a region slot is currently mapped        */
static UINT64  lfb_slot_base;    /* GPA of the current slot (when on)        */
static UINT32  lfb_slot_off;     /* VRAM offset the slot starts at (§law64)  */
static UINT32  lfb_slot_len;     /* bytes mapped                              */

/* The KVM dedicated slot only serves the hardware-VM path.  The software
 * executor (DEBUG_EXEC_JIT) resolves guest-physical accesses ABOVE guest RAM
 * through the JIT's coalescing range table (guest_himap, command.h
 * mem_read/write) instead of EPT, so it needs the LFB mapped there too —
 * otherwise Duke3D's framebuffer writes at 0xfe000000 hit an unmapped high
 * page and get dropped (black screen).  The per-page notes coalesce into ONE
 * guest_himap entry (contiguous backing), so this does NOT re-introduce the
 * fixed 128-slot KVM high-map overflow that motivated the dedicated slot —
 * that limit is g_himap in kvm.c, a different table. */
void cirrus_blt_apertures_map(UINT64 base);   /* §blt-apertures, defined below */
void cirrus_blt_apertures_unmap(void);

/* How many times the LFB window has been mapped this run — the coordinate
 * TRAP=lfb[:N] counts on (fired at each (re)map below). */
static UINT32 g_lfb_map_seq;


static void vbe_lfb_jit_set(UINT64 base, UINT32 off, UINT32 len, BOOLEAN mapped)
{
    UINT32 pages = len / GUEST_PAGE_SIZE;
    UINT64 hva   = (UINT64)(UINTN)vs.memory + off;
    if (mapped) {
        /* One range, re-backed in place: the §law64 page moves under a fixed
         * gpa, which a per-page note cannot express. */
        guest_himap_replace(base, len, hva, GUEST_PERM_R | GUEST_PERM_W);   /* RW, no exec */
        return;
    }
    for (UINT32 i = 0; i < pages; i++)
        guest_himap_note_perm(base + (UINT64)i * GUEST_PAGE_SIZE,
                              FALSE, FALSE, FALSE);          /* reads 0 / drop */
}

static BOOLEAN s3_linear_on(void);     /* §lfb-gate, below */
static void lfb_pace_sync(void);       /* §lfb-pace, below */
static UINT32  s3_linear_size(void);

/* §law64 — CR31 / CR6A moved: only a 64 KB ViRGE window shows a page, so only
 * then is there anything to remap (bank switching stays off this path). */
void vbe_lfb_law64_note(void)
{
    if (vs.s3.active && s3_linear_on() && s3_linear_size() == 0x10000u)
        vbe_lfb_reeval();
}

static UINT32 g_nbl_off;
static UINT8  s3_nbl(UINT8 b) { return (UINT8)((b << 4) | (b >> 4)); }
JIT_ABI static UINT32 s3_nbl_read(void *ctx, UINT32 rel, UINT32 size)
{
    (void)ctx; UINT32 v = 0;
    for (UINT32 i = 0; i < size; i++)
        v |= (UINT32)s3_nbl(vs.memory[(g_nbl_off + rel + i) & (vs.memsize - 1u)]) << (8u * i);
    return v;
}
JIT_ABI static void s3_nbl_write(void *ctx, UINT32 rel, UINT32 value, UINT32 size)
{
    (void)ctx;
    for (UINT32 i = 0; i < size; i++)
        vs.memory[(g_nbl_off + rel + i) & (vs.memsize - 1u)] = s3_nbl((UINT8)(value >> (8u * i)));
}

void cirrus_memsys_untrap_now(void);   /* §cl-lazy-untrap */
void vbe_lfb_reeval(void)
{
    cirrus_memsys_untrap_now();          /* §cl-lazy-untrap — 쉬는 가로채기가 슬롯을 쥔 채 슬롯이 움직이면 안 된다 */
    UINT64  base   = 0;
    BOOLEAN enable = FALSE;

    /* The linear framebuffer decodes at PCI BAR0 under two profiles:
     *   - DISPI/VBE: only while a DISPI LFB mode is enabled (lfb_enabled).
     *   - Cirrus GD5446: BAR0 is a permanent linear aperture over VRAM
     *     whenever the card's memory space is decoded — there is no
     *     per-mode LFB-enable bit (matches QEMU cirrus_linear).  So map it
     *     as soon as SeaBIOS assigns BAR0 + COMMAND.MEMORY at PCI init and
     *     keep it mapped.  The renderer reads VRAM directly either way;
     *     this only decides where guest LFB writes (Duke3D, VBETEST linear,
     *     the Win3.1 Cirrus driver) land — without it they hit an unmapped
     *     high page and drop, leaving a black screen (only DAC/palette
     *     effects, which are framebuffer-independent, show through). */
    /* ★Ask the VGA device for its own PCI handle.  This used to be
     * pci_find_device(0, 2, 0) — a copy of the card's slot number living one
     * file away from the code that assigns it.  When the card moved to the
     * board's real slot (dev 9) the lookup returned NULL, `want_lfb` could
     * never be honoured, and every LFB write dropped exactly as the comment
     * above predicted: black screen, only DAC/palette effects showing. */
    pci_device_t *d = vs.memory ? vga_device_pci() : NULL;
    /* S3: BAR0 decodes VRAM only while linear addressing is enabled
     * (§lfb-gate — CR58 b4, or MM850C b4 / 4AE8 b4; DB019-B 11202-11210,
     * DB014-B 10799-10805).  It used to be mapped whenever the S3 path was
     * active, because the open VBIOS advertises PhysBasePtr = BAR0 and Duke3D
     * writes there; both open VBIOSes now set CR58 b4 on a linear mode set,
     * which is what the hardware needs. */
    /* The basic card (and its §v2 variants) IS QEMU's std VGA: there BAR0 is VRAM whenever memory space is
     * decoded — ENABLE.LFB_ENABLED only picks how the A0000 window behaves (QEMU vga.c maps vram at BAR0 once).
     * Guests rely on it: GRUB's video_bochs sets ENABLE = 1 (no LFB bit) and draws at BAR0 — Debian on the
     * basic card stayed black at 800×600×24 with VRAM all zero (12-02).  bochs-display likewise (no ENABLE.LFB;
     * its VBIOS draws text with DISPI_ENABLED alone).  Bochs itself gates on lfb_enabled; the period cards
     * have their own rules below. */
    BOOLEAN want_lfb = (vs.vbe.enabled && vs.vbe.lfb_enabled)
                    || vga_card_is_std()
                    || vs.cirrus.active
                    || (vs.s3.active && s3_linear_on());
    BOOLEAN decoded  = FALSE;           /* BAR0 assigned + memory decode on */
    if (d && (want_lfb || vs.s3.active)) {
        UINT16 cmd = pci_cfg_read16(d->config, PCI_COMMAND);
        base = (UINT64)(pci_cfg_read32(d->config, vga_card_is_vmsvga() ? PCI_BAR1 : PCI_BAR0) & ~0xFU);   /* §x3 VMware: BAR1 */
        /* Valid decode: memory space enabled, base above guest RAM, VRAM-aligned,
         * and fully fitting below the platform MMIO (IOAPIC).  Rejects byte-write
         * transients and garbage intermediate bases.
         * ★Not «inside the SeaBIOS window (E0000000+)» any more: Windows 98
         * re-assigns a BAR the firmware left disabled from its own pool, right
         * above RAM — measured 2026-11-20 on the §dual-head second card, whose
         * BAR0 the Award POST left off: Win98 put it at 0x09000000 on a 128 MB
         * guest.  The old window check never mapped that, so the card's linear
         * framebuffer was dead.  Real PCI decodes wherever the BAR says. */
        BOOLEAN base_valid = base >= g_guest_ram_size && base >= 0x100000u
                          && base + vs.memsize <= VBE_PCI_WINDOW_END
                          && (base & (vs.memsize - 1)) == 0;
        decoded = (cmd & PCI_CMD_MEMORY) && base_valid;
        /* Trio64 46E8 b3 / 102H SLP gate the memory decoders as PCI04 b1 does
         * (DB014-B 9343-9406; t64res se46e8_lfb_off · pci04_b1_lfb_off) */
        /* §v2 bochs-display: no MISC / legacy display memory — its BAR0 follows PCI04 b1 alone */
        enable  = decoded && want_lfb && (vga_card_is_std() || vga_dispmem_on());   /* QEMU: MISC b1 gates A0000 only */
    }

    /* VL-Bus card (486 boards): no BAR — the window is wherever CR59/CR5A put it
     * (86Box s3_updatemapping: linear_base = CR5A << 16 | CR59 << 24), above RAM and
     * aligned to the window; the open VBIOS and the Phoenix ROM program them. */
    if (!d && vga_card_is_vlb() && vs.s3.active) {
        base = ((UINT64)vs.s3.crtc[0x59] << 24) | ((UINT64)(vs.s3.crtc[0x5a] & 0x80) << 16);
        BOOLEAN ok = base >= g_guest_ram_size && base + vs.memsize <= 0x100000000ull
                  && (base & (vs.memsize - 1)) == 0;
        enable = ok && want_lfb && vga_dispmem_on();
    }

    /* GD5428 on the VL-Bus (86Box gd543x_recalc_mapping, the `<= 5429 || !pci` arm): no
     * BAR — the linear window exists only while SR07 asks for it (bit 0 packed SVGA and an
     * address in SR07[7:4]; cirrus_linear_aperture), at SR07[7:4] MB with 16 KB banking
     * (1 MB long) or SR07[7:5] with 4 KB banking (2 MB long).  The part decodes 24 address
     * bits (base_ignore 0xff000000), so the window is inside the first 16 MB; it is mapped
     * only where it does not cover guest RAM. */
    UINT32 cl_vlb_len = 0;
    if (!d && vga_card_is_vlb() && vs.cirrus.active) {
        BOOLEAN g16 = (vs.cirrus.gr[0x0B] & 0x20) != 0;
        base = (UINT64)(vs.cirrus.sr[0x07] & (g16 ? 0xF0u : 0xE0u)) << 16;
        cl_vlb_len = g16 ? 0x100000u : 0x200000u;
        if (cl_vlb_len > vs.memsize) cl_vlb_len = vs.memsize;
        BOOLEAN ok = base && base >= g_guest_ram_size && base + cl_vlb_len <= 0x1000000ull;
        enable = ok && cirrus_linear_aperture() && vga_dispmem_on();
    }

    /* Banshee/Voodoo3: the linear window is memBaseAddr1 (BAR1), decoded whenever memory
     * space is on (86Box linear_mapping — no per-mode enable).  Below lfbMemoryConfig's tile
     * base it is a plain alias of VRAM (the slot); the rest of its 32 MB is trapped by
     * banshee.c (tiled remap · nothing above VRAM). */
    BOOLEAN bns_on = FALSE;
    UINT32  bns_len = 0;
    if (vga_card_is_banshee()) {
        bns_on = banshee_lfb(&base, &bns_len);
        enable = bns_on && bns_len > 0;
    }

    /* On real hardware CR59/CR5A ARE the BAR0 mirror — a PCI BAR write updates
     * them (86Box s3_virge_pci_write case 0x59) and linear_base is then derived
     * from them.  Keep that invariant so the new-MMIO window, which sits at
     * linear_base + 0x1000000, follows BAR0 instead of the power-on default.
     * ★On BAR0, not on the linear window (§lfb-gate): the new MMIO decodes
     * with linear addressing off, and the Windows drivers reach it first. */
    if (vs.s3.active && decoded) {
        vs.s3.crtc[0x59] = (UINT8)((base >> 24) & 0xFF);
        /* Trio64: only CR5A b7 is a BAR bit (8 MB decode); b6-0 are R/W
         * (DB014-B; t64rb CR5A). */
        vs.s3.crtc[0x5a] = vga_s3_is_trio64()
                         ? (UINT8)((vs.s3.crtc[0x5a] & 0x7F) | ((base >> 16) & 0x80))
                         : (UINT8)((base >> 16) & 0xFF);
        s3_update_mapping();
    }

    /* §law64 — the ViRGE window is CR58 b1-0 big (DB019-B CR58 · CR59-5A table).
     * Only the 64 KB size changes what the slot shows: one 64 KB page, chosen by
     * CR6A b5-0 when CR31 b0 enables banking (5871-5875, 11262-11264).  The
     * larger sizes cover all of VRAM; what decodes above VRAM is not specified. */
    UINT32 off = 0, len = vs.memsize;
    if (enable && vs.s3.active && s3_linear_size() == 0x10000u) {
        len = 0x10000u;
        if (vs.s3.crtc[0x31] & 0x01)
            off = ((UINT32)(vs.s3.crtc[0x6a] & 0x3F) << 16) & (vs.memsize - 1u);
    }

    /* Trio64 CR58 b1-0 = 01/10: a 1 MB / 2 MB window (DB014-B 10785-10788,
     * 10836-10846; t64res law1m/law2m) — above it nothing of VRAM answers. */
    if (enable && vga_s3_is_trio64() && s3_linear_size() > 0x10000u &&
        s3_linear_size() < vs.memsize)
        len = s3_linear_size();
    if (enable && cl_vlb_len) len = cl_vlb_len;
    if (enable && bns_on) len = bns_len;
    if (vga_card_is_banshee()) banshee_lfb_trap_update(base, bns_on);

    /* §nbl — Trio64 CR53 b6 «swap nibbles in each byte of a linear memory
     * address read or write» (DB014-B 10626-10629; t64res nbl_*).  No direct
     * slot can swap, so while it is set the window is trapped. */
    {
        static int    nh = -1;
        static UINT64 nb;
        static UINT32 nl;
        BOOLEAN nbl  = enable && vga_s3_is_trio64() && (vs.s3.crtc[0x53] & 0x40);
        if (nh >= 0 && (!nbl || base != nb || len != nl || off != g_nbl_off)) {
            mmio_unregister(nh); nh = -1;
        }
        if (nbl && nh < 0) {
            g_nbl_off = off;
            nh = mmio_register(base, len, 0, &vs, s3_nbl_read, s3_nbl_write);
            nb = base; nl = len;
        }
        if (nbl) enable = FALSE;                 /* the trap serves it, not a slot */
    }

    if (enable && lfb_slot_on && base == lfb_slot_base &&
        off == lfb_slot_off && len == lfb_slot_len) {
        if (vga_card_is_banshee()) { banshee_lfb_carve(TRUE, lfb_slot_base); lfb_pace_sync(); }   /* §lfb-cmdfifo */
        return;                                  /* already mapped there */
    }

    /* Disabling or relocating: retract the JIT view of the old base
     * (the KVM slot is deleted-by-number below, independent of gpa). */
    if (lfb_slot_on && (!enable || base != lfb_slot_base ||
                        off != lfb_slot_off || len != lfb_slot_len))
        vbe_lfb_jit_set(lfb_slot_base, lfb_slot_off, lfb_slot_len, FALSE);

    if (enable) {
        vm_map_region(vcpu, base, (UINT64)(UINTN)vs.memory + off, len, TRUE);
        vbe_lfb_jit_set(base, off, len, TRUE);
        lfb_slot_on = TRUE; lfb_slot_base = base; lfb_slot_off = off; lfb_slot_len = len;
        cirrus_blt_apertures_map(base);
        /* §clmmio-pciaddr lives INSIDE this slot's last page, so it must be
         * re-carved every time the slot is (re)installed at a new base. */
        cirrus_update_mmio();
        g_lfb_map_seq++;
        serial_printf("[VBE] LFB slot mapped @0x%x (%dMB VRAM) — map #%d\n",
                      base, (UINT64)(vs.memsize >> 20), (UINT64)g_lfb_map_seq);
        /* §1.1 — 매핑 감지+로그(위 `map #n`)는 항상, 행동은 TRAP=lfb[:N] 이 정한다.
         * n 이 중요하다: SeaBIOS 가 PCI init 에서 BAR0 를
         * 잡으니 map #1 은 POST — 잡을 값어치가 있는 건 디스플레이 드라이버가 일으키는
         * RELOCATION(로그의 `unmapped … apertures trapped … mapped` 3연) 이고, 위 `map #n`
         * 접미사로 정상 런에서 n 을 미리 읽어 TRAP=lfb:N/snap 처럼 무장한다.
         * (스냅샷을 원하면 snap 은 §deferred-snap 로 경계에서 저장된다.) */
        trap_hit(TRAP_LFB, g_lfb_map_seq, 0);
    } else if (lfb_slot_on) {
        cirrus_blt_apertures_unmap();
        /* Retract §clmmio-pciaddr BEFORE the slot goes: its page perm is set on
         * a mapping that is about to disappear, and the handle would otherwise
         * point at an address nothing decodes. */
        lfb_slot_on = FALSE;                 /* makes cirrus_update_mmio want=0 */
        cirrus_update_mmio();
        vm_map_region(vcpu, lfb_slot_base, 0, 0, FALSE);
        serial_print("[VBE] LFB slot unmapped\n");
    }
    if (vga_card_is_banshee()) banshee_lfb_carve(lfb_slot_on, lfb_slot_base);   /* §lfb-cmdfifo */
    lfb_pace_sync();                     /* §lfb-pace — 슬롯이 서거나 옮기거나 내려갔다 */
}

/* Remap the legacy 0xA0000-0xAFFFF window (16 × 4KB pages) to the
 * requested VBE bank's 64KB slice of VRAM.  Called from BANK / ENABLE
 * handlers so guest packed-mode writes through the bank window land at
 * the correct VRAM offset.  Without this remap the window stays pinned
 * at the boot-time vga_device.c mapping (vs.memory[0..127KB]) and BANK
 * register changes are no-ops as far as guest memory access is
 * concerned.  Page perms RWX (same as legacy mapping) so the access
 * path stays EPT-direct — no trap, full speed. */
static void vbe_remap_window_to_offset(UINT64 base_off)
{
    if (!vs.memory) return;
    for (UINT32 i = 0; i < 16; i++) {
        UINT64 gpa = 0xA0000 + i * GUEST_PAGE_SIZE;
        UINT64 hpa = (UINT64)(UINTN)vs.memory + base_off
                   + i * GUEST_PAGE_SIZE;
        vm_remap_page(vcpu, gpa, hpa, TRUE, TRUE, TRUE);
    }
}
static void vbe_remap_window_to_bank(UINT32 bank) { vbe_remap_window_to_offset((UINT64)bank << 16); }

/* Voodoo3 vgaInit1 — the 0xA0000 window's write bank (b9-0) and read bank (b19-10), in
 * 32 KB units (86Box banshee_ext_outl: write_bank = (v & 0x3ff) << 15).  In chain-4 the
 * window is a flat VRAM alias at the bank, served EPT-direct like the DISPI / S3 banks.
 * ★Not modelled: different read and write banks (the window maps the write bank) and
 * the bank in planar modes — both logged. */
void banshee_bank_update(void)
{
    if (!vs.memory || !vga_card_is_banshee()) return;
    UINT32 wb = banshee_write_bank(), rb = banshee_read_bank();
    static int said;
    if (wb != rb && said < 4) { said++;
        serial_printf("[banshee] split banks (write %x · read %x) — window maps the write bank\n",
                      (UINT64)wb, (UINT64)rb); }
    if (vs.sequencer.chain_four && (UINT64)wb + 0x10000u <= vs.memsize)
        vbe_remap_window_to_offset(wb);
    else if (wb && said < 8) { said++;
        serial_printf("[banshee] bank %x outside chain-4 — not applied\n", (UINT64)wb); }
    vga_mem_ept_update();   /* the remap hands the pages back RWX — re-arm a trap (s3_update_bank) */
}

/*
 * §one-bank — the bank index the 0xA0000 window is displaced by, for BOTH the
 * paths that can serve that window.
 *
 * ★IT MUST BE ONE READER.  The CR31 bit-0 Bank Enable gate lived only in
 * s3_aperture_bank_offset() — the TRAPPED path — while s3_update_bank(), the
 * chain-4 EPT remap, took vs.s3.bank raw.  So a chain-4 mode with Bank Enable
 * clear had its window remapped to bank<<16 where the reference addresses VRAM
 * 0 (86Box s3_recalctimings zeroes write_bank AND read_bank, vid_s3.c:4739).
 *
 * That defect is invisible to every guest-side check, which is why it survived:
 * the fill and the read-back both travel through the SAME displaced window, so
 * they agree with each other perfectly.  Only the scan-out — which does not go
 * through the window — sees the bytes are not where the card would have put
 * them.  vgafuzz-trio64 case 078 is the measured instance: CR51 = 0x3b makes
 * bank bits 5:4 = 2, the 32 KB fill landed 2 MB up, and the renderer read zeros
 * at 0x0012C while the oracle read the pattern — with `rb` identical on both
 * axes.  [[feedback_readback_agreement_is_not_write_path_innocence]]
 */
static UINT32 s3_effective_bank(void)
{
    if (!vs.s3.active) return 0;

    /* CR31 bit 0 = Bank Enable.  Clear, in a plain VGA mode, zeroes the bank —
     * see the reference note in s3_aperture_bank_offset() below.
     *
     * ★TRIO64 ONLY.  This is the third place the two S3 families disagree
     * ([[project_s3_two_families_two_files]]).  `s3_recalctimings` has
     *
     *     if (!(svga->crtc[0x31] & 0x01)) { svga->write_bank = 0;
     *                                       svga->read_bank  = 0; }
     *
     * (vid_s3.c:4779 and :4960, both in the non-enhanced arm) and CR31 bit 0
     * appears NOWHERE in vid_s3_virge.c — that file mentions crtc[0x31] exactly
     * three times, all bit 3 (:951 display mask, :1070 enhanced mapping) or a
     * read-back mask (:759).  The ViRGE re-arms the bank from the register
     * composition alone, in the CR35 / CR51 / CR6A handlers AND on an SR04
     * chain-4 change, never consulting Bank Enable.
     *
     * MEASURED (vgafuzz-virge, 2026-08-02): of the 22 crc-only residual rows
     * CR31 bit 0 is SET in 45%, against 79% of the 433 rows that pass — a
     * strong DEPLETION, i.e. the failures cluster where we zero a bank the card
     * keeps.  chain-4 is enriched the same way (77% vs 47%) because the bank is
     * shifted << 16 there against << 14 otherwise, so the displacement we drop
     * is four times larger and far more likely to move the picture. */
    /* ★Both books state it without a mode exception: «0 = address offset bits …
     * are disabled» (DB014-B 9676-9683, DB019-B 10234-10240; t64res · virgeres
     * bank_*).  The reference keeps the bank in enhanced mode (and the ViRGE file
     * never reads the bit). */
    if (!(vs.s3.crtc[0x31] & 0x01))
        return 0;

    return (UINT32)vs.s3.bank;                      /* composite CR35+CR51+CR6A */
}

/* S3 ViRGE/DX enhanced-mode bank switch — CR6A selects the VRAM bank mapped
 * at the 0xA0000 window (86Box vid_s3_virge.c case 0x6a: bank = CR6A, << 16
 * when SR04 chain-4 = 64KB granularity — the packed 8bpp path we render).
 * Called from the CR6A write handler so guest packed-mode writes through the
 * window land in the right bank.  Reuses the DISPI EPT-direct remap. */
void s3_update_bank(void)
{
    if (!vs.memory) return;
    /* Never hand the window back as RWX-direct while the card does not decode
     * it (§banked-dark).  This remap is the documented way the aperture gets
     * silently untrapped — vga_mem_ept_update has a comment from the other
     * side — and here it would undo a DECODE decision, not just a trap. */
    if (!s3_banked_window_dark() && vs.sequencer.chain_four) {   /* remap: only the 64KB chain-4 path */
        UINT32 bank = s3_effective_bank();          /* §one-bank */
        if (((UINT64)(bank + 1) << 16) <= (UINT64)vs.memsize)       /* in VRAM */
            vbe_remap_window_to_bank(bank);
    }

    /* ★Re-arm the aperture afterwards.  The remap hands all sixteen pages back
     * RWX-direct, and it does that WITHOUT asking whether the aperture is
     * supposed to be emulated — so a bank update silently untraps a window that
     * vga_mem_ept_update had just decided to trap.  vga_mem_ept_update carries a
     * warning about this from its own side; this is the S3 side of it.
     *
     * MEASURED (vgafuzz-trio64): the perturbation order writes GR06 and then
     * CR51, and CR51 is one of the registers that composes the bank.  On the
     * cases where GR06 had moved the window to 0xB0000/0xB8000 — i.e. the card
     * must answer 0xFF at 0xA0000 — the following CR51 write untrapped it, and
     * the scenario's own read-back came from live VRAM.  The oracle returns 0xFF
     * for ~99.6% of those 32 KB (tools/vga-aperture.sh, cases 01B/0A1/0A2/0A8/
     * 0E6/0ED).  Cost when nothing is trapped: one predicate, no EPT writes.
     *
     * Runs on EVERY branch, including the dark / planar ones that do not remap:
     * the planar bank is an input vga_mem_ept_update freezes for the trapped
     * write path (§uvga), so a bank write must reach it too. */
    vga_mem_ept_update();
}

/* ================================================================== */
/* S3 ViRGE MMIO windows (86Box s3_virge_updatemapping)               */
/* ================================================================== */
/*
 * The ViRGE exposes its 2D-engine register file through two windows, both
 * gated by CR53:
 *
 *   CR53[4] "old MMIO"  — the legacy 0xA0000 window STOPS being a
 *                         framebuffer aperture and becomes the register
 *                         file (86Box: mem_mapping_disable(&svga->mapping)
 *                         then mmio_mapping at 0xA0000, or 0xB8000 when
 *                         CR53[5] is also set).
 *   CR53[3] "new MMIO"  — the same file at linear_base + 0x1000000.
 *
 * Missing this switch is what wedged the Korean Win3.1 S3VIRGE.DRV: it
 * enables both bits (CR53=0x18), and with 0xA0000 still mapped as VRAM its
 * 2D command writes were splattered into the framebuffer as pixels while
 * its status polls read pixels back instead of engine state.
 */
/* Image-transfer-port write count.  A guest that streams N dwords should land
 * N here; fewer means writes reached VRAM instead of the register window,
 * which is the shape of a stale fast-path mapping bypassing the MMIO trap. */
UINT32 g_s3_imgport_writes;

/* Engine pixel writes.  If this stays 0 the engine never drew, and any
 * cross-axis CRC agreement is agreement about the prefill, not about the
 * engine — the failure mode that would make the whole oracle vacuous. */
UINT32 g_s3_px_writes;

/* The new MMIO window registers with this ctx so the handlers can tell it from
 * the old A0000/B8000 window (the alternate image port is new-MMIO only). */
static int s3_newmmio_ctx;
void *vbe_s3_newmmio_ctx(void) { return &s3_newmmio_ctx; }   /* §s3d-busy — its read cost (vga_device.c) */
JIT_ABI static UINT32 s3_mmio_read(void *ctx, UINT32 off, UINT32 size);
JIT_ABI static void   s3_mmio_write(void *ctx, UINT32 off, UINT32 value, UINT32 size);
static BOOLEAN s3_mmio_write_bulk(void *ctx, UINT32 off, const UINT8 *src, UINT32 len, UINT32 esz);

/* §lfb-gate — the ViRGE's linear window decodes only while CR58 b4 or MM850C
 * b4 is set (DB019-B CR58 11202-11210 · MM850C 15732-15736 «ORed … equivalent»;
 * virgectl lfb_*).  The Trio64 spells the second term ADVFUNC_CNTL (4AE8) b4.
 * MM850C is host-only state (vs is a raw snapshot head); a restore takes it as
 * 0, so a guest that opened the window by MM850C alone reopens it by its next
 * write — the drivers we run use CR58. */
static UINT32 s3v_advfunc;
static BOOLEAN s3_linear_on(void)
{
    return (vs.s3.crtc[0x58] & 0x10) ||
           (vga_s3_is_trio64() ? (vs.s3.accel.advfunc_cntl & 0x10) != 0
                               : (s3v_advfunc & 0x10) != 0);
}

/* Does the S3 old-MMIO window currently own 0xA0000?  vga_mem_ept_update()
 * consults this so the VGA planar/chain-4 trap logic keeps its hands off the
 * window while the 2D register file is mapped there. */
BOOLEAN s3_mmio_owns_a0000(void)
{
    if (!vs.s3.active) return FALSE;

    /* TWO bits open this window, not one.  86Box s3_updatemapping (and its
     * ViRGE twin) both spell the enable as
     *     (crtc[0x53] & 0x10) || (advfunc_cntl & 0x20)
     * and we only had the first.  While there was no register file to put
     * here that omission was invisible — s3_banked_window_dark() already knew
     * about bit 5 and turned the aperture off for it, which is what the
     * hardware looks like from the framebuffer side.  Now that the Trio64's
     * Enhanced Commands file answers here (§mmio-owner), a driver that arms
     * the window the ADVFUNC way instead of the CR53 way would find nothing
     * at all, which is indistinguishable from an engine that does not exist. */
    if (!(vs.s3.crtc[0x53] & 0x10) && !(vs.s3.accel.advfunc_cntl & 0x20))
        return FALSE;

    /* CR53 bit 5 RELOCATES the window to 0xB8000/32 KB rather than closing it
     * — but only on the parts that have that bit.  The reference gates the
     * relocation on `chip >= S3_TRIO64V` (the ViRGE is past that line, the
     * plain Trio64 is not), so on a Trio64 the bit does not move anything and
     * the window stays where it is.  On the ViRGE the A0000 window goes away
     * and the B window trap answers instead (§mmio-b8000). */
    if ((vs.s3.crtc[0x53] & 0x20) && !vga_s3_is_trio64()) return FALSE;

    return TRUE;
}

/*
 * §aperture-bank — what the S3 bank adds to an aperture offset.
 *
 * 86Box keeps it in svga->write_bank / read_bank, set on every CR35/CR51/CR6A
 * write (vid_s3.c:3244) and added by svga_decode_addr for memory-map modes 0
 * and 1 only:
 *
 *     if (svga->chain4) write_bank = read_bank = s3->bank << 16;
 *     else              write_bank = read_bank = s3->bank << 14;
 *
 * ★The shift is NOT constant.  We modelled the chain-4 half as an EPT remap of
 * the window (s3_update_bank, bank << 16) and had NOTHING for the other half —
 * so a planar / Mode X / text mode with a non-zero bank addressed VRAM offset 0
 * while the card addresses bank << 14.  vgafuzz-trio64 perturbs CR51, whose
 * bits 3:2 are bank bits 5:4, which is why the residual clustered there.
 *
 * The caller is the trapped aperture path; the EPT-direct chain-4 path gets the
 * same displacement from the remap instead, and the two are exclusive per
 * access, so this never double-counts.
 */
UINT32 s3_aperture_bank_offset(void)
{
    if (!vs.s3.active) return 0;

    /* ...and CR31 bit 0 is the Bank Enable.  With it clear in a plain VGA mode
     * the reference ZEROES both banks (vid_s3.c:4739, in the non-enhanced arm
     * of the non-enhanced-8bpp arm), so the aperture addresses VRAM 0 whatever
     * CR35/CR51/CR6A hold.  Measured on the planar640 base mode: cases with
     * CR31 bit 0 CLEAR disagreed 53% (n=15) against 22% with it set.
     *
     * ★Modelled as a predicate, not as the reference's stored write_bank: there
     * the zeroing happens at recalctimings and a later CR6A write re-arms the
     * bank without re-consulting CR31.  A guest that clears Bank Enable and then
     * writes CR6A would see the bank on real hardware and 0 here.  Stated rather
     * than hidden; closing it needs the bank to become stored state updated from
     * both places, which is a bigger move than the defect justifies today. */
    /* §one-bank — the gate itself lives in s3_effective_bank(); this function is
     * only the shift.  Keeping the predicate in two places is what let the
     * chain-4 remap disagree with this path in the first place. */
    return s3_effective_bank() << (vs.sequencer.chain_four ? 16 : 14);
}

/* Linear-framebuffer size selector, CR58[1:0] (86Box s3_updatemapping).
 * The 4 MB entry for code 3 is the Trio64/86C928 value; the parts with more
 * VRAM read 8 MB there. */
static UINT32 s3_linear_size(void)
{
    switch (vs.s3.crtc[0x58] & 0x03) {
    case 0:  return 0x10000u;    /* 64 KB  */
    case 1:  return 0x100000u;   /* 1 MB   */
    case 2:  return 0x200000u;   /* 2 MB   */
    default: return 0x400000u;   /* 4 MB   */
    }
}

/*
 * §banked-dark — see s3_banked_window_dark() in vga_state.h.
 *
 * 86Box s3_updatemapping, read as a decision about svga->mapping alone:
 *
 *   linear on (CR58 bit 4 or ADVFUNC_CNTL bit 4)
 *       -> mapping DISABLED,
 *          except it comes back at 0xA0000/64 KB when the linear aperture
 *          would have landed on the aperture itself (base 0xA0000) or is only
 *          64 KB wide, AND the old-MMIO window is not claiming it.
 *   old MMIO on (CR53 bit 4 or ADVFUNC_CNTL bit 5)
 *       -> mapping DISABLED (the register file has the address).
 *
 * MEASURED, and this is why it exists (tools/vga-aperture.sh, vgafuzz-trio64
 * cases 01B/0A1/0A2/0A8/0E6/0ED): the oracle's 32 KB aperture read back 0xFF
 * on ~99.6% of bytes while ours returned live VRAM.  The VBIOS sets
 * ADVFUNC_CNTL bit 4 for its VESA modes, so on those cases the card does not
 * answer at 0xA0000 at all — and our writes through that window were landing
 * in VRAM where the hardware drops them.
 *
 * ADVFUNC_CNTL bit 5 is the second way to open the old-MMIO window, and it is
 * now honoured on BOTH sides — here, where it takes the aperture away, and in
 * s3_mmio_owns_a0000(), where it hands the address to the register file.  It
 * used to appear only here, which was right about the framebuffer and silent
 * about the engine.
 */
BOOLEAN s3_banked_window_dark(void)
{
    if (!vs.s3.active) return FALSE;

    /* ViRGE CR53 b5 moves the old MMIO window to B8000-BFFFF and «leaves
     * A0000H - B7FFFH free for VGA memory» (DB019-B 5764-5776; virgeres
     * cr53b5_*). */
    if (((vs.s3.crtc[0x53] & 0x10) || (vs.s3.accel.advfunc_cntl & 0x20)) &&
        !(!vga_s3_is_trio64() && (vs.s3.crtc[0x53] & 0x20)))
        return TRUE;

    if (s3_linear_on()) {
        UINT32 size = s3_linear_size();
        UINT32 base = (((UINT32)vs.s3.crtc[0x5a] << 16)
                     | ((UINT32)vs.s3.crtc[0x59] << 24)) & ~(size - 1u);
        /* «Enabling linear addressing disables access to the A000H-AFFFH
         * region unless banking is enabled via bit 0 of CR31, the window size is
         * set to 64K … and A000H is specified as the base» — all three (DB019-B
         * 11206-11208, DB014-B 10801-10805; virgemix · t64lfb law64_a000_dark).
         * The reference puts the window back on either of the last two alone. */
        return !((vs.s3.crtc[0x31] & 0x01) && size == 0x10000u && base == 0xA0000u);
    }
    return FALSE;
}

/* 0xB0000-0xBFFFF must be TRAPPED while an S3 card exists, exactly as it is for
 * Cirrus (cirrus_claim_bwindow).  Not because the S3 wants those bytes — it does
 * not — but because GR06[3:2] decides whether the card decodes them AT ALL, and
 * that decision is only enforced where an access can be seen.
 *
 * What was wrong.  The S3 path registered 64K at 0xA0000 for its own register
 * file and nothing at all over 0xB0000-0xBFFFF, while the legacy aperture
 * registration (vga_mem.c) is also only 64K.  So on this card the B window was
 * owned by nobody: a guest access there never reached vga_mem_read/write and
 * therefore never met vga_window_decodes(), the gate that makes an undecoded
 * window read 0xFF and swallow writes.  Cirrus escapes this only because its own
 * card layer claims the full 128K.
 *
 * Measured (vgatrans T14, our axis, both cards on the open VBIOS): with the 64K
 * window selected at 0xA0000, 4000 bytes of 0x5A written to 0xB8000 — an address
 * the guest is told is dead — landed in VRAM and corrupted the text page.  Both
 * halves of the test then read the same thing, so `map1: text page dead` and
 * `map3: text page intact` came back IDENTICAL (rb=5F96D92E for both) where
 * Cirrus separates them.  Silent VRAM writes at a dead address is the worse half
 * of that; the read returning live memory instead of 0xFF is the visible one.
 *
 * The trap is claimed on card presence, never released — the same contract as
 * the Cirrus B window, and for the same reason: whether the window decodes is a
 * per-access question about GR06, not a mapping state we can precompute.
 * (project_cirrus_vram_is_one_array: "창 트랩은 매핑 상태 아니라 카드 존재로".)
 *
 * It routes to the LEGACY vga_mem path, not to the S3 MMIO handler: the S3 has
 * no register file there, and the legacy path is where this card's framebuffer
 * accesses already go. */
static int g_s3_bwin_handle = -1;

/* §mmio-b8000 — ViRGE CR53 b5 with b4-3 = 10 moves the Trio64-type MMIO window
 * to B8000-BFFFF (DB019-B CR53 · §15.1.1 «starting at A8000H (or B8000H)»),
 * at the same offsets as the A8000 window: B000:A4D4 is MMA4D4.  A0000-B7FFF
 * then carry no image transfer area.  w = gpa - 0xA0000 here. */
static BOOLEAN s3v_mmio_at_b8000(UINT32 w)
{
    /* b4-3 = 10 (old) or 11 (old + new) — both enable the old window (5764-5767). */
    return w >= 0x18000u && (vs.s3.crtc[0x53] & 0x30) == 0x30 && !vga_s3_is_trio64();   /* CR53 먼저 — 텍스트 모드는 여기서 끝 (§tvga · 카드 판별은 다른 파일 호출) */
}
JIT_ABI static UINT32 s3_bwin_read(void *ctx, UINT32 w, UINT32 size)
{
    if (s3v_mmio_at_b8000(w)) return s3_mmio_read(ctx, w - 0x10000u, size);
    return vga_mem_read(ctx, w, size);
}
JIT_ABI static void s3_bwin_write(void *ctx, UINT32 w, UINT32 value, UINT32 size)
{
    if (s3v_mmio_at_b8000(w)) { s3_mmio_write(ctx, w - 0x10000u, value, size); return; }
    vga_mem_write(ctx, w, value, size);
}

/* ★§bwin-bulk (12-11 · 대조 벤치 J2) — B 창 (텍스트 VRAM B8000) 의 REP 쓰기 런.  벌크 라이터가 없어 B8000 의 `rep stos`/`rep movs` 가
 *   원소마다 런 헬퍼 → 사양 → 원소 경로를 돌았다 (DOS TopBench JIT).  원소 경로와 같은 호출을 같은 순서로 친다 (원소마다 `vga_mem_write`
 *   폭 esz).  런의 어느 끝이라도 ViRGE 옛 MMIO 창 (B8000 위 · CR53) 이면 사양 — 그 레지스터 쓰기는 원소 경로가 친다. */
static BOOLEAN s3_bwin_write_bulk(void *ctx, UINT32 w, const UINT8 *src, UINT32 len, UINT32 esz)
{
    if (!len || (esz != 1u && esz != 2u && esz != 4u) || (len & (esz - 1u)) || s3v_mmio_at_b8000(w) || s3v_mmio_at_b8000(w + len - 1u)) return FALSE;
    /* 폭별 고리 — 가변 폭 memcpy 가 원소마다 라이브러리 호출이 됐다 */
    if (esz == 1u)      for (UINT32 i = 0; i < len; i++)      vga_mem_write(ctx, w + i, src[i], 1u);
    else if (esz == 2u) for (UINT32 i = 0; i < len; i += 2u) { UINT16 x; __builtin_memcpy(&x, src + i, 2); vga_mem_write(ctx, w + i, x, 2u); }
    else                for (UINT32 i = 0; i < len; i += 4u) { UINT32 x; __builtin_memcpy(&x, src + i, 4); vga_mem_write(ctx, w + i, x, 4u); }
    return TRUE;
}

static void s3_claim_bwindow(void)
{
    if (g_s3_bwin_handle < 0) {
        g_s3_bwin_handle = mmio_register(0xB0000, 0x10000, 0x10000, &vs,
                                         s3_bwin_read, s3_bwin_write);
        mmio_set_write_bulk(g_s3_bwin_handle, s3_bwin_write_bulk);   /* §bwin-bulk */
    }
    for (UINT32 i = 0; i < 16; i++)
        vm_set_page_perm(vcpu, 0xB0000 + i * GUEST_PAGE_SIZE, FALSE, FALSE, FALSE);
}

/* Card-ops mem_ept slot for S3.  Returns FALSE — S3 does NOT take the 0xA0000
 * aperture, the legacy vga_mem.c body still owns it.  This exists only to claim
 * the B window on every mode-affecting change, which is when a guest can first
 * reach it.
 *
 * Claimed from TWO places on purpose, and the claim is idempotent.  This hook
 * does not run while the S3 2D register file owns 0xA0000: vga_mem_ept_update()
 * checks s3_mmio_owns_a0000() and returns BEFORE the card-ops dispatch.  So
 * s3_update_mapping() claims it as well, covering the CR53 path this one cannot
 * see.  Missing either leaves a window in which 0xB0000-0xBFFFF is untrapped,
 * and untrapped is exactly the defect. */
BOOLEAN s3_mem_ept_update(void)
{
    if (vs.s3.active && vs.memory) s3_claim_bwindow();
    return FALSE;                      /* legacy path keeps 0xA0000 */
}

/* §big-endian — the ViRGE decodes a second 32 MB address space for big-endian
 * hosts (DB019-B 5837-5839: «add 2 to the most significant hex digit»):
 * linear_base + 0x2000000 is the big-endian linear window and + 0x3000000 the
 * big-endian MMIO block, live with the new MMIO (5880-5891).  Accesses there
 * swap byte lanes — CR53 b2-1 (+ b6 nibbles) for linear addressing (11036-11068,
 * 5892-5893 «both reads and writes»), CR61 b6-5 for image writes (11365-11369),
 * CR54 b1-0 for everything else (11083-11093).  A swap is a lane XOR: byte i of
 * an access lands on lane ((addr + i) ^ x) — 1 for «bytes within each word», 3
 * for «bytes reversed» — which says the same for every access width.  The
 * little-endian spaces never swap (whether CR53 b2-1 reaches them is the
 * 11036 / 5892 contradiction; virgemix le_lin_cr53_swap is SILENT). */
static int    g_s3be_lin_h = -1, g_s3be_reg_h = -1;
static UINT32 g_s3be_lin_base, g_s3be_reg_base;

static UINT32 s3be_xor(UINT8 mode, BOOLEAN by_be, UINT32 size)
{
    switch (mode & 3) {
    case 1:  return 1;
    case 2:  return 3;
    case 3:  /* CR54 only: by the byte enables — all four = reversed, one
              * word = within that word, anything else = none (11086-11093) */
             return by_be ? (size == 4 ? 3u : size == 2 ? 1u : 0u) : 0u;
    default: return 0;
    }
}
static UINT8 s3be_nib(UINT8 b) { return (UINT8)((b << 4) | (b >> 4)); }

JIT_ABI static UINT32 s3be_lin_read(void *ctx, UINT32 off, UINT32 size)
{
    (void)ctx;
    if (!vga_pci_mem_on()) return 0xFFFFFFFFu >> (32u - 8u * size);   /* PCI04 b1 (virgeres pci04_b1_be) */
    UINT32 x = s3be_xor((UINT8)(vs.s3.crtc[0x53] >> 1), FALSE, size), v = 0;
    for (UINT32 i = 0; i < size; i++) {
        UINT8 b = vs.memory[((off + i) ^ x) & (vs.memsize - 1u)];
        if (vs.s3.crtc[0x53] & 0x40) b = s3be_nib(b);
        v |= (UINT32)b << (8u * i);
    }
    return v;
}
JIT_ABI static void s3be_lin_write(void *ctx, UINT32 off, UINT32 value, UINT32 size)
{
    (void)ctx;
    if (!vga_pci_mem_on()) return;                                      /* PCI04 b1 */
    UINT32 x = s3be_xor((UINT8)(vs.s3.crtc[0x53] >> 1), FALSE, size);
    for (UINT32 i = 0; i < size; i++) {
        UINT8 b = (UINT8)(value >> (8u * i));
        if (vs.s3.crtc[0x53] & 0x40) b = s3be_nib(b);
        vs.memory[((off + i) ^ x) & (vs.memsize - 1u)] = b;
    }
}
static UINT32 s3be_reg_xor(UINT32 off, UINT32 size)
{
    return off < 0x8000u ? s3be_xor((UINT8)(vs.s3.crtc[0x61] >> 5), FALSE, size)   /* image */
                         : s3be_xor(vs.s3.crtc[0x54], TRUE, size);
}
JIT_ABI static UINT32 s3be_reg_read(void *ctx, UINT32 off, UINT32 size)
{
    UINT32 x = s3be_reg_xor(off, size), a = off & ~3u, d, v = 0;
    if (!x) return s3_mmio_read(ctx, off, size);
    d = s3_mmio_read(ctx, a, 4);
    for (UINT32 i = 0; i < size; i++)
        v |= ((d >> (8u * (((off - a) + i) ^ x))) & 0xFFu) << (8u * i);
    return v;
}
JIT_ABI static void s3be_reg_write(void *ctx, UINT32 off, UINT32 value, UINT32 size)
{
    UINT32 x = s3be_reg_xor(off, size), a = off & ~3u, d = 0, m = 0;
    if (!x) { s3_mmio_write(ctx, off, value, size); return; }
    for (UINT32 i = 0; i < size; i++) {
        UINT32 l = ((off - a) + i) ^ x;
        d |= ((value >> (8u * i)) & 0xFFu) << (8u * l);
        m |= 1u << l;
    }
    if (m == 0xFu)      s3_mmio_write(ctx, a, d, 4);
    else if (m == 0x3u) s3_mmio_write(ctx, a, d & 0xFFFFu, 2);
    else if (m == 0xCu) s3_mmio_write(ctx, a + 2u, d >> 16, 2);
    else for (UINT32 l = 0; l < 4; l++)
        if (m & (1u << l)) s3_mmio_write(ctx, a + l, (d >> (8u * l)) & 0xFFu, 1);
}
static void s3be_place(int *h, UINT32 *cur, UINT32 want, UINT32 size,
                       mmio_read_fn rd, mmio_write_fn wr)
{
    if (*h >= 0 && *cur != want) { mmio_unregister(*h); *h = -1; *cur = 0; }
    if (want && *h < 0) { *h = mmio_register(want, size, 0, &vs, rd, wr); *cur = want; }
}

void s3_update_mapping(void)
{
    if (!vs.s3.active || !vs.memory) return;

    s3_claim_bwindow();

    /* linear_base mirrors PCI BAR0 through CR59/CR5A on real hardware
     * (86Box: linear_base = (crtc[0x5a] << 16) | (crtc[0x59] << 24), and a
     * BAR0 config write updates those CRTC bytes). */
    vs.s3.linear_base = ((UINT32)vs.s3.crtc[0x5a] << 16)
                      | ((UINT32)vs.s3.crtc[0x59] << 24);

    BOOLEAN old_mmio = (vs.s3.crtc[0x53] & 0x10) != 0;
    /* «New MMIO» (BAR0+16MB) is a ViRGE window; CR53 b3 is reserved on the
     * Trio64 (DB014-B 10617; t64scn cr53_b3_rsvd). */
    BOOLEAN new_mmio = !vga_s3_is_trio64() && (vs.s3.crtc[0x53] & 0x08) != 0;

    /* ---- old MMIO at 0xA0000 ---- */
    if (s3_mmio_owns_a0000()) {
        if (vs.s3.mmio_old_handle < 0) {
            /* Take the window away from the VGA aperture first: if the planar
             * trap owns it, drop that registration so the two don't overlap. */
            if (vga_aperture_trapped()) vga_mem_ept_release();
            vs.s3.mmio_old_handle = mmio_register(0xA0000, 0x10000, 0, &vs,
                                                  s3_mmio_read, s3_mmio_write);
            mmio_set_write_bulk(vs.s3.mmio_old_handle, s3_mmio_write_bulk);
            for (UINT32 i = 0; i < 16; i++)
                vm_set_page_perm(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE,
                                 FALSE, FALSE, FALSE);
            serial_print("[S3MMIO] old MMIO window ON at 0xA0000\n");
        }
    } else if (vs.s3.mmio_old_handle >= 0) {
        mmio_unregister(vs.s3.mmio_old_handle);
        vs.s3.mmio_old_handle = -1;
        serial_printf("[S3MMIO] old MMIO window OFF (imgport=%d px=%d)\n",
                      (UINT64)g_s3_imgport_writes, (UINT64)g_s3_px_writes);
        /* Hand 0xA0000 back to the framebuffer/VGA path at the current bank. */
        s3_update_bank();
        vga_mem_ept_update();
    }
    (void)old_mmio;

    /* ---- new MMIO at linear_base + 0x1000000 ---- */
    UINT32 want_new = new_mmio && vs.s3.linear_base ? vs.s3.linear_base + 0x1000000u : 0;
    if (vs.s3.mmio_new_handle >= 0 && vs.s3.mmio_new_base != want_new) {
        mmio_unregister(vs.s3.mmio_new_handle);
        vs.s3.mmio_new_handle = -1;
        vs.s3.mmio_new_base   = 0;
    }
    /* ---- §big-endian spaces (ViRGE, with the new MMIO) ---- */
    s3be_place(&g_s3be_reg_h, &g_s3be_reg_base,
               want_new ? vs.s3.linear_base + 0x3000000u : 0, 0x10000u,
               s3be_reg_read, s3be_reg_write);
    s3be_place(&g_s3be_lin_h, &g_s3be_lin_base,
               (want_new && s3_linear_on()) ? vs.s3.linear_base + 0x2000000u : 0, vs.memsize,
               s3be_lin_read, s3be_lin_write);
    if (want_new && vs.s3.mmio_new_handle < 0) {
        vs.s3.mmio_new_handle = mmio_register(want_new, 0x10000, 0, &s3_newmmio_ctx,
                                              s3_mmio_read, s3_mmio_write);
        mmio_set_write_bulk(vs.s3.mmio_new_handle, s3_mmio_write_bulk);
        vs.s3.mmio_new_base   = want_new;
        /* Confirm the region is actually routable: mmio_register alone only
         * installs the callback — the access path still has to decide the GPA
         * is MMIO (region_for / the JIT host-pointer fast path).  Log the
         * verdict for the status register so a silently-unrouted window is
         * visible instead of surfacing as "driver read 0 and hung". */
        serial_printf("[S3MMIO] new MMIO window ON at %08x  is_mmio(8504)=%d\n",
                      (UINT64)want_new,
                      (UINT64)(mmio_is_mmio(want_new + 0x8504, FALSE) ? 1 : 0));
    }

    /* Whether the banked aperture decodes at all is decided by the same
     * registers this function reads (§banked-dark), so re-arm the aperture
     * trap here too.  Without it the decode change is invisible until some
     * other mode-affecting write happens to call vga_mem_ept_update, and in
     * between the guest gets EPT-direct VRAM at an address the card has
     * stopped answering. */
    vga_mem_ept_update();
}

/* ---- 2D drawing engine (86Box s3_virge_bitblt) -------------------- */
/*
 * CMD_SET field layout (86Box lines 419-451).  Only the 2D bits are used
 * here; 17-24 double as 3D names on the triangle path, which we do not
 * implement.
 */
#define S3D_CMD_AE          (1u << 0)    /* autoexecute: fire on coord write  */
#define S3D_CMD_HC          (1u << 1)    /* hardware clipping enable          */
#define S3D_CMD_FORMAT_MASK (7u << 2)    /* 0=8bpp 1=16bpp 2=24bpp            */
#define S3D_CMD_DE          (1u << 5)    /* draw enable (0 = run, write nothing) */
#define S3D_CMD_MS          (1u << 6)    /* mono source (1bpp, expanded)      */
#define S3D_CMD_IDS         (1u << 7)    /* image data from CPU port          */
#define S3D_CMD_MP          (1u << 8)    /* mono 8x8 pattern                  */
#define S3D_CMD_TP          (1u << 9)    /* transparency                      */
#define S3D_CMD_ITA_MASK    (3u << 10)   /* image transfer alignment          */
#define S3D_CMD_FDO_SHIFT   12           /* first doubleword offset, bits 13-12 */
#define S3D_CMD_XP          (1u << 25)   /* x increments positive             */
#define S3D_CMD_YP          (1u << 26)   /* y increments positive             */
#define S3D_CMD_MASK        (15u << 27)  /* command select                    */
#define S3D_CMD_BITBLT      (0u << 27)
#define S3D_CMD_RECTFILL    (2u << 27)
#define S3D_CMD_LINE        (3u << 27)
#define S3D_CMD_POLY        (5u << 27)
#define S3D_CMD_NOP         (15u << 27)

/*
 * Ternary raster op.  86Box spells this as a 256-case switch (ROPMIX); the
 * cases are just the truth table of the 8-bit ROP indexed by (P<<2)|(S<<1)|D,
 * so evaluating all bit positions at once is equivalent and far smaller.
 * Verified against 86Box's own cases: 0xF0 -> P, 0xCC -> S, 0xAA -> D,
 * 0xFA -> D|P, 0xFC -> P|S, 0xFF -> ~0.
 */
static UINT32 s3d_rop_mix(UINT8 rop, UINT32 D, UINT32 P, UINT32 S)
{
    UINT32 out = 0;
    if (rop & 0x01) out |= ~P & ~S & ~D;
    if (rop & 0x02) out |= ~P & ~S &  D;
    if (rop & 0x04) out |= ~P &  S & ~D;
    if (rop & 0x08) out |= ~P &  S &  D;
    if (rop & 0x10) out |=  P & ~S & ~D;
    if (rop & 0x20) out |=  P & ~S &  D;
    if (rop & 0x40) out |=  P &  S & ~D;
    if (rop & 0x80) out |=  P &  S &  D;
    return out;
}

/* VRAM access by destination format (86Box READ/WRITE macros, keyed off
 * CMD_SET's format field): fmt 0 = 8bpp byte, 1 = 16bpp little-endian word,
 * 2 = 24bpp three bytes (the reference reads/writes a dword but preserves the
 * fourth byte, which is what a 3-byte access is). */
static UINT32 s3d_read_px(UINT32 addr, UINT32 fmt)
{
    if (!vs.memory || !vs.memsize) return 0;
    switch (fmt) {
    case 0:  return vs.memory[addr % vs.memsize];
    case 1:  return  (UINT32)vs.memory[ addr      % vs.memsize]
                  | ((UINT32)vs.memory[(addr + 1) % vs.memsize] << 8);
    default: return  (UINT32)vs.memory[ addr      % vs.memsize]
                  | ((UINT32)vs.memory[(addr + 1) % vs.memsize] << 8)
                  | ((UINT32)vs.memory[(addr + 2) % vs.memsize] << 16);
    }
}

static void s3d_write_px(UINT32 addr, UINT32 val, UINT32 fmt)
{
    if (!vs.memory || !vs.memsize) return;
    vs.memory[addr % vs.memsize] = (UINT8)val;
    if (fmt >= 1) vs.memory[(addr + 1) % vs.memsize] = (UINT8)(val >> 8);
    if (fmt >= 2) vs.memory[(addr + 2) % vs.memsize] = (UINT8)(val >> 16);
    g_s3_px_writes++;
}

/*
 * Execute (or continue) the programmed command.
 *
 * count == -1  — a fresh trigger: latch the origin into the running cursor and
 *                run to completion, unless the source is CPU data (IDS), in
 *                which case we return and each image-port write feeds us.
 * count >  0   — bits of CPU image data arriving through the transfer port.
 */
static UINT32 s3_lp_shadow[2][6];      /* §rb-shadow — [0] A96C..A97C (5), [1] AD68..AD7C (6) */
static void s3v_engine_done(void);     /* §virge-irq — defined with the MM8504 state */
static void s3d_engine_finish(UINT32 cmd, INT32 x_mul);   /* §s3d-busy — defined with the MM8504 state */

/* §2d-line-poly — 2D LINE (3) and POLYGON (5) commands, DB019-B §15.4.4.3-4
 * and §19 A96C-A97C / AD68-AD7C.  Inputs are the registers as the guest wrote
 * them (s3_lp_shadow).  The spec fixes the parameters (S11.20 x start/delta,
 * bottom-up scanlines, END0/END1 clipping of the first/last scanline, edge
 * update bits 28/29); it does not state which pixels an X-major scanline
 * covers — that span rule follows 86Box s3_virge_bitblt LINE/POLY.
 * The polygon edge walkers persist between trapezoids (edges not re-specified
 * keep walking); host-only, a snapshot restore starts a fresh polygon. */
static UINT32 s3d_poly_l, s3d_poly_r;

static void s3d_line_poly(UINT32 op, UINT32 cmd, UINT32 fmt, INT32 x_mul,
                          const UINT32 *pattern_data)
{
    UINT8 rop = (UINT8)((cmd >> 17) & 0xFF);
    BOOLEAN de = (cmd & S3D_CMD_DE) != 0;
#define S3D_CLIPPED(X, Y) ((cmd & S3D_CMD_HC) && \
    ((X) < (INT32)vs.s3.d.clip_l || (X) > (INT32)vs.s3.d.clip_r || \
     (Y) < (INT32)vs.s3.d.clip_t || (Y) > (INT32)vs.s3.d.clip_b))

    if (op == S3D_CMD_LINE) {
        INT32  xend0 = (INT32)((s3_lp_shadow[0][0] >> 16) & 0x7FF);
        INT32  xend1 = (INT32)(s3_lp_shadow[0][0] & 0x7FF);
        INT32  ldx   = (INT32)s3_lp_shadow[0][1];
        INT32  xs    = (INT32)s3_lp_shadow[0][2];
        INT32  y     = (INT32)(s3_lp_shadow[0][3] & 0x7FF);
        INT32  cnt   = (INT32)(s3_lp_shadow[0][4] & 0x7FF);
        BOOLEAN ltr  = (s3_lp_shadow[0][4] >> 31) != 0;   /* DIR: 1 = left to right */
        for (INT32 h = cnt; h > 0; h--) {
            INT32 x = xs >> 20, new_x;
            BOOLEAN first = TRUE;
            if (h == cnt && ((ltr && x > xend0) || (!ltr && x < xend0))) x = xend0;
            new_x = (h == 1) ? xend1 + (ltr ? 1 : -1) : (xs + ldx) >> 20;
            if (!((ltr && x > new_x) || (!ltr && x < new_x))) {
                do {
                    BOOLEAN upd = de;
                    if ((h == cnt || !first) && ((ltr && x < xend0) || (!ltr && x > xend0))) upd = FALSE;
                    if ((h == 1 || !first) && ((ltr && x > xend1) || (!ltr && x < xend1)))   upd = FALSE;
                    if (S3D_CLIPPED(x, y)) upd = FALSE;
                    if (upd) {
                        UINT32 a = vs.s3.d.dest_base + (UINT32)x * (UINT32)x_mul
                                 + (UINT32)y * vs.s3.d.dest_str;
                        UINT32 d = s3d_read_px(a, fmt);
                        /* pattern forced to 1 = PAT_FG (§15.4.4.3); no source */
                        s3d_write_px(a, s3d_rop_mix(rop, d, vs.s3.d.pat_fg_clr, 0) & 0xFFFFFF, fmt);
                    }
                    if (x < new_x) x++; else if (x > new_x) x--;
                    first = FALSE;
                } while (x != new_x);
            }
            xs += ldx;
            y--;
        }
        return;
    }

    /* POLY: one trapezoid per AD7C; bit 28 reloads the right edge, 29 the left. */
    UINT32 pycnt = s3_lp_shadow[1][5];                       /* AD7C */
    if (pycnt & (1u << 28)) s3d_poly_r = s3_lp_shadow[1][1];   /* AD6C right x start */
    if (pycnt & (1u << 29)) s3d_poly_l = s3_lp_shadow[1][3];   /* AD74 left  x start */
    INT32 rdx = (INT32)s3_lp_shadow[1][0], ldx = (INT32)s3_lp_shadow[1][2];
    for (INT32 h = (INT32)(pycnt & 0x7FF); h > 0; h--) {
        INT32 y    = (INT32)(s3_lp_shadow[1][4] & 0x7FF);      /* AD78 */
        INT32 x    = (INT32)(s3d_poly_l >> 20) & 0x7FF;
        INT32 xend = (INT32)(s3d_poly_r >> 20) & 0x7FF;
        INT32 xdir = (x < xend) ? 1 : -1;
        do {
            if (de && !S3D_CLIPPED(x, y)) {
                UINT32 a = vs.s3.d.dest_base + (UINT32)x * (UINT32)x_mul
                         + (UINT32)y * vs.s3.d.dest_str;
                UINT32 d = s3d_read_px(a, fmt);
                s3d_write_px(a, s3d_rop_mix(rop, d, pattern_data[(y & 7) * 8 + (x & 7)], 0) & 0xFFFFFF, fmt);
            }
            x = (x + xdir) & 0x7FF;
        } while (x != ((xend + xdir) & 0x7FF));
        s3d_poly_l += (UINT32)ldx;
        s3d_poly_r += (UINT32)rdx;
        s3_lp_shadow[1][4] = (s3_lp_shadow[1][4] & ~0x7FFu) | ((UINT32)(y - 1) & 0x7FFu);
    }
#undef S3D_CLIPPED
}

/* §fdo — CMD_SET FDO (bits 13-12): the FIRST doubleword of a CPU image
 * transfer starts at byte FDO (DB019-B 12376-12380); later doublewords are
 * whole.  Armed when a CPU-fed BitBLT starts, consumed by its first data write.
 * Host-only: a snapshot taken between the two lands on a fresh transfer. */
static BOOLEAN s3d_fdo_pending;

/* S3d engine software reset — MM8504 b15-14 = 10b, or CR66 b1 = 1 (DB019-B
 * 15690-15700, 11436-11442).  The book says only «reset» — that the command
 * in progress is abandoned (image data still arriving for a CPU-fed BitBLT
 * draws nothing) is our reading of an engine reset, as for the Trio64 GE-RST.  Whether the engine
 * then stays held until 01b is not stated; ours runs the next command as soon
 * as it is issued.  Interrupt status is left alone (the book does not say a
 * reset clears it). (virgeres rst_*) */
static void s3d_busy_reset(void);   /* §s3d-busy */
static void s3d_q_drain(void);      /* §s3d-prog */
void s3v_engine_reset(void)
{
    s3d_q_drain();                     /* §s3d-prog — 줄 선 명령은 리셋 전에 그린다 (지금까지의 결과와 같게) */
    s3d_busy_reset();                  /* §s3d-busy — the aborted command no longer occupies the engine */
    vs.s3.d.w = 0; vs.s3.d.h = 0;
    vs.s3.d.data_left_count = 0;
    s3d_fdo_pending = FALSE;
}

/* §blt-rows — 화면→화면 SRCCOPY (CC) · PATCOPY (F0) BitBLT 를 줄 단위로.  아래 픽셀 루프와 «같은 결과 · 같은 끝 상태»
 *   인 경우만 맡는다:  ROP CC 또는 F0 · TP 0 · DE 1 · CPU 데이터 없음 (IDS 0 — MS 는 IDS 없이 VRAM 색 픽셀이라 같은 갈래) · x 좌표가 0x7FF 를
 *   넘나들지 않음 · 줄 바이트 런이 VRAM 끝을 감싸지 않음.  클리핑(HC)은 줄마다 y 로 거르고 x 는 구간으로 자른다.
 *   원본과 대상 런이 겹치는 줄은 픽셀 루프와 같은 순서(x_inc 방향)로 픽셀씩 옮긴다 — 겹침을 «잘못된 방향» 으로 시킨
 *   드라이버의 번짐까지 같다.  줄 순서도 y_inc 그대로.  DH4PK 타이틀 페이드: 프레임마다 640x480 16 bpp 앞 버퍼 BLT 가
 *   픽셀마다 read_px·read_px·rop_mix·write_px (vCPU 의 ~17 %, perf cycles:G 2026-11-01). */
static UINT8 s3d_pat_row[8][2048u * 3u];             /* §blt-rows PATCOPY — 패턴 8 줄을 펼친 바이트열 */
static BOOLEAN s3d_blt_rows(UINT32 cmd, INT32 x_mul, INT32 x_inc, INT32 y_inc, const UINT32 *pat)
{
    if ((cmd & (S3D_CMD_IDS | S3D_CMD_TP)) || !(cmd & S3D_CMD_DE)) return FALSE;
    const BOOLEAN patcopy = vs.s3.d.rop == 0xF0;    /* PATCOPY — 원본을 안 쓴다 (TP 0 이라 원본 읽기의 부수 효과도 없다) */
    if (vs.s3.d.rop != 0xCC && !patcopy) return FALSE;
    if (!vs.memory || !vs.memsize || (vs.memsize & (vs.memsize - 1u))) return FALSE;
    const UINT32 mask = vs.memsize - 1u;
    const INT32  W = (INT32)vs.s3.d.r_width + 1, H = vs.s3.d.h;
    const INT32  sx0 = vs.s3.d.rsrc_x, dx0 = vs.s3.d.rdest_x;
    if (H <= 0) return FALSE;
    if (x_inc > 0) { if ((!patcopy && sx0 + W - 1 > 0x7FF) || dx0 + W - 1 > 0x7FF) return FALSE; }
    else           { if ((!patcopy && sx0 - (W - 1) < 0)   || dx0 - (W - 1) < 0)   return FALSE; }
    const BOOLEAN hc = (cmd & S3D_CMD_HC) != 0;
    INT32 klo = 0, khi = W - 1;                      /* 줄 안 픽셀 번호 k (x_inc 방향 순서) 중 그려지는 구간 */
    if (hc) {
        INT32 cl = vs.s3.d.clip_l, cr = vs.s3.d.clip_r;
        if (x_inc > 0) { if (cl - dx0 > klo) klo = cl - dx0; if (cr - dx0 < khi) khi = cr - dx0; }
        else           { if (dx0 - cr > klo) klo = dx0 - cr; if (dx0 - cl < khi) khi = dx0 - cl; }
    }
    const INT32 n = khi - klo + 1, bytes = n * x_mul;
    const INT32 dxs = dx0 + klo * x_inc, sxs = sx0 + klo * x_inc;
    const INT32 dleft = x_inc > 0 ? dxs : dxs - (n - 1), sleft = x_inc > 0 ? sxs : sxs - (n - 1);
    /* 1 차 — 감싸는 런이 하나라도 있으면 맡지 않는다 (아무것도 쓰기 전에 판정) */
    if (n > 0) {
        INT32 sy = vs.s3.d.rsrc_y, dy = vs.s3.d.rdest_y;
        for (INT32 r = 0; r < H; r++, sy += y_inc, dy += y_inc) {
            if (hc && (dy < (INT32)vs.s3.d.clip_t || dy > (INT32)vs.s3.d.clip_b)) continue;
            UINT32 da = (vs.s3.d.dest_base + (UINT32)dleft * (UINT32)x_mul + (UINT32)dy * vs.s3.d.dest_str) & mask;
            UINT32 sa = (vs.s3.d.src_base  + (UINT32)sleft * (UINT32)x_mul + (UINT32)sy * vs.s3.d.src_str)  & mask;
            if ((UINT64)da + (UINT32)bytes > vs.memsize || (!patcopy && (UINT64)sa + (UINT32)bytes > vs.memsize)) return FALSE;
        }
        if (patcopy) {                               /* 패턴 줄 8 개 — 픽셀 루프의 pattern_data[(dest_y & 7) * 8 + (dest_x & 7)] */
            for (INT32 py = 0; py < 8; py++)
                for (INT32 i = 0; i < n; i++) {
                    UINT32 v = pat[py * 8 + ((dleft + i) & 7)] & 0xFFFFFFu;
                    for (INT32 q = 0; q < x_mul; q++) s3d_pat_row[py][i * x_mul + q] = (UINT8)(v >> (8 * q));
                }
        }
        sy = vs.s3.d.rsrc_y; dy = vs.s3.d.rdest_y;
        UINT8 *m = vs.memory;
        for (INT32 r = 0; r < H; r++, sy += y_inc, dy += y_inc) {
            if (hc && (dy < (INT32)vs.s3.d.clip_t || dy > (INT32)vs.s3.d.clip_b)) continue;
            UINT32 da = (vs.s3.d.dest_base + (UINT32)dleft * (UINT32)x_mul + (UINT32)dy * vs.s3.d.dest_str) & mask;
            UINT32 sa = (vs.s3.d.src_base  + (UINT32)sleft * (UINT32)x_mul + (UINT32)sy * vs.s3.d.src_str)  & mask;
            if (patcopy) { __builtin_memcpy(m + da, s3d_pat_row[dy & 7], (UINT32)bytes); g_s3_px_writes += (UINT32)n; continue; }
            if (da == sa) { g_s3_px_writes += (UINT32)n; continue; }
            if (da + (UINT32)bytes <= sa || sa + (UINT32)bytes <= da) {
                __builtin_memcpy(m + da, m + sa, (UINT32)bytes);
            } else if (x_inc > 0) {                  /* 겹침 — 픽셀 루프 순서 그대로 (왼쪽부터) */
                for (INT32 k = 0; k < n; k++) {
                    UINT8 px[3];
                    for (INT32 q = 0; q < x_mul; q++) px[q] = m[sa + (UINT32)(k * x_mul + q)];
                    for (INT32 q = 0; q < x_mul; q++) m[da + (UINT32)(k * x_mul + q)] = px[q];
                }
            } else {                                 /* 겹침 — 오른쪽부터 */
                for (INT32 k = n - 1; k >= 0; k--) {
                    UINT8 px[3];
                    for (INT32 q = 0; q < x_mul; q++) px[q] = m[sa + (UINT32)(k * x_mul + q)];
                    for (INT32 q = 0; q < x_mul; q++) m[da + (UINT32)(k * x_mul + q)] = px[q];
                }
            }
            g_s3_px_writes += (UINT32)n;
        }
    }
    /* 끝 상태 — 픽셀 루프가 마지막 줄을 마친 때와 같다 */
    vs.s3.d.src_x  = vs.s3.d.rsrc_x;  vs.s3.d.dest_x = vs.s3.d.rdest_x;
    vs.s3.d.w      = vs.s3.d.r_width;
    vs.s3.d.src_y  = (INT32)vs.s3.d.rsrc_y  + H * y_inc;
    vs.s3.d.dest_y = (INT32)vs.s3.d.rdest_y + H * y_inc;
    vs.s3.d.h      = 0;
    return TRUE;
}

static BOOLEAN s3d_q_replay;                                   /* §s3d-prog — running a queued command */
static BOOLEAN s3d_q_try_enqueue(UINT32 cmd, INT32 x_mul);     /* §s3d-prog */
static void s3d_execute(INT32 count, UINT32 cpu_dat)
{
    UINT32 cmd = vs.s3.d.cmd_set;
    /* A fill's RDEST is «the upper left hand corner of the filled rectangle»
     * (DB019-B 12505-12530) — XP/YP do not move it (virgeres fill_xy*). */
    BOOLEAN fill = (cmd & S3D_CMD_MASK) == S3D_CMD_RECTFILL;
    INT32  x_inc = (fill || (cmd & S3D_CMD_XP)) ? 1 : -1;
    INT32  y_inc = (fill || (cmd & S3D_CMD_YP)) ? 1 : -1;
    UINT32 mono_pattern[64];
    UINT32 *pattern_data;
    UINT32 src_fg, src_bg;
    UINT32 fmt;                          /* 0=8bpp 1=16bpp 2=24bpp */
    INT32  x_mul;                        /* bytes per pixel */
    INT32  cpu_dat_shift;
    INT32  count_mask;

    /* Destination format (86Box s3_virge_bitblt head switch). */
    switch (cmd & S3D_CMD_FORMAT_MASK) {
    case (0u << 2):
        fmt = 0; x_mul = 1; cpu_dat_shift = 8;
        pattern_data = vs.s3.d.pattern_8;
        src_fg = vs.s3.d.src_fg_clr & 0xFF;
        src_bg = vs.s3.d.src_bg_clr & 0xFF;
        break;
    case (1u << 2):
        fmt = 1; x_mul = 2; cpu_dat_shift = 16;
        pattern_data = vs.s3.d.pattern_16;
        src_fg = vs.s3.d.src_fg_clr & 0xFFFF;
        src_bg = vs.s3.d.src_bg_clr & 0xFFFF;
        break;
    default:
        fmt = 2; x_mul = 3; cpu_dat_shift = 24;
        pattern_data = vs.s3.d.pattern_24;
        src_fg = vs.s3.d.src_fg_clr;
        src_bg = vs.s3.d.src_bg_clr;
        break;
    }

    switch (cmd & S3D_CMD_ITA_MASK) {
    case (0u << 10): count_mask = ~0x7;  break;   /* byte  */
    case (1u << 10): count_mask = ~0xf;  break;   /* word  */
    default:         count_mask = ~0x1f; break;   /* dword */
    }

    /* Mono pattern: mono_pat_0 holds rows 0-3, mono_pat_1 rows 4-7, and the
     * bit order is reversed within each row (86Box writes index 7-x). */
    if (cmd & S3D_CMD_MP) {
        for (int y = 0; y < 4; y++) {
            for (int x = 0; x < 8; x++) {
                mono_pattern[y * 8 + (7 - x)] =
                    (vs.s3.d.mono_pat_0 & (1u << (x + y * 8)))
                        ? vs.s3.d.pat_fg_clr : vs.s3.d.pat_bg_clr;
                mono_pattern[(y + 4) * 8 + (7 - x)] =
                    (vs.s3.d.mono_pat_1 & (1u << (x + y * 8)))
                        ? vs.s3.d.pat_fg_clr : vs.s3.d.pat_bg_clr;
            }
        }
        pattern_data = mono_pattern;
    }

    UINT32 op = cmd & S3D_CMD_MASK;
    if (op == S3D_CMD_NOP) return;
    if (op == S3D_CMD_LINE || op == S3D_CMD_POLY) {
        s3d_q_drain();                                         /* §s3d-prog */
        s3d_line_poly(op, cmd, fmt, x_mul, pattern_data);
        s3v_engine_done();
        return;
    }
    if (op != S3D_CMD_BITBLT && op != S3D_CMD_RECTFILL)
        return;                           /* reserved command codes */

    BOOLEAN fresh = FALSE;                /* §blt-rows — 커서가 방금 원점에서 다시 섰다 */
    if (count == -1 && debug_class_is_on(DBG_CLS_S3D)) {
        /* DBG_CLASSES=S3D: each distinct command word once, with the operands
         * that decide what it draws (src/dst base · strides · colour key). */
        static UINT32 seen[128], nseen, total;
        total++;
        UINT32 i;
        for (i = 0; i < nseen && seen[i] != cmd; i++) ;
        if (i == nseen && nseen < 128) {
            seen[nseen++] = cmd;
            serial_printf("[S3D] #%u cmd=%08x op=%u fmt=%u ids=%u ms=%u tp=%u mp=%u hc=%u rop=%02x "
                          "src=(%d,%d)@%x/%d dst=(%d,%d)@%x/%d wh=(%d,%d) fg=%x bg=%x\n",
                          (UINT64)total, (UINT64)cmd, (UINT64)(op >> 27), (UINT64)fmt,
                          (UINT64)!!(cmd & S3D_CMD_IDS), (UINT64)!!(cmd & S3D_CMD_MS),
                          (UINT64)!!(cmd & S3D_CMD_TP), (UINT64)!!(cmd & S3D_CMD_MP),
                          (UINT64)!!(cmd & S3D_CMD_HC), (UINT64)((cmd >> 17) & 0xFF),
                          (UINT64)vs.s3.d.rsrc_x, (UINT64)vs.s3.d.rsrc_y,
                          (UINT64)vs.s3.d.src_base, (UINT64)vs.s3.d.src_str,
                          (UINT64)vs.s3.d.rdest_x, (UINT64)vs.s3.d.rdest_y,
                          (UINT64)vs.s3.d.dest_base, (UINT64)vs.s3.d.dest_str,
                          (UINT64)vs.s3.d.r_width, (UINT64)vs.s3.d.r_height,
                          (UINT64)vs.s3.d.src_fg_clr, (UINT64)vs.s3.d.src_bg_clr);
        }
    }
    if (count == -1 && !s3d_q_replay) {   /* §s3d-prog */
        BOOLEAN queueable = op == S3D_CMD_RECTFILL || !(cmd & S3D_CMD_IDS);
        if (!queueable) s3d_q_drain();                         /* CPU-fed: the queue goes first */
        else if (vs.s3.d.r_height && s3d_q_try_enqueue(cmd, x_mul)) return;
    }
    if (count == -1) {
#if DEBUG_S3_TRACE
        {
            static UINT32 trig;
            if (trig < 20) {
                trig++;
                serial_printf("[S3CMD] cmd=%08x dst=(%d,%d) wh=(%d,%d) "
                              "dbase=%x dstr=%d sstr=%d rop=%02x\n",
                              (UINT64)cmd, (UINT64)vs.s3.d.rdest_x,
                              (UINT64)vs.s3.d.rdest_y, (UINT64)vs.s3.d.r_width,
                              (UINT64)vs.s3.d.r_height, (UINT64)vs.s3.d.dest_base,
                              (UINT64)vs.s3.d.dest_str, (UINT64)vs.s3.d.src_str,
                              (UINT64)((cmd >> 17) & 0xFF));
            }
        }
#endif
        vs.s3.d.src_x  = vs.s3.d.rsrc_x;   vs.s3.d.src_y  = vs.s3.d.rsrc_y;
        vs.s3.d.dest_x = vs.s3.d.rdest_x;  vs.s3.d.dest_y = vs.s3.d.rdest_y;
        vs.s3.d.w      = vs.s3.d.r_width;  vs.s3.d.h      = vs.s3.d.r_height;
        vs.s3.d.rop    = (UINT8)((cmd >> 17) & 0xFF);
        vs.s3.d.data_left_count = 0;
        if (op == S3D_CMD_BITBLT && (cmd & S3D_CMD_IDS)) {
            s3d_fdo_pending = TRUE;
            return;                       /* wait for the CPU data stream */
        }
        count = 1;                        /* run to completion below */
        fresh = TRUE;
    }
    if (!vs.s3.d.h) return;

    /* A screen-to-screen blit or a fill runs to completion in one call; only
     * the CPU-fed path is metered by `count` bits. */
    BOOLEAN cpu_fed = (op == S3D_CMD_BITBLT) && (cmd & S3D_CMD_IDS);
    if (fresh && op == S3D_CMD_BITBLT && s3d_blt_rows(cmd, x_mul, x_inc, y_inc, pattern_data)) {   /* §blt-rows */
        s3d_engine_finish(cmd, x_mul);
        return;
    }

    if (cpu_fed && s3d_fdo_pending) {
        UINT32 skip = ((cmd >> S3D_CMD_FDO_SHIFT) & 3u) * 8u;
        s3d_fdo_pending = FALSE;
        if (skip && count >= (INT32)skip) {
            /* Mono data arrives byte-swapped and is consumed from bit 31
             * (address order), colour data from bit 0 — skip that end. */
            if (cmd & S3D_CMD_MS) cpu_dat <<= skip; else cpu_dat >>= skip;
            count -= (INT32)skip;
        }
    }
    /* §tp-screen-source — TP applies to a screen-source BitBLT too, against the
     * book.  DB019-B 12352 says TP «is effective only when bit 7 [IDS] … is set
     * to 1», and 1e715ea0 followed it.  The consumer says otherwise: the Win98
     * ViRGE DirectDraw driver does its colour-keyed (DDBLT_KEYSRC) blits as
     * VRAM→VRAM BitBLT with TP=1 and the key in SRC_FG — DH4PK «Type V»
     * (cmd=07980226, SRC_FG=7c1f = RGB555 magenta; DBG_CLASSES=S3D, 2026-11-01)
     * came out with magenta boxes round every sprite, a magenta cursor fringe
     * and a red sea.  A vendor driver keying every sprite through a bit the
     * silicon ignored would have been broken on every ViRGE, so the chip does
     * it; 86Box (s3_virge_bitblt) does it too.  The 24 bpp exclusion (12349-
     * 12350) stays — nothing contradicts it. */
    BOOLEAN tp = (cmd & S3D_CMD_TP) != 0;
    UINT32  px_mask = (fmt == 0) ? 0xFFu : (fmt == 1) ? 0xFFFFu : 0xFFFFFFu;

    while (vs.s3.d.h && (cpu_fed ? (count > 0) : 1)) {
        UINT32 dest_addr = vs.s3.d.dest_base + (UINT32)vs.s3.d.dest_x * x_mul
                         + (UINT32)vs.s3.d.dest_y * vs.s3.d.dest_str;
        UINT32 source = 0, dest = 0, pattern, out;
        int    update = 1;

        if (op == S3D_CMD_BITBLT) {
            UINT32 src_addr = vs.s3.d.src_base + (UINT32)vs.s3.d.src_x * x_mul
                            + (UINT32)vs.s3.d.src_y * vs.s3.d.src_str;
            switch (cmd & (S3D_CMD_MS | S3D_CMD_IDS)) {
            case 0:
            case S3D_CMD_MS:                       /* source from VRAM */
                source = s3d_read_px(src_addr, fmt);
                if (tp && fmt != 2 && source == src_fg) update = 0;   /* §tp-screen-source */
                break;
            case S3D_CMD_IDS:                      /* CPU colour data */
                /* A pixel can straddle two CPU writes (always at 24bpp,
                 * and whenever a write is narrower than the pixel):
                 * data_left carries the partial pixel across calls (86Box
                 * "Handle shifting for 24-bit data" branch, verbatim). */
                if (vs.s3.d.data_left_count) {
                    source  = vs.s3.d.data_left;
                    source |= (cpu_dat << vs.s3.d.data_left_count) & ~0xFF000000u;
                    cpu_dat >>= (cpu_dat_shift - vs.s3.d.data_left_count);
                    count   -= (cpu_dat_shift - vs.s3.d.data_left_count);
                    vs.s3.d.data_left_count = 0;
                } else {
                    source = cpu_dat;
                    cpu_dat >>= cpu_dat_shift;
                    count   -= cpu_dat_shift;
                }
                if (count > 0 && count < cpu_dat_shift) {
                    vs.s3.d.data_left       = cpu_dat;
                    vs.s3.d.data_left_count = count;
                    count                   = 0;
                }
                if (tp && fmt != 2 && (source & px_mask) == src_fg) update = 0;
                break;
            case S3D_CMD_IDS | S3D_CMD_MS:         /* CPU mono, colour expand */
                source = (cpu_dat & (1u << 31)) ? src_fg : src_bg;
                if (tp && !(cpu_dat & (1u << 31))) update = 0;
                cpu_dat <<= 1;
                count--;
                break;
            }
        } else {
            /* RECTFILL: no source, the pattern is pat_fg_clr (below). */
        }

        if ((cmd & S3D_CMD_HC) &&
            (vs.s3.d.dest_x < (INT32)vs.s3.d.clip_l ||
             vs.s3.d.dest_x > (INT32)vs.s3.d.clip_r ||
             vs.s3.d.dest_y < (INT32)vs.s3.d.clip_t ||
             vs.s3.d.dest_y > (INT32)vs.s3.d.clip_b))
            update = 0;

        /* DE=0: the command runs in full, only the pixel write is withheld
         * (12301-12305). */
        if (!(cmd & S3D_CMD_DE)) update = 0;

        if (update) {
            dest    = s3d_read_px(dest_addr, fmt);
            pattern = (op == S3D_CMD_RECTFILL)
                    ? vs.s3.d.pat_fg_clr
                    : pattern_data[(vs.s3.d.dest_y & 7) * 8 + (vs.s3.d.dest_x & 7)];
            out = s3d_rop_mix(vs.s3.d.rop, dest, pattern, source) & 0xFFFFFF;
            s3d_write_px(dest_addr, out, fmt);
        }

        vs.s3.d.src_x  = (vs.s3.d.src_x  + x_inc) & 0x7FF;
        vs.s3.d.dest_x = (vs.s3.d.dest_x + x_inc) & 0x7FF;
        if (!vs.s3.d.w) {
            vs.s3.d.src_x  = vs.s3.d.rsrc_x;
            vs.s3.d.dest_x = vs.s3.d.rdest_x;
            vs.s3.d.w      = vs.s3.d.r_width;
            vs.s3.d.src_y  += y_inc;
            vs.s3.d.dest_y += y_inc;
            vs.s3.d.h--;
            /* Each scanline of CPU image data is padded to the ITA alignment;
             * discard the pad bits so the next row starts on a fresh dword. */
            if (cpu_fed) {
                if ((cmd & S3D_CMD_MS))
                    cpu_dat <<= (count - (count & count_mask));
                else
                    cpu_dat >>= (count - (count & count_mask));
                count &= count_mask;
                vs.s3.d.data_left_count = 0;
            }
            if (!vs.s3.d.h) { s3d_engine_finish(cmd, x_mul); return; }
        } else {
            vs.s3.d.w--;
        }
        if (!cpu_fed && !vs.s3.d.h) { s3d_engine_finish(cmd, x_mul); return; }
    }
}

/* ---- 2D register file access ------------------------------------- */
/*
 * Increment A: the windows are mapped and every access is traced, so the
 * next build tells us exactly which engine registers S3VIRGE.DRV drives and
 * in what order.  The engine itself is not emulated yet — reads return 0.
 *
 * Log budget is per 4-byte register slot (not per access) so a status-poll
 * spin cannot flood COM1 while a one-shot command sequence stays fully
 * visible.
 */
#if DEBUG_S3_TRACE
static UINT8 s3_mmio_rd_logged[0x4000];
static UINT8 s3_mmio_wr_logged[0x4000];
#endif


/*
 * SUBSYS_STAT (offset 0x8504) — the register S3VIRGE.DRV spins on.
 * 86Box s3_virge_mmio_read_l case 0x8504:
 *      ret  = 0x0000c000;
 *      ret |= (busy || !FIFO_EMPTY) ? 0x1000 : 0x3000;
 *      ret |= subsys_stat;
 * so bit13 (0x2000) set == engine idle + FIFO empty.  The byte read at
 * 0x8505 carries the same bits shifted down 8 (0x30 idle / 0x10 busy), and a
 * byte read at 0x8504 returns subsys_stat alone.
 *
 * We execute every command synchronously (no FIFO thread), so the engine is
 * idle by the time the guest can observe it — always report idle.  Returning
 * busy (or the 0 an unimplemented stub returns) is exactly what wedges the
 * driver, so this is the one value that must be right even before the 2D
 * engine exists.
 */
static UINT8 s3_subsys_stat;    /* interrupt flags, write-1-to-clear */

/* ================================================================== */
/* §virge-irq — the ViRGE interrupt (DB019-B §12.7, CR11, CR32, MM8504) */
/* ================================================================== */
/* Two sources reach PCI INTA#, both gated by CR32 bit 4 (txt 5442-5444):
 *   VGA style   — CR11 bit 4 = 0 clears and holds the vertical-retrace latch,
 *                 1 lets it catch the next retrace; bit 5 = 0 enables the
 *                 interrupt (8404-8418).  The latch reads at 3C2 bit 7 (7608).
 *   MM8504      — status bits 6-0 (VSY · 3D DON · FIFO OVF · FIFO EMP · HD DON ·
 *                 CD DON · 3DF EMP), write-1-to-clear; each has its own enable,
 *                 and the enables are NOT status+8: HDD is bit 7, CDD bit 12,
 *                 3DF bit 13 (15604-15699).  (86Box uses status & (val >> 8),
 *                 which mis-wires those three.)
 * The pin is a level: it stays asserted until every enabled source is clear.
 * Host-only state — vs is a serialized struct head (see §rb-shadow). */
static UINT16  s3_subsys_cntl;          /* MM8504 write bits 13-7 */
static BOOLEAN s3v_vint_pending;        /* CR11-style latch, 3C2 bit 7 */
static int     s3v_vsync_timer = -1;
static BOOLEAN s3v_irq_up;
/* §vsync-lazy — 귀선 tick 이 IRQ 를 «올릴 수 없는» 동안(인터럽트 문이 닫혔다) tick 은 상태 래치만 세우는 장부라 vCPU 를 깨우지
 *   않는다 (게으름 — 다음 경계에서 큐와 함께 돈다).  그 래치를 게스트가 «읽는» 자리는 `s3v_vsync_observe` 가 지난 기한을 그
 *   자리에서 적용한다 (PIT §observe-catchup 과 같은 뜻 — 읽은 순간 실기에서 섰을 비트는 서 있어야 한다).  기한은 GUEST 시계(tick 의
 *   `sched`) 축이고, 이미 적용한 기한은 tick 이 다시 적용하지 않는다 (게스트가 지운 비트를 늦은 tick 이 되살리지 않게). */
static int     s3v_vs_lazy = -1;                /* 지금 건 게으름 (−1 = 아직) */
static UINT64  s3v_vs_applied;                  /* 마지막으로 적용한 귀선 기한 (GUEST TSC) */
static UINT64  s3v_vs_interval_tsc;             /* tick 주기 (GUEST TSC) */

void vga_retrace_window(UINT32 *vtotal, UINT32 *vrstart, UINT32 *vrend);   /* vga_regs.c */
static BOOLEAN s3v_is_virge(void) { return vga_card_is_s3() && !vga_s3_is_trio64(); }
/* The VGA vertical-retrace latch (CR11 b4 clear/arm, ISR0 3C2 b7) is the same
 * on all three cards (GD5446 TRM CR11 6353-6362; DB014-B §10.7 4628-4659;
 * cl46scn irq_*).  Each drives its PCI INTA# pin by its own gate, below. */
static BOOLEAN vint_card(void) { return vga_card_is_s3() || vs.cirrus.active || vga_card_is_banshee(); }

static UINT8 s3v_enabled_status(void)
{
    UINT16 c = s3_subsys_cntl;
    UINT8  m = 0;
    if (c & (1u << 8))  m |= 0x01;      /* VSY      */
    if (c & (1u << 9))  m |= 0x02;      /* 3D DON   */
    if (c & (1u << 10)) m |= 0x04;      /* FIFO OVF */
    if (c & (1u << 11)) m |= 0x08;      /* FIFO EMP */
    if (c & (1u << 7))  m |= 0x10;      /* HD DON   */
    if (c & (1u << 12)) m |= 0x20;      /* CD DON   */
    if (c & (1u << 13)) m |= 0x40;      /* 3DF EMP  */
    return (UINT8)(s3_subsys_stat & m);
}

/* tick 이 INTA 를 올릴 수 있나 — 아래 `s3v_irq_update` 의 카드별 문 (래치·상태 비트 앞의 것만) */
static BOOLEAN s3v_tick_gate(void)
{
    if (!vint_card()) return FALSE;
    if (vs.cirrus.active) return (vs.cirrus.gr[0x17] & 0x04) && !(vs.CRTC.reg[0x3F] & 0x20);
    if (vga_card_is_banshee()) return banshee_vint_gate();
    return (vs.s3.crtc[0x32] & 0x10) != 0;
}
static void s3v_vs_lazy_sync(void)
{
    const int want = s3v_tick_gate() ? 0 : 1;
    if (s3v_vsync_timer >= 0 && want != s3v_vs_lazy) { timer_set_lazy(s3v_vsync_timer, (BOOLEAN)want); s3v_vs_lazy = want; }
}
static void s3v_irq_update(void)
{
    s3v_vs_lazy_sync();                         /* §vsync-lazy — 문이 움직이는 자리가 다 여기를 지난다 */
    if (!vint_card()) return;
    pci_device_t *pd = vga_device_pci();
    if (!pd) return;
    BOOLEAN vga  = s3v_vint_pending && !(vs.CRTC.reg[0x11] & 0x20);
    BOOLEAN up;
    if (vs.cirrus.active) {
        /* GD5446: GR17[2] lets an internal interrupt drive INTR# (the board
         * claims INTA, PCI3D; TRM 8.26 «Disable INTR#»), CR3F[5] = 0 makes VGA
         * VSYNC the request (6.14) — the V-Port VREF source has no input here. */
        up = (vs.cirrus.gr[0x17] & 0x04) && !(vs.CRTC.reg[0x3F] & 0x20) && vga;
    } else if (vga_card_is_banshee()) {
        /* Banshee/Voodoo3: pciInit0 b18 lets the VGA vsync interrupt drive INTA#
         * (86Box banshee_vga_vsync_enabled — CR11 b4 armed · b5 clear · pciInit0 b18). */
        up = banshee_vint_gate() && vga;
    } else if (vga_s3_is_trio64()) {
        /* Trio64: CR32 b4 gates everything; VGA mode (4AE8 b0 = 0) has only the
         * CR11 retrace interrupt, Enhanced mode the 42E8 sources — status b3-0
         * under enables b11-8, held until every status bit is clear (4628-4659). */
        UINT8 st = (UINT8)(vs.s3.accel.subsys_stat & (vs.s3.accel.subsys_cntl >> 8) & 0x0F);
        up = (vs.s3.crtc[0x32] & 0x10) &&
             ((vs.s3.accel.advfunc_cntl & 0x01) ? st != 0 : vga);
    } else {
        up = (vs.s3.crtc[0x32] & 0x10) && (vga || s3v_enabled_status());
    }
    if (up == s3v_irq_up) return;
    s3v_irq_up = up;
    pci_irq_set_level(pd, PCI_PIN_INTA, up);   /* §pci-bridge — by the function (it may sit behind a bridge) */
}

/* Any other input of the pin moved (42E8 / 4AE8 on the Trio64, GR17 / CR3F on
 * the GD5446). */
void vga_vint_update(void) { s3v_irq_update(); }

/* A CRTC write that can move the line: CR11 (latch clear/arm, enable) or CR32. */
void s3v_crtc_written(UINT8 idx)
{
    if (!vint_card()) return;
    if (idx == 0x11 && !(vs.CRTC.reg[0x11] & 0x10)) s3v_vint_pending = FALSE;
    if (idx == 0x11 || idx == 0x32) s3v_irq_update();
}

static void s3v_vsync_apply(UINT32 n);
/* §vsync-lazy — 귀선 래치를 읽는 자리 (3C2 b7 · 42E8/8504 상태) 가 먼저 부른다: tick 이 게으름이면 지난 기한을 여기서 적용한다. */
void s3v_vsync_observe(void)
{
    if (s3v_vs_lazy != 1 || !s3v_vs_interval_tsc || !s3v_vs_applied) return;
    const UINT64 now = guest_now();
    if (now < s3v_vs_applied + s3v_vs_interval_tsc) return;
    const UINT64 k = (now - s3v_vs_applied) / s3v_vs_interval_tsc;
    s3v_vs_applied += k * s3v_vs_interval_tsc;
    s3v_vsync_apply(k > 0xffffffffu ? 0xffffffffu : (UINT32)k);
}

/* 3C2 (Input Status 0) bit 7 — the vertical retrace interrupt is pending. */
UINT8 s3v_isr0_bit7(void)
{
    s3v_vsync_observe();
    return (vint_card() && s3v_vint_pending) ? 0x80 : 0x00;
}

/* S3d engine finished a command: it is idle with its FIFO empty (3D DON,
 * FIFO EMP, 3DF EMP — 15553, 15561, 15581).  Our engine is synchronous. */
static void s3v_engine_done(void)
{
    s3_subsys_stat |= 0x02 | 0x08 | 0x40;
    s3v_irq_update();
}

/* ══ §s3d-busy — the 2D engine takes guest time (2026-11-01, user decision) ══════════════════════════════════
 * The command is still carried out in full the moment it is triggered (the VRAM is final at once, as a disk
 * transfer's data is), but the engine reports BUSY on MM8504/8505 until the guest instant the real engine would
 * have finished, and its completion (HD DON · FIFO EMP · the interrupt) is raised at that instant — the same
 * shape as the ATA completion delay.  Drivers wait for idle before the next drawing command; with the engine
 * finishing in zero guest time that wait was missing from every frame.  Observed (DH4PK opening scroll,
 * experiments/dh4pk-scroll-slow.ini, removed 2026-11-01 — git history): without it the game's flips were not tied to the retrace (flip interval
 * ~33.0 ms against two frames = 33.52 ms) and the picture stepped 1/2/3 frames — a visible judder; with it
 * the flips lock to 33.52 ms and every step is two frames.  86Box polls 8504 ~1000 times per frame there
 * (its engine runs on a host thread) and is mostly locked too.  WHY the engine wait moves the game onto the
 * flip wait is not traced yet (the game's frame-start logic was not read).
 *   Duration = bytes the engine moves / 340 MB/s.  ★86Box-MATCHED (2026-11-09, user decision: «no measured
 *   throughput → match 86Box»).  No measured ViRGE/DX 2D throughput was found (DB019-B and the DX delta give
 *   none; the web has only the 400 MB/s theoretical memory bandwidth and a 42–51 MB/s Dr. Hardware memory test).
 *   86Box measured with OSA_VIRGE_BUSY (vid_s3_virge.c — the same byte count as below, over the guest-TSC span of
 *   each FIFO-thread busy period): the Win98 INF-folder PageDown scroll at 1024x768x24, PII 300, three pages =
 *   97 MB each in 235 / 297 / 337 ms of guest time (414 / 327 / 288 MB/s, overall 338 MB/s).  ★86Box's figure is
 *   its host thread's speed seen through its guest clock, not a hardware model — it moves with host load.  It
 *   replaces our earlier 200 MB/s (half the theoretical bandwidth), which made that scroll ~1.8x longer than
 *   86Box's.  Bytes: destination writes, plus source reads when the ROP uses
 *   the source (screen source only — a CPU-fed blit is paced by the CPU's own writes and finishes with the
 *   last one), plus destination reads when the ROP uses the destination.
 *   Back-to-back commands queue: the next one starts when the previous one ends.
 *   Host-only state: a snapshot restore finds the engine idle.  3D, LINE and POLYGON still finish at once. */
#define S3D_BYTES_PER_US 340u
static UINT64 s3d_done_at;             /* guest TSC the engine goes idle (0 = idle) */
static int    s3d_done_timer = -1;
static BOOLEAN s3d_done_owed;          /* completion not yet raised */
static void s3d_q_run(BOOLEAN all);
static BOOLEAN s3d_busy_now(void)
{
    s3d_q_run(FALSE);                  /* §s3d-prog — what has started by now is in the VRAM before the guest looks */
    if (!s3d_done_at) return FALSE;
    if (guest_now() < s3d_done_at) return TRUE;
    s3d_done_at = 0;
    if (s3d_done_owed) { s3d_done_owed = FALSE; s3v_engine_done(); }   /* the timer may not have run yet */
    return FALSE;
}
static void s3d_done_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (s3d_done_timer >= 0) { timer_unregister(s3d_done_timer); s3d_done_timer = -1; }
    (void)s3d_busy_now();                                           /* raises the completion if it is due */
    if (s3d_done_at) {                                              /* a later command extended the busy time */
        UINT64 now = guest_now(), us = (s3d_done_at - now + tsc_per_us - 1u) / tsc_per_us;
        s3d_done_timer = timer_register_bsp(s3d_done_fire, NULL, us ? us : 1u);
        if (s3d_done_timer < 0) { s3d_done_at = 0; if (s3d_done_owed) { s3d_done_owed = FALSE; s3v_engine_done(); } }
    }
}
static void s3d_busy_reset(void)
{
    s3d_q_drain();
    if (s3d_done_timer >= 0) { timer_unregister(s3d_done_timer); s3d_done_timer = -1; }
    s3d_done_at = 0; s3d_done_owed = FALSE;
}
static void s3d_engine_finish(UINT32 cmd, INT32 x_mul)
{
    if (s3d_q_replay) return;          /* §s3d-prog — its time was booked when it was queued */
    UINT32 op  = cmd & S3D_CMD_MASK;
    UINT8  rop = (UINT8)((cmd >> 17) & 0xFF);
    UINT64 px  = (UINT64)((UINT32)vs.s3.d.r_width + 1u) * (UINT64)vs.s3.d.r_height;
    BOOLEAN uses_src = op == S3D_CMD_BITBLT && !(cmd & S3D_CMD_IDS) && ((rop >> 2) ^ rop) & 0x33;
    BOOLEAN uses_dst = (((rop >> 1) ^ rop) & 0x55) != 0;
    UINT64 bytes = px * (UINT64)x_mul * (1u + (uses_src ? 1u : 0u) + (uses_dst ? 1u : 0u));
    UINT64 dur   = bytes * tsc_per_us / S3D_BYTES_PER_US;
    if (__builtin_expect(g_dev_stat, 0)) {   /* §s3d-stat — 엔진 명령 · 모델 바쁨 시간 (JIT_STATS=dev) */
        static UINT64 t0, n, n_ids, n_fill, n_ss, b, busy_us, mx_us, n_big, n_queued, px_sum;
        static UINT32 rop_n[256];
        UINT64 now0 = guest_now();
        if (!t0) t0 = now0;
        n++; px_sum += px;
        if (op == S3D_CMD_BITBLT && (cmd & S3D_CMD_IDS)) n_ids++;
        else {
            UINT64 us = dur / (tsc_per_us ? tsc_per_us : 1u);
            if (op == S3D_CMD_BITBLT && uses_src) n_ss++; else n_fill++;
            {   static UINT32 big_logged;
                if (us >= 1000u && big_logged < 60) {
                    big_logged++;
                    serial_printf("[S3D-big] op %x rop %02x w %u h %u dst %x src %x dstride %u srcstride %u cmd %08x us %u\n",
                                  (UINT64)op, (UINT64)rop, (UINT64)vs.s3.d.r_width + 1u, (UINT64)vs.s3.d.r_height,
                                  (UINT64)vs.s3.d.dest_base, (UINT64)vs.s3.d.src_base,
                                  (UINT64)vs.s3.d.dest_str, (UINT64)vs.s3.d.src_str, (UINT64)cmd, us);
                }
            }
            b += bytes; busy_us += us; if (us > mx_us) mx_us = us; if (us >= 1000u) n_big++;
            if (s3d_done_at > now0) n_queued++;
            rop_n[rop]++;
        }
        if (now0 - t0 >= 1000000ull * tsc_per_us) {
            UINT32 r1 = 0, r2 = 0;
            for (UINT32 r = 0; r < 256; r++) { if (rop_n[r] > rop_n[r1]) { r2 = r1; r1 = r; } else if (r != r1 && rop_n[r] > rop_n[r2]) r2 = r; }
            serial_printf("[S3D-stat] 1 s: 명령 %u (CPU 공급 %u · 화면→화면 %u · 채움 %u) · 픽셀 %u · 모델 바이트 %u · 바쁨 %u us (최대 %u · 1 ms+ %u · 줄 섬 %u) · x_mul %d · ROP %02x×%u %02x×%u\n",
                          n, n_ids, n_ss, n_fill, px_sum, b, busy_us, mx_us, n_big, n_queued, (INT64)x_mul,
                          (UINT64)r1, (UINT64)rop_n[r1], (UINT64)r2, (UINT64)rop_n[r2]);
            t0 = now0; n = n_ids = n_fill = n_ss = b = busy_us = mx_us = n_big = n_queued = px_sum = 0;
            for (UINT32 r = 0; r < 256; r++) rop_n[r] = 0;
        }
    }
    if (op == S3D_CMD_BITBLT && (cmd & S3D_CMD_IDS)) { s3v_engine_done(); return; }   /* CPU-fed: done with its last write */
    {   /* ★S3D_BUSY — 엔진 시간 모델 켜기 (기본 끔 · 2026-11-10 사용자 «일단 한번 빼 보자»): Windows 작업 전체가 실기보다 느린 지금은
         *   엔진이 게스트 시간 0 으로 끝나는 쪽이 체감에 낫다 (Trio64 · Cirrus 도 0).  끄면 명령은 즉시 끝나 바쁨 비트도 안 서고
         *   §s3d-prog 대기열 · §s3d-fifo 칸도 생기지 않는다.  켰을 때만 위 모델 (340 MB/s).  DH4PK 오프닝 스크롤 떨림 (이 모델을
         *   넣은 이유 — 위 머리말) 이 돌아오는지 사용자 확인 중. */
        static int on = -1;
        if (on < 0) { const char *e = getenv("S3D_BUSY"); on = (e && e[0] == '1'); }
        if (!on) { s3v_engine_done(); return; }
    }
    if (!dur) { s3v_engine_done(); return; }
    UINT64 now   = guest_now();
    UINT64 start = (s3d_done_at > now) ? s3d_done_at : now;
    s3d_done_at  = start + dur;
    s3d_done_owed = TRUE;
    if (s3d_done_timer < 0) {
        UINT64 us = (s3d_done_at - now + tsc_per_us - 1u) / tsc_per_us;
        s3d_done_timer = timer_register_bsp(s3d_done_fire, NULL, us ? us : 1u);
        if (s3d_done_timer < 0) {                                   /* wheel full — finish at once, loudly */
            serial_printf("[S3D] §s3d-busy: no timer slot, completing inline\n");
            s3d_done_at = 0; s3d_done_owed = FALSE; s3v_engine_done();
        }
    }
}

/* ══ §s3d-prog — queued commands reach the VRAM in order, at the guest instant each one starts (2026-11-09, user
 * decision) ══════════════════════════════════════════════════════════════════════════════════════════════════
 * §s3d-busy alone carried every command out the moment it was written and only queued its completion time, so a
 * driver that issues a burst (the Win98 listview smooth scroll on ViRGE: ~40 screen copies in ~214 ms against
 * ~0.4 s of modelled engine time) showed the whole burst at once and then sat on the MM8504 busy bit for the rest
 * — «everything drawn, then frozen».  The real engine takes commands from its FIFO one after another, so the
 * picture changes command by command.  Now a screen-source BitBLT or a RECTFILL issued while the engine is still
 * busy is kept as a copy of the programmed 2D register file (vs.s3.d — the r* origin, colours, clip, pattern RAM
 * views; the engine itself never writes the programmed half back, so the copy is exactly what the FIFO would
 * hold) and executed when the command before it ends.  Its time is booked when it is queued, as before, so the
 * busy bit and the completion are unchanged.
 *   The queue is emptied at once (drawn now, time unchanged) before anything that must see its result or is not
 * modelled in it: a CPU-fed BitBLT (image data follows through the port), LINE / POLYGON, a 3D command, an engine
 * reset, a snapshot save.  A guest that reads the VRAM through the LFB while the engine is busy sees the partial
 * picture, as on the card; drivers wait for idle first, and idle is only reported once the queue is empty.
 *   Not modelled: the FIFO's depth.  The card holds 16 register writes (MM8504 b12-8, constant 16 here), which
 * would make the driver wait for free slots after a couple of commands; this queue takes S3D_Q_MAX commands and
 * draws the oldest early when it is full.  S3D_PROG=0 restores the draw-at-once behaviour. */
#define S3D_Q_MAX 1024u
typedef struct { UINT64 start; UINT32 writes; __typeof__(vs.s3.d) d; } s3d_q_ent_t;
static s3d_q_ent_t s3d_q[S3D_Q_MAX];
static UINT32 s3d_q_head, s3d_q_n;
static int    s3d_q_timer = -1;
static int    s3d_q_on = -1;
/* §s3d-fifo — the 16-slot command FIFO (MM8504 b12-8, DB019-B; ViRGE/DX 16).  An engine-register write made while
 * the engine is busy waits in the FIFO until the engine starts the command it belongs to; the free count the guest
 * polls is 16 minus those writes.  The driver waits on that count (S3VIRGE.DRV: MM8504 «and ah,1Fh / cmp ah,4 /
 * jl», MM850C «and ax,3C0h / cmp ax,200h / jl»), so its own clock — and Windows' — sees the engine's time, as on
 * the card.  A write into a full FIFO would stall the bus on the card; here it is only counted ([S3DQ] overflow).
 * S3D_FIFO=0 reports 16 free always (as before). */
static UINT32 s3d_fifo_pend;           /* writes in the FIFO: queued commands' writes + s3d_fifo_w */
static UINT32 s3d_fifo_w;              /* writes after the last queued command (its successor's, not yet triggered) */
static UINT32 s3d_fifo_over;
static int    s3d_fifo_on = -1;
static void s3d_q_exec_head(void)
{
    static __typeof__(vs.s3.d) live;                 /* the guest's register file as it stands now */
    s3d_q_ent_t *e = &s3d_q[s3d_q_head];
    live = vs.s3.d;
    vs.s3.d = e->d;
    s3d_q_head = (s3d_q_head + 1u) % S3D_Q_MAX; s3d_q_n--;
    s3d_fifo_pend -= e->writes < s3d_fifo_pend ? e->writes : s3d_fifo_pend;   /* §s3d-fifo — the engine took them */
    s3d_q_replay = TRUE;
    s3d_execute(-1, 0);
    s3d_q_replay = FALSE;
    vs.s3.d = live;
}
static void s3d_q_fire(void *arg, UINT64 sched);
static void s3d_q_arm(void)
{
    if (s3d_q_timer >= 0) { timer_unregister(s3d_q_timer); s3d_q_timer = -1; }
    if (!s3d_q_n) return;
    UINT64 now = guest_now(), at = s3d_q[s3d_q_head].start;
    UINT64 us = at > now ? (at - now + tsc_per_us - 1u) / tsc_per_us : 1u;
    s3d_q_timer = timer_register_bsp(s3d_q_fire, NULL, us ? us : 1u);
    if (s3d_q_timer < 0) {                                       /* wheel full — draw the rest now, loudly */
        serial_printf("[S3D] §s3d-prog: no timer slot, drawing the queue now\n");
        while (s3d_q_n) s3d_q_exec_head();
    }
}
static int s3d_q_log = -1;             /* S3D_Q_LOG=<n> — n lines of queue events (enqueue · run · drain); cmd/wh = the live register file */
static void s3d_q_note(const char *what, UINT32 n)
{
    if (s3d_q_log < 0) { const char *e = getenv("S3D_Q_LOG"); s3d_q_log = e ? atoi(e) : 0; }
    if (s3d_q_log <= 0) return;
    s3d_q_log--;
    UINT64 now = guest_now();
    serial_printf("[S3DQ] t=%u %s n=%u q=%u busy_left=%u us cmd=%08x wh=%ux%u\n", now / tsc_per_us, what, (UINT64)n,
                  (UINT64)s3d_q_n, s3d_done_at > now ? (s3d_done_at - now) / tsc_per_us : 0,
                  (UINT64)vs.s3.d.cmd_set, (UINT64)vs.s3.d.r_width + 1u, (UINT64)vs.s3.d.r_height);
}
static void s3d_q_run(BOOLEAN all)
{
    if (!s3d_q_n) return;
    UINT64 now = guest_now();
    UINT32 before = s3d_q_n;
    if (all) s3d_q_note("drain", s3d_q_n);
    while (s3d_q_n && (all || s3d_q[s3d_q_head].start <= now)) s3d_q_exec_head();
    if (!all && s3d_q_n != before) s3d_q_note("ran", before - s3d_q_n);
    if (s3d_q_n != before || !s3d_q_n) s3d_q_arm();
}
static void s3d_q_drain(void) { s3d_q_run(TRUE); }
static void s3d_q_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (s3d_q_timer >= 0) { timer_unregister(s3d_q_timer); s3d_q_timer = -1; }
    s3d_q_run(FALSE);
    if (s3d_q_n && s3d_q_timer < 0) s3d_q_arm();
}
static BOOLEAN s3d_q_try_enqueue(UINT32 cmd, INT32 x_mul)
{
    if (s3d_q_on < 0) { const char *e = getenv("S3D_PROG"); s3d_q_on = !(e && e[0] == '0'); }
    if (!s3d_q_on) return FALSE;
    s3d_q_run(FALSE);
    UINT64 now = guest_now();
    if (!s3d_q_n && s3d_done_at <= now) return FALSE;           /* engine idle: run it now */
    if (s3d_q_n == S3D_Q_MAX) s3d_q_exec_head();                 /* full: the oldest is drawn early */
    UINT64 start = s3d_done_at > now ? s3d_done_at : now;
    s3d_q_ent_t *e = &s3d_q[(s3d_q_head + s3d_q_n) % S3D_Q_MAX];
    e->start = start;
    e->writes = s3d_fifo_w; s3d_fifo_w = 0;                     /* §s3d-fifo */
    e->d = vs.s3.d;
    s3d_q_n++;
    s3d_engine_finish(cmd, x_mul);                               /* books its time: s3d_done_at moves on */
    s3d_q_note("queued", 1);
    if (s3d_q_n == 1) s3d_q_arm();
    return TRUE;
}
void s3v_engine_drain(void) { s3d_q_drain(); }
static void s3d_q_discard(void)
{
    if (s3d_q_timer >= 0) { timer_unregister(s3d_q_timer); s3d_q_timer = -1; }
    s3d_q_head = s3d_q_n = 0;
    s3d_fifo_pend = s3d_fifo_w = 0;
}
/* §s3d-fifo — settle the FIFO to «now» and return its free slots (0..16). */
static UINT32 s3d_fifo_free(void)
{
    if (s3d_fifo_on < 0) { const char *e = getenv("S3D_FIFO"); s3d_fifo_on = !(e && e[0] == '0'); }
    if (!s3d_fifo_on) return 16u;
    s3d_q_run(FALSE);
    if (!s3d_q_n && s3d_done_at <= guest_now()) {               /* idle engine: everything written is taken */
        s3d_fifo_pend = 0; s3d_fifo_w = 0;
    }
    return s3d_fifo_pend >= 16u ? 0u : 16u - s3d_fifo_pend;
}
/* An engine-register write: it takes a slot while the engine is busy. */
static void s3d_fifo_write(UINT32 off)
{
    if (s3d_fifo_free() == 16u && !s3d_q_n && s3d_done_at <= guest_now()) return;   /* idle: taken at once */
    if (!s3d_fifo_on) return;
    if (s3d_fifo_pend >= 16u) {
        s3d_fifo_over++;
        if (s3d_fifo_over <= 20 || !(s3d_fifo_over & (s3d_fifo_over - 1)))
            serial_printf("[S3DQ] overflow #%u: write %04x into a full FIFO (the card would stall the bus)\n",
                          (UINT64)s3d_fifo_over, (UINT64)off);
    }
    s3d_fifo_pend++; s3d_fifo_w++;
}

/* §ramdac-sig — RAMDAC signature analysis (DB019-B §8.7 3489-3580, SR18
 * 10041-10075, CR6E 11669-11682).  Per colour byte IN of every active pixel:
 *   Qnext[k-1] = XNOR(IN[k], Q[k]) for k = 1..7,
 *   Qnext[7]   = XNOR(XNOR(IN[0], Q[0]), XNOR(IN[3], Q[3])),
 * the signature is NOT Q.  SR18 b0 clocks it (each frame scanned out while it is set),
 * b1 low-high-low resets Q to 0, b2/b3/b4 low-high-low select red / green /
 * blue for CR6E.  IN = the displayed channel byte: exact for the book's black
 * test screen; how a 6-bit DAC entry widens to 8 bits is not stated.  Host-only.
 * (virgeres sig_*) */
UINT8  g_s3v_sig_q[3];
UINT8  g_s3v_sig_sel;
static UINT8 s3v_sig_step(UINT8 q, UINT8 in)
{
    UINT8 x = (UINT8)~(in ^ q);                     /* bitwise XNOR(IN, Q) */
    UINT8 nq = (UINT8)(x >> 1);                     /* Qnext[k-1] = x[k] */
    UINT8 b7 = (UINT8)(~((x & 1) ^ ((x >> 3) & 1)) & 1);
    return (UINT8)((nq & 0x7F) | (b7 << 7));
}
/* Clocking window in guest time: set on the SR18 b0 rise, closed on its fall.
 * A frame counts when its whole scan-out (frame top .. vertical sync start)
 * falls inside the window. */
UINT64 g_s3v_sig_on, g_s3v_sig_off;
/* Called by the raster scan-out once per frame, with the frame's active pixels. */
void s3v_sig_raster_frame(const surface_t *f, UINT64 top, UINT64 close)
{
    if (!g_s3v_sig_on || top < g_s3v_sig_on || close > g_s3v_sig_off || !f->pixels) return;
    for (UINT32 y = 0; y < f->used.h; y++) {
        const UINT32 *row = f->pixels + (UINTN)(f->used.y + y) * f->stride + f->used.x;
        for (UINT32 x = 0; x < f->used.w; x++) {
            UINT32 p = row[x];
            g_s3v_sig_q[0] = s3v_sig_step(g_s3v_sig_q[0], (UINT8)(p >> 16));
            g_s3v_sig_q[1] = s3v_sig_step(g_s3v_sig_q[1], (UINT8)(p >> 8));
            g_s3v_sig_q[2] = s3v_sig_step(g_s3v_sig_q[2], (UINT8)p);
        }
    }
}

/* Once per frame: vertical sync goes active. */
static void s3v_vsync_tick(void *arg, UINT64 sched)
{
    (void)arg;
    UINT32 vt, vrs, vre;
    vga_retrace_window(&vt, &vrs, &vre);
    if (vt >= 1000 && vt <= 100000 && s3v_vsync_timer >= 0) {
        timer_set_interval(s3v_vsync_timer, vt);
        s3v_vs_interval_tsc = (UINT64)vt * tsc_per_us;
    }
    if (sched && sched <= s3v_vs_applied) { s3v_vs_lazy_sync(); return; }   /* §vsync-lazy — 읽는 자리가 이미 적용했다 */
    if (sched) s3v_vs_applied = sched;
    s3v_vsync_apply(1);
}
/* 귀선 한 번의 상태 변화 (tick 과 `s3v_vsync_observe` 가 같이 쓴다) · n = 그동안 지난 귀선 수 (래치는 한 번이면 같고 ·
 * Voodoo3 의 스왑 장부는 귀선마다 센다 — §banshee-ovl) */
static void s3v_vsync_apply(UINT32 n)
{
    if (!vint_card()) { s3v_vs_lazy_sync(); return; }
    if (vga_card_is_banshee()) banshee_vsync(n);
    /* GD5446 interlaced (CR1A[0]): the vertical interrupt is generated only at
     * the end of odd fields (TRM 12273-12276; cl46res cr1a_ilace_irq). */
    static BOOLEAN odd_field;
    odd_field = !odd_field;
    BOOLEAN field_ok = !(vs.cirrus.active && (vs.CRTC.reg[0x1A] & 0x01)) || odd_field;
    if ((vs.CRTC.reg[0x11] & 0x10) && field_ok) s3v_vint_pending = TRUE;   /* armed latch catches it */
    /* ViRGE/DX MM81CC b7 Enable Register Load «is automatically cleared to 0
     * after being set» — at the VSYNC that loads (delta 2194-2213; virgeres
     * mm81cc_b7_clr). */
    if (s3v_is_virge()) vs.s3.str_buffer_ctrl &= ~0x80u;
    if (vga_s3_is_trio64()) vs.s3.accel.subsys_stat |= 0x01;  /* 42E8 VSY INT */
    else if (s3v_is_virge()) s3_subsys_stat |= 0x01;          /* VSY */
    s3v_irq_update();
}

/* DBG_CLASSES=OVL: streams-block register traffic, in order, with the shared tick
 * stamp.  The overlay is programmed as a SEQUENCE (chroma key, format, buffer
 * address, size, then blend-enable); a per-frame snapshot of the end state
 * cannot show where a setup that never finishes gives up. */
static void s3_str_trace(const char *dir, UINT32 off, UINT32 val, UINT32 size)
{
    static UINT32 n;   /* DBG_CLASSES=OVL */
    if (!debug_class_is_on(DBG_CLS_OVL) || n >= 3000u) return;
    n++;
    serial_printf("[STR%s] t=%d off=%04x val=%08x sz=%d\n",
                  dir, (UINT64)pic_debug_tick(), (UINT64)off, (UINT64)val, (UINT64)size);
}

/*
 * Streams-processor register write — the ONE place a streams register is
 * decoded (86Box s3_virge_mmio_write_l cases 0x8180-0x81fc).
 *
 * It is a function and not an inline switch because the snapshot load path
 * calls it too.  A payload carries the RAW register; letting the load assign
 * the decoded halves itself would put a second copy of every formula in the
 * tree, and the two would drift silently — the class of bug where save and
 * load each re-derive a field their own way and the machine comes back subtly
 * different (feedback_verify_paths_no_guest_can_reach).  One writer, one
 * formula, both callers.
 *
 * Returns TRUE if `reg` is a streams register we decode.
 */
/* MM81E8 bits 15-13 (ViRGE/DX vertical filter / line-frame indicator controls,
 * delta 2214-2227).  vs.s3.str_dda_v holds the sign-extended 12-bit accumulator
 * the renderer wants; these bits live beside it. */
static UINT32 s3_81e8_dx;

static void s3_note_str_sa(void)
{
    UINT32 b = (vs.s3.str_buffer_ctrl & 1) ? vs.s3.str_pri_fb1 : vs.s3.str_pri_fb0;
    vga_raster_note_edge(VGA_EDGE_S3_STR_SA, &b, sizeof b);
}

static BOOLEAN s3_streams_write(UINT32 reg, UINT32 value)
{
    switch (reg) {
    /* Registers the renderer never interprets — stored raw so the driver's
     * read-modify-write round-trips (S3VIRGE.DRV does exactly that). */
    case 0x8194: vs.s3.str_chroma_upper = value; return TRUE;
    case 0x81dc: vs.s3.str_overlay_ctrl = value; return TRUE;
    case 0x81ec: vs.s3.str_fifo_ctrl    = value; return TRUE;
    case 0x81f0: vs.s3.str_pri_start    = value; return TRUE;

    /* ---- PRIMARY stream.  With CR67[3:2]=11 these, not the CRTC, say where
     * scan-out starts and how wide the raster is (see s3_decode_mode). ---- */
    case 0x8180: vs.s3.str_pri_ctrl    = value; return TRUE;
    /* §str-sa-latch — the primary stream's start address is a FRAME edge, like
     * the CRTC start (86Box: the 81C0/81C4/81CC writes recompute memaddr_latch,
     * which svga_poll loads into memaddr only at the frame boundary).  A
     * DirectDraw flip (DH4PK opening scroll: 81C0 = 0 / 96000 written at any
     * scan line) used to switch buffers mid-scan — the scroll tore at a line
     * that crawled up the screen.  Each write notes the effective base. */
    case 0x81c0: vs.s3.str_pri_fb0     = value & (vs.memsize ? vs.memsize - 1 : 0x7fffff); s3_note_str_sa(); return TRUE;
    case 0x81c4: vs.s3.str_pri_fb1     = value & (vs.memsize ? vs.memsize - 1 : 0x7fffff); s3_note_str_sa(); return TRUE;
    case 0x81c8: vs.s3.str_pri_stride  = value & 0xfff; return TRUE;
    case 0x81cc: vs.s3.str_buffer_ctrl = value; s3_note_str_sa(); return TRUE;
    case 0x81f4: vs.s3.str_pri_size = value;
                 vs.s3.str_pri_w = (UINT16)((value >> 16) & 0x7ff);
                 vs.s3.str_pri_h = (UINT16)(value & 0x7ff); return TRUE;

    /* ---- SECONDARY stream (video overlay) ---- */
    case 0x8184: vs.s3.str_chroma_ctrl = value; return TRUE;
    /* ★The sign bit of these scale factors sits one bit ABOVE the mask, not at
     * the top of it.  We used to test the top bit of the masked value, which
     * reads K1 and the DDA accumulators as 11-bit and K2 as 10-bit — the four
     * sites were self-consistent, so nothing pointed at them until the
     * exchange put our decoded value next to the reference's.
     *
     * Three things say the wider reading is the register and ours was a
     * porting slip.  (1) The MASKS we already carry are 0x7ff and 0x3ff; a
     * field whose sign bit is inside its own mask leaves the top mask bit
     * meaning two things at once, while a sign one bit above makes mask and
     * width agree — 12 bits for K1/DDA, 11 for K2.  (2) That ASYMMETRY is a
     * layout fact, not a coding convention: an invented rule would have given
     * both the same shape.  (3) The DDA is programmed as K1 = source_width - 1,
     * so anything wider than 1024 pixels sets the disputed bit — under the old
     * reading a 1280-wide source's scale factor decoded as a large negative.
     *
     * No datasheet on hand, so this is inference, not a quotation; it is safe
     * to act on because nothing outside this file reads the decoded values yet
     * (secondary-stream scaling is not implemented), so the change is visible
     * only in register read-back and the snapshot payload. */
    case 0x8190: vs.s3.str_sec_ctrl = value;           /* sdif = [26:24] */
                 { INT32 v = value & 0x7ff; if (value & 0x800) v |= ~0x7ff; vs.s3.str_dda_h = v; } return TRUE;
    case 0x8198: vs.s3.str_sec_filter = value; return TRUE;
    case 0x81a0: vs.s3.str_blend_ctrl = value; return TRUE;
    case 0x81d0: vs.s3.str_sec_fb0 = value & (vs.memsize ? vs.memsize - 1 : 0x3fffff); return TRUE;
    case 0x81d4: vs.s3.str_sec_fb1 = value & (vs.memsize ? vs.memsize - 1 : 0x3fffff); return TRUE;
    case 0x81d8: vs.s3.str_sec_stride = value & 0xFFFu; return TRUE;   /* b11-0, b31-12 reserved (14899-14910) */
    /* Sign bit one above the mask — see the note at case 0x8190. */
    case 0x81e0: { INT32 v = value & 0x7ff; if (value & 0x800) v |= ~0x7ff; vs.s3.str_k1_v = v; return TRUE; }
    case 0x81e4: { INT32 v = value & 0x3ff; if (value & 0x400) v |= ~0x3ff; vs.s3.str_k2_v = v; return TRUE; }
    case 0x81e8: { INT32 v = value & 0x7ff; if (value & 0x800) v |= ~0x7ff; vs.s3.str_dda_v = v;
                   s3_81e8_dx = value & 0xE000u; return TRUE; }
    case 0x81f8: vs.s3.str_sec_start = value;
                 vs.s3.str_sec_x = (UINT16)((value >> 16) & 0x7ff);
                 vs.s3.str_sec_y = (UINT16)(value & 0x7ff); return TRUE;
    case 0x81fc: vs.s3.str_sec_size = value;
                 vs.s3.str_sec_w = (UINT16)((value >> 16) & 0x7ff);
                 vs.s3.str_sec_h = (UINT16)(value & 0x7ff); return TRUE;
    default: return FALSE;
    }
}


/*
 * §mmio-owner — WHICH register file answers at the MMIO window.
 *
 * The window is at the same address on both parts, but what sits behind it is
 * not the same hardware: a ViRGE answers with the S3D blitter plus the streams
 * processor (this file), a Trio64 with the legacy Enhanced Commands engine the
 * ViRGE dropped (s3_accel.c).  They are different register files that happen
 * to share an aperture.
 *
 * Split on the CARD, not on the offset.  The two decodes do not collide today
 * (the packed image ends at 0x816E, the ViRGE's streams block starts at
 * 0x8180), but that is an accident of layout: the question an access actually
 * poses is "which chip am I talking to", and answering it by address would
 * quietly mis-route the first time either file grew.
 */
static BOOLEAN s3_mmio_is_legacy_engine(void)
{
    return vga_s3_is_trio64();
}

/* §rb-shadow — registers the spec defines as read/write that no part of our
 * device acts on yet: the 2D line (A96C-A97C) and polygon (AD68-AD7C) walker
 * inputs (we draw neither command), the command-DMA base (MM8590) and the DDC
 * serial port (MMFF20).  They must still read back what was written (DB019-B;
 * virgerb).  Host-only on purpose — vs.s3 is serialized as a raw struct head,
 * and growing it would cost every saved snapshot its lossless path; a restore
 * leaves these at 0, which no consumer reads. */
/* s3_lp_shadow is declared above s3d_execute: [0] = A96C..A97C (5 registers),
 * [1] = AD68..AD7C (6, AD68 first) — the line/polygon command inputs. */
static UINT32 s3_cmd_dma_base;         /* MM8590: b31-12 base, b1 buffer size */
static UINT32 s3_ddc_ctl;              /* MMFF20: b4 SPE, b1 SDW, b0 SCW */

/* Registers no part of our device acts on yet, at their DB019-B / ViRGE/DX
 * power-on defaults ("Undefined" → 0): colour adjust (DX), MPC FIFO/MIU/timeout
 * control, the MPC DMA read window, DX scratch + wakeup, video/command DMA
 * address/length/pointers, LPB control and window registers.  Triggers and
 * runtime-status registers (MM8588/859C enables, FF04 status, FF18 data, the
 * FF40 output FIFO) are deliberately NOT here — storing them would pretend an
 * action happened.  ★MM8208 used to read all-ones, matching 86Box; S3VIRGE.DRV
 * reads it, and the chip answers its stored value (power-on 0808h). */
static struct { UINT16 off; UINT32 v; } s3_rb_regs[] = {
    { 0x819C, 0 },
    { 0x8200, 0x00010400u }, { 0x8208, 0x00000808u }, { 0x820C, 0x08080810u },
    { 0x8220, 0 }, { 0x8224, 0 },
    { 0x8508, 0 }, { 0x8510, 0 },
    /* MM8204 MIU control (DB019-B 15300-15349, power-on 0); MM8588 / MM859C —
     * the video / command DMA enables read back what was written (15862-15881,
     * 15988-16005; virgeres vdma_en_rd0 · cdma_en_rd0 · mm8204_rw). */
    { 0x8204, 0 }, { 0x8588, 0 }, { 0x859C, 0 },
    { 0x8580, 0 }, { 0x8584, 0 }, { 0x8594, 0 }, { 0x8598, 0 },
    { 0xFF00, 0 }, { 0xFF08, 0 }, { 0xFF0C, 0 }, { 0xFF10, 0 }, { 0xFF14, 0 },
    { 0xFF1C, 0 }, { 0xFF24, 0 }, { 0xFF28, 0 }, { 0xFF2C, 0 }, { 0xFF34, 0 },
};
static UINT32 *s3_rb_slot(UINT32 off)
{
    for (UINTN i = 0; i < sizeof s3_rb_regs / sizeof s3_rb_regs[0]; i++)
        if (s3_rb_regs[i].off == off) return &s3_rb_regs[i].v;
    return NULL;
}

/* §cmd-dma — the S3d command DMA channel (DB019-B §15.6.2 7424-7477, §23.2
 * 15895-16005).  A 4K/64K circular buffer at MM8590; while MM859C CDE = 1 and
 * the bus master enable PCI04 b2 = 1 (16800-16802), doublewords are fetched from
 * the read pointer MM8598 up to the write pointer MM8594, RP advancing per
 * doubleword.  Each update begins with a header: b15-0 doubleword count,
 * b29-16 register offset >> 2, b31 = 1 image data (fed to the image transfer
 * port).  Synchronous: run on every pointer/enable change.  The block in
 * progress is host-only, like the rest of §rb-shadow. (virgeres cdma_*) */
static UINT32  s3v_cdma_left, s3v_cdma_reg;
static BOOLEAN s3v_cdma_img;
void s3v_cmd_dma_run(void)
{
    static int busy;
    UINT32 *en = s3_rb_slot(0x859C), *wp = s3_rb_slot(0x8594), *rp = s3_rb_slot(0x8598);
    if (busy || !s3v_is_virge() || !(*en & 1u)) return;
    { pci_device_t *pd = vga_device_pci();
      if (pd && !(pci_cfg_read16(pd->config, PCI_COMMAND) & PCI_CMD_BUS_MASTER)) return; }
    BOOLEAN big = (s3_cmd_dma_base & 0x02u) != 0;
    UINT32 msk  = big ? 0xFFFCu : 0x0FFCu;
    UINT32 base = s3_cmd_dma_base & (big ? 0xFFFF0000u : 0xFFFFF000u);
    UINT32 r = *rp & msk, w = *wp & msk;
    busy = 1;
    for (UINT32 n = 0; r != w && n <= msk; n++) {
        UINT32 d = mem_read32(base | r);
        r = (r + 4u) & msk;
        *rp = r;
        if (!s3v_cdma_left) {
            s3v_cdma_left = d & 0xFFFFu;
            s3v_cdma_reg  = ((d >> 16) & 0x3FFFu) << 2;
            s3v_cdma_img  = (d >> 31) != 0;
            continue;
        }
        s3v_cdma_left--;
        if (s3v_cdma_img) s3_mmio_write(NULL, 0, d, 4);
        else { s3_mmio_write(NULL, s3v_cdma_reg, d, 4); s3v_cdma_reg += 4u; }
    }
    busy = 0;
}

/* The S3d 3D register file (B000-BFFF) and the colour pattern RAM (A000-A1FF)
 * as the guest wrote them.  We do not run the 3D engine yet, so the 3D file is
 * only stored; the pattern RAM's three per-format views (vs.s3.d.pattern_*)
 * cannot be inverted, so the raw RAM is kept beside them for readback. */
static UINT32 s3_3d_regs[0x1000 / 4];
static UINT32 s3_pat_ram[0x200 / 4];

/* §s3d-3d — a write landed in the 3D register file (already stored).
 * The 3D line unit (B0D4-B17C) and the triangle unit (B4D4-B57C) share the
 * registers of the same mnemonic — Z_BASE, DEST_BASE, CLIP_L_R/T_B,
 * DEST_SRC_STR, Z_STRIDE, FOG_CLR … CMD_SET — at both addresses (DB019-B
 * 11760-11765), so the B0D4-B100 and B4D4-B500 views mirror each other (86Box
 * keeps one copy too; the 2D A4xx file stays separate, as there).  Then the
 * trigger: CMD_SET with AE=0, or the unit's last register (B17C line / B57C
 * triangle) with AE=1 (13230-13243).  Our engine is synchronous, so the
 * command finishes here and the done/FIFO-empty sources rise (§virge-irq). */
static void s3d_3d_written(UINT32 off)
{
    UINT32 i = (off - 0xB000) >> 2;
    if (off >= 0xB0D4 && off <= 0xB100) s3_3d_regs[i + (0x400 >> 2)] = s3_3d_regs[i];
    if (off >= 0xB4D4 && off <= 0xB500) s3_3d_regs[i - (0x400 >> 2)] = s3_3d_regs[i];
    UINT32 cmd = (off < 0xB400) ? s3_3d_regs[0x100 >> 2] : s3_3d_regs[0x500 >> 2];
    int f = s3d_3d_should_fire(off, s3_3d_regs[i], cmd);
    if (!f || !vs.memory || !vs.memsize) return;
    if (debug_class_is_on(DBG_CLS_S3D)) {
        /* DBG_CLASSES=S3D: each distinct 3D command word once, with the
         * destination / Z / texture setup that decides where it lands. */
        static UINT32 seen3[128], nseen3, total3;
        const UINT32 *u = (f == 1) ? &s3_3d_regs[0x400 >> 2] : s3_3d_regs;
        total3++;
        UINT32 k;
        UINT32 key3 = cmd ^ (s3_3d_regs[0x508 >> 2] & 0x80000000u ? 0x8000u : 0u) ^ ((UINT32)f << 30);
        for (k = 0; k < nseen3 && seen3[k] != key3; k++) ;
        if (k == nseen3 && nseen3 < 128) {
            seen3[nseen3++] = key3;
            serial_printf("[S3D3] #%u %s cmd=%08x zbase=%x dbase=%x clipLR=%x clipTB=%x "
                          "str=%x zstr=%x tbase=%x tbdr=%x b504=%x b508=%x\n",
                          (UINT64)total3, f == 1 ? "tri" : "line", (UINT64)cmd,
                          (UINT64)u[0xD4 >> 2], (UINT64)u[0xD8 >> 2], (UINT64)u[0xDC >> 2],
                          (UINT64)u[0xE0 >> 2], (UINT64)u[0xE4 >> 2], (UINT64)u[0xE8 >> 2],
                          (UINT64)u[0xEC >> 2], (UINT64)u[0xF0 >> 2],
                          (UINT64)s3_3d_regs[0x504 >> 2], (UINT64)s3_3d_regs[0x508 >> 2]);
        }
    }
    s3d_q_drain();                                             /* §s3d-prog — 2D queue before the 3D command */
    if (f == 1) s3d_3d_execute(s3_3d_regs, vs.memory, vs.memsize - 1u);
    else        s3d_3d_execute_line(s3_3d_regs, vs.memory, vs.memsize - 1u);
    s3v_engine_done();
}

static UINT32 *s3_lp_slot(UINT32 off)
{
    if (off >= 0xA96C && off <= 0xA97F) return &s3_lp_shadow[0][(off - 0xA96C) >> 2];
    if (off >= 0xAD68 && off <= 0xAD7F) return &s3_lp_shadow[1][(off - 0xAD68) >> 2];
    return NULL;
}

/* MMFF20 (§24 "Serial Port Register").  The lines are open-collector: we pull one
 * low only with SPE=1 and its write bit 0; SDA is also wired-AND with the monitor
 * (ddc.c).  Bits 12-8 mirror bits 4-0. */
static void s3_ddc_written(void)
{
    UINT32 w   = s3_ddc_ctl & 0x13u;
    /* SPE is the ViRGE book's (DB019-B); the Trio64 has no spec, and 86Box drives regardless. */
    BOOLEAN en = (w & 0x10u) != 0 || vga_s3_is_trio64();
    ddc_lines(!en || (w & 1u), !en || (w & 2u));
}
static UINT32 s3_ddc_read(void)
{
    UINT32 w   = s3_ddc_ctl & 0x13u;
    UINT32 scr = ddc_scl_in() ? 1u : 0u;
    UINT32 sdr = ddc_sda_in() ? 1u : 0u;
    UINT32 lo  = w | (scr << 2) | (sdr << 3);
    return lo | ((lo & 0x1Fu) << 8);
}

/* The Trio64 reaches the same port through its Enhanced Commands file (s3_accel.c). */
UINT32 s3_ddc_port_read(void) { return s3_ddc_read(); }
void   s3_ddc_port_write(UINT32 off, UINT32 value, UINT32 size)
{
    UINT32 sh = (off & 3u) * 8u;
    UINT32 m  = (size >= 4) ? 0xFFFFFFFFu : (((1u << (size * 8)) - 1u) << sh);
    s3_ddc_ctl = (s3_ddc_ctl & ~m) | ((value << sh) & m);
    s3_ddc_written();
}

/* 2D register file readback, A400 view (A8xx/ACxx fold onto it).  Rebuilt
 * from the decoded fields the engine uses, so a snapshot restore reads back
 * what it restored. */
static BOOLEAN s3d2_read(UINT32 idx, UINT32 *out)
{
    switch (idx) {
    case 0x0D4: *out = vs.s3.d.src_base;  return TRUE;
    case 0x0D8: *out = vs.s3.d.dest_base; return TRUE;
    case 0x0DC: *out = ((UINT32)vs.s3.d.clip_l << 16) | vs.s3.d.clip_r; return TRUE;
    case 0x0E0: *out = ((UINT32)vs.s3.d.clip_t << 16) | vs.s3.d.clip_b; return TRUE;
    case 0x0E4: *out = (vs.s3.d.dest_str << 16) | vs.s3.d.src_str;     return TRUE;
    case 0x0E8: *out = vs.s3.d.mono_pat_0; return TRUE;
    case 0x0EC: *out = vs.s3.d.mono_pat_1; return TRUE;
    case 0x0F0: *out = vs.s3.d.pat_bg_clr; return TRUE;
    case 0x0F4: *out = vs.s3.d.pat_fg_clr; return TRUE;
    case 0x0F8: *out = vs.s3.d.src_bg_clr; return TRUE;
    case 0x0FC: *out = vs.s3.d.src_fg_clr; return TRUE;
    case 0x100: *out = vs.s3.d.cmd_set;    return TRUE;
    case 0x104: *out = ((UINT32)vs.s3.d.r_width << 16) | vs.s3.d.r_height; return TRUE;
    case 0x108: *out = ((UINT32)vs.s3.d.rsrc_x  << 16) | vs.s3.d.rsrc_y;   return TRUE;
    case 0x10C: *out = ((UINT32)vs.s3.d.rdest_x << 16) | vs.s3.d.rdest_y;  return TRUE;
    }
    return FALSE;
}

static UINT32 s3_narrow(UINT32 v, UINT32 off, UINT32 size)
{
    v >>= (off & 3u) * 8u;
    if (size < 4) v &= (1u << (size * 8)) - 1u;
    return v;
}

/* Both windows (0xA0000 and linear_base+0x1000000) alias the same 64KB register file and register with
 * internal base 0 — so `off` is the offset within that file whichever window the access came through. */
static BOOLEAN s3v_mmio_decodes(UINT32 off);
JIT_ABI static UINT32 s3_mmio_read(void *ctx, UINT32 off, UINT32 size)
{

    if (!vga_pci_mem_on()) return 0xFFFFFFFFu >> (32u - 8u * size);   /* PCI04 b1 · 46E8 b3 */
    if (s3_mmio_is_legacy_engine()) return s3_accel_mmio_read(off, size);
    if (!s3v_mmio_decodes(off)) return 0xFFFFFFFFu >> (32u - 8u * size);

    /* VGA port alias (86Box: s3_virge_in(addr & 0x3ff)). */
    if (off >= 0x83B0 && off <= 0x83DF) {
        UINT16 port = (UINT16)(off & 0x3FF);
        UINT32 v = vga_port_read(port);
        if (size >= 2) v |= (UINT32)vga_port_read((UINT16)(port + 1)) << 8;
        if (size == 4) {
            v |= (UINT32)vga_port_read((UINT16)(port + 2)) << 16;
            v |= (UINT32)vga_port_read((UINT16)(port + 3)) << 24;
        }
        return v;
    }

    if (off == 0x8504 || off == 0x8505) {
        /* 86Box read_l case 0x8504: ret = 0xC000, then |= 0x3000 when idle
         * (0x1000 when busy) -> idle = 0xF000, busy = 0xD000.  The byte at
         * 0x8505 is the same field shifted down: 0xC0 | 0x30 = 0xF0 idle.
         *
         * Bits 12:8 are the FREE-FIFO-SLOT COUNT, not a flag — S3VIRGE.DRV
         * spins on exactly that:
         *      mov eax, fs:[8504] / and ah,1Fh / cmp ah,4 / jl <loop>
         * i.e. it waits for >= 4 free slots.  0xF000 gives ah&0x1F = 0x10 =
         * 16, which is precisely ViRGE/DX's fifo_slots_num; anything with
         * bit 12 clear reads as 0 free slots and hangs the driver forever. */
        s3v_vsync_observe();                   /* §vsync-lazy */
        /* §s3d-busy — bit 13 (0x20 in the 8505 byte) clears while the engine works (86Box: 0x1000 busy ·
         * 0x3000 idle).  The free-FIFO-slot field (bits 12-8) stays 16: the FIFO itself is not modelled. */
        BOOLEAN busy = s3d_busy_now();
        UINT32 fr = s3d_fifo_free();           /* §s3d-fifo — bits 12-8 */
        UINT32 hi = 0xC0u | (busy ? 0u : 0x20u) | (fr & 0x1Fu);
        UINT32 v = (off == 0x8505) ? hi
                 : (size == 1 ? s3_subsys_stat : ((hi << 8) | s3_subsys_stat));
        /* ViRGE/DX: bits 31-24 show the MM8508 scratch byte (delta 2934). */
        if (off == 0x8504 && size == 4) v |= *s3_rb_slot(0x8508) & 0xFF000000u;
#if DEBUG_S3_TRACE
        static UINT32 stat_logged;
        if (stat_logged < 12) {
            stat_logged++;
            serial_printf("[S3STAT] rd off=%04x size=%d -> %04x\n",
                          (UINT64)off, (UINT64)size, (UINT64)v);
        }
#endif
        return v;
    }

    /* ADVFUNC_CNTL readback + FIFO free-slot count (86Box read_w case 0x850c:
     *   ret = (advfunc_cntl & 0x3f) | (fifo_slots_num << 6)).
     * Bits 6-9 are a 4-BIT free-slot field.  S3VIRGE.DRV waits for the engine
     * FIFO to have >= 8 slots free before submitting:
     *   mov ax,es:[850C] / and ax,0x3C0 / cmp ax,0x200 / jl loop
     * The ViRGE/DX has fifo_slots_num = 8 (86Box: the S3_VIRGEDX default case;
     * only GX2 / Trio3D2X report 16).  8 << 6 = 0x200 satisfies the poll.
     * Reporting 16 overflowed the 4-bit field into bit 10, leaving bits 6-9 = 0
     * so the driver spun here forever (the MCIAVI playback hang).  Our 2D engine
     * completes synchronously, so all 8 slots are always free — a constant 8 is
     * the correct idle report.  advfunc_cntl is never written by the guest
     * (verified) so its readback is 0, matching 86Box. */
    if (off == 0x850C) { UINT32 fr = s3d_fifo_free(); return (s3v_advfunc & 0x13u) | ((fr < 8u ? fr : 8u) << 6); }   /* §s3d-fifo */
    if (off == 0x850D && size == 1) return 8u >> 2;

    /* Streams-processor registers are READ/WRITE on the chip (86Box
     * s3_virge_mmio_read_l cases 0x8180-0x81fc return the stored value).  Ours
     * used to fall through to the all-ones default, so S3VIRGE.DRV's read-
     * modify-write of these registers folded 0xFFFFFFFF into every field it
     * did not itself set: blend_ctrl came back as 0xf9ffffff / 0xfdffffff and
     * buffer_ctrl as 0xfffffff8 instead of clean field values.  Reconstruct
     * each register from the decoded state we keep, so a RMW round-trips.
     * (Byte/word reads extract from the dword — the chip is byte-addressable;
     * 86Box's narrow handlers answer 0xff there, which no driver relies on.) */
    if (off >= 0x8180 && off <= 0x81FF) {
        UINT32 reg = off & ~3u, v;
        switch (reg) {
        case 0x8180: v = vs.s3.str_pri_ctrl;    break;
        case 0x8184: v = vs.s3.str_chroma_ctrl; break;
        case 0x8190: v = vs.s3.str_sec_ctrl;    break;
        case 0x8198: v = vs.s3.str_sec_filter;  break;
        case 0x81a0: v = vs.s3.str_blend_ctrl;  break;
        case 0x81c0: v = vs.s3.str_pri_fb0;     break;
        case 0x81c4: v = vs.s3.str_pri_fb1;     break;
        case 0x81c8: v = vs.s3.str_pri_stride;  break;
        case 0x81cc: v = vs.s3.str_buffer_ctrl; break;
        case 0x81d0: v = vs.s3.str_sec_fb0;     break;
        case 0x81d4: v = vs.s3.str_sec_fb1;     break;
        case 0x81d8: v = vs.s3.str_sec_stride;  break;
        case 0x81e0: v = (UINT32)vs.s3.str_k1_v;  break;
        case 0x81e4: v = (UINT32)vs.s3.str_k2_v;  break;
        case 0x81e8: v = ((UINT32)vs.s3.str_dda_v & 0xFFFu) | s3_81e8_dx; break;
        case 0x819c: v = *s3_rb_slot(0x819C); break;
        /* Raw, not re-encoded from the decoded halves — 86Box answers the
         * stored dword here too (read_l cases 0x81f4-0x81fc), so a driver's
         * read-modify-write gets back the bits outside [26:16]/[10:0] it set. */
        case 0x81f4: v = vs.s3.str_pri_size;  break;
        case 0x81f8: v = vs.s3.str_sec_start; break;
        case 0x81fc: v = vs.s3.str_sec_size;  break;
        /* chroma_upper_bound / overlay_ctrl / fifo_ctrl / pri_start: not
         * interpreted by the renderer, shadowed only so RMW round-trips. */
        case 0x8194: v = vs.s3.str_chroma_upper; break;
        case 0x81dc: v = vs.s3.str_overlay_ctrl; break;
        case 0x81ec: v = vs.s3.str_fifo_ctrl;    break;
        case 0x81f0: v = vs.s3.str_pri_start;    break;
        default:     v = 0; break;
        }
        UINT32 sh = (off & 3u) * 8u;
        v >>= sh;
        if (size < 4) v &= (1u << (size * 8)) - 1u;
        s3_str_trace("R", off, v, size);
        return v;
    }

    /* §rb-shadow reads */
    {
        UINT32 *lp = s3_lp_slot(off & ~3u);
        if (lp) return s3_narrow(*lp, off, size);
        UINT32 *rb = s3_rb_slot(off & ~3u);
        /* ViRGE/DX MM8204 b30 «Reserved = 1» (delta 2273; virgeres mm8204_b30). */
        if (rb && (off & ~3u) == 0x8204) return s3_narrow(*rb | 0x40000000u, off, size);
        if (rb) return s3_narrow(*rb, off, size);
        if (off >= 0xB000 && off < 0xC000) return s3_narrow(s3_3d_regs[(off - 0xB000) >> 2], off, size);
        if (off >= 0xA000 && off < 0xA200) return s3_narrow(s3_pat_ram[(off - 0xA000) >> 2], off, size);
        if ((off & ~3u) == 0x8590) return s3_narrow(s3_cmd_dma_base, off, size);
        if ((off & ~3u) == 0xFF20) return s3_narrow(s3_ddc_read(), off, size);
    }
    if (off >= 0xA400 && off < 0xB000) {
        UINT32 v;
        if (s3d2_read(((off & ~3u) - 0xA400) % 0x400, &v)) return s3_narrow(v, off, size);
    }

    /* Undecoded registers read back all-ones, NOT zero: 86Box's three MMIO
     * read handlers all start `ret = 0xffffffff` (read_l line 1283, and the
     * byte/word equivalents) and only assign on a decoded case.  Returning 0
     * here is a real behavioural difference — S3VIRGE.DRV reads 0x8208, which
     * 86Box does not decode at all, and a 0 vs all-ones answer sends it down a
     * different path. */
    UINT32 ones = (size >= 4) ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u);
#if DEBUG_S3_TRACE
    UINT32 slot = (off >> 2) & 0x3FFF;
    if (s3_mmio_rd_logged[slot] < 3) {
        s3_mmio_rd_logged[slot]++;
        serial_printf("[S3MMIO] RD off=%04x size=%d -> %08x (undecoded)\n",
                      (UINT64)off, (UINT64)size, (UINT64)ones);
    }
#endif
    return ones;
}

/* §s3-srccopy8 — 이미지 전송의 흔한 모양 하나를 «줄 단위 복사» 로 (s3d_execute 를 원소마다 부르지 않는다).
 *
 * 공명전(koumei-s3virge) 실측: 벌크 바이트의 99.9 % 가 «BITBLT · CPU 데이터 · ROP CC(SRCCOPY) · 8bpp · 모노/투명 없음 ·
 * dword 정렬 · 양의 방향 · 원소 4 B» 였고, 원소 하나에 262 사이클(실행 시간의 14 %)이 들었다.  그 모양에서 s3d_execute 가
 * 하는 일은 «픽셀마다 소스 바이트를 목적지에 쓴다» 뿐이다 — ROP CC 는 소스 그대로, 8bpp 에 dword 원소면 부분 픽셀
 * (`data_left`)이 없고, 줄 끝에서 원소의 남은 비트를 버린다(ITA dword).  그래서 한 줄 = 남은 픽셀(w+1)을 복사하고
 * 소스는 dword 로 올림한 만큼 소비한다.  상태 갱신(좌표 · w · h · 계수기)은 원소 경로와 같다.
 * ★조건 밖(클립이 사각형을 자르거나 11 비트 좌표가 줄 안에서 감기는 경우 포함)은 전부 원소 경로 그대로다. */
static BOOLEAN s3d_srccopy8_ok(UINT32 esz)
{
    UINT32 cmd = vs.s3.d.cmd_set;
    if (esz != 4u)                                                        return FALSE;
    if ((cmd & S3D_CMD_MASK) != S3D_CMD_BITBLT)                           return FALSE;
    if ((cmd & (S3D_CMD_IDS | S3D_CMD_MS | S3D_CMD_TP)) != S3D_CMD_IDS)   return FALSE;
    if ((cmd & S3D_CMD_FORMAT_MASK) != 0u)                                return FALSE;   /* 8bpp */
    if ((cmd & S3D_CMD_ITA_MASK) < (2u << 10))                            return FALSE;   /* dword 정렬 */
    if ((cmd & (S3D_CMD_XP | S3D_CMD_YP)) != (S3D_CMD_XP | S3D_CMD_YP))   return FALSE;
    if (vs.s3.d.rop != 0xCCu || vs.s3.d.data_left_count)                  return FALSE;
    if (!vs.memory || !vs.memsize)                                        return FALSE;
    if ((UINT32)vs.s3.d.rdest_x + vs.s3.d.r_width > 0x7FFu)               return FALSE;   /* 줄 안에서 x 가 안 감긴다 */
    if (vs.s3.d.dest_x < 0 || vs.s3.d.w < 0 || (UINT32)vs.s3.d.dest_x + (UINT32)vs.s3.d.w > 0x7FFu) return FALSE;
    if ((cmd & S3D_CMD_HC) && vs.s3.d.h > 0) {                            /* 남은 사각형이 통째로 클립 안 */
        if ((INT32)vs.s3.d.rdest_x < (INT32)vs.s3.d.clip_l || (INT32)vs.s3.d.rdest_x + (INT32)vs.s3.d.r_width > (INT32)vs.s3.d.clip_r) return FALSE;
        if (vs.s3.d.dest_y < (INT32)vs.s3.d.clip_t || vs.s3.d.dest_y + vs.s3.d.h - 1 > (INT32)vs.s3.d.clip_b)                           return FALSE;
    }
    return TRUE;
}
/* 쓰기를 적용한다 — 또는 (`log_n` 이 있으면) 적용하지 않고 (주소, 값) 을 적는다 (자기 검사용). */
static void s3d_srccopy8_run(const UINT8 *src, UINT32 len, UINT32 *log_addr, UINT8 *log_val, UINT32 *log_n)
{
    UINT32 pos = 0, px = 0;
    while (pos < len && vs.s3.d.h) {                                      /* h == 0 뒤의 원소는 원소 경로에서도 무동작 */
        UINT32 P    = (UINT32)vs.s3.d.w + 1u;                             /* 이 줄에 남은 픽셀 */
        UINT32 need = (P + 3u) & ~3u;                                     /* 이 줄이 먹는 바이트 (dword 올림) */
        UINT32 avail = len - pos;                                         /* 4 의 배수 */
        BOOLEAN row_end = (BOOLEAN)(avail >= need);
        UINT32 n    = row_end ? P : avail;                                /* 줄이 안 끝나면 avail < P */
        UINT32 addr = vs.s3.d.dest_base + (UINT32)vs.s3.d.dest_x + (UINT32)vs.s3.d.dest_y * vs.s3.d.dest_str;
        if (log_n) {
            for (UINT32 i = 0; i < n; i++) { log_addr[*log_n] = (addr + i) % vs.memsize; log_val[*log_n] = src[pos + i]; (*log_n)++; }
        } else {
            UINT32 a = addr % vs.memsize;
            if (a + n <= vs.memsize) __builtin_memcpy(vs.memory + a, src + pos, n);
            else for (UINT32 i = 0; i < n; i++) vs.memory[(addr + i) % vs.memsize] = src[pos + i];
        }
        px += n;
        if (row_end) {
            pos += need;
            vs.s3.d.src_x  = vs.s3.d.rsrc_x;  vs.s3.d.dest_x = vs.s3.d.rdest_x;  vs.s3.d.w = vs.s3.d.r_width;
            vs.s3.d.src_y++;                  vs.s3.d.dest_y++;                  vs.s3.d.h--;
            vs.s3.d.data_left_count = 0;
        } else {
            pos = len;
            vs.s3.d.w     -= (INT32)n;
            vs.s3.d.src_x  = (vs.s3.d.src_x  + (INT32)n) & 0x7FF;
            vs.s3.d.dest_x = (vs.s3.d.dest_x + (INT32)n) & 0x7FF;
        }
    }
    if (log_n) return;
    g_s3_imgport_writes += len / 4u;
    g_s3_px_writes += px;
}

/* §mmio-bulk — 이미지 전송 포트(off < 0x8000) 전용 벌크 라이터.
 *
 * s3_mmio_write() 의 그 가지와 «한 원소씩 똑같은 일» 을 하되, 영역 조회와 앞쪽
 * 디코드 체인을 런당 한 번으로 접는다.  픽셀 작업(s3d_execute)은 그대로다.
 *
 * ★조금이라도 의미가 달라질 수 있는 경우는 전부 FALSE 로 사양한다:
 *   · 레거시(Trio64) 엔진이 이 창을 갖고 있으면 — 그쪽은 s3_accel_mmio_write 다.
 *   · 런이 0x8000 을 넘으면 — 뒤쪽은 스트림/2D 레지스터 파일이라 완전히 다르다.
 *   · esz 가 1/2/4 가 아니거나 len 이 esz 의 배수가 아니면.
 * ★MS(모노 소스) 비트는 «원소마다» 다시 읽는다 — s3d_execute 가 명령을 끝내면서
 *   cmd_set 을 바꿀 수 있고, 원소 경로도 매번 다시 읽기 때문이다. */
static BOOLEAN s3_mmio_write_bulk(void *ctx, UINT32 off, const UINT8 *src, UINT32 len, UINT32 esz)
{
    if (esz != 1u && esz != 2u && esz != 4u) return FALSE;
    if (!len || (len % esz) != 0u)           return FALSE;
    if (s3_mmio_is_legacy_engine())          return FALSE;

    if (off >= 0x8000u || (UINT64)off + len > 0x8000u) return FALSE;
    if (!vga_pci_mem_on()) return TRUE;                     /* PCI04 b1: dropped */

    if (s3d_srccopy8_ok(esz)) {                                           /* §s3-srccopy8 */
        s3d_srccopy8_run(src, len, (UINT32 *)0, (UINT8 *)0, (UINT32 *)0);
        return TRUE;
    }

    for (UINT32 i = 0; i < len; i += esz) {
        UINT32 value = 0;
        for (UINT32 b = 0; b < esz; b++)
            value |= (UINT32)src[i + b] << (b * 8);

        g_s3_imgport_writes++;
        UINT32 v = value;
        if (vs.s3.d.cmd_set & S3D_CMD_MS) {
            if (esz == 4)
                v = ((value & 0xFF000000u) >> 24) | ((value & 0x00FF0000u) >> 8)
                  | ((value & 0x0000FF00u) <<  8) | ((value & 0x000000FFu) << 24);
            else if (esz == 2)
                v = (((value >> 8) & 0xFFu) | ((value & 0xFFu) << 8)) << 16;
        }
        s3d_execute((INT32)(esz * 8), v);
    }
    return TRUE;
}

/* ViRGE MMIO decode gates: PCI04 b1 (memory space, DB019-B 16796-16798);
 * the S3d register file A000-BFFF only with CR40 b0 (Appendix B.4 18028-18031,
 * 10704-10712); the RAMDAC alias 83C6-83C9 only with CR65 b2 = 0 — §8.3
 * (3482-3487) «CR65_2 must be cleared to 0 to enable» against the register
 * page's «1 = enabled» (11394-11398): §8.3 is taken, it is the reading under
 * which «the BIOS should program this bit to 0 after each reset» enables it.
 * (virgeres pci04_mem_mmio · cr40_gate · cr65_b2_gate) */
static BOOLEAN s3v_mmio_decodes(UINT32 off)
{
    if (!vga_pci_mem_on()) return FALSE;
    if (vga_s3_is_trio64()) return TRUE;
    if (off >= 0xA000 && off < 0xC000 && !(vs.s3.crtc[0x40] & 0x01)) return FALSE;
    if (off >= 0x83C6 && off <= 0x83C9 && (vs.s3.crtc[0x65] & 0x04)) return FALSE;
    return TRUE;
}

JIT_ABI static void s3_mmio_write(void *ctx, UINT32 off, UINT32 value, UINT32 size)
{

    if (!vga_pci_mem_on()) return;                                      /* PCI04 b1 · 46E8 b3 */
    if (s3_mmio_is_legacy_engine()) { s3_accel_mmio_write(off, value, size); return; }
    if (!s3v_mmio_decodes(off)) return;
    if (off >= 0xA000 && off < 0xC000) s3d_fifo_write(off);            /* §s3d-fifo — engine registers */

    if (off >= 0x83B0 && off <= 0x83DF) {
        UINT16 port = (UINT16)(off & 0x3FF);
        vga_port_write(port, (UINT8)(value & 0xFF));
        if (size >= 2) vga_port_write((UINT16)(port + 1), (UINT8)(value >> 8));
        if (size == 4) {
            vga_port_write((UINT16)(port + 2), (UINT8)(value >> 16));
            vga_port_write((UINT16)(port + 3), (UINT8)(value >> 24));
        }
        return;
    }

    /* MM850C ADVFUNC_CNTL (DB019-B §22): b0 enhanced enable (ORed with CR66
     * b0), b1 read-DMA reset, b4 linear addressing enable (ORed with CR58 b4 —
     * §lfb-gate).  The rest of the dword is the FIFO status, read-only. */
    if ((off & ~3u) == 0x850C) {
        if (off == 0x850C) {
            s3v_advfunc = value & 0x13u;
            vbe_lfb_reeval();
        }
        return;
    }

    /* 86Box case 0x8504 (write): low byte is write-1-to-clear on the flags,
     * high byte is the interrupt-enable mask (subsys_cntl, unused here). */
    if (off == 0x8504) {
        /* bits 6-0 clear their status, bit 7 and 13-8 are the enables, 15-14
         * reset the engine (s3v_engine_reset). */
        s3_subsys_stat &= (UINT8)~(value & 0x7F);
        if (size >= 2 && ((value >> 14) & 3u) == 2u) s3v_engine_reset();   /* S3d RST = 10b */
        if (size >= 2) s3_subsys_cntl = (UINT16)(value & 0x3F80u);
        else           s3_subsys_cntl = (UINT16)((s3_subsys_cntl & ~0x80u) | (value & 0x80u));
        s3v_irq_update();
        return;
    }

    /* Streams processor — PRIMARY stream registers (86Box s3_virge_mmio_write
     * cases 0x8180/0x81c0-0x81f4).  Captured so the primary scan-out can follow
     * them when CR67[3:2]=11 (streams/overlay mode) — see s3_decode_mode.  Only
     * the primary plane is honoured for now (desktop renders correctly instead
     * of the VGA-fallback distortion); the secondary video overlay is TODO. */
    if (off >= 0x8180 && off <= 0x81FF) s3_str_trace("W", off, value, size);

    if (off >= 0x8180 && off <= 0x81FF && s3_streams_write(off, value)) return;

    /* §rb-shadow writes (dword registers; narrower writes merge in place) */
    {
        UINT32 *slot = s3_lp_slot(off & ~3u);
        if (!slot) slot = s3_rb_slot(off & ~3u);
        if (!slot && off >= 0xB000 && off < 0xC000) slot = &s3_3d_regs[(off - 0xB000) >> 2];
        UINT32 *dst  = slot ? slot
                     : ((off & ~3u) == 0x8590) ? &s3_cmd_dma_base
                     : ((off & ~3u) == 0xFF20) ? &s3_ddc_ctl : NULL;
        if (dst) {
            UINT32 sh = (off & 3u) * 8u;
            UINT32 m  = (size >= 4) ? 0xFFFFFFFFu : (((1u << (size * 8)) - 1u) << sh);
            *dst = (*dst & ~m) | ((value << sh) & m);
            if (dst == &s3_ddc_ctl) s3_ddc_written();
            /* The count register of a line (A97C) / trapezoid (AD7C) starts the
             * command under autoexecute (§15.4.4.3-4); without AE the CMD_SET
             * write does. */
            if (((off & ~3u) == 0xA97C || (off & ~3u) == 0xAD7C) && (vs.s3.d.cmd_set & S3D_CMD_AE))
                s3d_execute(-1, 0);
            if (off >= 0xB000 && off < 0xC000) s3d_3d_written(off & ~3u);
            if ((off & ~3u) == 0x8594 || (off & ~3u) == 0x859C) s3v_cmd_dma_run();   /* §cmd-dma */
            return;
        }
    }

    /* Image transfer port (0x0000-0x7FFF): CPU-to-screen pixel data.  86Box
     * feeds s3_virge_bitblt(virge, 8|16|32, val) by access width.
     *
     * Mono source is byte-swapped on the way in (86Box fifo_thread, the
     * FIFO_WRITE_WORD / FIFO_WRITE_DWORD cases).  The colour-expand path then
     * consumes bits MSB-first, so without the swap each 8-pixel group of a
     * glyph is drawn in the wrong order — which is exactly how Korean text
     * came out shredded while colour icons, which take the un-swapped path,
     * stayed clean. */
    /* The image transfer port: 100 0000-100 7FFF, and through the new MMIO
     * window also the alternate range 100 D000-100 EFFF (DB019-B 12325-12329;
     * virgeres altport_d000). */
    if (off < 0x8000 || (ctx == &s3_newmmio_ctx && off >= 0xD000 && off < 0xF000)) {
        g_s3_imgport_writes++;
        UINT32 v = value;
        if (vs.s3.d.cmd_set & S3D_CMD_MS) {
            if (size == 4)
                v = ((value & 0xFF000000u) >> 24) | ((value & 0x00FF0000u) >> 8)
                  | ((value & 0x0000FF00u) <<  8) | ((value & 0x000000FFu) << 24);
            else if (size == 2)
                v = (((value >> 8) & 0xFFu) | ((value & 0xFFu) << 8)) << 16;
        }
        s3d_execute((INT32)(size * 8), v);
        return;
    }

    /* 2D engine register file.  0xA4xx (BitBLT), 0xA8xx (line) and 0xACxx
     * (polygon) are three aliases of the same physical registers, so decode on
     * the low byte after folding the alias away. */
    if (off >= 0xA000 && off < 0xB000) {
        if (off < 0xA200) {                    /* colour pattern RAM, 8x8 */
            /* One dword fills every per-format view at once (86Box
             * s3_virge_mmio_write_fifo_l case 0xa000...0xa1fc): 4 adjacent
             * 8bpp cells, 2 16bpp cells, and 4 bytes scattered over the
             * 24bpp cells' colour channels.  Only dword writes reach the
             * engine FIFO on the reference too (its byte/word MMIO paths
             * misroute this range), so smaller sizes are dropped. */
            if (size == 4) {
                s3_pat_ram[(off - 0xA000) >> 2] = value;
                UINT32 x = off & 4;
                UINT32 y = (off >> 3) & 7;
                vs.s3.d.pattern_8[y * 8 + x]     = value & 0xFF;
                vs.s3.d.pattern_8[y * 8 + x + 1] = (value >> 8)  & 0xFF;
                vs.s3.d.pattern_8[y * 8 + x + 2] = (value >> 16) & 0xFF;
                vs.s3.d.pattern_8[y * 8 + x + 3] = (value >> 24) & 0xFF;

                x = (off >> 1) & 6;
                y = (off >> 4) & 7;
                vs.s3.d.pattern_16[y * 8 + x]     = value & 0xFFFF;
                vs.s3.d.pattern_16[y * 8 + x + 1] = value >> 16;

                UINT32 a = off & 0xFF;
                for (UINT32 xx = 0; xx < 4; xx++) {
                    x = ((a + xx) / 3) % 8;
                    y = ((a + xx) / 24) % 8;
                    UINT32 chan = ((a + xx) % 3) << 3;
                    UINT32 byte = xx << 3;
                    vs.s3.d.pattern_24[y * 8 + x] &= ~(0xFFu << chan);
                    vs.s3.d.pattern_24[y * 8 + x] |= ((value >> byte) & 0xFF) << chan;
                }
            }
            return;
        }
        /* 0xA4xx (BitBLT) / 0xA8xx (line) / 0xACxx (polygon) are three views of
         * one register file, spaced 0x400 apart — normalise to the 0xA400 view
         * so e.g. 0xA4D4, 0xA8D4 and 0xACD4 all decode as src_base, and
         * 0xA500/0xA900/0xAD00 all decode as CMD_SET. */
        if (off < 0xA400) return;              /* gap below the register file */
        UINT32 idx = (off - 0xA400) % 0x400;
        switch (idx) {
        case 0x0D4: vs.s3.d.src_base  = value & 0x7FFFF8; return;
        case 0x0D8: vs.s3.d.dest_base = value & 0x7FFFF8; return;
        case 0x0DC: vs.s3.d.clip_l = (UINT16)((value >> 16) & 0x7FF);
                    vs.s3.d.clip_r = (UINT16)(value & 0x7FF);  return;
        case 0x0E0: vs.s3.d.clip_t = (UINT16)((value >> 16) & 0x7FF);
                    vs.s3.d.clip_b = (UINT16)(value & 0x7FF);  return;
        case 0x0E4: vs.s3.d.dest_str = (value >> 16) & 0xFF8;
                    vs.s3.d.src_str  = value & 0xFF8;          return;
        case 0x0E8: vs.s3.d.mono_pat_0 = value; return;
        case 0x0EC: vs.s3.d.mono_pat_1 = value; return;
        case 0x0F0: vs.s3.d.pat_bg_clr = value; return;
        case 0x0F4: vs.s3.d.pat_fg_clr = value; return;
        case 0x0F8: vs.s3.d.src_bg_clr = value; return;
        case 0x0FC: vs.s3.d.src_fg_clr = value; return;
        case 0x100:                             /* CMD_SET */
            vs.s3.d.cmd_set = value;
            /* Without autoexecute the command fires on this write itself
             * (86Box line 1611); with it, the coordinate write triggers. */
            if (!(value & S3D_CMD_AE)) s3d_execute(-1, 0);
            return;
        case 0x104: vs.s3.d.r_width  = (UINT16)((value >> 16) & 0x7FF);
                    vs.s3.d.r_height = (UINT16)(value & 0x7FF);  return;
        case 0x108: vs.s3.d.rsrc_x = (UINT16)((value >> 16) & 0x7FF);
                    vs.s3.d.rsrc_y = (UINT16)(value & 0x7FF);    return;
        case 0x10C: vs.s3.d.rdest_x = (UINT16)((value >> 16) & 0x7FF);
                    vs.s3.d.rdest_y = (UINT16)(value & 0x7FF);
                    /* ★Fires ONLY under autoexecute.  Exactly one of the two
                     * registers starts the command, and which one is what the
                     * AE bit selects: with AE clear the CMD_SET write above
                     * fires, with AE set this coordinate write does (86Box
                     * case 0xa50c, `if (cmd_set & CMD_SET_AE)`).  Firing here
                     * unconditionally meant that a driver working WITHOUT
                     * autoexecute drew the same command TWICE — once when it
                     * programmed CMD_SET and again at the next coordinate
                     * write.  For a ROP that is not idempotent (XOR, the usual
                     * choice for rubber-band and caret drawing) the second
                     * pass undoes the first. */
                    if (vs.s3.d.cmd_set & S3D_CMD_AE) s3d_execute(-1, 0);
                    return;
        }
    }

#if DEBUG_S3_TRACE
    UINT32 slot = (off >> 2) & 0x3FFF;
    if (s3_mmio_wr_logged[slot] < 3) {
        s3_mmio_wr_logged[slot]++;
        serial_printf("[S3MMIO] WR off=%04x size=%d val=%08x\n",
                      (UINT64)off, (UINT64)size, (UINT64)value);
    }
#endif
    (void)size;
}

/* ================================================================== */
/* Snapshot — the two units that live at MMIO, not in an index space   */
/*                                                                     */
/* See s3_virge_snap.h for the exchange layout and why these need a    */
/* place of their own.  Nothing here is a second ledger: capture reads */
/* the stored register, apply pushes it back through the same          */
/* s3_streams_write() the guest's MMIO writes go through.              */
/*                                                                     */
/* (§s3d-prog: the 2D queue IS drained before a save — vga_snap_save_ */
/*  stream calls s3v_engine_drain — so what follows still holds.)      */
/* ★No queue to drain on this side, unlike the reference.  86Box runs  */
/*   its engine on two host threads (a FIFO thread and a 3D render     */
/*   ring) so a save can catch the register file describing a moment   */
/*   the VRAM has not reached yet; ours executes each command inside   */
/*   the faulting write, so the register file and the VRAM are always  */
/*   the same instant.  That is why the accessor pair takes no drain   */
/*   and why the payload carries no queue.                             */
/* ================================================================== */

void s3_virge_snap_capture(s3_virge_streams_snap_t *st, s3_virge_s3d_snap_t *d)
{
    if (st) {
        for (UINTN i = 0; i < sizeof(*st); i++) ((UINT8 *)st)[i] = 0;
        st->pri_ctrl           = vs.s3.str_pri_ctrl;
        st->chroma_ctrl        = vs.s3.str_chroma_ctrl;
        st->sec_ctrl           = vs.s3.str_sec_ctrl;
        st->chroma_upper_bound = vs.s3.str_chroma_upper;
        st->sec_filter         = vs.s3.str_sec_filter;
        st->blend_ctrl         = vs.s3.str_blend_ctrl;
        st->pri_fb0            = vs.s3.str_pri_fb0;
        st->pri_fb1            = vs.s3.str_pri_fb1;
        st->pri_stride         = vs.s3.str_pri_stride;
        st->buffer_ctrl        = vs.s3.str_buffer_ctrl;
        st->sec_fb0            = vs.s3.str_sec_fb0;
        st->sec_fb1            = vs.s3.str_sec_fb1;
        st->sec_stride         = vs.s3.str_sec_stride;
        st->overlay_ctrl       = vs.s3.str_overlay_ctrl;
        st->fifo_ctrl          = vs.s3.str_fifo_ctrl;
        st->pri_start          = vs.s3.str_pri_start;
        st->pri_size           = vs.s3.str_pri_size;
        st->sec_start          = vs.s3.str_sec_start;
        st->sec_size           = vs.s3.str_sec_size;
        st->k1_vert_scale      = vs.s3.str_k1_v;
        st->k2_vert_scale      = vs.s3.str_k2_v;
        st->dda_vert_accum     = vs.s3.str_dda_v;
    }

    if (d) {
        for (UINTN i = 0; i < sizeof(*d); i++) ((UINT8 *)d)[i] = 0;
        d->src_base        = vs.s3.d.src_base;
        d->dest_base       = vs.s3.d.dest_base;
        d->src_str         = vs.s3.d.src_str;
        d->dest_str        = vs.s3.d.dest_str;
        d->clip_l          = vs.s3.d.clip_l;
        d->clip_r          = vs.s3.d.clip_r;
        d->clip_t          = vs.s3.d.clip_t;
        d->clip_b          = vs.s3.d.clip_b;
        d->mono_pat_0      = vs.s3.d.mono_pat_0;
        d->mono_pat_1      = vs.s3.d.mono_pat_1;
        d->pat_bg_clr      = vs.s3.d.pat_bg_clr;
        d->pat_fg_clr      = vs.s3.d.pat_fg_clr;
        d->src_bg_clr      = vs.s3.d.src_bg_clr;
        d->src_fg_clr      = vs.s3.d.src_fg_clr;
        d->cmd_set         = vs.s3.d.cmd_set;
        d->r_width         = vs.s3.d.r_width;
        d->r_height        = vs.s3.d.r_height;
        d->rsrc_x          = vs.s3.d.rsrc_x;
        d->rsrc_y          = vs.s3.d.rsrc_y;
        d->rdest_x         = vs.s3.d.rdest_x;
        d->rdest_y         = vs.s3.d.rdest_y;
        d->src_x           = vs.s3.d.src_x;
        d->src_y           = vs.s3.d.src_y;
        d->dest_x          = vs.s3.d.dest_x;
        d->dest_y          = vs.s3.d.dest_y;
        d->w               = vs.s3.d.w;
        d->h               = vs.s3.d.h;
        d->data_left       = vs.s3.d.data_left;
        d->data_left_count = vs.s3.d.data_left_count;
        d->rop             = vs.s3.d.rop;
        for (UINTN i = 0; i < 64; i++) {
            d->pattern_8[i]  = vs.s3.d.pattern_8[i];
            d->pattern_16[i] = vs.s3.d.pattern_16[i];
            d->pattern_24[i] = vs.s3.d.pattern_24[i];
        }
    }
}

void s3_virge_snap_apply(const s3_virge_streams_snap_t *st,
                         const s3_virge_s3d_snap_t *d)
{
    /* §virge-irq — the interrupt sources are host-only and restart clear, so
     * the pin must restart low too (the PCI router's own snapshot may carry
     * our bit from the saving machine). */
    s3_subsys_stat = 0; s3_subsys_cntl = 0; s3v_vint_pending = FALSE; s3v_irq_up = FALSE;
    s3d_q_discard();   /* §s3d-prog — commands queued in the machine we are leaving must not draw into this one */
    { pci_device_t *pd = vga_device_pci(); if (pd && s3v_is_virge()) pci_irq_set_level(pd, PCI_PIN_INTA, FALSE); }

    if (st) {
        /* Through the write path, register by register — the decoded halves
         * (pri_w/pri_h, sec_x/sec_y, sdif, dda_h) are rebuilt by the same
         * formula that built them the first time. */
        s3_streams_write(0x8180, st->pri_ctrl);
        s3_streams_write(0x8184, st->chroma_ctrl);
        s3_streams_write(0x8190, st->sec_ctrl);
        s3_streams_write(0x8194, st->chroma_upper_bound);
        s3_streams_write(0x8198, st->sec_filter);
        s3_streams_write(0x81a0, st->blend_ctrl);
        s3_streams_write(0x81c0, st->pri_fb0);
        s3_streams_write(0x81c4, st->pri_fb1);
        s3_streams_write(0x81c8, st->pri_stride);
        s3_streams_write(0x81cc, st->buffer_ctrl);
        s3_streams_write(0x81d0, st->sec_fb0);
        s3_streams_write(0x81d4, st->sec_fb1);
        s3_streams_write(0x81d8, st->sec_stride);
        s3_streams_write(0x81dc, st->overlay_ctrl);
        s3_streams_write(0x81ec, st->fifo_ctrl);
        s3_streams_write(0x81f0, st->pri_start);
        s3_streams_write(0x81f4, st->pri_size);
        s3_streams_write(0x81f8, st->sec_start);
        s3_streams_write(0x81fc, st->sec_size);
        /* 0x81E0/E4/E8 keep no raw copy on either axis — assigned decoded.
         * Going through the write path here would need a raw dword we do not
         * have, and re-encoding one would round the value it sign extended. */
        vs.s3.str_k1_v  = st->k1_vert_scale;
        vs.s3.str_k2_v  = st->k2_vert_scale;
        vs.s3.str_dda_v = st->dda_vert_accum;
    }

    if (d) {
        vs.s3.d.src_base        = d->src_base;
        vs.s3.d.dest_base       = d->dest_base;
        vs.s3.d.src_str         = d->src_str;
        vs.s3.d.dest_str        = d->dest_str;
        vs.s3.d.clip_l          = d->clip_l;
        vs.s3.d.clip_r          = d->clip_r;
        vs.s3.d.clip_t          = d->clip_t;
        vs.s3.d.clip_b          = d->clip_b;
        vs.s3.d.mono_pat_0      = d->mono_pat_0;
        vs.s3.d.mono_pat_1      = d->mono_pat_1;
        vs.s3.d.pat_bg_clr      = d->pat_bg_clr;
        vs.s3.d.pat_fg_clr      = d->pat_fg_clr;
        vs.s3.d.src_bg_clr      = d->src_bg_clr;
        vs.s3.d.src_fg_clr      = d->src_fg_clr;
        vs.s3.d.cmd_set         = d->cmd_set;
        vs.s3.d.r_width         = d->r_width;
        vs.s3.d.r_height        = d->r_height;
        vs.s3.d.rsrc_x          = d->rsrc_x;
        vs.s3.d.rsrc_y          = d->rsrc_y;
        vs.s3.d.rdest_x         = d->rdest_x;
        vs.s3.d.rdest_y         = d->rdest_y;
        vs.s3.d.src_x           = d->src_x;
        vs.s3.d.src_y           = d->src_y;
        vs.s3.d.dest_x          = d->dest_x;
        vs.s3.d.dest_y          = d->dest_y;
        vs.s3.d.w               = d->w;
        vs.s3.d.h               = d->h;
        vs.s3.d.data_left       = d->data_left;
        vs.s3.d.data_left_count = d->data_left_count;
        vs.s3.d.rop             = d->rop;
        for (UINTN i = 0; i < 64; i++) {
            vs.s3.d.pattern_8[i]  = d->pattern_8[i];
            vs.s3.d.pattern_16[i] = d->pattern_16[i];
            vs.s3.d.pattern_24[i] = d->pattern_24[i];
        }
    }
}

/* Cirrus bank switching — remap the legacy 0xA0000-0xAFFFF window to the
 * VRAM bank(s) selected by GR09/GR0A/GR0B.  Cirrus banking differs from
 * DISPI banking: the offset comes from GR09 (window A) / GR0A (window B),
 * scaled by GR0B bit5 (16KB vs 4KB granularity), and GR0B bit0 selects
 * dual-bank (two independent 32KB halves) vs single-bank (one linear 64KB
 * window from GR09).  Mirrors QEMU cirrus_update_bank_ptr().  Reuses the
 * same EPT-direct window-remap mechanism as vbe_remap_window_to_bank so
 * packed writes through the window stay full-speed (no trap). */
/* Bank-switch count (geom diagnostic; a plain total, reported by vga_geom_dump
 * alongside the full per-switch [GEOM] trace below — not a summary substitute). */
UINT32 g_cirrus_bank_switches;

void cirrus_update_bank(void)
{
    if (!vs.memory) return;

    /* Cirrus 86Box-model rewrite: the new engine owns the A0000 datapath and
     * recomputes its dual bank (svga.extra_banks) from GR09/0A/0B on every
     * trapped access.  It must NOT be EPT-direct remapped here — that would
     * un-trap the aperture and bypass the plane-interleaved engine.  Re-assert
     * the full-trap mapping (vga_card_try_mem_ept -> cirrus_mem_mapping_update)
     * and skip the entire legacy remap body. */
    if (vga_card_try_mem_ept()) return;

    UINT8  gr0b   = vs.cirrus.gr[0x0b];
    UINT32 shift  = (gr0b & 0x20) ? 14 : 12;      /* 16KB : 4KB granularity */
    UINT32 b0     = (UINT32)vs.cirrus.gr[0x09] << shift;
    UINT32 b1     = (gr0b & 0x01)                 /* dual-bank */
                  ? ((UINT32)vs.cirrus.gr[0x0a] << shift)
                  : b0 + 0x8000;                  /* single: 2nd half continues */
    /* Full per-switch bank trace (GEOM class; `log geom on`).  Duke3D/UniVBE
     * sweeps all of VRAM through the 0xA0000 window — hundreds of switches — so
     * this is only for deliberate diagnosis (off by default).  Records every
     * remap so a scattered-write bug (bank offset landing wrong) is visible in
     * the full sequence, not a lossy summary. */
    if (vs.cirrus.bank_base[0] != b0 || vs.cirrus.bank_base[1] != b1) {
        g_cirrus_bank_switches++;
        debug_printf(DBG_CLS_GEOM, "bank %x/%x->%x/%x (GR09=%02x 0a=%02x 0b=%02x "
                     "sr07=%02x) #%u\n",
                     (UINT64)vs.cirrus.bank_base[0], (UINT64)vs.cirrus.bank_base[1],
                     (UINT64)b0, (UINT64)b1, (UINT64)vs.cirrus.gr[0x09],
                     (UINT64)vs.cirrus.gr[0x0a], (UINT64)vs.cirrus.gr[0x0b],
                     (UINT64)vs.cirrus.sr[0x07], (UINT64)g_cirrus_bank_switches);
    }
    vs.cirrus.bank_base[0] = b0;
    vs.cirrus.bank_base[1] = b1;

    /* Only Cirrus packed/banked modes (SR07 extended-enable set) route the
     * 0xA0000 window through these bank offsets.  In standard VGA modes the
     * window belongs to the planar / chain-4 pipeline whose EPT trap state
     * is owned by vga_mem_ept_update(); remapping it here (RWX, direct)
     * would silently un-trap it — vga_mem_ept_update won't re-assert the
     * trap when it is already registered — and planar writes would then
     * bypass the plane-distribute logic (Win3.1's 16-color VGA driver drew
     * as vertical-stripe garbage).  clext's mode_switchback writes
     * GR09/0A/0B=0 on every mode set, standard modes included, so this gate
     * is essential.  Bank offsets above are still tracked for when a Cirrus
     * mode does activate. */
    if (!(vs.cirrus.sr[0x07] & 0x01)) {
        /* Packed mode is OFF (standard VGA / mode 13h / planar).  If a prior
         * packed mode left the 0xA0000 window mapped to a Cirrus bank offset,
         * that STALE mapping persists here — standard-VGA and mode-13h writes go
         * through this window, so a stale bank displaces every write by that
         * offset.  This is the Win3.1-drag → Second-Reality black-scene bug: the
         * drag left the window at bank 1 (0x10000) and SR's mode 13h inherited
         * it, displacing the whole scene +64KB (display reads VRAM[0]=black).
         * Restore the window to the standard legacy mapping (VRAM[0..]) and
         * re-assert the mode's trap (planar needs the plane pipeline; chain-4 /
         * mode-13h stays EPT-direct).  Guarded on an actually-stale mapping so
         * ordinary GR writes in non-packed modes stay cheap. */
        if (vs.cirrus.active && guest_pages &&
            guest_pages[0xA0000u >> 12] != (UINT8 *)vs.memory) {
            /* Diagnostic (GEOM): the window-bank sync was broken — packed mode
             * is off (GR09/SR07 say bank 0) yet the window is still mapped to a
             * stale Cirrus bank left by a prior packed session (e.g. a Win3.1
             * drag).  Fires exactly when this fix heals it.  Measured: fires on
             * the post-drag SR path, never on a clean (no-drag) run. */
            debug_printf(DBG_CLS_GEOM, "BANKSYNC BREAK: packed off but win0=%lx "
                         "(GR09=%02x SR07=%02x) -> restore bank0\n",
                         (UINT64)((UINT64)(UINTN)guest_pages[0xA0000u >> 12]
                                  - (UINT64)(UINTN)vs.memory),
                         (UINT64)vs.cirrus.gr[0x09], (UINT64)vs.cirrus.sr[0x07]);
            for (UINT32 i = 0; i < 16; i++)
                vm_remap_page(vcpu, 0xA0000 + i * GUEST_PAGE_SIZE,
                              (UINT64)(UINTN)vs.memory + i * GUEST_PAGE_SIZE,
                              TRUE, TRUE, TRUE);
            vga_mem_ept_update();
        }
        return;
    }

    /* Cirrus scaled aperture (chain-4 off / GR0B ADDR_BY8|16 in packed mode): the
     * window-move copy is a ×2^ashift latch block-copy that must be TRAPPED and
     * emulated (vga_mem.c), NOT mapped byte-linear direct — mapping it direct is the
     * ÷N window-move scatter bug.
     * bank_base[] above is set for the trap handler; skip the direct remap and hand
     * the aperture to vga_mem_ept_update's MMIO trap. */
    {
        extern UINT32 cirrus_scaled_ashift(void);
        UINT32 ash = cirrus_scaled_ashift();
        debug_printf(DBG_CLS_GEOM, "bankmap: ashift=%d b0=%x b1=%x gr09=%02x gr0b=%02x "
                     "gr06=%02x -> %a\n", (UINT64)ash, (UINT64)b0, (UINT64)b1,
                     (UINT64)vs.cirrus.gr[0x09], (UINT64)vs.cirrus.gr[0x0b],
                     (UINT64)vs.graphics_ctrl.memory_mapping,
                     ash ? "TRAP (scaled)" : "direct remap");
        if (ash) { vga_mem_ept_update(); return; }
    }

    /* §window-decode — packed mode does NOT exempt the card from GR06.
     *
     * The reference picks the banked window's base from gdcreg[6][3:2] in the
     * same branch that handles packed SVGA (gd543x_recalc_mapping,
     * vid_cl54xx.c:1752-1776: A0000 only for 0x0/0x4, else B0000/B8000), so with
     * the window moved the card is absent from A0000 — reads float, writes are
     * lost.  Mapping the bank RWX-direct here made it answer anyway, and worse,
     * the direct remap CLOBBERS the perms vga_mem_ept_update just armed for this
     * case (its already-registered path only re-applies perms when the read
     * policy flips), so the trap that should have refused the access was silently
     * undone.  Leave the pages alone and let the trap serve the dead window. */
    if (vs.graphics_ctrl.memory_mapping >= 2) { vga_mem_ept_update(); return; }

    /* Pages 0-7 (0xA0000-0xA7FFF) from bank A, pages 8-15 (0xA8000-
     * 0xAFFFF) from bank B.  In single-bank mode b1 = b0 + 32KB, so the
     * two halves are contiguous and the window is one linear 64KB slice. */
    for (UINT32 i = 0; i < 16; i++) {
        UINT32 off = (i < 8) ? (b0 + i * GUEST_PAGE_SIZE)
                             : (b1 + (i - 8) * GUEST_PAGE_SIZE);
        if (vs.memsize) off %= vs.memsize;        /* wrap within VRAM */
        UINT64 gpa = 0xA0000 + i * GUEST_PAGE_SIZE;
        UINT64 hpa = (UINT64)(UINTN)vs.memory + off;
        vm_remap_page(vcpu, gpa, hpa, TRUE, TRUE, TRUE);
    }
    /* Sync the MMIO trap state ONLY when a trap is currently armed: if we just LEFT
     * scaled mode (chain-4 restored after a window-move copy) the trap is still
     * registered → unregister it and return the aperture to direct.  When nothing is
     * trapped (the normal ×1 packed path — Duke3D/UniVBE sweeping banks) this call is
     * skipped, so the fast path pays no per-bank-switch cost. */
    {
        extern int vga_aperture_trapped(void);
        if (vga_aperture_trapped()) vga_mem_ept_update();
    }
}

/* ================================================================== */
/* Cirrus GD5446 hardware BitBLT engine (86Box vid_cl54xx.c port)      */
/* ------------------------------------------------------------------ */
/* Win3.1's native gd5426 driver draws window frames, fills, text      */
/* glyphs and icons through the hardware blitter (GR20-3F).  Without   */
/* it those draws are dropped -> black boxes.  86Box is the oracle.    */
/* Phase 1 = 8bpp VRAM-source paths (pattern-copy/color-expand/solid   */
/* fill + screen-to-screen normal blit + the 16 ROPs).  MEMSYSSRC      */
/* (CPU-fed icon bitmaps) is Phase 2.                                  */

#define CL_BLT_BACKWARDS      0x01
#define CL_BLT_MEMSYSDEST     0x02
#define CL_BLT_MEMSYSSRC      0x04
#define CL_BLT_TRANSPCOMP     0x08
#define CL_BLT_PATTERNCOPY    0x40
#define CL_BLT_COLOREXPAND    0x80
#define CL_BLT_PIXWIDTHMASK   0x30
#define CL_BLTEXT_BACKGRNDONLY 0x08
#define CL_BLTEXT_SOLIDFILL    0x04
#define CL_BLTEXT_COLOREXPINV  0x02
#define CL_BLTEXT_DWORDGRAN    0x01

/* §silent-drop counters — every place a BLT command or a VRAM write can be
 * discarded WITHOUT reaching the engine.  A dropped command and a command the
 * driver never issued produce the same (empty) trace, and that ambiguity cost a
 * whole investigation: a 16x14 caption button was missing from the screen AND
 * from the [clblt] trace, and there was no way to tell which. */
UINT32 g_blt_refused_busy;      /* AUTOSTART front replaced a set still waiting (§blt-dbuf) */
UINT32 g_blt_mmio_dropped;      /* MMIO write outside the register window       */

/* BLT register file latched from vs.cirrus.gr[] at START time. */
struct cl_blt_ctx {
    UINT32 vram_mask, dst_addr, src_addr, dst_pitch, src_pitch;
    UINT16 width, height;          /* stored minus-one, in BYTES (loop uses <=) */
    UINT8  mode, modeext, rop, mask;
    UINT32 fg, bg;                 /* colour, up to 32-bit (byte lanes per pixel) */
    UINT16 trans_col;
    UINT16 trans_mask;             /* GD5426/28 GR38/39 «don't care» bits of the key (0 = whole pixel) */
    int    pattern_x;              /* left-skip, in BYTES (pixels × pixel_width) */
    int    pixel_width;            /* bytes per pixel: 1=8bpp 2=16bpp 3=24 4=32 */
    int    dir;                    /* walk direction: +1 forward, -1 backwards */
};

/* Raster-op (86Box gd54xx_rop): res = ROP(dst, src). */
static UINT8 cl_rop(UINT8 rop, UINT8 dst, UINT8 src)
{
    switch (rop) {
    case 0x00: return 0x00;
    case 0x05: return src & dst;
    case 0x06: return dst;
    case 0x09: return src & ~dst;
    case 0x0b: return (UINT8)~dst;
    case 0x0d: return src;
    case 0x0e: return 0xff;
    case 0x50: return ~src & dst;
    case 0x59: return src ^ dst;
    case 0x6d: return src | dst;
    case 0x90: return (UINT8)~(src | dst);
    case 0x95: return (UINT8)~(src ^ dst);
    case 0xad: return src | (UINT8)~dst;
    case 0xd0: return (UINT8)~src;
    case 0xd6: return (UINT8)~src | dst;
    case 0xda: return (UINT8)~(src & dst);
    default:   return src;                 /* unmodeled ROP: SRCCOPY fallback */
    }
}

/* §vram-watch, BLT-engine side.  86Box names its engine stores "blit"
 * (osa_vramw at gd54xx_blit's three store sites); without the same probe here
 * our side reports "0 engine writes" for a page the engine is in fact painting,
 * and that reads as "nobody wrote it".  Same tag + same field order so the two
 * streams diff line-for-line. */
static inline void cl_vramw_blit(const UINT8 *dst, UINT8 target)
{
    if (!g_vram_watch_on) return;         /* per-PIXEL gate: inline, no call */
    UINT32 off = (UINT32)(dst - vs.memory);
    if (vram_watch_hit(off))
        serial_printf("[vramw] blit vram=%x val=%02x\n", (UINT64)off, (UINT64)target);
}

/* Every BitBLT VRAM store.  GRB[2] = 1 makes SR2 «a byte-wise write protect
 * for the entire 8-byte data path … the bytes of each qword destination write»
 * (TRM 14352-14358).  Only SR2[3:0] does it — bits 7:4 are Reserved and «3:0 …
 * can also control which bytes are written by the BitBLT engine» (§4.17
 * 5211-5213).  Reading bit k for byte k of the qword (k = addr & 7) took the
 * reserved bits as «protect bytes 4-7»: Win95's Cirrus driver keeps GR0B=24h ·
 * SR2=0Fh through its BitBLTs, so every pattern fill painted 4 bytes and left 4
 * (Win95 Setup dialogs in vertical stripes).  How the four bits map onto the
 * eight bytes the TRM does not draw — dword lane (addr & 3) here; SR2=0Fh and
 * 00h come out the same under any map (cl46res sr2_zero_blt; sr2_lanes SILENT). */
static inline void cl_blt_store(UINT8 *dst, UINT8 v)
{
    if ((vs.cirrus.gr[0x0B] & 0x04) &&
        !(vs.sequencer.seq2_raw & (1u << ((UINT32)(dst - vs.memory) & 3u))))
        return;
    cl_vramw_blit(dst, v);
    *dst = v;
}

/* Per-pixel writer (86Box gd54xx_blit), 8bpp.  mask = color-expand bit /
 * transparent-comparison result; skip = left-skip pixel. */
static inline void cl_blit_px(UINT8 mode, UINT8 modeext, int mask, int skip,
                              UINT8 *dst, UINT8 target)
{

    int is_transp = (mode & CL_BLT_MEMSYSDEST) ? 0 : (mode & CL_BLT_TRANSPCOMP);
    int is_bgonly = (mode & CL_BLT_MEMSYSDEST) ? 0 : (modeext & CL_BLTEXT_BACKGRNDONLY);
    if (mode & CL_BLT_MEMSYSDEST) skip = 0;

    if (is_transp) {
        if ((mode & CL_BLT_COLOREXPAND) && (modeext & CL_BLTEXT_COLOREXPINV))
            mask = !mask;
        if (mask && !skip) cl_blt_store(dst, target);
    } else if ((mode & CL_BLT_COLOREXPAND) && is_bgonly) {
        if (mask || !skip) cl_blt_store(dst, target);
    } else {
        if (!skip) cl_blt_store(dst, target);
    }
}

/* Color-expand: mono bit -> fg/bg, byte lane `shift` of the pixel (86Box
 * gd54xx_color_expand).  For 8bpp shift is always 0 → fg/bg low byte. */
static inline UINT8 cl_color_expand(UINT8 mode, int mask, UINT32 fg, UINT32 bg, int shift)
{
    UINT32 c = (mode & CL_BLT_TRANSPCOMP) ? fg : (mask ? fg : bg);
    return (UINT8)(c >> (shift << 3));
}

/* Transparent comparison (86Box gd54xx_transparent_comp): only for
 * pixel_width <= 2 with TRANSPARENTCOMP enabled; returns "write this pixel".
 * Split from the ctx form so the MEMSYS-SRC streaming engine — which keeps its
 * own latched register file, not a cl_blt_ctx — can call the same rule. */
/* §cl-key — transparency without colour expansion (GR30[3], 8/16 bpp): the
 * WHOLE pixel about to be written is compared with GR34/GR35 and one that
 * «matches in all 8 or 16 bits» is not written (TRM 8445-8451, 14278-14284; only
 * ROP = source copy is allowed, so source and written value agree).  TRUE =
 * write the pixel.  `px` holds the pixel's bytes, low first. */
static inline int cl_key_pass(const struct cl_blt_ctx *c, const UINT8 *px)
{
    if (c->pixel_width > 2 || !(c->mode & CL_BLT_TRANSPCOMP)) return 1;
    UINT32 pv = px[0], key = c->trans_col & 0xFF;
    if (c->pixel_width == 2) { pv |= (UINT32)px[1] << 8; key = c->trans_col; }
    return ((pv ^ key) & ~(UINT32)c->trans_mask) != 0;
}

/* PATTERNCOPY (mode 0x40) — any pixel width.  Color-expand pattern / solid
 * fill / full-colour 8x8 pattern.  Faithful port of 86Box gd54xx_pattern_copy.
 * width/pattern_x are in BYTES; the outer loop steps one pixel (pixel_width
 * bytes) and the inner xx loop walks that pixel's byte lanes. */
/* §cl-patcache — patterned polygon fills (TRM 9.4.11.2, 14333-14343): the first
 * colour-expanded pattern BitBLT reads the 8-byte mono pattern; as long as the
 * Source Start Address (GR2C-2E) and BLT Mode (GR30) are not written, later ones
 * reuse it without reading, and the Y offset (initially GR2C[2:0]) increments
 * modulo 8 at the end of each operation.  Host-only state. */
static BOOLEAN g_clpat_valid;
static UINT8   g_clpat[8], g_clpat_y;
void cirrus_blt_patcache_invalidate(void) { g_clpat_valid = FALSE; }

/* §pat-fast — PATTERNCOPY 를 행 단위 memcpy 로 (§blt-fast 와 같은 원칙: 결과 바이트가 같은 경우만).
 *   위의 일반 걷기는 바이트마다 ROP switch · 쓰기 보호 · 워치 · 마스크 판정을 다시 한다.  Win98 탐색기가 아이콘
 *   목록을 스크롤할 때 배경 칠하기가 그 걷기로 vCPU 시간의 ~24 % 를 썼다 (perf 2026-11-09, 1024×768×24 bpp).
 *   타는 조건 = 걷기가 «모든 바이트를 쓰고, 쓰는 값이 dst 와 무관한» 경우:
 *     · ROP = 소스 (0x0d) · 왼쪽 자르기(pattern_x) 0 · 투명 비교 꺼짐 (cl_blit_px 의 모든 갈래가 쓴다)
 *     · 쓰기 보호 lane 없음 · VRAM 워치 꺼짐 · 어느 행도 VRAM 끝을 넘지 않음
 *     · 색 확장이면 단색 채우기(solid) 만 — 값 = fg 의 byte lane;  전색 패턴이면 패턴 8 줄이 dst 와 겹치지 않음
 *       (걷기는 패턴을 그때그때 읽는다 — 겹치면 앞서 쓴 바이트를 읽을 수 있다)
 *   CL_PAT_FAST=0 은 늘 걷기 · CL_PAT_FASTCHK=1 은 VRAM 사본에 지름길을 돌려 걷기와 바이트 대조. */
#define CL_PAT_ROW_MAX 16384u
static int g_pat_fast = -1, g_pat_fastchk = -1;
static BOOLEAN cl_pattern_fast_ok(const struct cl_blt_ctx *c)
{
    const int pw = c->pixel_width;
    const int colexp = (c->mode & CL_BLT_COLOREXPAND) != 0;
    if (c->rop != 0x0d || c->pattern_x || (c->mode & (CL_BLT_TRANSPCOMP | CL_BLT_MEMSYSDEST))) return FALSE;
    if (colexp && !(c->modeext & CL_BLTEXT_SOLIDFILL)) return FALSE;
    if (pw < 1 || pw > 4) return FALSE;
    if ((vs.cirrus.gr[0x0B] & 0x04) && (vs.sequencer.seq2_raw & 0x0F) != 0x0F) return FALSE;
    if (g_vram_watch_on) return FALSE;
    const UINT32 m = c->vram_mask;
    const UINT32 n = ((UINT32)c->width / (UINT32)pw + 1u) * (UINT32)pw;     /* 걷기가 한 행에 쓰는 바이트 */
    const UINT32 d0 = c->dst_addr & m;
    const UINT64 dlast = (UINT64)d0 + (UINT64)c->height * c->dst_pitch + n - 1;   /* 행 간격이 양수 · 위로 걷는다 */
    if ((INT32)c->dst_pitch < 0 || dlast > m || n > CL_PAT_ROW_MAX) return FALSE;
    if (!colexp) {
        const UINT32 pp = (pw == 3) ? 32u : (UINT32)(pw << 3);
        const UINT32 ps = (c->src_addr & ~0x07u) & m, pe = ps + 8u * pp - 1u;
        if (pe > m) return FALSE;
        for (UINT32 y = 0; y <= c->height; y++) {                 /* 패턴 영역과 dst 행이 겹치면 걷기로 */
            const UINT32 ds = d0 + y * c->dst_pitch, de = ds + n - 1;
            if (!(de < ps || ds > pe)) return FALSE;
        }
    }
    return TRUE;
}
static void cl_pattern_fast_run(UINT8 *vram, const struct cl_blt_ctx *c)
{
    const int pw = c->pixel_width;
    const UINT32 m = c->vram_mask;
    const UINT32 n = ((UINT32)c->width / (UINT32)pw + 1u) * (UINT32)pw;
    UINT32 d = c->dst_addr & m;
    if (c->mode & CL_BLT_COLOREXPAND) {                           /* 단색: 한 행을 만들어 행마다 복사 */
        static UINT8 row[CL_PAT_ROW_MAX];                         /* n ≤ 상한은 _ok 가 보장 */
        for (int xx = 0; xx < pw; xx++) row[xx] = (UINT8)(c->fg >> (xx << 3));
        for (UINT32 k = (UINT32)pw; k < n; k <<= 1) memcpy(row + k, row, (n - k < k) ? n - k : k);
        for (UINT32 y = 0; y <= c->height; y++, d += c->dst_pitch) memcpy(vram + d, row, n);
        return;
    }
    const UINT32 pp = (pw == 3) ? 32u : (UINT32)(pw << 3), per = (UINT32)(pw << 3);
    const UINT32 srca = (c->src_addr & ~0x07u) & m;
    int py = c->src_addr & 0x07;
    for (UINT32 y = 0; y <= c->height; y++, d += c->dst_pitch, py = (py + 1) & 7) {
        const UINT8 *pat = vram + srca + (UINT32)py * pp;           /* 한 줄 = per 바이트가 x 로 되풀이 (x % per) */
        for (UINT32 x = 0; x < n; x += per) memcpy(vram + d + x, pat, (n - x < per) ? n - x : per);
    }
}
static void cl_pattern_copy_walk(const struct cl_blt_ctx *c);
static void cl_pattern_copy(const struct cl_blt_ctx *c)
{
    if (g_pat_fast < 0) {
        const char *e = getenv("CL_PAT_FAST"), *k = getenv("CL_PAT_FASTCHK");
        g_pat_fast = !(e && *e == '0');
        g_pat_fastchk = (k && *k == '1');
    }
    static UINT64 n_fast, n_walk;
    if (!g_pat_fast || !cl_pattern_fast_ok(c)) {
        n_walk++;
        if (g_pat_fastchk && (n_walk & (n_walk - 1)) == 0)
            serial_printf("[clblt] §pat-fast: 지름길 %u · 걷기 %u (마지막 걷기 mode=%02x ext=%02x rop=%02x pw=%d px=%d)\n",
                          n_fast, n_walk, (UINT64)c->mode, (UINT64)c->modeext, (UINT64)c->rop, (INT64)c->pixel_width, (INT64)c->pattern_x);
        cl_pattern_copy_walk(c); return;
    }
    n_fast++;
    if (g_pat_fastchk) {
        static UINT8 *shadow; static UINT32 shadow_sz; static UINT64 checked, bad;
        if (shadow_sz != vs.memsize) { free(shadow); shadow = malloc(vs.memsize); shadow_sz = shadow ? vs.memsize : 0; }
        if (shadow) {
            memcpy(shadow, vs.memory, vs.memsize);
            cl_pattern_fast_run(shadow, c);
            cl_pattern_copy_walk(c);
            checked++;
            if (memcmp(shadow, vs.memory, vs.memsize)) {
                UINT32 i = 0; while (shadow[i] == vs.memory[i]) i++;
                if (bad++ < 16) serial_printf("[clblt] §pat-fast MISMATCH #%u at vram %x: fast %02x walk %02x (w=%u h=%u src=%x dst=%x pw=%d mode=%02x ext=%02x)\n",
                                              bad, i, shadow[i], vs.memory[i], (UINT64)c->width + 1, (UINT64)c->height + 1,
                                              c->src_addr, c->dst_addr, (INT64)c->pixel_width, (UINT64)c->mode, (UINT64)c->modeext);
            }
            if ((checked & (checked - 1)) == 0) serial_printf("[clblt] §pat-fast check: %u 채우기, %u 불일치 · 걷기 %u (pw=%d)\n", checked, bad, n_walk, (INT64)c->pixel_width);
            return;
        }
    }
    cl_pattern_fast_run(vs.memory, c);
}

static void cl_pattern_copy_walk(const struct cl_blt_ctx *c)
{
    UINT8 *vram = vs.memory;
    UINT32 m  = c->vram_mask;
    int    pw = c->pixel_width;
    UINT32 dsta = c->dst_addr & m;
    int    pattern_y = c->src_addr & 0x07;
    UINT32 srca = (c->src_addr & ~0x07u) & m;      /* pattern boundary */
    int    colexp = (c->mode & CL_BLT_COLOREXPAND) != 0;
    /* Pattern line bytes: color-expand=1, 24bpp=32, else pixel_width*8. */
    int    pat_pitch = colexp ? 1 : (pw == 3 ? 32 : (pw << 3));
    const BOOLEAN solid = colexp && (c->modeext & CL_BLTEXT_SOLIDFILL);
    UINT8 y_start = 0;
    if (colexp && !solid) {
        if (!g_clpat_valid) {
            for (int i = 0; i < 8; i++) g_clpat[i] = vram[(srca + (UINT32)i) & m];
            g_clpat_y = (UINT8)pattern_y;
            g_clpat_valid = TRUE;
        }
        pattern_y = g_clpat_y;
        y_start = g_clpat_y;
    }

    for (UINT32 y = 0; y <= c->height; y++) {
        UINT32 srca2 = srca + (UINT32)pattern_y * pat_pitch;
        int    pixel = 0;
        for (UINT32 x = 0; x <= c->width; x += (UINT32)pw) {
            int bitmask = 0;
            if (colexp)
                bitmask = solid ? 1 : (g_clpat[pattern_y & 7] & (0x80 >> pixel));
            else {
                UINT8 px[2] = { vram[(srca2 + (x % (UINT32)(pw << 3))) & m],
                                vram[(srca2 + (x % (UINT32)(pw << 3)) + 1) & m] };
                bitmask = cl_key_pass(c, px);
            }
            for (int xx = 0; xx < pw; xx++) {
                UINT8 src;
                if (colexp)
                    src = cl_color_expand(c->mode, bitmask, c->fg, c->bg, xx);
                else
                    src = vram[(srca2 + (x % (UINT32)(pw << 3)) + xx) & m];
                UINT8 *dst = &vram[(dsta + x + xx) & m];
                UINT8  target = cl_rop(c->rop, *dst, src);
                int    skip = (pw == 3) ? ((int)(x + xx) < c->pattern_x)
                                        : ((int)x < c->pattern_x);
                cl_blit_px(c->mode, c->modeext, bitmask, skip, dst, target);
            }
            pixel = (pixel + 1) & 7;
        }
        pattern_y = (pattern_y + 1) & 7;
        dsta += c->dst_pitch;
    }
    if (colexp && !solid) g_clpat_y = (UINT8)((y_start + 1u) & 7u);   /* §cl-patcache */
}

/* Normal blit (86Box gd54xx_normal_blit) — 8bpp, count = run-to-completion.
 * Screen-to-screen copy, or VRAM-source color-expand. */
/* §blt-fast — a plain screen-to-screen SRCCOPY row by row.  The general walk
 * below pays a ROP switch, a write-protect test and a watch test per BYTE; a
 * DirectDraw game blitting its whole frame through the engine every frame
 * (대항해시대Ⅳ PK: one 640x480 copy per frame) spent ~5 ms of a 35 ms frame
 * there (perf cycles:G 2026-10-31: cirrus_blt_start + cl_rop 14 %).  Taken only
 * where the walk's result is the same bytes: no colour expand, no transparency,
 * ROP = source, no left clip, no write-protected lane, no VRAM watch, no row
 * wrapping the VRAM end, and no row whose byte-by-byte order would read a byte
 * it already overwrote (the walk is sequential; memmove is not when the dst start
 * lies inside the src row ahead of the walk).  FALSE = take the walk.
 * CL_BLT_FAST=0 never takes it · CL_BLT_FASTCHK=1 runs it on a copy of VRAM next
 * to the walk and reports any byte that differs. */
static int g_blt_fast = -1, g_blt_fastchk = -1;
static BOOLEAN cl_blit_fast_ok(const struct cl_blt_ctx *c)
{
    if (c->mode & (CL_BLT_COLOREXPAND | CL_BLT_TRANSPCOMP)) return FALSE;
    if (c->rop != 0x0d || c->pattern_x) return FALSE;
    if ((vs.cirrus.gr[0x0B] & 0x04) && (vs.sequencer.seq2_raw & 0x0F) != 0x0F) return FALSE;
    if (g_vram_watch_on) return FALSE;
    const UINT32 m = c->vram_mask, n = (UINT32)c->width + 1;
    UINT32 sb = c->src_addr, db = c->dst_addr;
    for (UINT32 h = 0; h <= c->height; h++) {
        UINT32 s = sb & m, d = db & m, slo, shi, dlo, dhi;
        if (c->dir > 0) { if (s + n - 1 > m || d + n - 1 > m) return FALSE; slo = s; shi = s + n - 1; dlo = d; dhi = d + n - 1;
                          if (slo < dlo && dlo <= shi) return FALSE; }
        else            { if (s < n - 1 || d < n - 1) return FALSE; slo = s - (n - 1); shi = s; dlo = d - (n - 1); dhi = d;
                          if (slo <= dhi && dhi < shi) return FALSE; }
        (void)dlo;
        sb = ((UINT32)(sb + c->src_pitch * (UINT32)c->dir)) & m;
        db = ((UINT32)(db + c->dst_pitch * (UINT32)c->dir)) & m;
    }
    return TRUE;
}
static void cl_blit_fast_run(UINT8 *vram, const struct cl_blt_ctx *c)
{
    const UINT32 m = c->vram_mask, n = (UINT32)c->width + 1;
    UINT32 sb = c->src_addr, db = c->dst_addr;
    for (UINT32 h = 0; h <= c->height; h++) {
        UINT32 s = sb & m, d = db & m;
        if (c->dir > 0) memmove(vram + d, vram + s, n);
        else            memmove(vram + d - (n - 1), vram + s - (n - 1), n);
        sb = ((UINT32)(sb + c->src_pitch * (UINT32)c->dir)) & m;
        db = ((UINT32)(db + c->dst_pitch * (UINT32)c->dir)) & m;
    }
}

static void cl_normal_blit_walk(const struct cl_blt_ctx *c);
static void cl_normal_blit(const struct cl_blt_ctx *c)
{
    if (g_blt_fast < 0) {
        const char *e = getenv("CL_BLT_FAST"), *k = getenv("CL_BLT_FASTCHK");
        g_blt_fast = !(e && *e == '0');
        g_blt_fastchk = (k && *k == '1');
    }
    if (!g_blt_fast || !cl_blit_fast_ok(c)) { cl_normal_blit_walk(c); return; }
    if (g_blt_fastchk) {
        static UINT8 *shadow; static UINT32 shadow_sz; static UINT64 checked, bad;
        if (shadow_sz != vs.memsize) { free(shadow); shadow = malloc(vs.memsize); shadow_sz = shadow ? vs.memsize : 0; }
        if (shadow) {
            memcpy(shadow, vs.memory, vs.memsize);
            cl_blit_fast_run(shadow, c);
            cl_normal_blit_walk(c);
            checked++;
            if (memcmp(shadow, vs.memory, vs.memsize)) {
                UINT32 i = 0; while (shadow[i] == vs.memory[i]) i++;
                if (bad++ < 16) serial_printf("[clblt] §blt-fast MISMATCH #%u at vram %x: fast %02x walk %02x (w=%u h=%u src=%x dst=%x dir=%d spitch=%x dpitch=%x)\n",
                                              bad, i, shadow[i], vs.memory[i], (UINT64)c->width + 1, (UINT64)c->height + 1,
                                              c->src_addr, c->dst_addr, (INT64)c->dir, c->src_pitch, c->dst_pitch);
            }
            if ((checked & 1023) == 0) serial_printf("[clblt] §blt-fast check: %u blits, %u mismatched\n", checked, bad);
            return;
        }
    }
    cl_blit_fast_run(vs.memory, c);
}

static void cl_normal_blit_walk(const struct cl_blt_ctx *c)
{
    UINT8 *vram = vs.memory;
    UINT32 m = c->vram_mask;
    int    dir = c->dir;           /* §one reader — decided in cirrus_blt_start */
    int    colexp = (c->mode & CL_BLT_COLOREXPAND) != 0;
    UINT32 src_addr = c->src_addr, dst_addr = c->dst_addr;
    UINT32 src_backup = src_addr, dst_backup = dst_addr;
    UINT16 width = c->width;
    int    x_count = 0, x_max = c->pixel_width << 3;
    INT32  height_int = (INT32)c->height;

    /* total byte count = (width+1) * (height+1) for run-to-completion */
    UINT64 count = (UINT64)(c->width + 1) * (UINT64)(c->height + 1);
    const BOOLEAN key_on = !colexp && (c->mode & CL_BLT_TRANSPCOMP) && c->pixel_width <= 2;
    BOOLEAN key_skip = FALSE;
    while (count) {
        int   mask;
        UINT8 src;
        if (colexp) {
            mask = vram[src_addr & m] & (0x80 >> (x_count / c->pixel_width));
            src  = cl_color_expand(c->mode, mask, c->fg, c->bg, x_count % c->pixel_width);
        } else {
            /* §cl-key — source transparency without colour expansion (GR30[3],
             * 8/16 bpp): the WHOLE pixel is compared with GR34/GR35 and a pixel
             * that «matches in all 8 or 16 bits» is not written (TRM 8445-8451,
             * 14278-14284).  Decided at the pixel's first byte; the engine runs
             * forwards under transparency (dir is forced +1 above). */
            if (key_on && (x_count % c->pixel_width) == 0) {
                UINT32 pv = vram[src_addr & m];
                if (c->pixel_width == 2) pv |= (UINT32)vram[(src_addr + 1) & m] << 8;
                key_skip = (((pv ^ (c->pixel_width == 2 ? (UINT32)c->trans_col
                                                        : (UINT32)(c->trans_col & 0xFF)))
                             & ~(UINT32)c->trans_mask) == 0);
            }
            src = vram[src_addr & m];
            src_addr = (UINT32)(src_addr + dir);
            mask = key_on ? !key_skip : 1;
        }
        count--;

        UINT8 dstv = vram[dst_addr & m];
        dstv = cl_rop(c->rop, dstv, src);
        if (colexp && (c->modeext & CL_BLTEXT_COLOREXPINV)) mask = !mask;

        /* GR2F clips the left edge; with GR33[3] (background-only clipping,
         * colour expand only) it suppresses only background pixels (TRM
         * 8390-8392). */
        BOOLEAN clipped = (c->width - width) < c->pattern_x;
        if (clipped && colexp && (c->modeext & CL_BLTEXT_BACKGRNDONLY) && mask)
            clipped = FALSE;
        if (!clipped &&
            !((c->mode & CL_BLT_TRANSPCOMP) && !mask)) {
            cl_blt_store(&vram[dst_addr & m], dstv);
        }

        dst_addr = (UINT32)(dst_addr + dir);
        x_count++;
        if (x_count == x_max) { x_count = 0; if (colexp) src_addr++; }

        width--;
        if (width == 0xffff) {                        /* end of scanline */
            width = c->width;
            dst_backup = (UINT32)(dst_backup + c->dst_pitch * dir);
            dst_addr = dst_backup & m;
            if (colexp) { if (x_count != 0) src_addr++; }
            else { src_backup = (UINT32)(src_backup + c->src_pitch * dir); src_addr = src_backup & m; }
            dst_backup &= m; src_backup &= m; x_count = 0;
            height_int--;
            if (height_int < 0) break;
        }
    }
}

/* ================================================================== */
/* MEMSYS-SRC streaming blit (86Box gd54xx_mem_sys_src)                */
/* ================================================================== */
/*
 * The Win3.1 256-colour driver draws icons, window-button glyphs AND every
 * latin/digit text glyph as CPU-fed image transfers: it programs a BLT with
 * CL_BLT_MEMSYSSRC (mode bit 0x04) then STREAMS the source through the linear
 * framebuffer aperture (PCI BAR0).  Unlike a VRAM-source blit this is stateful
 * — START only ARMS the engine (86Box gd54xx_start_blit with count=0xffffffff);
 * each subsequent aperture write then feeds one source byte and the engine
 * walks the destination rectangle applying the ROP.  86Box's aperture write
 * handler (gd54xx_write) diverts to gd54xx_mem_sys_src_write while a blit is
 * armed (countminusone); we reproduce that by trapping the linear aperture
 * (drop its KVM slot + register an MMIO handler) for the duration of the
 * stream, then restoring it.
 *
 * The stream has TWO shapes and the driver uses both:
 *
 *   raw (no COLOREXPAND)  — one source byte per destination pixel.  Icons and
 *                           window-button faces.  mode=0x04 in the trace.
 *   colour-expand         — one source BIT per destination pixel, expanded to
 *                           fg/bg.  This is the text path: mode=0x84, one blit
 *                           per glyph (measured widths 4..18, height 16 = the
 *                           proportional latin cells).  Without DWORDGRANULARITY
 *                           the mask is consumed a BYTE at a time (8 bits,
 *                           MSB-first) — 86Box gd54xx_mem_sys_src_write issues
 *                           four count=8 calls per streamed dword.
 *
 * Colour-expand used to be dropped at the START (the `SKIP-memsys` arm), which
 * is what left every latin glyph blank while hangul — drawn by the Taebaek
 * font engine through the VRAM-source cache path (mode=0x80) — came out fine.
 * The dropped blits also left the engine unarmed, so the driver's source
 * stream landed in the aperture as plain data: the noise block at the top-left
 * of the desktop was the glyph bitmaps themselves written straight to VRAM.
 *
 * MEMSYSDEST (CPU read-back of screen data) stays unported.  §cl-bc000 — with
 * GR31[6] = 1 (Revision A, TRM 8176-8179, §9.2.7.5 13280-13284, §9.4.4.3
 * 13976-13986) a colour-expand stream is taken ONLY at 000BC000-000BFFFF, and
 * writes to the linear aperture (and the A0000 window) stay normal memory
 * writes meanwhile.  Latched at the arm (the host must wait for idle before
 * changing GR31[6], 13982-13983). (cl46res bc000_*)
 *
 * ★The stream walks the register set latched when it STARTED (`c`), not the
 * live file: the control registers are double-buffered (§blt-dbuf), so a
 * driver that loads the next glyph while this one drains — the Win3.1
 * 256-colour driver does — is loading operation n + 1, which the AutoStart
 * front queues.  86Box re-latches per chunk instead; a snapshot-at-arm engine
 * WITHOUT the queue hung Program Manager (the next set's front was dropped).
 */
static struct {
    BOOLEAN active;
    UINT32  dst_backup;             /* current destination byte address */
    UINT32  x_count, xx_count;      /* position within the scanline / pixel */
    UINT32  y_count;                /* scanline within the rectangle    */
    UINT32  sys_src32;              /* 4-byte stream accumulator         */
    UINT8   sys_cnt;
    UINT64  streamed;               /* destination steps taken (runaway guard) */
    int     ap_handle;              /* linear-aperture MMIO trap handle  */
    BOOLEAN lfb_trapped;            /* did we take the LFB for this blit? */
    BOOLEAN alt;                    /* GR31[6]: the stream comes in at BC000 (§cl-bc000) */
    int     alt_handle;
    struct cl_blt_ctx c;            /* the running blit's registers (§blt-dbuf) */
    UINT8   kbyte[2], kvalid;       /* §cl-key: the pixel being assembled */
    UINT32  kdst[2];
} g_clms = { .ap_handle = -1, .alt_handle = -1 };

/* §blt-dbuf — the BitBLT control registers are double-buffered (TRM 1361-1365,
 * 13855-13875): the running operation keeps the set it started with while the
 * host loads the next one into vs.cirrus.gr[].  An AutoStart front that arrives
 * while BUSY therefore QUEUES the loaded set (GR31[4] = 1, 8218-8220) and the
 * engine starts it when the current operation completes.  86Box re-latches the
 * live registers per streamed chunk instead (vid_cl54xx.c gd54xx_start_blit). */
static BOOLEAN g_cl_blt_queued;

/* BLT status register (MMIO 0x40 / GR31) bits — 86Box CIRRUS_BLT_*. */
#define CL_BLT_ST_BUSY       0x01
#define CL_BLT_ST_START      0x02
#define CL_BLT_ST_RESET      0x04
#define CL_BLT_ST_FIFOUSED   0x10
#define CL_BLT_ST_PAUSED     0x20
#define CL_BLT_ST_APERTURE2  0x40
#define CL_BLT_ST_AUTOSTART  0x80

/* §blt-busy — the register half of 86Box gd54xx_reset_blit.  A CPU-fed blit is
 * NOT synchronous: START/AUTOSTART only arms it and it stays BUSY until the
 * source stream fills the rectangle.  Everything that ends a blit clears these
 * three bits, and the two start fronts refuse to fire while BUSY is set. */
static void cl_blt_status_clear(void)
{
    vs.cirrus.gr[0x31] &= (UINT8)~(CL_BLT_ST_START | CL_BLT_ST_BUSY | CL_BLT_ST_FIFOUSED);  gd54xx_mark_sync_dirty();   /* §sync-dirty */
}

void cirrus_blt_start(void);
/* An operation completed: start the queued set if one is waiting (§blt-dbuf).
 * GR31[0] stays 1 until every buffered BitBLT is done (13843-13845). */
static void cl_blt_complete(void)
{
    extern void cirrus_blt_done_flip(void);
    cirrus_blt_done_flip();      /* CR5E = 111 + GR33[4]: BitBLT-synchronous switch */
    cl_blt_status_clear();
    if (g_cl_blt_queued) {
        g_cl_blt_queued = FALSE;
        vs.cirrus.gr[0x31] |= CL_BLT_ST_BUSY;  gd54xx_mark_sync_dirty();   /* §sync-dirty */
        cirrus_blt_start();
    }
}

JIT_ABI static UINT32 cl_memsys_read(void *ctx, UINT32 addr, UINT32 size);
JIT_ABI static void   cl_memsys_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size);
static void   cl_blt_latch(struct cl_blt_ctx *c);

/* §cpu-store-watch — the last hole in §vram-watch.
 *
 * Every probe above sits inside a DEVICE handler, so it can only see a store
 * that faulted.  A guest store that reaches VRAM through the JIT's
 * fast host-pointer path (lmem_put §fast) or through plain guest_pages[] RAM
 * never enters a handler at all, and the whole set of probes then reports
 * "nobody wrote this page" for a page the guest is actively painting.  This
 * hook is called from lmem_put with the FINAL host destination, so it answers
 * "who wrote it" for the paths that have no device on them.  Env gate is the
 * same VRAM_WATCH window; silent (and one compare) when unset. */
void osa_cpu_store_probe(const UINT8 *hostp, UINT32 lin, UINT32 gpa,
                         UINT32 w, UINT64 val, UINT16 cs, UINT32 rip)
{
    if (!vs.memory || !hostp) return;
    UINT64 off = (UINT64)(UINTN)hostp - (UINT64)(UINTN)vs.memory;
    if (off >= vs.memsize) return;                    /* not VRAM */
    if (!vram_watch_hit((UINT32)off)) return;
    serial_printf("[vramw] cpu-store vram=%x lin=%x gpa=%x w=%d val=%x cs:ip=%x:%x\n",
                  off, (UINT64)lin, (UINT64)gpa, (UINT64)w, (UINT64)val,
                  (UINT64)cs, (UINT64)rip);
}


/* Trap/untrap the linear framebuffer aperture (BAR0) so streamed source bytes
 * fault into cl_memsys_write instead of landing in VRAM.  lfb_slot_base/on are
 * this file's LFB-slot statics (vbe_lfb_reeval). */
static BOOLEAN cirrus_mmio_owns_linear(void);   /* §clmmio-pciaddr — 정의는 아래 */
static void cl_memsys_trap(BOOLEAN on)
{
    if (on && g_clms.alt) {                                    /* §cl-bc000 */
        g_clms.alt_handle = mmio_register(0xBC000, 0x4000, 0, (void *)&g_clms,
                                          cl_memsys_read, cl_memsys_write);
        for (UINT32 i = 0; i < 4; i++)
            vm_set_page_perm(vcpu, 0xBC000 + i * GUEST_PAGE_SIZE, FALSE, FALSE, FALSE);
        return;
    }
    if (!on && g_clms.alt_handle >= 0) {
        mmio_unregister(g_clms.alt_handle);
        g_clms.alt_handle = -1;
        for (UINT32 i = 0; i < 4; i++)
            vm_set_page_perm(vcpu, 0xBC000 + i * GUEST_PAGE_SIZE, TRUE, TRUE, TRUE);
    }
    if (on) {
        if (!lfb_slot_on) return;   /* no linear aperture mapped: nothing to trap */
        if (g_clms.lfb_trapped) return;   /* §cl-lazy-untrap — 앞 스트림의 가로채기가 아직 서 있다: 그대로 쓴다 */
        g_clms.lfb_trapped = TRUE;
        lfb_pace_sync();                                       /* §lfb-pace — 스트림이 LFB 를 쥔다: 비킨다 */
        vm_map_region(vcpu, lfb_slot_base, 0, 0, FALSE);      /* drop slot → trap */
        /* ★§clmmio-pciaddr 페이지 (슬롯 마지막 페이지 · BLT 레지스터) 는 덮지 않는다 — 덮으면 그 페이지의 BLT 프로그래밍이 VRAM 으로
         *   샌다.  스트림마다 바로 풀던 동안은 드라이버가 스트림 «뒤» 에야 레지스터를 만져 드러나지 않았고, §cl-lazy-untrap 이
         *   가로채기를 2 ms 남기자 Win98 (SeaBIOS cirrus) 로그온 창의 글자가 첫 자만 그려졌다 (2026-11-09 사용자). */
        UINT32 tlen = vs.memsize - ((cirrus_mmio_owns_linear() && vs.memsize > GUEST_PAGE_SIZE) ? GUEST_PAGE_SIZE : 0u);
        g_clms.ap_handle = mmio_register(lfb_slot_base, tlen, 0, &vs,
                                         cl_memsys_read, cl_memsys_write);
    } else {
        if (!g_clms.lfb_trapped) return;
        g_clms.lfb_trapped = FALSE;
        if (g_clms.ap_handle >= 0) {
            mmio_unregister(g_clms.ap_handle);
            g_clms.ap_handle = -1;
        }
        vm_map_region(vcpu, lfb_slot_base, (UINT64)(UINTN)vs.memory, vs.memsize, TRUE);
        vbe_lfb_jit_set(lfb_slot_base, 0, vs.memsize, TRUE);   /* restore jit view */
        lfb_pace_sync();                                       /* §lfb-pace — 스트림이 놓았다 */
    }
}

/* ★§cl-lazy-untrap — CPU 공급 BLT (글자 · 아이콘) 마다 가로채기를 걸고 풀면 매번 슬롯 떼기·붙이기 + MMIO 표 다시 짜기
 *   (mmio_pm_rebuild) + TLB 범위 비우기가 두 번씩 든다.  Win98 폴더 스크롤 한 번에 글자 BLT 477 개 — perf (cirrus · JIT_RING0=0)
 *   로 vCPU 의 ~9–10 % (2026-11-09).  그래서 스트림이 끝나도 바로 풀지 않고 게스트 시각 CL_UNTRAP_US 뒤에 푼다; 그 안에 다음 스트림이
 *   오면 서 있는 가로채기를 그대로 쓴다.  가로챈 채 쉬는 동안 LFB 쓰기는 VRAM 에 그대로 (cl_memsys_write — 일시정지 갈래와 같다),
 *   읽기는 원래 VRAM 이다 (cl_memsys_read) · 버스 시간은 같은 문맥 (&vs) 표로 청구된다.  LFB 가 움직이면 (vbe_lfb_reeval) · 리셋 ·
 *   스냅샷은 바로 푼다.  CL_LAZY_UNTRAP=0 이면 예전대로 스트림마다 푼다. */
#define CL_UNTRAP_US 2000u
static int g_cl_untrap_timer = -1;
static int g_cl_lazy_on = -1;
static void cl_untrap_cancel(void)
{
    if (g_cl_untrap_timer >= 0) { timer_unregister(g_cl_untrap_timer); g_cl_untrap_timer = -1; }
}
static void cl_untrap_now(void)                 /* 쉬는 가로채기를 지금 푼다 (스트림이 돌고 있으면 안 건드린다) */
{
    cl_untrap_cancel();
    if (!g_clms.active && g_clms.lfb_trapped) cl_memsys_trap(FALSE);
}
static void cl_untrap_fire(void *arg, UINT64 sched) { (void)arg; (void)sched; cl_untrap_now(); }
static void cl_untrap_later(void)
{
    if (g_cl_lazy_on < 0) { const char *e = getenv("CL_LAZY_UNTRAP"); g_cl_lazy_on = !(e && e[0] == '0'); }
    /* ★§untrap-replay (12-19) — 기록/재생 판은 바로 푼다: 지연은 호스트 시계로 흐르는데, 가로채는 동안의 LFB 엔 벌크 쓰기가 없어 REP 가
     *   원소마다 세이고 풀린 뒤엔 한 번으로 세인다 → 푸는 때가 gcount 에 섞여 재생이 갈렸다 (Win98 cirrus 7/7 · 바로 풀면 0/7). */
    if (!g_cl_lazy_on || g_jrr_mode != JRR_OFF || !g_clms.lfb_trapped) { cl_memsys_trap(FALSE); return; }
    if (g_cl_untrap_timer >= 0) timer_unregister(g_cl_untrap_timer);
    g_cl_untrap_timer = timer_register_bsp(cl_untrap_fire, NULL, CL_UNTRAP_US);
    if (g_cl_untrap_timer < 0) cl_memsys_trap(FALSE);   /* 바퀴가 찼다 — 바로 푼다 */
}
void cirrus_memsys_untrap_now(void) { cl_untrap_now(); }   /* vbe_lfb_reeval — LFB 가 움직이기 전에 */

/* ★§lfb-pace — 페이서 판의 LFB 버스 시간 (docs/cpu/DESIGN-PACER.md §5.3).
 *
 * LFB 슬롯은 JIT 에게 호스트 포인터 빠른 길이라 쓰기가 어떤 장치도 안 지나고, 그래서 장부에 0 이 청구됐다.
 * 86Box 는 카드 표대로 매 접근에 버스 시간을 뺀다 (vid_cl54xx.c timing_gd54xx_pci: 쓰기 4·4·8 · 읽기 10·10·20 PCI 클럭).
 * 실측 2026-10-31 Pandemonium (Win98 cirrus · 같은 지도 화면): 86Box 한 프레임 34 ms · 그 쓰기 비용만 0 으로 한 빌드 8 ms ·
 * 우리 (JIT · 페이서 4) 12~14 ms — 게임의 프레임 제한기가 «게임이 빠르다» 로 보고 Sleep 하다 Win98 의 5 ms 눈금에 35 ms 를
 * 받아 25 프레임마다 꺼졌다 켜졌다 (주기적 3 배 가속).
 *
 * 페이서가 켜진 동안 슬롯 위에 «VRAM 을 그대로» 읽고 쓰는 영역을 둔다.  문맥이 &vs 라 vga_bus_timing_update 의 카드 표를
 * 받고, JIT 은 이 페이지를 장치 프레임으로 보아 직행 썽크가 표를 읽어 접근마다 청구한다 (`rep movs` 는 벌크 = 원소 수 × 표).
 * HV 의 EPT 슬롯은 그대로다 (region_for 의 perm 그림자는 RAM 페이지만 보고, HV 는 슬롯에서 exit 하지 않는다 — 페이서도
 * 없다).  페이서가 꺼진 판은 등록하지 않는다 — 빠른 길 그대로.
 * Cirrus 는 슬롯 마지막 페이지에 §clmmio-pciaddr (BLT MMIO) 가 산다 — 겹치면 슬롯 번호가 이기므로 그 페이지는 뺀다.
 * BitBLT 스트림이 LFB 를 쥘 때(cl_memsys_trap)는 비킨다. */
static int    g_lfb_pace_h[3] = { -1, -1, -1 };   /* the region · or its pieces around Voodoo3 CMDFIFO carves */
static UINT64 g_lfb_pace_sig;
static UINT64 g_lfb_pace_base;
static UINT32 g_lfb_pace_len, g_lfb_pace_off;
/* ★핸들러는 vs.memory 를 읽지 않는다 — VGA 저장(vga_snap_save_stream)이 구조체를 쓰는 동안 그것을 NULL 로 비우고,
 *   vCPU 가 아닌 스레드의 저장(prun keysnap)과 겹치면 NULL 을 밟는다 (2026-10-31 실측: 링 0 KVM_RUN EFAULT).
 *   VRAM 백킹은 전원부터 끝까지 그대로라 등록 때 잡아 둔다. */
static UINT8 *g_lfb_pace_mem;
static UINT32 g_lfb_pace_mask;
JIT_ABI static UINT32 lfb_pace_read(void *ctx, UINT32 a, UINT32 size)
{
    (void)ctx;
    const UINT8 *p = g_lfb_pace_mem + (a & g_lfb_pace_mask);
    return size == 1u ? *p : size == 2u ? *(const UINT16 *)p : *(const UINT32 *)p;
}
JIT_ABI static void lfb_pace_write(void *ctx, UINT32 a, UINT32 v, UINT32 size)
{
    (void)ctx;
    UINT8 *p = g_lfb_pace_mem + (a & g_lfb_pace_mask);
    if (size == 1u) *p = (UINT8)v; else if (size == 2u) *(UINT16 *)p = (UINT16)v; else *(UINT32 *)p = v;
}
static BOOLEAN lfb_pace_write_bulk(void *ctx, UINT32 a, const UINT8 *src, UINT32 len, UINT32 esz)
{
    (void)ctx; (void)esz;
    a &= g_lfb_pace_mask;
    if ((UINT64)a + len > (UINT64)g_lfb_pace_mask + 1u) return FALSE;
    __builtin_memcpy(g_lfb_pace_mem + a, src, len);
    return TRUE;
}
static void lfb_pace_sync(void)
{
    UINT32  len  = lfb_slot_len - ((vs.cirrus.active && lfb_slot_len > 0x1000u) ? 0x1000u : 0u);
    BOOLEAN want = g_mmio_pace_hook && lfb_slot_on && !g_clms.lfb_trapped && vs.memory && len;
    /* ★Voodoo3 — the pages banshee.c carves for a CMDFIFO (§lfb-cmdfifo) stay out of this region (it
     *   is registered first, so it would win them, and its §vram-direct thunk stores without a callback):
     *   the region becomes the pieces around them, like the Cirrus BLT page above. */
    UINT32 clo[2] = { 0, 0 }, chi[2] = { 0, 0 };
    UINT32 nc = (want && vga_card_is_banshee()) ? banshee_lfb_carves(clo, chi, len) : 0u;
    UINT64 sig = ((UINT64)clo[0] << 32 | chi[0]) ^ ((UINT64)clo[1] << 32 | chi[1]) * 0x9E3779B97F4A7C15ull ^ nc;
    if (g_lfb_pace_h[0] >= 0 && (!want || g_lfb_pace_base != lfb_slot_base || g_lfb_pace_len != len ||
                                 g_lfb_pace_off != lfb_slot_off || g_lfb_pace_sig != sig)) {
        for (int i = 0; i < 3; i++)
            if (g_lfb_pace_h[i] >= 0) { mmio_unregister(g_lfb_pace_h[i]); g_lfb_pace_h[i] = -1; }
    }
    if (want && g_lfb_pace_h[0] < 0) {
        g_lfb_pace_mem = vs.memory; g_lfb_pace_mask = vs.memsize - 1u;
        UINT32 at = 0, k = 0;
        for (UINT32 i = 0; i <= nc && k < 3; i++) {
            UINT32 end = i < nc ? clo[i] : len;
            if (end > at) {
                int h = mmio_register(lfb_slot_base + at, end - at, lfb_slot_off + at, &vs, lfb_pace_read, lfb_pace_write);
                if (h >= 0) {
                    mmio_set_write_bulk(h, lfb_pace_write_bulk);
                    mmio_set_direct(h, g_lfb_pace_mem, g_lfb_pace_mask);   /* §vram-direct — 콜백이 하는 일 그대로 */
                }
                g_lfb_pace_h[k++] = h;
            }
            if (i < nc) at = chi[i];
        }
        if (g_lfb_pace_h[0] >= 0) {
            g_lfb_pace_base = lfb_slot_base; g_lfb_pace_len = len; g_lfb_pace_off = lfb_slot_off; g_lfb_pace_sig = sig;
            static int said;
            if (!said++) serial_printf("[VBE] §lfb-pace: LFB @0x%x %d KB 에 버스 시간 청구 (페이서 판)\n",
                                       lfb_slot_base, (UINT64)(len >> 10));
        }
    }
}
/* ★§win-pace — 페이서 판의 레거시 창(A0000-AFFFF) 버스 시간.
 *
 * 뱅크 SVGA(VESA 뱅크 모드 · Cirrus 패킹 창 · S3 뱅크)와 체인-4 창은 그 페이지를 VRAM 에 «직접» 사상한다
 * (cirrus_update_bank · vbe_remap_window_to_bank · vga_mem_ept_update) — 장치를 안 지나니 장부에 0 이 청구됐다.
 * 실측 2026-11-02 Video Speed 3.10 (msdoskr/cirrus-real · JIT_PACE=4): VESA 101h/111h 쓰기·읽기 286 MB/s (주메모리 속도),
 * 86Box 15.1/6.2 MB/s.  LFB 는 §lfb-pace 가 덮었고 이 창만 빠져 있었다.
 *
 * 페이서가 켜진 동안 창 위에 «직접 사상 위» 영역(mmio_set_over_direct)을 둔다 — 페이지가 지금 VRAM 에 직접 사상돼 있을
 * 때만 이 영역이 이긴다.  트랩된 페이지(평면 엔진 · 죽은 창)는 perm 이 없어 원래 주인이 받는다.  ★바이트는 «그 순간의»
 * 사상(guest_pages)으로 읽고 쓴다 — 뱅크 전환이 초당 수천 번이어도 등록을 고칠 일이 없고, 낡은 뱅크 오프셋이 생길 자리가
 * 없다.  문맥은 vga_bus_win_ctx() — 카드 표와 같되 S3 뱅크 SVGA 에서는 §s3-banked-real 실측 값. */
static int g_win_pace_h = -1;
static inline UINT8 *win_pace_ptr(UINT32 a)   /* a = 창 안 오프셋 (gpa − A0000) */
{
    UINT32 gpa = 0xA0000u + (a & 0xFFFFu);
    return guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFFu);
}
JIT_ABI static UINT32 win_pace_read(void *ctx, UINT32 a, UINT32 size)
{
    (void)ctx;
    vga_bus_win_check();                              /* §s3-banked-real — 창 모드가 바뀌었으면 표를 (이 접근은 옛 표) */
    if (((a & 0xFFFu) + size) > 0x1000u) {            /* 페이지 걸침 — 바이트로 (두 뱅크가 다를 수 있다) */
        UINT32 v = 0;
        for (UINT32 i = 0; i < size; i++) v |= (UINT32)*win_pace_ptr(a + i) << (8u * i);
        return v;
    }
    const UINT8 *p = win_pace_ptr(a);
    return size == 1u ? *p : size == 2u ? *(const UINT16 *)p : *(const UINT32 *)p;
}
JIT_ABI static void win_pace_write(void *ctx, UINT32 a, UINT32 v, UINT32 size)
{
    (void)ctx;
    vga_bus_win_check();
    if (((a & 0xFFFu) + size) > 0x1000u) {
        for (UINT32 i = 0; i < size; i++) *win_pace_ptr(a + i) = (UINT8)(v >> (8u * i));
        return;
    }
    UINT8 *p = win_pace_ptr(a);
    if (size == 1u) *p = (UINT8)v; else if (size == 2u) *(UINT16 *)p = (UINT16)v; else *(UINT32 *)p = v;
}
static BOOLEAN win_pace_write_bulk(void *ctx, UINT32 a, const UINT8 *src, UINT32 len, UINT32 esz)
{
    (void)ctx; (void)esz;
    if ((UINT64)a + len > 0x10000u) return FALSE;
    vga_bus_win_check();
    while (len) {                                     /* 페이지마다 — 페이지마다 사상이 다르다 */
        UINT32 n = 0x1000u - (a & 0xFFFu);
        if (n > len) n = len;
        __builtin_memcpy(win_pace_ptr(a), src, n);
        a += n; src += n; len -= n;
    }
    return TRUE;
}
static void win_pace_sync(void)
{
    BOOLEAN want = g_mmio_pace_hook && vs.memory && guest_pages;
    if (g_win_pace_h >= 0 && !want) { mmio_unregister(g_win_pace_h); g_win_pace_h = -1; }
    if (want && g_win_pace_h < 0) {
        g_win_pace_h = mmio_register(0xA0000, 0x10000, 0x00000, vga_bus_win_ctx(), win_pace_read, win_pace_write);
        if (g_win_pace_h >= 0) {
            mmio_set_write_bulk(g_win_pace_h, win_pace_write_bulk);
            mmio_set_over_direct(g_win_pace_h, vs.memory, vs.memory + vs.memsize);
            serial_printf("[VBE] §win-pace: A0000 창 (VRAM 직접 사상일 때) 에 버스 시간 청구 (페이서 판)\n");
        }
    }
}

/* 페이서가 켜질 때 (jit init) — 슬롯이 이미 서 있으면 지금 단다. */
void vbe_lfb_pace_sync(void) { lfb_pace_sync(); win_pace_sync(); }

/* §cl-sys-a0000 — the stream may also arrive through the A0000 window (TRM
 * 8213-8221: «writes to the display memory address range are sent to the BitBLT
 * engine»).  In packed SVGA that window is EPT-direct, so while a stream is
 * armed the card engine takes it over (cirrus_engine_owns_mode) and
 * gd54xx_write feeds the bytes in.  Re-deciding the mapping at arm and at
 * teardown is cheap: the Win3.1 / Win95 drivers arm a handful of streams per
 * boot (measured 2026-10-07: 2 and 6). */
BOOLEAN cirrus_memsys_armed(void) { return g_clms.active && !g_clms.alt; }
static void cl_memsys_feed(int ap, UINT8 val);
/* §cl-bc000 — a write that reached BC000-BFFFF; TRUE when the armed stream took
 * it.  size 0 only asks whether such a stream is armed. */
BOOLEAN cirrus_memsys_alt_take(UINT32 w, UINT32 value, UINT32 size)
{
    (void)w;
    if (!g_clms.active || !g_clms.alt) return FALSE;
    for (UINT32 i = 0; i < size; i++) cl_memsys_feed(0, (UINT8)(value >> (i * 8)));
    return TRUE;
}
static void cl_memsys_window(void)
{
    vga_mem_ept_update();
}

/* Tear the stream down WITHOUT touching the status register — 86Box's
 * re-arm path (mem_sys_src with count==0xffffffff) does not reset_blit. */

static void cl_memsys_abort(void)
{
    if (!g_clms.active) return;
    debug_printf(DBG_CLS_GEOM, "[clms] fin steps=%d x=%d y=%d sys_cnt=%d\n",
        (int)g_clms.streamed, (int)g_clms.x_count, (int)g_clms.y_count,
        (int)g_clms.sys_cnt);
    g_clms.active = FALSE;
    cl_untrap_later();          /* §cl-lazy-untrap */
    cl_memsys_window();
}

/* Rectangle complete — 86Box gd54xx_reset_blit: drop the stream AND clear the
 * status bits so the next START/AUTOSTART is allowed through. */
static void cl_memsys_finish(void)
{
    if (!g_clms.active) return;
    cl_memsys_abort();
    cl_blt_complete();
}

/* Reset any in-flight stream (snapshot restore / mode teardown safety). */
void cirrus_memsys_reset(void)
{
    g_cl_blt_queued = FALSE;
    g_clpat_valid   = FALSE;   /* §cl-patcache — host state, never carried */
    if (g_clms.active) cl_memsys_finish();
    cl_untrap_now();            /* §cl-lazy-untrap — 쉬는 가로채기도 지금 */
    g_clms.ap_handle = -1;
    g_clms.alt_handle = -1;

    /* ★§load-blt-idle — a loaded machine cannot be mid-blit, so its BLT status
     * must not claim to be.
     *
     * Our start fronts are EDGE triggered (§blt-busy): `cirrus_blt_start` runs
     * only on a 0->1 transition of START, and AUTOSTART refuses while BUSY is
     * set.  A payload that restores GR31 with those bits already set therefore
     * arms a permanent refusal — the guest writes START, there is no edge because
     * the bit was already 1, and **no blit ever runs again**.  Nothing else looks
     * wrong: registers all read back correctly and the guest keeps programming
     * banks, so the only visible effect is that everything the driver draws
     * through the accelerator silently disappears.
     *
     * Measured 2026-08-15 on the 86Box->us cross-load: GR31 read back 0x02
     * (START) 1,673 times where a native run reads 0x00, and the whole run
     * issued ZERO blits against a native paint's 43 — dialog frames and fills
     * gone, CPU-drawn text still there.
     *
     * The in-flight half of a blit is host state that no payload carries
     * ([[project_snapshot_drops_inflight_device_ops]]), which is exactly why the
     * register half must be brought back to idle rather than trusted. */
    vs.cirrus.gr[0x31] &= (UINT8)~(CL_BLT_ST_START | CL_BLT_ST_BUSY | CL_BLT_ST_FIFOUSED);  gd54xx_mark_sync_dirty();   /* §sync-dirty */
}

/* Consume one streamed chunk — a full 32-bit dword for the raw / dword-
 * granularity shapes, or a single mask byte for byte-granularity colour-expand
 * (86Box gd54xx_mem_sys_src, the `else if (countminusone)` branch).  Walks the
 * destination rectangle applying the ROP and breaks at end-of-scanline so the
 * next chunk realigns (the driver pads each source line out to a boundary).
 *
 * Uses the set latched at the arm (§clms header, §blt-dbuf). */
static void cl_memsys_chunk(UINT32 cpu_dat)
{
    const struct cl_blt_ctx c = g_clms.c;

    UINT8 *vram   = vs.memory;
    UINT32 m      = c.vram_mask;
    int    colexp = (c.mode & CL_BLT_COLOREXPAND) != 0;
    int    key_on = !colexp && (c.mode & CL_BLT_TRANSPCOMP) && c.pixel_width <= 2;
    int    mask_shift;

    if (!colexp || (c.modeext & CL_BLTEXT_DWORDGRAN)) {
        /* Line-start dword phase from the mask register bits 5-6: the first
         * dword of each scanline may skip leading bytes; mid-line dwords start
         * at 0.  Only the raw shape shifts the data — colour-expand indexes the
         * mask with mask_shift instead. */
        UINT32 lead = (!g_clms.xx_count && !g_clms.x_count) ? (UINT32)((c.mask >> 5) & 3) : 0;
        UINT32 byte_pos = lead << 3;
        mask_shift = 31 - (int)byte_pos;
        if (!colexp) cpu_dat >>= byte_pos;
        /* The skipped lead is CLIPPED, not dropped: the guest points the
         * destination left of the data and widens the line to cover it, so the
         * first valid source byte lands `lead` source bytes in (TRM 14032-14035).
         * 86Box (vid_cl54xx.c:4026-4034) writes it at the start address instead. */
        if (lead) {
            UINT32 adv = colexp ? lead * 8u * (UINT32)c.pixel_width : lead;
            if (adv > (UINT32)c.width) adv = (UINT32)c.width;
            g_clms.dst_backup += adv * (UINT32)c.dir;
            g_clms.x_count    += adv;
        }
    } else {
        mask_shift = 7;              /* one byte = 8 mask bits, MSB first */
    }

    while (mask_shift > -1) {
        UINT8 exp;
        int   bitmask;

        if (colexp) {
            bitmask = (int)((cpu_dat >> mask_shift) & 1);
            exp     = cl_color_expand(c.mode, bitmask, c.fg, c.bg, (int)g_clms.xx_count);
        } else {
            exp     = (UINT8)(cpu_dat & 0xff);
            bitmask = 1;
        }

        UINT8 *dst    = &vram[g_clms.dst_backup & m];
        UINT8  target = cl_rop(c.rop, *dst, exp);
        int    skip   = (c.pixel_width == 3 && colexp)
                      ? ((int)(g_clms.x_count + g_clms.xx_count) < c.pattern_x)
                      : ((int)g_clms.x_count < c.pattern_x);
        if (key_on) {
            /* §cl-key: the decision needs the whole pixel, and a 16 bpp
             * pixel's two bytes can arrive in different dwords — hold the
             * bytes until the pixel is complete. */
            UINT32 b = g_clms.x_count % (UINT32)c.pixel_width;
            if (b == 0) g_clms.kvalid = 0;
            g_clms.kbyte[b] = exp; g_clms.kdst[b] = g_clms.dst_backup;
            g_clms.kvalid |= (UINT8)(1u << b);
            if (b == (UINT32)c.pixel_width - 1u && cl_key_pass(&c, g_clms.kbyte))
                for (UINT32 i = 0; i < (UINT32)c.pixel_width; i++)
                    if (g_clms.kvalid & (1u << i)) {
                        UINT8 *d = &vram[g_clms.kdst[i] & m];
                        UINT8  t = cl_rop(c.rop, *d, g_clms.kbyte[i]);
                        cl_blt_store(d, t);
                    }
        } else
            cl_blit_px(c.mode, c.modeext, bitmask, skip, dst, target);

        g_clms.dst_backup += (UINT32)c.dir;
        g_clms.streamed++;

        if (colexp)
            g_clms.xx_count = (g_clms.xx_count + 1) % (UINT32)c.pixel_width;

        if (g_clms.xx_count) continue;      /* mid-pixel: same mask bit again */

        /* One mask bit / one source byte consumed. */
        if (colexp) mask_shift--;
        else      { cpu_dat >>= 8; mask_shift -= 8; }

        g_clms.x_count = (g_clms.x_count + (colexp ? (UINT32)c.pixel_width : 1))
                       % ((UINT32)c.width + 1);
        if (g_clms.x_count == 0) {
            g_clms.y_count = (g_clms.y_count + 1) % ((UINT32)c.height + 1);
            if (g_clms.y_count)
                g_clms.dst_backup = c.dst_addr + c.dst_pitch * g_clms.y_count * (UINT32)c.dir;
            else { cl_memsys_finish(); return; }   /* rectangle complete */
            break;   /* discard the rest of this chunk (scanline realign) */
        }
    }
    /* Runaway guard — upstream has none, but upstream cannot be wedged by a
     * lost stream byte.  The ceiling is pathological, not a rectangle bound:
     * a legitimate blit cannot walk more destination bytes than there is VRAM. */
    if (g_clms.streamed > (UINT64)vs.memsize) cl_memsys_finish();
}

/* §blt-apertures — which byte lane of the accumulating dword this source byte
 * lands in (86Box gd54xx_mem_sys_pos_adj).  Apertures 1 and 2 are the SAME
 * VRAM seen through swapped byte lanes; the driver picks one to get the mask
 * bit order it wants without shuffling in software.  The swap applies only to
 * byte-granularity colour expand — dword granularity reads the lanes straight,
 * which is why the driver uses aperture 2 for exactly those blits. */
static UINT32 cl_memsys_pos_adj(int ap, UINT32 pos)
{
    if ((g_clms.c.mode & CL_BLT_COLOREXPAND) &&
        !(g_clms.c.modeext & CL_BLTEXT_DWORDGRAN)) {
        if (ap == 1) return pos ^ 1;
        if (ap == 2) return pos ^ 3;
    }
    return pos;
}

/* 86Box gd54xx_mem_sys_src_write: accumulate a dword, then hand it to the
 * engine — as FOUR separate 8-bit mask feeds for byte-granularity colour
 * expand (low byte first), or as one 32-bit chunk otherwise. */
static void cl_memsys_feed(int ap, UINT8 val)
{
    UINT32 adj;

    if (!g_clms.active) return;
    adj = cl_memsys_pos_adj(ap, g_clms.sys_cnt);
    g_clms.sys_src32 &= ~(0xffu << (adj << 3));
    g_clms.sys_src32 |= (UINT32)val << (adj << 3);
    g_clms.sys_cnt = (g_clms.sys_cnt + 1) & 3;
    if (g_clms.sys_cnt) return;

    if ((g_clms.c.mode & CL_BLT_COLOREXPAND) &&
        !(g_clms.c.modeext & CL_BLTEXT_DWORDGRAN)) {
        for (int i = 0; i < 32 && g_clms.active; i += 8)
            cl_memsys_chunk((g_clms.sys_src32 >> i) & 0xff);
    } else {
        cl_memsys_chunk(g_clms.sys_src32);
    }
}

/* The trapped linear aperture during a stream (ctx = &vs; addr = offset in
 * aperture 0): «Reads are always permitted and return valid data» (TRM 8212,
 * 13950-13954) — the VRAM, as the A0000 path already gives.  The GR31[6]
 * BC000 aperture (ctx = &g_clms) is write-only BitBLT data: reads give 0.
 * (cl46res blt_rd_sys_lfb) */
JIT_ABI static UINT32 cl_memsys_read(void *ctx, UINT32 addr, UINT32 size)
{
    UINT32 v = 0;
    if (ctx == (void *)&g_clms || !vs.memory || !vs.memsize) return 0;
    for (UINT32 i = 0; i < size; i++)
        v |= (UINT32)vs.memory[(addr + i) & (vs.memsize - 1)] << (i * 8);
    return v;
}

/* §cl-sys-a0000 — an armed system-to-screen BitBLT takes writes to the display
 * memory address range as source data unless GR31[5] pauses it (TRM 8213-8221);
 * 86Box gd54xx_write diverts the A0000 window on the same predicate.  Returns
 * TRUE when the byte was consumed. */
BOOLEAN cirrus_memsys_take_window_byte(UINT8 val)
{
    if (!g_clms.active || g_clms.alt || (vs.cirrus.gr[0x31] & CL_BLT_ST_PAUSED)) return FALSE;
    cl_memsys_feed(0, val);
    return TRUE;
}

JIT_ABI static void cl_memsys_write(void *ctx, UINT32 addr, UINT32 value, UINT32 size)
{
    /* GR31[5] Pause: display-memory writes are ordinary writes and the engine
     * ignores them (TRM 8207-8216) — through the linear aperture as through
     * A0000.  The BC000 aperture is not display memory. (cl46res pause_lfb) */
    if (ctx != (void *)&g_clms && (!g_clms.active || (vs.cirrus.gr[0x31] & CL_BLT_ST_PAUSED))) {   /* §cl-lazy-untrap — 쉬는 가로채기도 */
        if (!vs.memory || !vs.memsize) return;
        for (UINT32 i = 0; i < size; i++)
            vs.memory[(addr + i) & (vs.memsize - 1)] = (UINT8)(value >> (i * 8));
        return;
    }
    /* 86Box ignores the stream address — consume sequentially */
    for (UINT32 i = 0; i < size; i++)
        cl_memsys_feed(0, (UINT8)(value >> (i * 8)));
}

/* ================================================================== */
/* §blt-apertures — the CL-GD5436+ 16MB linear window                 */
/* ================================================================== */
/*
 * A GD5436+ on PCI decodes SIXTEEN megabytes at BAR0, not four: the same 4MB
 * of VRAM appears four times, and the copy is selected by the guest physical
 * address bits [23:22] (86Box gd543x_recalc_mapping sets `size = 16MB` for
 * >= CLGD5436 and `aperture_mask = 0x03` exactly when size >= 16MB;
 * gd54xx_get_aperture is `(addr >> 22) & aperture_mask`, and every linear
 * accessor then does `addr &= 0x003fffff`).
 *
 * Apertures 1 and 2 exist for ONE purpose: a CPU-fed BitBLT source stream
 * written through them has its byte lanes swapped on the way into the blitter
 * (cl_memsys_pos_adj).  The Win3.1 256-colour driver uses that to push
 * colour-expand glyph masks in the bit order the engine wants without
 * shuffling them itself.
 *
 * ★This is an INPUT to the guest's behaviour, not a detail.  Measured
 * 2026-08-03: with a 4MB BAR the driver streamed every glyph through aperture
 * 0; the moment BAR0 advertised 16MB it switched to aperture 1 (byte
 * granularity) and aperture 2 (dword granularity) — the same apertures, and
 * byte-for-byte the same stream, as the 86Box oracle.  Aperture 0 keeps its
 * KVM slot (it is the framebuffer and must stay fast); 1-3 are trapped,
 * because they are rare and must be able to divert into the blitter.
 */
#define CL_AP_SIZE   0x400000u                 /* one 4MB aperture */
static int g_cl_ap_handle = -1;
static UINT64 g_cl_ap_base;                    /* GPA of aperture 1 */

/* Offset within the 16MB window (aperture 0 is the KVM-mapped framebuffer, so
 * only 1-3 reach these handlers). */

/* The region registers with internal base CL_AP_SIZE, so `rel` is the offset within the 16MB aperture
 * block (aperture index = bits [23:22]). */
JIT_ABI static UINT32 cl_aperture_read(void *ctx, UINT32 rel, UINT32 size)
{
    UINT32 off = rel & (vs.memsize - 1);   /* every aperture aliases VRAM */
    UINT32 v = 0;
    if (!vs.memory) return 0;
    for (UINT32 i = 0; i < size; i++)
        v |= (UINT32)vs.memory[(off + i) & (vs.memsize - 1)] << (i * 8);
    return v;
}

JIT_ABI static void cl_aperture_write(void *ctx, UINT32 rel, UINT32 value, UINT32 size)
{
    int    ap  = (int)((rel >> 22) & 3);       /* 86Box gd54xx_get_aperture */

    /* Armed CPU→screen blit: these bytes are the source stream, not stores.
     * 86Box gd54xx_writeb_linear diverts on exactly this predicate. */
    if (g_clms.active && !g_clms.alt && !(vs.cirrus.gr[0x31] & CL_BLT_ST_PAUSED)) {
        for (UINT32 i = 0; i < size; i++)
            cl_memsys_feed(ap, (UINT8)(value >> (i * 8)));
        return;
    }

    if (!vs.memory) return;
    /* §cl-vap — the fourth aperture is the VIDEO aperture (TRM 13219).  With
     * CR3F[4] = 1 (9172-9182): CR3E[3:1] = 000 → YUV12 planar assist — each
     * 1-MB area's 0-512K / 512K-768K / 768K-1M take Y / V / U and steer them
     * into U0 V0 Y1 Y0 dwords (Table 9-7 13243-13249, Eq. 9-12..9-14
     * 16261-16300, Figure 9-12); CR3E[3:1] = 100/101 → RGB auto-decimation —
     * the high word (C/BE[3:2]) is ignored, the offset is halved and CR3F[0]
     * replaces A21 (9214-9217).  Byte writes «are not supported» there; they
     * follow the same lane rule here. (cl46vap) */
    if (ap == 3 && (vs.CRTC.reg[0x3F] & 0x10)) {
        UINT32 vf = ((UINT32)vs.CRTC.reg[0x3E] >> 1) & 7u;
        for (UINT32 i = 0; i < size; i++) {
            UINT32 a = (rel & 0x3FFFFFu) + i, fb;
            if (vf == 0) {
                UINT32 area = a & ~0xFFFFFu, o = a & 0xFFFFFu;
                fb = (o < 0x80000u) ? area + 4u * (o >> 1) + ((o & 1u) ? 2u : 3u)
                   : (o < 0xC0000u) ? area + 4u * (o - 0x80000u) + 1u
                                    : area + 4u * (o - 0xC0000u);
            } else if (vf == 4 || vf == 5) {
                if (a & 2u) continue;                          /* the high word */
                fb = (((UINT32)vs.CRTC.reg[0x3F] & 1u) << 21) | ((a & ~3u) >> 1) | (a & 1u);
            } else fb = a;
            vs.memory[fb & (vs.memsize - 1)] = (UINT8)(value >> (i * 8));
        }
        return;
    }
    {
        UINT32 off = rel & (vs.memsize - 1);       /* every aperture aliases VRAM */
        if (vram_watch_hit(off))                   /* §vram-watch (cirrus_gd54xx.c) */
            serial_printf("[vramw] aperture%d rel=%x -> vram=%x size=%d val=%x\n",
                          (UINT64)ap, (UINT64)rel, (UINT64)off, (UINT64)size, (UINT64)value);
        for (UINT32 i = 0; i < size; i++)
            vs.memory[(off + i) & (vs.memsize - 1)] = (UINT8)(value >> (i * 8));
    }
}

/* Trap apertures 1-3 for the life of the LFB mapping.  Called from
 * vbe_lfb_reeval right after aperture 0's KVM slot is installed. */
void cirrus_blt_apertures_map(UINT64 base)
{
    if (!vs.cirrus.active) return;             /* S3 keeps its single 4MB BAR */
    if (cirrus_chip_id() < CIRRUS_ID_CLGD5436) return;   /* the 16 MB / four-aperture window is 5436+ */
    if (g_cl_ap_handle >= 0 && g_cl_ap_base == base + CL_AP_SIZE) return;
    if (g_cl_ap_handle >= 0) { mmio_unregister(g_cl_ap_handle); g_cl_ap_handle = -1; }
    g_cl_ap_base = base + CL_AP_SIZE;
    /* §cl-ap-region — no vm_map_region(…, FALSE) here.  Apertures 1-3 lie past the
     * LFB region [base, base+memsize), so no slot covers them and they already fault
     * to us.  The call (8b3150ed) meant «delete the slot at this gpa», but a card's
     * region is ONE slot keyed by card, not gpa: it switched off the aperture-0 LFB
     * region vbe_lfb_reeval had just installed — under CPU=HV_ONLY every LFB access
     * of a 5436+ then trapped, and Win98's accelerated driver stalled at logon. */
    g_cl_ap_handle = mmio_register(g_cl_ap_base, 3 * CL_AP_SIZE, CL_AP_SIZE, &vs,
                                   cl_aperture_read, cl_aperture_write);
    serial_print("[VBE] Cirrus BitBLT apertures 1-3 trapped @0x");
    serial_print_hex(g_cl_ap_base);
    serial_print("\n");
}

void cirrus_blt_apertures_unmap(void)
{
    if (g_cl_ap_handle < 0) return;
    mmio_unregister(g_cl_ap_handle);
    g_cl_ap_handle = -1;
    g_cl_ap_base   = 0;
}

/* Arm a MEMSYS-SRC blit (raw or colour-expand) and trap the aperture for the
 * stream — 86Box gd54xx_mem_sys_src with count==0xffffffff.  Only the WALK is
 * initialised, and the register set is latched with it (§blt-dbuf). */
static void cl_memsys_arm(const struct cl_blt_ctx *c)
{
    cl_memsys_abort();          /* previous stream cut short (status untouched) */

    g_clms.c = *c;
    g_clms.dst_backup = c->dst_addr;
    g_clms.x_count = g_clms.xx_count = g_clms.y_count = 0;
    g_clms.sys_src32 = 0; g_clms.sys_cnt = 0;
    g_clms.streamed  = 0;
    g_clms.alt = (vs.cirrus.gr[0x31] & 0x40) && (c->mode & CL_BLT_COLOREXPAND);   /* §cl-bc000 */
    if (g_clms.alt) cl_untrap_now();   /* §cl-lazy-untrap — BC000 스트림 동안 LFB 는 보통 VRAM 이어야 한다 (active 를 세우기 «전») */
    g_clms.active = TRUE;

    cl_untrap_cancel();         /* §cl-lazy-untrap — 서 있으면 그대로 쓴다 */
    const BOOLEAN was_trapped = g_clms.lfb_trapped;
    cl_memsys_trap(TRUE);
    cl_memsys_window();
    debug_printf(DBG_CLS_GEOM, "[clms] arm w=%u h=%u dst=%x pitch=%u rop=%02x mode=%02x "
        "ext=%02x pw=%d fg=%x bg=%x lfb=%d trapped %d->%d ap=%x alt=%d\n",
        c->width + 1, c->height + 1, c->dst_addr, c->dst_pitch, c->rop, c->mode,
        c->modeext, c->pixel_width, c->fg, c->bg, lfb_slot_on ? 1 : 0,
        (int)was_trapped, (int)g_clms.lfb_trapped, (UINT64)(UINT32)g_clms.ap_handle, (int)g_clms.alt);
}

/* §one reader — latch the BLT register file out of vs.cirrus.gr[] into a
 * cl_blt_ctx at START (86Box gd54xx_start_blit). */
static void cl_blt_latch(struct cl_blt_ctx *c)
{
    const UINT8 *g = vs.cirrus.gr;

    c->vram_mask = vs.memsize - 1;
    c->width     = (UINT16)(g[0x20] | (g[0x21] << 8));
    c->height    = (UINT16)(g[0x22] | (g[0x23] << 8));
    c->dst_pitch = (UINT16)(g[0x24] | (g[0x25] << 8));
    c->src_pitch = (UINT16)(g[0x26] | (g[0x27] << 8));
    c->dst_addr  = (UINT32)g[0x28] | ((UINT32)g[0x29] << 8) | ((UINT32)g[0x2a] << 16);
    c->src_addr  = (UINT32)g[0x2c] | ((UINT32)g[0x2d] << 8) | ((UINT32)g[0x2e] << 16);
    c->mask      = g[0x2f];
    c->mode      = g[0x30];
    c->rop       = g[0x32];
    c->modeext   = g[0x33];
    /* Colour registers, up to 32-bit: GR00/GR10/GR12/GR14 = bg byte 0..3,
     * GR01/GR11/GR13/GR15 = fg byte 0..3 (86Box gd543x_mmio_write mapping).
     * For 8bpp only byte 0 is read (color_expand shift==0) so the widening is
     * inert on the packed path. */
    c->bg = (UINT32)g[0x00] | ((UINT32)g[0x10] << 8)
          | ((UINT32)g[0x12] << 16) | ((UINT32)g[0x14] << 24);
    c->fg = (UINT32)g[0x01] | ((UINT32)g[0x11] << 8)
          | ((UINT32)g[0x13] << 16) | ((UINT32)g[0x15] << 24);
    c->trans_col = (UINT16)(g[0x34] | (g[0x35] << 8));
    c->trans_mask = 0;
    /* GD5428 (86Box gd543x_mmio_write · gd54xx_transparent_comp): the register file is
     * narrower below the 5434 — width 11 bits · height 10 · addresses 21 · colours 16 —
     * there is no GR33 (mode extension, 5436+), and the 5426/5428 key has a «don't care»
     * mask in GR38/39. */
    if (!cirrus_is_5434()) {
        c->width    &= 0x07ff;
        c->height   &= 0x03ff;
        c->dst_addr &= 0x1fffff;
        c->src_addr &= 0x1fffff;
        c->bg       &= 0xffff;
        c->fg       &= 0xffff;
    }
    if (cirrus_chip_id() < CIRRUS_ID_CLGD5436) c->modeext = 0;
    if (cirrus_chip_id() == CIRRUS_ID_CLGD5428)
        c->trans_mask = (UINT16)(g[0x38] | (g[0x39] << 8));

    /* Pixel width from mode bits 5:4 (86Box gd54xx_get_pixel_width). */
    switch (c->mode & CL_BLT_PIXWIDTHMASK) {
    case 0x00: c->pixel_width = 1; break;   /*  8bpp */
    case 0x10: c->pixel_width = 2; break;   /* 16bpp (RGB555/565) */
    case 0x20: c->pixel_width = 3; break;   /* 24bpp */
    default:   c->pixel_width = 4; break;   /* 32bpp */
    }

    /* dir + pattern_x are decided before the blit kind is chosen. */
    c->dir = ((c->mode & CL_BLT_BACKWARDS) &&
              !(c->mode & (CL_BLT_PATTERNCOPY | CL_BLT_COLOREXPAND)) &&
              !(c->mode & CL_BLT_TRANSPCOMP)) ? -1 : 1;

    if (c->mode & (CL_BLT_PATTERNCOPY | CL_BLT_COLOREXPAND))
        c->pattern_x = (c->pixel_width == 3) ? (c->mask & 0x1f)
                                             : (c->mask & 0x07) * c->pixel_width;
    else
        c->pattern_x = 0;
}

/* START / AUTOSTART — run the blitter (86Box gd54xx_start_blit).
 * Called from the GR31 and MMIO-0x40 status fronts via §blt-busy. */
void cirrus_blt_start(void)
{
    {   extern void cirrus_shadow_off(void); cirrus_shadow_off(); }   /* §cl-shadow — BLT 는 VRAM 을 읽고 쓴다: 그림자를 먼저 내보내고 덫으로 */
    if (!vs.memory || !vs.memsize) return;

    struct cl_blt_ctx c;
    cl_blt_latch(&c);
    {   /* §cl-cmd-log — CL_CMD_LOG=<n>: BLT n 개의 게스트 시각 · 크기 · 모드 · ROP · 지난 BLT 뒤 장부 항목 (MMIO · REP · IO · 사건 사이클)
         *   · 탕감 (S3_CMD_LOG 의 짝 — 호스트 비용이 게스트 시간으로 새는 자리를 BLT 사이로 가른다) */
        static INT64 left = -1; static UINT64 t_prev, pc[4], pf;
        if (left < 0) { const char *e = getenv("CL_CMD_LOG"); left = (e && *e) ? atoll(e) : 0; }
        if (left > 0) {
            extern UINT64 g_pace_cat[4]; extern UINT64 g_pace_forgiven_all_us;
            left--;
            UINT64 us = guest_now() / (tsc_per_us ? tsc_per_us : 1u);
            serial_printf("[CLCMD] t=%lu us (+%lu) w %u h %u mode %02x rop %02x dst %x | cyc mmio %lu rep %lu io %lu ev %lu · 탕감 %lu us\n",
                          us, us - t_prev, (UINT64)c.width + 1, (UINT64)c.height + 1, (UINT64)c.mode, (UINT64)c.rop, (UINT64)c.dst_addr,
                          g_pace_cat[0] - pc[0], g_pace_cat[1] - pc[1], g_pace_cat[2] - pc[2], g_pace_cat[3] - pc[3],
                          g_pace_forgiven_all_us - pf);
            for (int k = 0; k < 4; k++) pc[k] = g_pace_cat[k];
            pf = g_pace_forgiven_all_us; t_prev = us;
        }
    }
    {   extern int g_rp_on; extern void row_probe(char, UINT32, UINT32, UINT32);   /* §row-probe */
        if (__builtin_expect(g_rp_on > 0, 0))
            row_probe('B', c.dst_addr, (UINT32)(c.width + 1) | ((UINT32)(c.height + 1) << 16), (UINT32)c.rop | (c.dst_pitch << 8) | ((UINT32)(c.mode & CL_BLT_MEMSYSSRC ? 1u : 0u) << 31)); }

    if (c.mode & CL_BLT_MEMSYSSRC) {
        /* CPU→screen image transfer.  Raw (icons, button faces) or colour-
         * expand (every latin text glyph) — both arm the streaming engine and
         * trap the aperture.  86Box gd54xx_mem_sys_src drops the command
         * outright when MEMSYSDEST or PATTERNCOPY is also set. */
        if (c.mode & (CL_BLT_MEMSYSDEST | CL_BLT_PATTERNCOPY)) {
            debug_printf(DBG_CLS_GEOM, "[clblt] memsys-src+dest/pattern → drop mode=%02x\n", c.mode);
            cl_blt_complete();
            return;
        }
        cl_memsys_arm(&c);   /* stays BUSY until the stream fills the rectangle */
        return;
    }
    if (c.mode & CL_BLT_MEMSYSDEST) {
        debug_printf(DBG_CLS_GEOM, "[clblt] SKIP-memsysdest w=%u h=%u dst=%x mode=%02x rop=%02x "
            "ext=%02x pw=%d fg=%x bg=%x\n", c.width+1, c.height+1, c.dst_addr, c.mode, c.rop,
            c.modeext, c.pixel_width, c.fg, c.bg);
        cl_blt_complete();
        return;  /* MEMSYSDEST (CPU read-back) still unported */
    }

    {
        UINT32 pa = (c.src_addr & ~0x07u) & c.vram_mask;
        UINT8 *pp = vs.memory + pa;
        debug_printf(DBG_CLS_GEOM, "[clblt] w=%u h=%u dst=%x src=%x mode=%02x rop=%02x "
            "ext=%02x pw=%d fg=%x bg=%x %s  pat=%02x%02x%02x%02x%02x%02x%02x%02x\n",
            c.width+1, c.height+1, c.dst_addr, c.src_addr, c.mode, c.rop, c.modeext,
            c.pixel_width, c.fg, c.bg, (c.mode & CL_BLT_PATTERNCOPY) ? "pattern" : "normal",
            pp[0],pp[1],pp[2],pp[3],pp[4],pp[5],pp[6],pp[7]);
    }

    if (c.mode & CL_BLT_PATTERNCOPY) cl_pattern_copy(&c);
    else                             cl_normal_blit(&c);

    cl_blt_complete();   /* VRAM-source blits run to completion inside the write */
}

/* §blt-busy — the BLT status register write (MMIO 0x40, mirrored by GR31).
 * 86Box gd543x_mmio_write case 0x40: RESET and START are EDGE triggered off the
 * previous value, and START additionally latches BUSY. */
/* GR33 is write-protected unless GRE[5] or GR31[7] (TRM 11816-11819; 8379-8380
 * also asks for CR5E[5] — the lenient reading is used). */
BOOLEAN cirrus_gr33_writable(void)
{
    if (cirrus_chip_id() < CIRRUS_ID_CLGD5436) return FALSE;   /* no GR33 below the 5436 */
    return (cirrus_gre() & 0x20) || (vs.cirrus.gr[0x31] & CL_BLT_ST_AUTOSTART);
}

void cirrus_blt_status_write(UINT8 val)
{
    UINT8 old = vs.cirrus.gr[0x31];
    /* b4 (buffered register status) and b0 (BLT status) are read-only (TRM
     * 8218-8231): a write keeps the engine's own BUSY and never sets b4. */
    vs.cirrus.gr[0x31] = (UINT8)((val & ~(CL_BLT_ST_BUSY | CL_BLT_ST_FIFOUSED))
                               | (old & (CL_BLT_ST_BUSY | CL_BLT_ST_FIFOUSED)));
    gd54xx_mark_sync_dirty();   /* §sync-dirty */

    if (!(old & CL_BLT_ST_RESET) && (val & CL_BLT_ST_RESET)) {
        g_cl_blt_queued = FALSE;           /* "the entire BitBLT engine immediately resets" */
        cl_memsys_abort();
        cl_blt_status_clear();
    } else if (!(old & CL_BLT_ST_START) && (val & CL_BLT_ST_START)) {
        vs.cirrus.gr[0x31] |= CL_BLT_ST_BUSY;  gd54xx_mark_sync_dirty();   /* §sync-dirty */
        cirrus_blt_start();
    }
}

/* §blt-busy — the CL-GD5436+ AUTOSTART front: writing the destination-address
 * high byte hands the loaded register set to the engine.  Idle: it starts now.
 * BUSY: the set waits in the buffered registers (§blt-dbuf, GR31[4] = 1) and
 * starts when the running operation completes — the host is "one parameter set
 * ahead of the engine" (13866-13867).  Before §blt-dbuf the front was REFUSED
 * here, which dropped the queued blit outright.  A second front while one set
 * is already waiting would be PCI-retried on the card (13886-13893); we cannot
 * stall the write, so the waiting set simply becomes the newer one. */
static void cirrus_blt_autostart(void)
{
    if (cirrus_chip_id() < CIRRUS_ID_CLGD5436) return;           /* AUTOSTART is 5436+ (86Box) */
    if (!(vs.cirrus.gr[0x31] & CL_BLT_ST_AUTOSTART)) return;
    if (vs.cirrus.gr[0x31] & CL_BLT_ST_BUSY) {
        if (g_cl_blt_queued) g_blt_refused_busy++;   /* §silent-drop — overwritten */
        g_cl_blt_queued = TRUE;
        vs.cirrus.gr[0x31] |= CL_BLT_ST_FIFOUSED;  gd54xx_mark_sync_dirty();   /* §sync-dirty */
        return;
    }
    vs.cirrus.gr[0x31] |= CL_BLT_ST_BUSY;  gd54xx_mark_sync_dirty();   /* §sync-dirty */
    cirrus_blt_start();
}

/* ================================================================== */
/* Cirrus MMIO BLT register window (86Box gd543x_mmio_write)          */
/* ================================================================== */
/*
 * In packed / hi-colour SVGA mode the CL-GD5446 exposes its BitBLT register
 * file as a 256-byte MMIO window (86Box gd543x_recalc_mapping).  SR17 bit2
 * (CIRRUS_MMIO_ENABLE) opens it; SR17 bit6 (CIRRUS_MMIO_USE_PCIADDR) clear
 * places it at 0xB8000 — set would move it into the PCI linear aperture, which
 * this driver does not use and we do not emulate.  The Windows 3.1 256-colour
 * driver paints the WHOLE desktop through this path (solid fills, colour-expand,
 * screen-to-screen copies) instead of the GR31 register interface the 16-colour
 * driver uses.  With the window undecoded every BLT command landed in VRAM as
 * data and was dropped, leaving the desktop black while the HW-cursor overlay
 * still drew the pointer — the 256-colour black-screen bug.
 *
 * The window feeds the SAME blitter as GR31: 86Box keeps one blt struct behind
 * both fronts, so each MMIO offset maps to the gr[] index cirrus_blt_start()
 * reads.  Offset 0x40 START (bit1) fires the blit; the CL-GD5436+ dst-addr-high
 * AUTOSTART (offset 0x12 when the status latch bit7 is set) is mirrored too.
 */
#define CIRRUS_SR7_BPP_SVGA         0x01
#define CIRRUS_MMIO_ENABLE          0x04
#define CIRRUS_MMIO_USE_PCIADDR     0x40
#define CIRRUS_BLT_START            0x02   /* status bit1 */
#define CIRRUS_BLT_AUTOSTART        0x80   /* status bit7 (>=5436) */

BOOLEAN cirrus_mmio_owns_b8000(void)
{
    return vs.cirrus.active
        && cirrus_has_mmio()                                  /* 5429+ (86Box) — none on a 5428 */
        && (vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA)       /* packed/hi SVGA  */
        && (vs.cirrus.sr[0x17] & CIRRUS_MMIO_ENABLE)         /* MMIO enabled    */
        && !(vs.cirrus.sr[0x17] & CIRRUS_MMIO_USE_PCIADDR);  /* window at B8000 */
}

/* §clmmio-pciaddr host-side window state.
 *
 * ★These are FILE STATICS, not fields of vs.cirrus — deliberately.  vs.cirrus is
 * serialized into the VGA snapshot head, and growing it mid-struct desynchronises
 * the TLV stream: measured 2026-08-23, adding two fields moved head_bytes
 * 12192 -> 12216 and every snapshot written by another build then failed to load
 * ("Unknown device ''" right after VGA).  The aperture-1-3 handle beside this one
 * (g_cl_ap_handle) already lives out here for the same reason: an mmio_register()
 * handle is HOST state and has no business in an exchange format. */
static int    g_cl_linmmio_handle = -1;
static UINT64 g_cl_linmmio_page   = 0;

/* Let go of the window — called by §load-mmio-teardown before a snapshot load
 * replaces the machine, since mmio.c regions[] is not snapshotted. */
void cirrus_mmio_lin_teardown(void)
{
    if (g_cl_linmmio_handle < 0) return;
    mmio_unregister(g_cl_linmmio_handle);
    if (g_cl_linmmio_page) vm_set_page_perm(vcpu, g_cl_linmmio_page, TRUE, TRUE, TRUE);
    g_cl_linmmio_handle = -1;
    g_cl_linmmio_page   = 0;
}

/* §clmmio-pciaddr — the same window with bit6 SET: the register file moves to
 * the top 256 bytes of the linear aperture.  86Box makes exactly this split
 * (gd543x_recalc_mapping: USE_PCIADDR set => mmio_mapping DISABLED, and
 * gd54xx_{read,write}b_linear then serve `addr >= vram_max - 256` themselves).
 * The two placements are mutually exclusive by construction — bit6 selects. */
static BOOLEAN cirrus_mmio_owns_linear(void)
{
    return vs.cirrus.active
        && cirrus_has_mmio()                                  /* 5429+ (86Box) */
        && (vs.cirrus.sr[0x07] & CIRRUS_SR7_BPP_SVGA)        /* packed/hi SVGA  */
        && (vs.cirrus.sr[0x17] & CIRRUS_MMIO_ENABLE)         /* MMIO enabled    */
        && (vs.cirrus.sr[0x17] & CIRRUS_MMIO_USE_PCIADDR);   /* window at BAR   */
}

static void   cl_blt_regs_write(UINT32 off, UINT32 value, UINT32 size);
static UINT32 cl_blt_regs_read (UINT32 off, UINT32 size);

/* Handlers for the trapped LAST PAGE of aperture 0.
 *
 * Only the top 256 bytes are registers; 86Box falls through to the ordinary
 * linear path for everything else, so the rest of the page must behave exactly
 * as the direct KVM mapping it replaces — plain VRAM.
 *
 * ★What is deliberately NOT here: the MEMSYS-SRC divert.  86Box's linear
 * writers check it AFTER the MMIO window, but aperture 0 has never been trapped
 * on our side, so no CPU->screen stream ever flowed through it here; adding the
 * divert for one page out of 4 MB would make that page behave unlike its
 * neighbours.  Streams keep arriving on apertures 1-3 (cl_aperture_write). */
/* The page registers with internal base 0 — `pgoff` is the offset within it. */
JIT_ABI static UINT32 cl_linmmio_read(void *ctx, UINT32 pgoff, UINT32 size)
{
    if (pgoff >= GUEST_PAGE_SIZE - 256u)
        return cl_blt_regs_read(pgoff & 0xFF, size);
    if (!vs.memory) return 0;
    UINT32 off = (vs.memsize - GUEST_PAGE_SIZE) + pgoff;
    UINT32 v = 0;
    for (UINT32 i = 0; i < size; i++)
        v |= (UINT32)vs.memory[(off + i) & (vs.memsize - 1)] << (i * 8);
    return v;
}

JIT_ABI static void cl_linmmio_write(void *ctx, UINT32 pgoff, UINT32 value, UINT32 size)
{
    if (pgoff >= GUEST_PAGE_SIZE - 256u) {
        cl_blt_regs_write(pgoff & 0xFF, value, size);
        return;
    }
    if (!vs.memory) return;
    UINT32 off = (vs.memsize - GUEST_PAGE_SIZE) + pgoff;
    for (UINT32 i = 0; i < size; i++)
        vs.memory[(off + i) & (vs.memsize - 1)] = (UINT8)(value >> (i * 8));
}

/* Decode one MMIO register byte into the gr[] index cirrus_blt_start() reads
 * (86Box gd543x_mmio_write case map, GD5446 fields).  The hi-colour byte lanes
 * (bg/fg [31:8], offsets 0x01-0x03 / 0x05-0x07) land in the extended colour GR
 * indices so cirrus_blt_start can assemble the full 16/24/32-bit fill colour. */
static void cirrus_mmio_blt_write1(UINT32 off, UINT8 val)
{
    UINT8 *g = vs.cirrus.gr;
    switch (off) {
    case 0x00: g[0x00] = val; break;                 /* bg colour  [7:0]     */
    case 0x01: g[0x10] = val; break;                 /* bg colour  [15:8]    */
    case 0x02: g[0x12] = val; break;                 /* bg colour  [23:16]   */
    case 0x03: g[0x14] = val; break;                 /* bg colour  [31:24]   */
    case 0x04: g[0x01] = val; break;                 /* fg colour  [7:0]     */
    case 0x05: g[0x11] = val; break;                 /* fg colour  [15:8]    */
    case 0x06: g[0x13] = val; break;                 /* fg colour  [23:16]   */
    case 0x07: g[0x15] = val; break;                 /* fg colour  [31:24]   */
    case 0x08: g[0x20] = val; break;                 /* width      [7:0]     */
    case 0x09: g[0x21] = val; break;                 /* width      [15:8]    */
    case 0x0a: g[0x22] = val; break;                 /* height     [7:0]     */
    case 0x0b: g[0x23] = val; break;                 /* height     [15:8]    */
    case 0x0c: g[0x24] = val; break;                 /* dst pitch  [7:0]     */
    case 0x0d: g[0x25] = val; break;                 /* dst pitch  [15:8]    */
    case 0x0e: g[0x26] = val; break;                 /* src pitch  [7:0]     */
    case 0x0f: g[0x27] = val; break;                 /* src pitch  [15:8]    */
    case 0x10: g[0x28] = val; break;                 /* dst addr   [7:0]     */
    case 0x11: g[0x29] = val; break;                 /* dst addr   [15:8]    */
    case 0x12: g[0x2a] = val;                        /* dst addr   [23:16]   */
        cirrus_blt_autostart();                      /* §blt-busy interlocked */
        break;
    case 0x14: g[0x2c] = val; cirrus_blt_patcache_invalidate(); break;   /* src addr [7:0]   */
    case 0x15: g[0x2d] = val; cirrus_blt_patcache_invalidate(); break;   /* src addr [15:8]  */
    case 0x16: g[0x2e] = val; cirrus_blt_patcache_invalidate(); break;   /* src addr [23:16] */
    case 0x17: g[0x2f] = val; break;                 /* transparency mask    */
    case 0x18: g[0x30] = val; cirrus_blt_patcache_invalidate(); break;   /* BLT mode */
    case 0x1a: g[0x32] = val; break;                 /* raster op            */
    case 0x1b: if (cirrus_gr33_writable()) g[0x33] = val; break;   /* mode extension */
    case 0x1c: g[0x34] = val; break;                 /* trans colour [7:0]   */
    case 0x1d: g[0x35] = val; break;                 /* trans colour [15:8]  */
    case 0x20: g[0x38] = val; break;                 /* trans mask   [7:0]   */
    case 0x21: g[0x39] = val; break;                 /* trans mask   [15:8]  */
    case 0x40:                                       /* BLT status / start   */
        cirrus_blt_status_write(val);                /* §blt-busy edge + BUSY */
        break;
    default: break;
    }
}

/* The register file itself, addressed by its 0-255 OFFSET — placement-neutral.
 * Both fronts (0xB8000 and §clmmio-pciaddr's top-of-aperture) feed this. */
static void cl_blt_regs_write(UINT32 off, UINT32 value, UINT32 size)
{
    for (UINT32 i = 0; i < size; i++)
        cirrus_mmio_blt_write1((off + i) & 0xFF, (UINT8)(value >> (i * 8)));
}

/* `w` = window offset (gpa − 0xA0000): the B8000 page registers with internal base 0x18000, the same space
 * the A/B window callbacks forward from. */
JIT_ABI void cirrus_blt_mmio_write(void *ctx, UINT32 w, UINT32 value, UINT32 size)
{
    /* «the 256-byte block is aliased every 256 bytes from 000B8000h–000BBF00h»
     * (TRM 12953-12955; cl46res mmio_alias_*) — 86Box decodes B8000-B80FF only.
     * Above BBFFF nothing answers.  PCI04 b1 off: no memory cycles at all. */
    if (w - 0x18000u >= 0x4000u || !vga_pci_mem_on()) {
        g_blt_mmio_dropped++;              /* §silent-drop — say so (see autostart) */
        debug_printf(DBG_CLS_GEOM, "[clblt] DROP mmio write outside 0xB8000-0xB80FF: "
                     "addr=%x size=%d (n=%d)\n",
                     (UINT64)(0xA0000u + w), (UINT64)size, (UINT64)g_blt_mmio_dropped);
        return;
    }
    cl_blt_regs_write(w & 0xFF, value, size);
}

JIT_ABI UINT32 cirrus_blt_mmio_read(void *ctx, UINT32 w, UINT32 size)
{
    if (!vga_pci_mem_on()) return 0xFFFFFFFFu >> (32u - 8u * size);
    return cl_blt_regs_read(w & 0xFF, size);
}

static UINT32 cl_blt_regs_read(UINT32 off, UINT32 size)
{
    const UINT32 addr = off;                 /* body below reads `addr & 0xFF` */
    /* The only register the driver polls is 0x40 (BLT status), and it must
     * report the REAL state: a CPU-fed blit stays BUSY until its source stream
     * fills the rectangle (86Box gd543x_mmio_read case 0x40 = blt.status).
     * Every other offset reads back 0xFF (86Box default) — the driver does not
     * depend on register read-back. */
    UINT32 v = 0;
    for (UINT32 i = 0; i < size; i++) {
        UINT8 b = (((addr + i) & 0xFF) == 0x40) ? vs.cirrus.gr[0x31] : 0xFF;
        v |= (UINT32)b << (i * 8);
    }
    /* §readback-stub — "the driver does not depend on register read-back" is an
     * ASSUMPTION this stub is built on, and an assumption about a guest is worth
     * exactly as much as the measurement behind it.  Count what it is actually
     * asked for, per offset, so the claim can be checked instead of believed. */
    {
        static UINT32 n[256];
        UINT32 off = addr & 0xFF;
        if (++n[off] == 1)
            debug_printf(DBG_CLS_GEOM, "[cl-rdbk] first read of BLT reg %02x (size=%d) -> %x\n",
                         (UINT64)off, (UINT64)size, (UINT64)v);
    }
    return v;
}

/* Settle the 0xB8000 BLT MMIO window against the current SR07/SR17 state.
 * Called from cirrus_mem_mapping_update() (the Cirrus EPT settle choke point,
 * reached on every mode/bank change) and directly from the SR17 write handler
 * (which otherwise only stores the byte).  Mirrors s3_update_mapping's
 * register/unregister + page-perm dance.
 *
 * Runs BEFORE the interleaved engine's own perm setting inside
 * cirrus_mem_mapping_update, so a transition into 16-colour planar (which also
 * covers 0xB8000 with its 128K trap) wins the shared page: owns_b8000 is FALSE
 * there (no BPP_SVGA), we restore RWX, then the engine re-clears it. */
void cirrus_update_mmio(void)
{
    if (!vs.cirrus.active || !vs.memory) return;

    if (cirrus_mmio_owns_b8000()) {
        if (vs.cirrus.mmio_blt_handle < 0) {
            vs.cirrus.mmio_blt_handle =
                mmio_register(0xB8000, 0x4000, 0x18000, &vs,
                              cirrus_blt_mmio_read, cirrus_blt_mmio_write);
            for (UINT32 i = 0; i < 4; i++)
                vm_set_page_perm(vcpu, 0xB8000 + i * GUEST_PAGE_SIZE, FALSE, FALSE, FALSE);
            /* §cl-blt-order (12-16) — a START / AutoStart write here arms the CPU-fed blit, which turns the LFB from RAM
             * into a trap.  Queued in the HV's coalesced ring it would take effect only at the next exit, AFTER the
             * guest's source stream had gone to the LFB as plain RAM writes: the engine then waits for data that has
             * already passed and the driver polls BUSY for ever (Win95 GD5446 hung at its first desktop glyph). */
            kvm_backend_coalesce_zone(0xB8000, 0x4000, FALSE);
            serial_print("[CLMMIO] BLT window ON at 0xB8000\n");
        }
    } else if (vs.cirrus.mmio_blt_handle >= 0) {
        mmio_unregister(vs.cirrus.mmio_blt_handle);
        vs.cirrus.mmio_blt_handle = -1;
        kvm_backend_coalesce_zone(0xB8000, 0x4000, TRUE);   /* §cl-blt-order */
        /* Return the page to its direct (text-buffer alias) mapping.  In packed
         * SVGA-linear mode it is not the framebuffer, so RWX-direct is harmless;
         * in 16-colour planar the interleaved engine re-clears it right after. */
        for (UINT32 i = 0; i < 4; i++)
            vm_set_page_perm(vcpu, 0xB8000 + i * GUEST_PAGE_SIZE, TRUE, TRUE, TRUE);
        serial_print("[CLMMIO] BLT window OFF\n");
    }

    /* §clmmio-pciaddr — the other placement.  Needs a mapped aperture to sit in,
     * so it also has to be re-settled whenever BAR0 moves (vbe_lfb_reeval calls
     * us after installing / before dropping the slot). */
    {
        UINT64 want = (cirrus_mmio_owns_linear() && lfb_slot_on && vs.memsize >= GUEST_PAGE_SIZE)
                    ? lfb_slot_base + vs.memsize - GUEST_PAGE_SIZE : 0;

        /* §cl-lazy-untrap — 선형 MMIO 페이지가 서거나 내려가면 쉬는 가로채기의 영역 (그 페이지를 뺐나) 이 낡는다 → 먼저 푼다.
         *   «바뀔 때만» — 이 함수는 스트림을 걸고 풀 때마다 (vga_mem_ept_update 를 거쳐) 불리므로 무조건 풀면 늦게 풀기가 없어진다. */
        if ((g_cl_linmmio_handle >= 0 && g_cl_linmmio_page != want) || (want && g_cl_linmmio_handle < 0))
            cirrus_memsys_untrap_now();
        if (g_cl_linmmio_handle >= 0 && g_cl_linmmio_page != want) {
            cirrus_mmio_lin_teardown();   /* unregister + give the page back */
            serial_print("[CLMMIO] BLT window OFF (linear)\n");
        }
        if (want && g_cl_linmmio_handle < 0) {
            g_cl_linmmio_page   = want;
            g_cl_linmmio_handle =
                mmio_register(want, GUEST_PAGE_SIZE, 0, &vs, cl_linmmio_read, cl_linmmio_write);
            /* Not-present so the access faults to us — the same dance the
             * 0xB8000 front does, and the only way to carve one page out of an
             * already-installed KVM slot. */
            vm_set_page_perm(vcpu, want, FALSE, FALSE, FALSE);
            serial_printf("[CLMMIO] BLT window ON at 0x%x (linear top-256, SR17=%x)\n",
                          (UINT64)want, (UINT64)vs.cirrus.sr[0x17]);
        }
    }
}

/* ================================================================== */
/* I/O read handler (16-bit)                                           */
/* ================================================================== */

static UINT16 vbe_io_read16(UINT16 port)
{
    if (port == VBE_DISPI_IOPORT_INDEX)
        return vs.vbe.curindex;

    /* Data register */
    switch (vs.vbe.curindex) {
    case VBE_DISPI_INDEX_ID:
        return vs.vbe.cur_dispi;
    case VBE_DISPI_INDEX_XRES:
        return vs.vbe.get_capabilities ? vs.vbe.max_xres : vs.vbe.xres;
    case VBE_DISPI_INDEX_YRES:
        return vs.vbe.get_capabilities ? vs.vbe.max_yres : vs.vbe.yres;
    case VBE_DISPI_INDEX_BPP:
        return vs.vbe.get_capabilities ? vs.vbe.max_bpp : vs.vbe.bpp;
    case VBE_DISPI_INDEX_ENABLE:
    {
        UINT16 ret = vs.vbe.enabled ? VBE_DISPI_ENABLED : 0;
        if (vs.vbe.get_capabilities) ret |= VBE_DISPI_GETCAPS;
        if (vs.vbe.dac_8bit) ret |= VBE_DISPI_8BIT_DAC;
        if (vs.vbe.lfb_enabled) ret |= VBE_DISPI_LFB_ENABLED;
        return ret;
    }
    case VBE_DISPI_INDEX_BANK:
        return vs.vbe.bank;
    case VBE_DISPI_INDEX_X_OFFSET:
        return vs.vbe.offset_x;
    case VBE_DISPI_INDEX_Y_OFFSET:
        return vs.vbe.offset_y;
    case VBE_DISPI_INDEX_VIRT_WIDTH:
        return vs.vbe.virtual_xres;
    case VBE_DISPI_INDEX_VIRT_HEIGHT:
        return vs.vbe.virtual_yres;
    case VBE_DISPI_INDEX_VIDEO_MEMORY_64K:
        return (UINT16)(vga_dispi_vram_kb() >> 6);
    case VBE_DISPI_INDEX_DDC:
        return 0x000F;  /* DDC not supported */
    default:
        return 0;
    }
}

/* §v2 — one DISPI register by index (bochs-display / virtio-vga BAR2 + 0x500 + 2·index): the same file as the
 * 0x1CE/0x1CF pair, the port pair's index latch left as it was. */
static void vbe_io_write16(UINT16 port, UINT16 value);
UINT16 vbe_dispi_reg_read(UINT16 idx)
{
    UINT16 keep = vs.vbe.curindex;
    vs.vbe.curindex = idx;
    UINT16 r = vbe_io_read16(VBE_DISPI_IOPORT_DATA);
    vs.vbe.curindex = keep;
    return r;
}
void vbe_dispi_reg_write(UINT16 idx, UINT16 val)
{
    UINT16 keep = vs.vbe.curindex;
    vs.vbe.curindex = idx;
    vbe_io_write16(VBE_DISPI_IOPORT_DATA, val);
    if (vs.vbe.curindex == idx) vs.vbe.curindex = keep;
}

/* 8-bit read fallback (low byte of 16-bit) */
static UINT8 vbe_io_read8(UINT16 port)
{
    return (UINT8)vbe_io_read16(port);
}

/* ================================================================== */
/* I/O write handler (16-bit)                                          */
/* ================================================================== */

static void vbe_io_write16(UINT16 port, UINT16 value)
{
    if (port == VBE_DISPI_IOPORT_INDEX) {
        vs.vbe.curindex = value;
        return;
    }

    /* Data register */
    switch (vs.vbe.curindex) {

    case VBE_DISPI_INDEX_ID:
        if (value >= VBE_DISPI_ID0 && value <= VBE_DISPI_ID5)
            vs.vbe.cur_dispi = value;
        break;

    case VBE_DISPI_INDEX_XRES:
        if (!vs.vbe.enabled && value <= vs.vbe.max_xres)
            vs.vbe.xres = value;
        break;

    case VBE_DISPI_INDEX_YRES:
        if (!vs.vbe.enabled && value <= vs.vbe.max_yres)
            vs.vbe.yres = value;
        break;

    case VBE_DISPI_INDEX_BPP:
        if (!vs.vbe.enabled) {
            if (value == 0) value = VBE_DISPI_BPP_8;
            if (value == VBE_DISPI_BPP_4  || value == VBE_DISPI_BPP_8  ||
                value == VBE_DISPI_BPP_15 || value == VBE_DISPI_BPP_16 ||
                value == VBE_DISPI_BPP_24 || value == VBE_DISPI_BPP_32)
                vs.vbe.bpp = value;
        }
        break;

    case VBE_DISPI_INDEX_BANK:
    {
        value &= 0xFF;
        UINT32 divider = (vs.vbe.bpp != VBE_DISPI_BPP_4) ? 64 : 256;
        if (value < (vga_dispi_vram_kb() / divider)) {
            if (!vs.vbe.lfb_enabled) {
                vs.vbe.bank = value;
                vs.plane_offset = (UINT32)vs.vbe.bank << 16;
                /* Slide the A0000 EPT window to the new bank.
                 * 4bpp keeps the legacy plane pipeline (vga_mem.c
                 * 4-plane distribute path), so only re-map for
                 * packed modes where the bank is a flat VRAM
                 * window. */
                if (vs.vbe.enabled && vs.vbe.bpp != VBE_DISPI_BPP_4)
                    vbe_remap_window_to_bank(vs.vbe.bank);
            }
        }
        break;
    }

    case VBE_DISPI_INDEX_ENABLE:
    {
        UINT8 new_dac_8bit;

        if ((value & VBE_DISPI_ENABLED) && !vs.vbe.enabled) {
            /* ---- VBE Enable ---- */
            vs.vbe.virtual_yres = vs.vbe.yres;
            vs.vbe.virtual_xres = vs.vbe.xres;
            vs.vbe.offset_x = 0;
            vs.vbe.offset_y = 0;
            vs.vbe.virtual_start = 0;

            switch (vs.vbe.bpp) {
            case VBE_DISPI_BPP_4:
                vs.vbe.bpp_multiplier = 1;
                vs.line_offset = vs.vbe.virtual_xres >> 3;
                break;
            case VBE_DISPI_BPP_8:
                vs.vbe.bpp_multiplier = 1;
                vs.line_offset = vs.vbe.virtual_xres;
                break;
            case VBE_DISPI_BPP_15:
            case VBE_DISPI_BPP_16:
                vs.vbe.bpp_multiplier = 2;
                vs.line_offset = (UINT32)vs.vbe.virtual_xres * 2;
                break;
            case VBE_DISPI_BPP_24:
                vs.vbe.bpp_multiplier = 3;
                vs.line_offset = (UINT32)vs.vbe.virtual_xres * 3;
                break;
            case VBE_DISPI_BPP_32:
                vs.vbe.bpp_multiplier = 4;
                vs.line_offset = (UINT32)vs.vbe.virtual_xres << 2;
                break;
            }

            vs.vbe.visible_screen_size = vs.line_offset * vs.vbe.yres;

            if (vs.vbe.bpp > 4) {
                vs.vbe.lfb_enabled = ((value & VBE_DISPI_LFB_ENABLED) != 0);
                if ((value & VBE_DISPI_NOCLEARMEM) == 0) {
                    for (UINT32 i = 0; i < vs.vbe.visible_screen_size && i < vs.memsize; i++)
                        vs.memory[i] = 0;
                }
                vs.last_bpp = (UINT8)vs.vbe.bpp;

                /* Map/relocate the LFB slot to the current BAR0 (D2).  Set
                 * vbe.enabled early so the reeval gate sees the mode active
                 * (it is otherwise assigned at the bottom of this handler). */
                vs.vbe.enabled = 1;
                if (vs.vbe.lfb_enabled)
                    vbe_lfb_reeval();

                /* Packed banked mode: reset bank to 0 and pin the
                 * A0000 EPT window there.  Previous-mode bank value
                 * would otherwise leak into the new mode and the first
                 * write through 0xA000:0 would land at the wrong VRAM
                 * offset until guest software touches BANK. */
                vs.vbe.bank = 0;
                vs.plane_offset = 0;
                if (!vs.vbe.lfb_enabled)
                    vbe_remap_window_to_bank(0);
            } else {
                /* 4bpp: the bank is a PLANE-space base — vga_plane_addr() adds
                 * it before the interleave, so one bank is 64 KB of plane
                 * offset exactly as it was when the planes were separate. */
                vs.plane_offset = (UINT32)vs.vbe.bank << 16;
            }

            serial_print("[VBE] Enabled: ");
            serial_print_hex(vs.vbe.xres);
            serial_print("x");
            serial_print_hex(vs.vbe.yres);
            serial_print("x");
            serial_print_hex(vs.vbe.bpp);
            serial_print("\n");

        } else if (((value & VBE_DISPI_ENABLED) == 0) && vs.vbe.enabled) {
            /* ---- VBE Disable ---- */
            vs.vbe.lfb_enabled = 0;
            vs.plane_offset = 0;
            vs.vbe.bank = 0;
            vbe_lfb_reeval();   /* lfb_enabled=0 -> tears the slot down */
            /* Restore legacy A0000 window mapping (vs.memory[0..127KB])
             * — vga_device.c set this at boot, but a stale post-banked
             * mode would leave it pointed at bank N. */
            vbe_remap_window_to_bank(0);
            serial_print("[VBE] Disabled\n");
        }

        {   const BOOLEAN was = vs.vbe.enabled;
            vs.vbe.enabled = ((value & VBE_DISPI_ENABLED) != 0);
            /* ★§vbe-off-pitch (12-19) — DISPI off: the row step goes back to the CRTC's (vga_recalc_line_offset — it
             *   skipped every CR13 write while DISPI owned the pitch).  Without it the VBE pitch stayed: XP's bugcheck
             *   screen (bochsvid HwResetHw turns DISPI off, bootvid sets mode 12h with the same CR13 = no recompute)
             *   drew with 4096 instead of 80 bytes a row — the whole blue screen squeezed into the top 9 lines. */
            if (was && !vs.vbe.enabled) vga_recalc_line_offset();
        }
        vs.vbe.get_capabilities = ((value & VBE_DISPI_GETCAPS) != 0);

        /* Re-evaluate the A0000 trap — VBE banked-mode (bpp >= 8 + LFB
         * off) requires it so vga_mem_{read,write}_byte's VBE branch
         * can apply the BANK offset.  Without this call, enable/disable
         * transitions leave the trap state stale. */
        vga_mem_ept_update();

        /* DAC 8-bit mode toggle */
        new_dac_8bit = ((value & VBE_DISPI_8BIT_DAC) != 0);
        if (new_dac_8bit != vs.vbe.dac_8bit) {
            if (new_dac_8bit) {
                for (int i = 0; i < 256; i++) {
                    vs.pel.data[i].red   <<= 2;
                    vs.pel.data[i].green <<= 2;
                    vs.pel.data[i].blue  <<= 2;
                }
            } else {
                for (int i = 0; i < 256; i++) {
                    vs.pel.data[i].red   >>= 2;
                    vs.pel.data[i].green >>= 2;
                    vs.pel.data[i].blue  >>= 2;
                }
            }
            vs.vbe.dac_8bit = new_dac_8bit;
            vs.dac_shift = new_dac_8bit ? 0 : 2;
        }
        break;
    }

    case VBE_DISPI_INDEX_X_OFFSET:
        vs.vbe.offset_x = value;
        vs.vbe.virtual_start = (UINT32)vs.vbe.offset_y * vs.line_offset
                             + (UINT32)vs.vbe.offset_x * vs.vbe.bpp_multiplier;
        break;

    case VBE_DISPI_INDEX_Y_OFFSET:
        vs.vbe.offset_y = value;
        vs.vbe.virtual_start = (UINT32)vs.vbe.offset_y * vs.line_offset
                             + (UINT32)vs.vbe.offset_x * vs.vbe.bpp_multiplier;
        break;

    case VBE_DISPI_INDEX_VIRT_WIDTH:
    {
        /* ★배수는 지금의 BPP 에서 (12-03 — vmdisp9x 가 DISPI 를 끈 채 VIRT_WIDTH 를 써서 ENABLE 때만 세우는
         *   bpp_multiplier 가 0 → 호스트 0 나눗셈 SIGFPE 로 VMM 이 죽었다).  QEMU 처럼 모르는 BPP 는 8 로 본다 · 폭 0 은 무시. */
        UINT32 mul = (vs.vbe.bpp == VBE_DISPI_BPP_32) ? 4u : (vs.vbe.bpp == VBE_DISPI_BPP_24) ? 3u
                   : (vs.vbe.bpp == VBE_DISPI_BPP_15 || vs.vbe.bpp == VBE_DISPI_BPP_16) ? 2u : 1u;
        if (value != 0 && value >= vs.vbe.xres) {
            vs.vbe.virtual_xres = value;
            vs.line_offset = (vs.vbe.bpp == VBE_DISPI_BPP_4) ? (UINT32)value >> 3 : (UINT32)value * mul;
            if (vs.line_offset) vs.vbe.virtual_yres = (UINT16)(vs.memsize / vs.line_offset);
        }
        break;
    }

    case VBE_DISPI_INDEX_VIRT_HEIGHT:
        /* Read-only for practical purposes; virtual_yres is auto-computed */
        break;

    default:
        break;
    }
    /* §blank-line — DISPI ENABLE flips vga_display_blanked() (a DISPI mode is never blanked by the VGA
     * signals), so it is an edge like an AR / SR01 / CR17 write.  The Standard VGA got it for free from the
     * VGA port writes around its mode sets; bochs-display has no VGA ports, and kept the power-on blank. */
    {
        extern void vga_raster_note_blank(void);
        if (vs.vbe.curindex == VBE_DISPI_INDEX_ENABLE) vga_raster_note_blank();
    }
}

/* 8-bit write fallback */
static void vbe_io_write8(UINT16 port, UINT8 value)
{
    vbe_io_write16(port, (UINT16)value);
}

/* ================================================================== */
/* Initialization                                                      */
/* ================================================================== */

/* ViRGE serial (DDC) port at I/O E8H — or E2H with CR6F b1 — unless CR6F b2
 * keeps it MMIO-only (FF20) (DB019-B CR6F 11709-11721, MMFF20 16470-16520;
 * virgeres ser_*).  Same register as MMFF20. */
static BOOLEAN s3v_ser_port(UINT16 port)
{
    if (!s3v_is_virge() || !vga_pci_io_on() || (vs.s3.crtc[0x6f] & 0x04)) return FALSE;
    return port == ((vs.s3.crtc[0x6f] & 0x02) ? 0xE2u : 0xE8u);
}
static UINT8 s3v_ser_read8(UINT16 port)
{
    return s3v_ser_port(port) ? (UINT8)s3_ddc_read() : 0xFF;
}
static void s3v_ser_write8(UINT16 port, UINT8 v)
{
    if (s3v_ser_port(port)) { s3_ddc_ctl = (s3_ddc_ctl & ~0xFFu) | v; s3_ddc_written(); }
}

void vbe_init(void)
{
    ioport_set_read8 (0xE8, s3v_ser_read8);  ioport_set_write8(0xE8, s3v_ser_write8);
    ioport_set_read8 (0xE2, s3v_ser_read8);  ioport_set_write8(0xE2, s3v_ser_write8);
    /* §virge-irq — vertical sync tick for the ViRGE interrupt sources: one BSP
     * callback per frame that re-reads the CRTC period and no-ops on other
     * cards.  First, because the DISPI branch below returns early. */
    if (s3v_vsync_timer < 0)
        s3v_vsync_timer = timer_register_bsp(s3v_vsync_tick, NULL, 14268);

    /* ★DISPI is an EMULATOR back door, not period hardware — so it must not be
     * decoded when the run has asked for the period firmware.
     *
     * 0x01CE/0x01CF let software set a mode by writing "1024, 768, 32bpp, on"
     * instead of programming CRTC/sequencer/GC registers.  Bochs invented it and
     * our open VBIOS uses it; a real 1990s board leaves those two addresses
     * undecoded, and so does 86Box.  `video_bios = real` means the guest is
     * running the period ROM, which never issues a DISPI access — the interface
     * is dead weight there, and a live port is not free.
     *
     * Measured 2026-08-17 on win95-predetect-trio64 (Win95 Setup "시스템 분석",
     * both axes from one snapshot): the detection sweep at 1E4F:DE1A walks 604
     * candidate addresses, identical on both axes, and forks on exactly one
     * answer —
     *
     *     ours    in b(1CF) = C0     (this interface answered)
     *     oracle  in b(1CF) = FF     (nobody decodes it)
     *
     * The oracle then probed 0x1CD 320 times and wrote 0x1CC <- 0xDC; we skipped
     * that branch entirely.  Both runs still finished detection and reached the
     * same next page, so nothing broke *here* — but the guest classified a device
     * differently because of a port no such machine has.
     *
     * Same shape as the `s3_accel_init()` line above: an interface that belongs
     * to one configuration must stay undecoded in the others.
     *
     * So it belongs to the basic card alone (VIDEO_CARD_STD — the only VBIOS
     * that drives it).  Cirrus · Trio64 · ViRGE leave the two ports undecoded
     * whichever firmware runs: their open VBIOSes program the card's own
     * registers and never touch DISPI, and `video_bios = real` (the case the
     * measurement above was taken on) is covered by the same rule. */
    if (vga_card_is_bdisp()) {   /* §v2 — its DISPI file is BAR2 + 0x500 (vga_device.c bdisp_mmio_*) */
        serial_print("[VBE] DISPI ports NOT registered — bochs-display (DISPI is MMIO at BAR2+0x500)\n");
        return;
    }
    if (!vga_card_is_std()) {
        serial_print("[VBE] DISPI ports NOT registered — period card "
                     "(0x01CE/0x01CF stay undecoded, as on the real board)\n");
        return;
    }

    /* Bochs VBE DISPI interface: 0x01CE (index) + 0x01CF (data).  The
     * spec defines 16-bit native access; byte access is also supported
     * (per Bochs vbe.cc) for drivers that split the word. */
    ioport_set_read8  (VBE_DISPI_IOPORT_INDEX, vbe_io_read8);
    ioport_set_write8 (VBE_DISPI_IOPORT_INDEX, vbe_io_write8);
    ioport_set_read16 (VBE_DISPI_IOPORT_INDEX, vbe_io_read16);
    ioport_set_write16(VBE_DISPI_IOPORT_INDEX, vbe_io_write16);

    ioport_set_read8  (VBE_DISPI_IOPORT_DATA, vbe_io_read8);
    ioport_set_write8 (VBE_DISPI_IOPORT_DATA, vbe_io_write8);
    ioport_set_read16 (VBE_DISPI_IOPORT_DATA, vbe_io_read16);
    ioport_set_write16(VBE_DISPI_IOPORT_DATA, vbe_io_write16);

    /* DISPI is a register interface of the PCI video card — PCI-paced. */
    ioport_set_bus(VBE_DISPI_IOPORT_INDEX, 2, TRUE);

    serial_print("[VBE] DISPI ports registered (0x01CE/0x01CF)\n");
}
