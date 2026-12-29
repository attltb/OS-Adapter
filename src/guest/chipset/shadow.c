/*
 * shadow.c — the legacy ROM window's shadow RAM (0xC0000-0xFFFFF).
 *
 * Every PC/AT board routes this window per region to ROM or to DRAM, for reads
 * and writes separately; the CHIPSET only decides which register bits name which
 * region.  This module is that routing, chipset-neutral: i440fx.c turns PAM
 * nibbles into shadow_set() calls, sis471.c its 32 KB shadow bits.  Extracted
 * from i440fx.c unchanged (2026-11-19, 486 Class — docs/device/DESIGN-486-CLASS.md).
 *
 * ★The snapshot TLV keeps its old name/magic ("i440fx", '44FX'): it always held
 *   only this module's state, and keeping them lets existing snapshots load.
 */
#include "guest/chipset/shadow.h"
#include "guest/mmio.h"
#include "tools/pmm.h"
#include "vm.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "fs/meta.h"
#include <stdio.h>
#include <string.h>

static snapshot_device_ops_t i440fx_snap_ops;
extern vcpu_t *vcpu;

/* ================================================================== */
/* PAM (Programmable Attribute Map) registers                          */
/* ================================================================== */

/*
 * PAM register layout (82441FX datasheet, Section 3.2.11):
 *
 *   PAM0 (0x59): bits [5:4] control 0xF0000-0xFFFFF (64KB)
 *                bits [1:0] are reserved
 *   PAM1 (0x5A): bits [1:0] → 0xC0000-0xC3FFF (16KB)
 *                bits [5:4] → 0xC4000-0xC7FFF (16KB)
 *   PAM2 (0x5B): bits [1:0] → 0xC8000-0xCBFFF
 *                bits [5:4] → 0xCC000-0xCFFFF
 *   PAM3 (0x5C): bits [1:0] → 0xD0000-0xD3FFF
 *                bits [5:4] → 0xD4000-0xD7FFF
 *   PAM4 (0x5D): bits [1:0] → 0xD8000-0xDBFFF
 *                bits [5:4] → 0xDC000-0xDFFFF
 *   PAM5 (0x5E): bits [1:0] → 0xE0000-0xE3FFF
 *                bits [5:4] → 0xE4000-0xE7FFF
 *   PAM6 (0x5F): bits [1:0] → 0xE8000-0xEBFFF
 *                bits [5:4] → 0xEC000-0xEFFFF
 *
 * Attribute encoding (per nibble, 82441FX datasheet §3.2.11):
 *   bit 0 = RE (1 = reads go to DRAM, 0 = reads go to PCI/ROM)
 *   bit 1 = WE (1 = writes go to DRAM, 0 = writes discarded at host bridge)
 *
 *   00: read=ROM,  write=discard  (power-on default)
 *   01: read=DRAM, write=discard  (shadow complete, locked)
 *   10: read=ROM,  write=DRAM     (shadow copy phase)
 *   11: read=DRAM, write=DRAM     (full DRAM access)
 *
 * In real hardware, the chipset routes accesses to either the PCI bus
 * (ROM) or DRAM.  We emulate this with two separate physical backing
 * stores per region, switching EPT mappings on attr changes.
 */

#define PAM_REGION_COUNT  13
#define PAM_MAX_PAGES     16  /* max pages per region (64KB / 4KB) */

typedef struct {
    UINT32 base;
    UINT32 size;
} pam_region_t;

static const pam_region_t pam_regions[PAM_REGION_COUNT] = {
    { 0xF0000, 0x10000 },  /* [0]  PAM0 hi: 0xF0000-0xFFFFF (64KB) */
    { 0xC0000, 0x04000 },  /* [1]  PAM1 lo: 0xC0000-0xC3FFF */
    { 0xC4000, 0x04000 },  /* [2]  PAM1 hi: 0xC4000-0xC7FFF */
    { 0xC8000, 0x04000 },  /* [3]  PAM2 lo */
    { 0xCC000, 0x04000 },  /* [4]  PAM2 hi */
    { 0xD0000, 0x04000 },  /* [5]  PAM3 lo */
    { 0xD4000, 0x04000 },  /* [6]  PAM3 hi */
    { 0xD8000, 0x04000 },  /* [7]  PAM4 lo */
    { 0xDC000, 0x04000 },  /* [8]  PAM4 hi */
    { 0xE0000, 0x04000 },  /* [9]  PAM5 lo */
    { 0xE4000, 0x04000 },  /* [10] PAM5 hi */
    { 0xE8000, 0x04000 },  /* [11] PAM6 lo */
    { 0xEC000, 0x04000 },  /* [12] PAM6 hi */
};

