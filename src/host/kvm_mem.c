/*
 * host/kvm_mem.c — Linux guest-memory backend (DESIGN-LINUX-KVM-PIVOT §5.4).
 *
 * The Linux implementation of the guest physical memory model.  On bare metal
 * boot.c sets guest_mem_base to a UEFI-allocated region, vm.c allocates the
 * guest_pages[] shadow array, and tools/pmm.c hands out ROM-shadow / VRAM
 * backing from a reserved pool — all §5.1 REMOVE.  Here we own those globals
 * and set them up over the VMM's mmap'd guest RAM:
 *
 *   guest_mem_base    — host base of the flat guest RAM (the mmap from vmm_main)
 *   guest_pages[i]    — host pointer for guest page i (identity map initially;
 *                       i440FX PAM / VGA remap individual pages on demand)
 *   guest_pages_perm  — per-page GUEST_PERM_* (RWX initially)
 *   pmm_alloc_pages() — host backing for ROM-shadow / VRAM tiles, allocated
 *                       OUTSIDE the flat RAM (PAM/VGA point guest_pages[] at it)
 *
 * The KVM backend (kvm.c) maintains its OWN slot pagemap fed by vm_ops
 * set_page_perm/remap_page; this model is what the *device emulation* reads, so
 * the two stay consistent through those ops.
 *
 * Hosted/glibc only (<sys/mman.h>) — NOT part of the freestanding EFI build.
 */
#include "mem.h"
#include "tools/pmm.h"
#include "guest/cpu/x86/cpu_mode.h"   /* §win0 — vcpu_cpu_decide */
#include "tools/serial.h"
#include "guest/bios/sysflash.h"

#include <stdlib.h>
#include <sys/mman.h>

/* Guest physical memory model — owned here on the Linux entry (the bare-metal
 * definitions live in boot.c/vm.c, which are REMOVE). */
UINT8  *guest_mem_base;
UINT8 **guest_pages;
UINT8  *guest_pages_perm;
UINTN   g_guest_num_pages;
UINT64  g_guest_ram_size;
UINT32  g_guest_ram_mb;

void host_kvm_mem_init(void *ram, UINTN size)
{
    guest_mem_base    = (UINT8 *)ram;
    g_guest_ram_size  = size;
    g_guest_ram_mb    = (UINT32)(size >> 20);
    g_guest_num_pages = (UINTN)(size >> GUEST_PAGE_SHIFT);

    guest_pages      = (UINT8 **)calloc(g_guest_num_pages, sizeof *guest_pages);
    guest_pages_perm = (UINT8 *)malloc(g_guest_num_pages);

    /* Identity-map every guest page to its flat backing + RWX (vm.h inline). */
    guest_mem_init();
}

/*
 * pmm_alloc_pages — host backing for ROM-shadow / VRAM pages that live OUTSIDE
 * the flat guest RAM (i440FX PAM DRAM transitions, VGA VRAM/ROM tiles point
 * guest_pages[] at these on demand).  A grow-only anonymous mmap pool; pages
 * are never freed (they live for the VM's lifetime, like the bare-metal pool).
 *
 * PROT_EXEC: the bare-metal PMM pool was identity-mapped RWX, and the
 * JIT relies on that — its x87/MMX/SSE host-FPU delegation engine writes
 * machine code into a PMM page and EXECUTES it as a trampoline (jit.c x87
 * engine).  Restore that here so those trampolines run (the data tiles being
 * executable too is harmless — the host only ever executes the trampoline). */
static void *pmm_mmap(size_t bytes, int extra)
{
    return mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | extra, -1, 0);
}
UINT64 pmm_alloc_pages(UINTN n)
{
    if (n == 0) return 0;
    size_t bytes = n << GUEST_PAGE_SHIFT;
    void *p = pmm_mmap(bytes, 0);
    if (p == MAP_FAILED) return 0;
    return (UINT64)(UINTN)p;
}
/* ★아래 2 GB (`MAP_32BIT`) — 낸 코드가 `[abs32]` 로 짚을 표용 (DESIGN-CHAIN §8).  RWX 는 위와 같은 이유로 (한 풀의 두 얼굴). */
UINT64 pmm_alloc_pages_low(UINTN n)
{
    if (n == 0) return 0;
    size_t bytes = n << GUEST_PAGE_SHIFT;
    void *p = pmm_mmap(bytes, MAP_32BIT);
    if (p == MAP_FAILED) return 0;
    return (UINT64)(UINTN)p;
}

