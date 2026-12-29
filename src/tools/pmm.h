#ifndef PMM_H
#define PMM_H

#include <efi.h>

/*
 * Simple bump allocator — no free.
 *
 * A single contiguous block is reserved at startup.
 * After that, pmm_alloc_pages() hands out pages from that pool.
 */

/* Initialize the pool.  base must be page-aligned and zeroed.  Pool
 * size is computed at boot time by boot_alloc_pmm_pool() — guest
 * ram_mb (clamped to host cap) plus a fixed 32 MB overhead. */
void pmm_init(UINT64 base, UINTN total_pages);

/* Allocate n contiguous pages (zeroed).  Returns physical address,
 * or 0 on failure.  No corresponding free — memory is permanent. */
UINT64 pmm_alloc_pages(UINTN n);

/* ★§abs32 (DESIGN-CHAIN §8) — 같은 것을 **호스트 주소 공간의 아래 2 GB** 에서 (Linux `MAP_32BIT`).  JIT 이 낸 코드가
 * 이 표를 `[abs32]`(SIB 절대 변위 — `movabs` 없이 한 명령)로 짚으려면 주소가 부호 있는 32 비트에 들어야 한다.
 * 블록 표(`g_jit_cache`)가 이걸로 온다.  못 얻으면 0 — 호출자가 보통 판으로 물러난다
 * (그러면 `jit_abs32_check` 가 «닿지 않는다» 를 이름 붙여 찍는다). */
UINT64 pmm_alloc_pages_low(UINTN n);

/* How many pages remain in the pool. */
UINTN pmm_free_pages(void);

/* Waste pages until the next allocation will be aligned to align_bytes.
 * align_bytes must be a power of two and a multiple of EFI_PAGE_SIZE.
 * Used by SVM NPT setup to ensure guest RAM base meets the 2MB-page
 * alignment requirement (reserved bits 20:13 in PDE.PS=1 entries). */
void pmm_align_next(UINT64 align_bytes);

#endif /* PMM_H */