/*
 * Per-region state: ROM and DRAM backing host-physical addresses.
 *
 * rom_hpa[]:  captured from the initial EPT mapping (before any PAM change).
 *             This is whatever was placed there during init — BIOS ROM,
 *             VGA option ROM, or the original guest_mem page.
 * dram_hpa[]: separately allocated DRAM pages.  Lazily allocated on first
 *             use (first transition to a write-to-DRAM or read-from-DRAM state).
 */
static struct {
    UINT64 rom_hpa[PAM_MAX_PAGES];
    UINT64 dram_hpa[PAM_MAX_PAGES];
    UINT8  cur_attr;
    int    mmio_handle;     /* >=0 if MMIO trap is active (attr=01) */
    int    mmio_handle2;    /* §vapic-ram — the second piece when the forced pages split the region (else -1) */
    UINT8  dram_allocated;  /* TRUE if DRAM pages have been allocated */
} pam_state[PAM_REGION_COUNT];

/*
 * Capture ROM backing HPAs from guest_pages[] for one region.
 * Called once at init, plus once again post-bios_init via
 * i440fx_recapture_rom_backing() to pick up the SeaBIOS shadow
 * mappings that bios_init installed.
 */
static void pam_capture_rom(int idx)
{
    const pam_region_t *r = &pam_regions[idx];
    UINT32 npages = r->size / EFI_PAGE_SIZE;
    for (UINT32 p = 0; p < npages; p++) {
        UINT32 gpa = r->base + p * EFI_PAGE_SIZE;
        UINTN page_idx = gpa >> GUEST_PAGE_SHIFT;
        pam_state[idx].rom_hpa[p] = (UINT64)(UINTN)guest_pages[page_idx];
    }
}

static void pam_apply(int idx, UINT8 attr);

/* §vapic-ram (DESIGN-P4-CLASS §6 A5 (a)) — a page range that stays DRAM, readable AND writable, whatever PAM says: the
 * kvmvapic option ROM's data (the guest's TPR record and the ROM's own relocated variables), which the guest writes
 * long after SeaBIOS write-protected the ROM area.  QEMU's twin is vapic_map_rom_writable (a RAM alias overlapping
 * the ROM region at priority 1000).  Not a chipset feature: a paravirtual hole the hypervisor's own ROM needs.  Set by
 * guest/irq/vapic.c (which also restores it on a snapshot load — it is not in this module's TLV). */
static UINT32 g_force_lo, g_force_hi;          /* [lo, hi) page-aligned · hi == 0 = none */
static inline BOOLEAN forced(UINT32 gpa) { return gpa >= g_force_lo && gpa < g_force_hi; }

void shadow_recapture_rom_backing(void)
{
    /* Retake the ROM reference of every region whose READS still go to ROM
     * (attr 0 or 2): there guest_pages[] holds the ROM page itself — bios_init
     * just put it there — so the capture is exact.  A region reading DRAM
     * (attr 1/3) has the shadow page in guest_pages[] and must keep its old
     * ROM reference, or a later return to a read-ROM state would serve shadow
     * bytes as ROM.
     *
     * ★Attr 2 used to be skipped too ("cur_attr == 0 only").  The PCI chipset
     * never had it at this point — PAM powers up 0 — but the SiS 471 powers the
     * F segment up at attr 2 (read ROM · write DRAM, 86Box sis_85c4xx_reset), so
     * its ROM reference stayed the pre-BIOS empty page.  Cold POST did not
     * notice; the warm restart after Award Setup's Save & Exit did: it drops
     * 52h back to 0 to re-copy the BIOS into shadow, our remap served the empty
     * page, and the hard-disk parameter table the BIOS then built at F000:F019
     * was never there — POST spun selecting a "drive" from ROM text
     * (2026-11-20, vli486sv2g).  A region already mapped at attr 2 gets its
     * mapping re-asserted with the new reference. */
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        UINT8 attr = pam_state[i].cur_attr;
        if (attr & SHADOW_RD_DRAM)
            continue;
        pam_capture_rom(i);
        if (attr != 0x00) {
            pam_state[i].cur_attr = 0xFF;      /* defeat the no-change gate */
            pam_apply(i, attr);
        }
    }
}

/*
 * Lazily allocate DRAM backing pages for a region.
 */
static void pam_alloc_dram(int idx)
{
    if (pam_state[idx].dram_allocated) return;

    const pam_region_t *r = &pam_regions[idx];
    UINT32 npages = r->size / EFI_PAGE_SIZE;
    UINT64 pa = pmm_alloc_pages(npages);
    if (!pa) {
        serial_print("[i440FX] PAM DRAM alloc failed for region ");
        serial_print_hex(idx);
        serial_print("\n");
        return;
    }

    for (UINT32 p = 0; p < npages; p++)
        pam_state[idx].dram_hpa[p] = pa + p * EFI_PAGE_SIZE;

    pam_state[idx].dram_allocated = TRUE;

    /* Register this region's contiguous DRAM block as a snapshot
     * page-source.  Tag derived from region index — stable across
     * same-build boots so cross-boot resolve works. */
    ept_kind_register(ept_kind_pam_dram(idx), pa, r->size);
}