/* ================================================================== */
/* High mappings — NPT/EPT pages ABOVE guest RAM (vm.h guest_himap_*)  */
/*                                                                     */
/* guest_pages[] is sized to guest RAM, so the JIT's mem_read/ */
/* mem_write out-of-RAM path (command.h) resolves above-RAM accesses   */
/* through this small range table instead.  The KVM backend's          */
/* remap_page/set_page_perm feed it for above-window pages (SeaBIOS     */
/* high alias 0xFFFC0000+, VBE LFB, option ROMs) so the JIT     */
/* fetches the REAL ROM bytes there rather than zeros.  This lived in   */
/* src/vm.c on bare metal (§5.1 REMOVE) and is restored here alongside  */
/* the guest_pages model it mirrors. */

guest_himap_t guest_himaps[GUEST_HIMAP_MAX];
UINTN         guest_himap_count;

/* Merge ranges that became gpa-, host- AND perm-contiguous again (after a
 * per-page perm change split them).  The table is tiny (GUEST_HIMAP_MAX). */
static void himap_coalesce(void)
{
    for (BOOLEAN again = TRUE; again; ) {
        again = FALSE;
        for (UINTN a = 0; a < guest_himap_count && !again; a++)
            for (UINTN b = 0; b < guest_himap_count; b++) {
                guest_himap_t *x = &guest_himaps[a], *y = &guest_himaps[b];
                if (a == b || x->perm != y->perm) continue;
                if (x->gpa + x->size != y->gpa || x->host + x->size != y->host) continue;
                x->size += y->size;
                guest_himaps[b] = guest_himaps[--guest_himap_count];
                again = TRUE;
                break;
            }
    }
}

/* Set the perm of ONE page inside range i — splitting the range around it when
 * the rest keeps a different perm, then re-merging what lines up again.
 * ★Perms used to be range-granular here: a single-page flip rewrote the whole
 * coalesced range.  That held only while every caller flipped a region with a
 * uniform page loop — and it stopped holding when §clmmio-pciaddr (vbe.c
 * cirrus_update_mmio) began carving the LAST page of the Cirrus LFB slot into
 * an MMIO trap: the not-present flip of that one page set the whole 4 MB LFB
 * range to perm 0, and every JIT write that reaches the LFB through this table
 * (string stores — REP MOVSD — through mem_write*) was silently dropped.
 * Win98's caption ?/✕ buttons and the display driver's off-screen VRAM caches
 * vanished that way (2026-10-27, Win98 install axis diff vs 86Box). */
static void himap_page_perm(UINTN i, UINT64 g, UINT8 p)
{
    guest_himap_t *m = &guest_himaps[i];
    if (m->perm == p) return;
    UINT64 end = m->gpa + m->size;
    UINTN need = (g > m->gpa ? 1u : 0u) + (g + GUEST_PAGE_SIZE < end ? 1u : 0u);
    if (guest_himap_count + need > GUEST_HIMAP_MAX) {
        serial_printf("[himap] WARN: table full, perm %x for gpa=%x not applied "
                      "(range %x..%x keeps %x)\n", (UINT64)p, g, m->gpa, end, (UINT64)m->perm);
        return;
    }
    if (g > m->gpa) {                                   /* left part keeps the old perm */
        guest_himap_t *l = &guest_himaps[guest_himap_count++];
        *l = *m; l->size = g - m->gpa;
    }
    if (g + GUEST_PAGE_SIZE < end) {                    /* right part keeps the old perm */
        guest_himap_t *r = &guest_himaps[guest_himap_count++];
        *r = *m; r->gpa = g + GUEST_PAGE_SIZE; r->host = m->host + (r->gpa - m->gpa);
        r->size = end - r->gpa;
    }
    m->host += g - m->gpa; m->gpa = g; m->size = GUEST_PAGE_SIZE; m->perm = p;
    himap_coalesce();
}