/*
 * MMIO callbacks — shared helpers looking up the region by address.
 *
 * attr=02 uses both read (→ROM) and write (→DRAM).
 * attr=00 / 01 only need the write callback: their reads are served by
 * EPT fast-path (to ROM and to DRAM respectively), and writes are
 * silently discarded — i440FX host-bridge semantics per datasheet
 * §3.2.11 ("WE=0: write cycles to this region are forwarded to the
 * PCI bus").  On a PC-compatible system nothing claims 0xC0000-
 * 0xFFFFF for writes, so the cycle ends at the PCI bus with no side
 * effect.  QEMU mirrors this (hw/pci-host/pam.c alias[0] points at
 * pci_address_space with no backing device).
 */
static UINT8 pam_mmio_read_byte(UINT32 addr)
{
    /* Read from the SAME backing the EPT maps for this PAM state: dram_hpa for
     * read-DRAM states (0x01/0x03, "shadow locked" — the BIOS copied ROM→RAM and
     * may have written data tables there), rom_hpa for read-ROM (0x00/0x02).
     * Native reads read-enabled regions straight through the EPT and never calls
     * this handler; only the JIT routes such reads here (mmio_is_mmio),
     * so reading rom_hpa unconditionally diverged from native — e.g. a VGA-BIOS
     * CS:[disp] table read returned 0 (pristine ROM) instead of the live shadow
     * value, garbaging a later BOUND.  Mirror the EPT remap in pam_apply(). */
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        if (pam_state[i].mmio_handle < 0 && pam_state[i].mmio_handle2 < 0) continue;
        const pam_region_t *r = &pam_regions[i];
        if (addr >= r->base && addr < r->base + r->size) {
            UINT32 off = addr - r->base;
            UINT32 page = off / EFI_PAGE_SIZE;
            UINT32 poff = off % EFI_PAGE_SIZE;
            BOOLEAN read_dram = (pam_state[i].cur_attr == 0x01 || pam_state[i].cur_attr == 0x03) || forced(addr);
            UINT8 *src = (UINT8 *)(UINTN)(read_dram ? pam_state[i].dram_hpa[page]
                                                    : pam_state[i].rom_hpa[page]);
            return src[poff];
        }
    }
    return 0xFF;
}

/* §anomaly-dump — 링에 찍힌 주소를 해독하려면 «그 순간의» 코드가 있어야 한다.
 * C0000-FFFFF 는 PAM 리전이라 게스트 메모리 이미지에 안 실리고(§owned-ranges),
 * ROM 파일과도 다르다 — BIOS 가 섀도 RAM 에 복사·수정하기 때문이다.  실제로
 * ROM 파일로 디스어셈블했다가 문자열 영역을 코드로 읽은 적이 있다.
 * pam_mmio_read_byte 와 같은 백킹을 쓰므로 게스트가 실행하는 바로 그 바이트다. */
void shadow_copy(UINT32 gpa, UINT8 *dst, UINT32 len)
{
    /* ★pam_mmio_read_byte 를 쓰면 안 된다.  그건 MMIO 로 라우팅된 리전(attr=01)만
     * 훑고, 코드를 «실행 중» 인 정상 상태는 EPT 직결이라 mmio_handle < 0 이다.
     * 그래서 매치가 안 되고 버스 풀업 0xFF 가 나온다 — 실제로 첫 캡처가 32 KB 전부
     * 0xFF 였고, 틀린 값을 조용히 냈다.  백킹에서 직접 읽는다: 읽기-DRAM 상태면
     * dram_hpa, 읽기-ROM 상태면 rom_hpa (pam_apply 의 EPT 라우팅과 같은 규칙). */
    for (UINT32 off = 0; off < len; off++) {
        UINT32 a = gpa + off;
        UINT8  v = 0xFF;
        for (int i = 0; i < PAM_REGION_COUNT; i++) {
            const pam_region_t *r = &pam_regions[i];
            if (a < r->base || a >= r->base + r->size) continue;
            UINT32 o = a - r->base, pg = o / EFI_PAGE_SIZE, po = o % EFI_PAGE_SIZE;
            BOOLEAN read_dram = (pam_state[i].cur_attr == 0x01 ||
                                 pam_state[i].cur_attr == 0x03) || forced(a);
            UINT64 hpa = read_dram ? pam_state[i].dram_hpa[pg]
                                   : pam_state[i].rom_hpa[pg];
            if (hpa) v = ((const UINT8 *)(UINTN)hpa)[po];
            break;
        }
        dst[off] = v;
    }
}

static void pam_mmio_write_byte(UINT32 addr, UINT8 val)
{
    /* Write to DRAM backing. */
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        if (pam_state[i].mmio_handle < 0 && pam_state[i].mmio_handle2 < 0) continue;
        const pam_region_t *r = &pam_regions[i];
        if (addr >= r->base && addr < r->base + r->size) {
            UINT32 off = addr - r->base;
            UINT32 page = off / EFI_PAGE_SIZE;
            UINT32 poff = off % EFI_PAGE_SIZE;
            UINT8 *dram = (UINT8 *)(UINTN)pam_state[i].dram_hpa[page];
            dram[poff] = val;
            return;
        }
    }
}

/* Public size-aware wrappers — PAM has no inherent byte-vs-word
 * distinction, so we just decompose. */
JIT_ABI static UINT32 pam_mmio_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    UINT32 v = 0;
    for (UINT32 i = 0; i < size; i++)
        v |= (UINT32)pam_mmio_read_byte(addr + i) << (i * 8);
    return v;
}

JIT_ABI static void pam_mmio_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    for (UINT32 i = 0; i < size; i++)
        pam_mmio_write_byte(addr + i, (UINT8)(val >> (i * 8)));
}

/* attr=00/01 write handler — datasheet WE=0 semantics.  Writes are
 * forwarded to PCI; no device claims the legacy 0xC0000-0xFFFFF range
 * so the cycle is absorbed with no effect.  Reads in these states use
 * the EPT fast path and never reach here. */
JIT_ABI static void pam_mmio_write_discard(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    /* WE=0 — the write is absorbed here and reaches nothing.
     *
     * ★It used to be OFFERED TO THE BIOS FLASH, on the reasoning that WE=0
     * forwards the cycle off the host bridge and the SST 29EE010 sits behind
     * BIOSCS#.  That reasoning is wrong for the machine we emulate, and the
     * guest proved it (2026-08-16).  This board's Award POST walks the whole
     * shadow window in 2 KB steps writing four bytes at each block's +0xA0 — a
     * probe that only makes sense if those writes go nowhere.  With the cycles
     * forwarded, one of them landed inside a still-open flash page load and
     * four bytes of the BIOS body were programmed, so the NEXT boot failed the
     * boot block's checksum and dropped into flash recovery.  The reference
     * does not forward either: with the region write-disabled 86Box's memory
     * system drops the cycle and its SST mapping never sees it.
     *
     * ★Nothing is lost by dropping it — this BIOS's real flash writer uses the
     * HIGH window (0xFFFE0000, sysflash.c SF_HIGH_BASE), which does not pass
     * through PAM at all.  Measured with the forwarding removed: the ESCD and
     * DMI blocks are still programmed exactly as before. */
    if (__builtin_expect(g_force_hi != 0, 0))         /* §vapic-ram — the forced pages take the write */
        for (UINT32 i = 0; i < size; i++)
            if (forced(addr + i)) pam_mmio_write_byte(addr + i, (UINT8)(val >> (i * 8)));
    (void)addr; (void)val; (void)size;
}

/* The region's MMIO trap, minus the §vapic-ram pages: those are plain DRAM for the JIT too (it routes an access through
 * a handler whenever one is registered over the address — a TPR record behind a byte-wise handler made the patched
 * TPR code slower in the JIT than the MMIO access it replaced). */
static void pam_register(int idx, mmio_write_fn wr)
{
    const pam_region_t *r = &pam_regions[idx];
    UINT32 lo = r->base, hi = r->base + r->size;
    if (!g_force_hi || g_force_hi <= lo || g_force_lo >= hi) {
        pam_state[idx].mmio_handle = mmio_register(lo, r->size, r->base, NULL, pam_mmio_read, wr);
        return;
    }
    if (g_force_lo > lo)
        pam_state[idx].mmio_handle = mmio_register(lo, g_force_lo - lo, r->base, NULL, pam_mmio_read, wr);
    if (g_force_hi < hi)
        pam_state[idx].mmio_handle2 = mmio_register(g_force_hi, hi - g_force_hi, g_force_hi, NULL, pam_mmio_read, wr);
}

/*
 * Apply EPT mapping for a PAM region based on the 2-bit attribute.
 *
 *   attr  read-from  write-to  implementation
 *   ----  ---------  --------  ------------------------------------------
 *    00   ROM        discard   EPT → ROM ro; MMIO write → discard
 *    01   DRAM       discard   EPT → DRAM ro; MMIO write → discard
 *    10   ROM        DRAM      EPT → ROM ro; MMIO write → DRAM
 *    11   DRAM       DRAM      EPT → DRAM, read-write + exec
 *
 * attr=00/01 still install an MMIO handler: EPT serves reads at native
 * speed but writes must trap so we can emulate the datasheet's WE=0
 * "write cycles forwarded to PCI" behaviour (no claimer → drop).
 */