void guest_himap_note(UINT64 gpa, UINT64 hpa, UINT8 perm)
{
    UINT64 g = gpa & ~0xFFFULL, h = hpa & ~0xFFFULL;
    for (UINTN i = 0; i < guest_himap_count; i++) {
        guest_himap_t *m = &guest_himaps[i];
        /* The registration pattern is a per-page loop over a contiguous region
         * (bios_init / vbe LFB / pci option ROM) — coalesce.  Coalesce ONLY when
         * the new page shares the range's perms too: a range carries one perm,
         * so merging two regions that will hold different perms lets the second
         * clobber the first.  Concretely, the 8 MB LFB (RW) and the Cirrus option
         * ROM right after it (R-X) become gpa- AND host-contiguous whenever
         * malloc places their backings back-to-back (bare metal) — without the
         * perm gate they merge, the ROM's R-X clears the LFB's write bit, and
         * Duke3D's framebuffer writes silently drop (black screen). */
        if (g == m->gpa + m->size && h == m->host + m->size && perm == m->perm) {
            m->size += GUEST_PAGE_SIZE;
            return;
        }
        if (g >= m->gpa && g < m->gpa + m->size) {
            if (h == m->host + (g - m->gpa)) {
                /* Same page re-noted (idempotent reeval, or unmap→remap at the
                 * same base): refresh THIS page's perm (himap_page_perm). */
                himap_page_perm(i, g, perm);
                return;
            }
            /* Backing change inside a coalesced range would need a split;
             * no current caller re-remaps an above-RAM page.  Loud skip so
             * a future caller surfaces instead of silently diverging. */
            serial_printf("[himap] WARN: re-remap gpa=%x -> hpa=%x ignored "
                          "(range %d backs %x)\n", g, h, (UINT64)i, m->host);
            return;
        }
    }
    if (guest_himap_count >= GUEST_HIMAP_MAX) {
        serial_printf("[himap] WARN: table full, gpa=%x unmirrored\n", g);
        return;
    }
    guest_himap_t *m = &guest_himaps[guest_himap_count++];
    m->gpa  = g;
    m->host = h;
    m->size = GUEST_PAGE_SIZE;
    m->perm = perm;
}

/* Re-back [gpa, gpa+size) with a new host range — the one change
 * guest_himap_note refuses (a backing change inside a coalesced range).  Every
 * range overlapping the span is trimmed (split if it straddles it), then the
 * span becomes one range.  Caller: the ViRGE 64 KB linear window, whose page
 * moves under a fixed gpa (vbe.c §law64). */
void guest_himap_replace(UINT64 gpa, UINT64 size, UINT64 hpa, UINT8 perm)
{
    UINT64 g = gpa & ~0xFFFULL, e = g + size;
    for (UINTN i = 0; i < guest_himap_count; ) {
        guest_himap_t *m = &guest_himaps[i];
        UINT64 me = m->gpa + m->size;
        if (me <= g || m->gpa >= e) { i++; continue; }
        if (m->gpa < g && me > e) {                     /* straddles: split */
            if (guest_himap_count >= GUEST_HIMAP_MAX) {
                serial_printf("[himap] WARN: table full, replace gpa=%x dropped\n", g);
                return;
            }
            guest_himap_t *r = &guest_himaps[guest_himap_count++];
            r->gpa = e; r->host = m->host + (e - m->gpa); r->size = me - e; r->perm = m->perm;
            m->size = g - m->gpa;
            i++;
        } else if (m->gpa < g) {                        /* keep the left part */
            m->size = g - m->gpa; i++;
        } else if (me > e) {                            /* keep the right part */
            m->host += e - m->gpa; m->size = me - e; m->gpa = e; i++;
        } else {                                        /* covered: delete */
            guest_himaps[i] = guest_himaps[--guest_himap_count];
        }
    }
    if (guest_himap_count >= GUEST_HIMAP_MAX) {
        serial_printf("[himap] WARN: table full, gpa=%x unmirrored\n", g);
        return;
    }
    guest_himap_t *m = &guest_himaps[guest_himap_count++];
    m->gpa = g; m->host = hpa & ~0xFFFULL; m->size = size; m->perm = perm;
}