static void pam_apply(int idx, UINT8 attr)
{
    const pam_region_t *r = &pam_regions[idx];
    UINT32 npages = r->size / EFI_PAGE_SIZE;
    UINT8 old_attr = pam_state[idx].cur_attr;

    if (attr == old_attr)
        return;

    /* Tear down old MMIO trap — all three WE=0/WE=1 states (00, 01, 10)
     * now register a handler; only attr=11 runs without one.  Re-register
     * below after the new EPT mapping is in place. */
    if (pam_state[idx].mmio_handle >= 0) {
        mmio_unregister(pam_state[idx].mmio_handle);
        pam_state[idx].mmio_handle = -1;
    }
    if (pam_state[idx].mmio_handle2 >= 0) {
        mmio_unregister(pam_state[idx].mmio_handle2);
        pam_state[idx].mmio_handle2 = -1;
    }

    /* Ensure DRAM backing exists for any state that uses DRAM */
    if (attr & 0x03)  /* any of bits 0 or 1 set → DRAM involved */
        pam_alloc_dram(idx);

    switch (attr) {
    case 0x00:
        /* Read ROM, write discard.  EPT reads fast-path to ROM; writes
         * trap via MMIO and are silently absorbed (datasheet WE=0).
         * Without the MMIO handler, probes like EMM386's ROM/RAM-detect
         * "write a byte then read it back" would NPF-fatal the VM. */
        for (UINT32 p = 0; p < npages; p++)
            vm_remap_page(vcpu, r->base + p * EFI_PAGE_SIZE,
                          pam_state[idx].rom_hpa[p], TRUE, FALSE, TRUE);
        pam_register(idx, pam_mmio_write_discard);
        break;

    case 0x01:
        /* Read DRAM, write discard.  Same as 0x00 but reads go to the
         * shadowed DRAM copy — the "shadow locked" state after a BIOS
         * has finished copying ROM → RAM. */
        for (UINT32 p = 0; p < npages; p++)
            vm_remap_page(vcpu, r->base + p * EFI_PAGE_SIZE,
                          pam_state[idx].dram_hpa[p], TRUE, FALSE, TRUE);
        pam_register(idx, pam_mmio_write_discard);
        break;

    case 0x02:
        /* Read ROM, write DRAM: reads and FETCHES go to the ROM page, only writes trap (→ the DRAM behind it).
         * ★Not a full trap (it was, until 2026-12-29): KVM cannot fetch an instruction from a page with no memory
         * under it — INTERNAL_ERROR/EMULATION.  The SiS 471 comes out of reset in this state (reg 52h = 0), so a
         * 486-class machine died at the reset vector on HV_ONLY / HYBRID; the JIT reads through the handler and
         * never noticed. */
        for (UINT32 p = 0; p < npages; p++)
            vm_remap_page(vcpu, r->base + p * EFI_PAGE_SIZE,
                          pam_state[idx].rom_hpa[p], TRUE, FALSE, TRUE);
        pam_register(idx, pam_mmio_write);
        break;

    case 0x03:
        /* Read DRAM, write DRAM → EPT to DRAM, read-write */
        for (UINT32 p = 0; p < npages; p++)
            vm_remap_page(vcpu, r->base + p * EFI_PAGE_SIZE,
                          pam_state[idx].dram_hpa[p], TRUE, TRUE, TRUE);
        break;
    }

    /* §vapic-ram — the forced pages: DRAM, read-write-execute, over whatever the state above mapped.  (The region's
     * MMIO handler, if any, stays registered over them — only the JIT routes accesses through it, and the handlers
     * above serve forced bytes from and to DRAM.) */
    if (g_force_hi && g_force_lo < r->base + r->size && r->base < g_force_hi) {
        pam_alloc_dram(idx);
        for (UINT32 p = 0; p < npages; p++) {
            UINT32 gpa = r->base + p * EFI_PAGE_SIZE;
            if (forced(gpa))
                vm_remap_page(vcpu, gpa, pam_state[idx].dram_hpa[p], TRUE, TRUE, TRUE);
        }
    }

    pam_state[idx].cur_attr = attr;
}

void shadow_force_ram(UINT32 base, UINT32 size)
{
    UINT32 old_lo = g_force_lo, old_hi = g_force_hi;
    g_force_lo = size ? (base & ~(EFI_PAGE_SIZE - 1)) : 0;
    g_force_hi = size ? ((base + size + EFI_PAGE_SIZE - 1) & ~(EFI_PAGE_SIZE - 1)) : 0;
    if (g_force_lo == old_lo && g_force_hi == old_hi) return;
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        const pam_region_t *r = &pam_regions[i];
        BOOLEAN hit_new = g_force_hi && g_force_lo < r->base + r->size && r->base < g_force_hi;
        BOOLEAN hit_old = old_hi && old_lo < r->base + r->size && r->base < old_hi;
        if (!hit_new && !hit_old) continue;
        UINT8 attr = pam_state[i].cur_attr;
        pam_state[i].cur_attr = 0xFF;          /* defeat the no-change gate */
        pam_apply(i, attr);
    }
    if (g_force_hi)
        serial_printf("[shadow] §vapic-ram %x-%x stays DRAM read-write\n", (UINT64)g_force_lo, (UINT64)g_force_hi);
}

/* Re-assert PAM's decode over [base, base+size).
 *
 * A PCI ROM BAR mapped into the legacy window (0xC0000-0xEFFFF) overlays GPAs
 * the host bridge otherwise owns.  When that BAR is torn down, real hardware
 * simply stops decoding it and the cycles fall back to the bridge — i.e. PAM's
 * CURRENT attribute applies again.  Our unmap instead cleared R/W/X and left
 * nobody owning the page: measured on the real Award ROM axis, after the video
 * ROM BAR moved away from 0xC0000 the page sat at `kind=TRAP perm=---
 * mmio_region=-1`, and the guest's next instruction FETCH there died as
 * KVM_EXIT_INTERNAL_ERROR/EMULATION (the kernel cannot emulate a fetch from
 * MMIO).  The JIT never noticed: its mem_read serves the bytes from
 * guest_pages[] whatever the perms say.
 *
 * ★A plain pam_apply(idx, cur_attr) is a no-op — it early-returns on
 * attr == old_attr, because the cached attribute is still accurate; it is the
 * MAPPING that was wiped underneath it.  So force the re-application. */
void shadow_reassert(UINT64 base, UINT64 size)
{
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        const pam_region_t *r = &pam_regions[i];
        if (base >= (UINT64)r->base + r->size || base + size <= (UINT64)r->base)
            continue;
        UINT8 attr = pam_state[i].cur_attr;
        pam_state[i].cur_attr = 0xFF;      /* sentinel: defeat the no-change gate */
        pam_apply(i, attr);
    }
}

void shadow_init(void)
{
    /* Capture ROM backing HPAs before any PAM changes, and install the
     * attr=00 write-discard MMIO handler right away so cold-boot writes
     * to ROM-mapped legacy space (e.g. EMM386 / JEMMEX probing for
     * shadow RAM by writing then reading back) don't NPF-fatal the VM.
     *
     * We register MMIO but leave the EPT alone — vc.c's vm init already
     * mapped these pages ROM-read-only, and bios_init() will adjust
     * 0xE0000-0xFFFFF in-place afterwards.  Registering MMIO here only
     * adds a write-fault → discard path; reads keep running through the
     * EPT fast path untouched. */
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        pam_capture_rom(i);
        pam_state[i].cur_attr = 0x00;
        pam_state[i].dram_allocated = FALSE;
        pam_state[i].mmio_handle2 = -1;
        const pam_region_t *r = &pam_regions[i];
        pam_state[i].mmio_handle =
            mmio_register(r->base, r->size, r->base, NULL, pam_mmio_read, pam_mmio_write_discard);
    }

    snapshot_register(&i440fx_snap_ops);
    /* §owned-ranges (tools/snapshot.h) — the shadow DRAM behind these windows is
     * ours, not the memory image's.  A PAM region at attribute 0 reads ROM, so
     * the memory section carries the ROM bytes for that GPA (correctly — it is
     * the guest's view), and a receiver that keeps guest RAM and shadow DRAM in
     * ONE array would apply those over what this module just restored. */
    {
        void snapshot_register_owned_module(void);
        snapshot_register_owned_module();
        for (int i = 0; i < PAM_REGION_COUNT; i++)
            snapshot_declare_owned_range(pam_regions[i].base, pam_regions[i].size,
                                         "i440fx");
    }
}

void shadow_set(int idx, UINT8 attr)
{
    if (idx >= 0 && idx < PAM_REGION_COUNT) pam_apply(idx, attr & 0x03);
}

void shadow_set_range(UINT32 base, UINT32 size, UINT8 attr)
{
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        const pam_region_t *r = &pam_regions[i];
        if (r->base >= base && r->base + r->size <= base + size)
            pam_apply(i, attr & 0x03);
        else if (r->base < base + size && base < r->base + r->size)
            /* ★A range that cuts a region cannot be represented — say so rather
             * than leave the region silently unchanged (that is how the SiS 471's
             * 32 KB F0000 set once missed the 64 KB F region entirely). */
            serial_printf("[shadow] ★ %x+%x cuts region %x+%x — not applied\n",
                          (UINT64)base, (UINT64)size, (UINT64)r->base, (UINT64)r->size);
    }
}