void guest_himap_note_perm(UINT64 gpa, BOOLEAN r, BOOLEAN w, BOOLEAN x)
{
    UINT64 g = gpa & ~0xFFFULL;
    UINT8  p = 0;
    if (r) p |= GUEST_PERM_R;
    if (w) p |= GUEST_PERM_W;
    if (x) p |= GUEST_PERM_X;
    for (UINTN i = 0; i < guest_himap_count; i++) {
        guest_himap_t *m = &guest_himaps[i];
        if (g >= m->gpa && g < m->gpa + m->size) {
            himap_page_perm(i, g, p);                   /* page-granular — see himap_page_perm */
            return;
        }
    }
}

static guest_himap_t *himap_find(UINT64 gpa, UINT32 w)
{
    for (UINTN i = 0; i < guest_himap_count; i++) {
        guest_himap_t *m = &guest_himaps[i];
        if (gpa >= m->gpa && gpa + w <= m->gpa + m->size)
            return m;
    }
    return (guest_himap_t *)0;
}

/* §str-himap — 런 경로용: [gpa, +len) 이 한 himap 범위 안이고 need 권한을 다 가지면 호스트 포인터.
 *   원소 경로(guest_himap_read/write)와 같은 술어 — 범위 밖·권한 없음(ROM·플래시)은 NULL 이라 원소 경로로 간다. */
UINT8 *guest_himap_host(UINT64 gpa, UINT32 len, UINT8 need)
{
    guest_himap_t *m = himap_find(gpa, len);
    if (!m || (m->perm & need) != need) return (UINT8 *)0;
    return (UINT8 *)(UINTN)(m->host + (gpa - m->gpa));
}

UINT64 guest_himap_read(UINT64 gpa, UINT32 w)
{
    guest_himap_t *m = himap_find(gpa, w);
    if (!m || !(m->perm & GUEST_PERM_R))
        return 0;                                 /* unmapped: reads 0 */
    const UINT8 *p = (const UINT8 *)(UINTN)(m->host + (gpa - m->gpa));
    switch (w) {
    case 1: return *p;
    case 2: return *(const UINT16 *)p;
    case 4: return *(const UINT32 *)p;
    case 8: return *(const UINT64 *)p;
    }
    return 0;
}

void guest_himap_write(UINT64 gpa, UINT32 w, UINT64 val)
{
    guest_himap_t *m = himap_find(gpa, w);
    if (!m || !(m->perm & GUEST_PERM_W)) {
        /* Not writable as memory — but the system ROM window is a FLASH part,
         * and a period BIOS programs its ESCD/DMI there through the high alias
         * (0xFFFE0000+) while running 32-bit POST code, which lands exactly
         * here.  Dropping those silently is what made POST end in "ERROR --
         * Can't Write ESCD": the writes vanished, the read-back compared
         * against pristine 0xFF, and the BIOS gave up after 10 retries.
         * Offer the cycle to the flash command decoder; anything it does not
         * claim keeps the old drop. */
        for (UINT32 i = 0; i < w; i++)
            if (!sysflash_write((UINT32)(gpa + i), (UINT8)(val >> (i * 8))))
                break;
        return;                  /* unmapped or ROM (e.g. SeaBIOS): dropped */
    }
    UINT8 *p = (UINT8 *)(UINTN)(m->host + (gpa - m->gpa));
    switch (w) {
    case 1: *p = (UINT8)val;             break;
    case 2: *(UINT16 *)p = (UINT16)val;  break;
    case 4: *(UINT32 *)p = (UINT32)val;  break;
    case 8: *(UINT64 *)p = val;          break;
    }
}