UINT8 shadow_attr_at(UINT32 gpa)
{
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        const pam_region_t *r = &pam_regions[i];
        if (gpa >= r->base && gpa < r->base + r->size) return pam_state[i].cur_attr;
    }
    return 0;
}


/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* PAM control registers live in PCI config space (saved by pci_emu).  */
/* This module owns two pieces the engine can't see otherwise:         */
/*                                                                     */
/*   1. cur_attr + dram_allocated per region — the EPT mapping in      */
/*      force and whether the region's shadow RAM has been allocated.  */
/*   2. dram_hpa[] page contents — the actual shadow-RAM bytes that    */
/*      EPT redirects guest reads/writes to when attr ∈ {01,02,03}.    */
/*      These pages live OUTSIDE guest_mem_base (separate PMM          */
/*      allocations) so snapshot.c's raw memory dump does not see      */
/*      them.  Without this we'd lose post-POST shadow content on      */
/*      load.                                                           */
/*                                                                     */
/* Streaming format: meta block (cur_attr + dram_allocated × 13) then  */
/* dram contents in region order, only for regions where               */
/* dram_allocated is set.  Load reads the meta, allocates dram for     */
/* the marked regions, reads contents into them, then runs pam_apply   */
/* per region to re-establish the EPT/MMIO mapping.  rom_hpa[] is      */
/* recaptured at boot's i440fx_recapture_rom_backing() and points back */
/* into guest_mem_base, which the engine restores raw.                 */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT8 cur_attr;          /* PAM attribute (00..03) */
    UINT8 dram_allocated;    /* BOOLEAN — was DRAM backing allocated */
    UINT8 reserved[2];
} i440fx_region_v2_t;

typedef struct __attribute__((packed)) {
    i440fx_region_v2_t regions[PAM_REGION_COUNT];
} i440fx_meta_v2_t;

static UINT32 i440fx_snap_size_fn(void)
{
    /* RLE 후 실 사이즈는 알 수 없음. raw 상한을 보고 — TLV.size 는
     * stream 끝나면 written byte 로 patch 됨. */
    UINT32 total = (UINT32)sizeof(i440fx_meta_v2_t);
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        if (pam_state[i].dram_allocated)
            total += pam_regions[i].size;
    }
    return total;
}

/* Region 별 페이지를 contiguous 로 모아 RLE 통과시키기 위한 staging.
 * PAM_MAX_PAGES (16) × 4 KB = 64 KB.  region 0 (PAM0 hi, 64 KB) 가 최대. */
static UINT8 g_pam_staging[PAM_MAX_PAGES * EFI_PAGE_SIZE];

static inline void pam_memcpy(void *dst, const void *src, UINTN n)
{
    __asm__ volatile("rep movsb"
                     : "+D"(dst), "+S"(src), "+c"(n)
                     :
                     : "memory");
}

static UINT64 i440fx_snap_estimate_fn(void)
{
    UINT64 total = sizeof(i440fx_meta_v2_t);
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        if (!pam_state[i].dram_allocated) continue;
        UINT32 npages = pam_regions[i].size / EFI_PAGE_SIZE;
        for (UINT32 p = 0; p < npages; p++)
            pam_memcpy(g_pam_staging + p * EFI_PAGE_SIZE,
                       (const void *)(UINTN)pam_state[i].dram_hpa[p],
                       EFI_PAGE_SIZE);
        total += snapshot_estimate_pages_rle(g_pam_staging, pam_regions[i].size);
    }
    return total;
}

static EFI_STATUS i440fx_snap_save_stream(meta_file_t *f)
{
    i440fx_meta_v2_t meta;
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        meta.regions[i].cur_attr       = pam_state[i].cur_attr;
        meta.regions[i].dram_allocated = pam_state[i].dram_allocated ? 1 : 0;
        meta.regions[i].reserved[0]    = 0;
        meta.regions[i].reserved[1]    = 0;
    }
    EFI_STATUS st = meta_write(f, &meta, sizeof(meta));
    if (EFI_ERROR(st)) return st;

    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        if (!pam_state[i].dram_allocated) continue;
        UINT32 npages = pam_regions[i].size / EFI_PAGE_SIZE;
        for (UINT32 p = 0; p < npages; p++) {
            const void *page = (const void *)(UINTN)pam_state[i].dram_hpa[p];
            pam_memcpy(g_pam_staging + p * EFI_PAGE_SIZE, page, EFI_PAGE_SIZE);
        }
        st = snapshot_save_pages_rle(f, g_pam_staging, pam_regions[i].size);
        if (EFI_ERROR(st)) return st;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS i440fx_snap_load_stream(meta_file_t *f, UINT32 size)
{
    (void)size;  /* RLE 후 사이즈는 가변 — TLV.size 만 신뢰, expected 계산 불가 */
    i440fx_meta_v2_t meta;
    UINTN got = 0;
    EFI_STATUS st = meta_read(f, &meta, sizeof(meta), &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof(meta)) return EFI_END_OF_FILE;

    /* Pass 1: allocate DRAM for marked regions and stream contents in.
     * pam_alloc_dram is idempotent so calling it before any pam_apply
     * change is safe. */
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        if (!meta.regions[i].dram_allocated) continue;
        pam_alloc_dram(i);
        if (!pam_state[i].dram_allocated) {
            serial_printf("[i440fx] pam_alloc_dram region %d failed\n",
                          (INT64)i);
            return EFI_OUT_OF_RESOURCES;
        }
        st = snapshot_load_pages_rle(f, g_pam_staging, pam_regions[i].size);
        if (EFI_ERROR(st)) return st;
        UINT32 npages = pam_regions[i].size / EFI_PAGE_SIZE;
        for (UINT32 p = 0; p < npages; p++) {
            void *page = (void *)(UINTN)pam_state[i].dram_hpa[p];
            pam_memcpy(page, g_pam_staging + p * EFI_PAGE_SIZE, EFI_PAGE_SIZE);
        }
    }

    /* Pass 2: re-establish EPT + MMIO trap from saved attr.  Done after
     * dram contents are in place so any pam_apply path that lands on
     * dram_hpa serves the right bytes. */
    for (int i = 0; i < PAM_REGION_COUNT; i++)
        pam_apply(i, meta.regions[i].cur_attr);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t i440fx_snap_ops = {
    .name         = "i440fx",
    .magic        = 0x58463434U,    /* '44FX' */
    .version      = 2,
    .size         = i440fx_snap_size_fn,
    .estimate     = i440fx_snap_estimate_fn,
    .fingerprint  = NULL,
    .save_stream  = i440fx_snap_save_stream,
    .load_stream  = i440fx_snap_load_stream,
};


/* ================================================================== */
/* §s3-carry — the shadow across the S3 re-exec                        */
/* ================================================================== */

/* §s3-carry — the PAM attribute of each region in one line (pam_state order: F0000 first, then C0000 … EC000) */
static void pam_attrs_print(const char *when)
{
    char b[PAM_REGION_COUNT * 3 + 1], *p = b;
    for (int i = 0; i < PAM_REGION_COUNT; i++) { *p++ = "0123"[pam_state[i].cur_attr & 3]; *p++ = pam_state[i].dram_allocated ? '+' : ' '; *p++ = ' '; }
    *p = 0;
    serial_printf("[S3] PAM %a: %a (F0000 64K · C0000 … EC000 16K · + = DRAM allocated)\n", when, b);
}

int shadow_s3_save(void *file)
{
    FILE *f = (FILE *)file;
    pam_attrs_print("at sleep");
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        const UINT8 hdr[2] = { pam_state[i].cur_attr, pam_state[i].dram_allocated };
        if (fwrite(hdr, 1, 2, f) != 2) return -1;
        if (!pam_state[i].dram_allocated) continue;
        UINT32 npages = pam_regions[i].size / EFI_PAGE_SIZE;
        for (UINT32 p = 0; p < npages; p++)
            if (fwrite((const void *)(UINTN)pam_state[i].dram_hpa[p], 1, EFI_PAGE_SIZE, f) != EFI_PAGE_SIZE) return -1;
    }
    return 0;
}

int shadow_s3_load(void *file)
{
    FILE *f = (FILE *)file;
    UINT8 attr[PAM_REGION_COUNT];
    for (int i = 0; i < PAM_REGION_COUNT; i++) {
        UINT8 hdr[2];
        if (fread(hdr, 1, 2, f) != 2) return -1;
        attr[i] = hdr[0] & 0x03;
        if (!hdr[1]) continue;
        pam_alloc_dram(i);
        if (!pam_state[i].dram_allocated) return -1;
        UINT32 npages = pam_regions[i].size / EFI_PAGE_SIZE;
        for (UINT32 p = 0; p < npages; p++)
            if (fread((void *)(UINTN)pam_state[i].dram_hpa[p], 1, EFI_PAGE_SIZE, f) != EFI_PAGE_SIZE) return -1;
    }
    for (int i = 0; i < PAM_REGION_COUNT; i++) pam_apply(i, attr[i]);
    pam_attrs_print("after wake");
    return 0;
}
