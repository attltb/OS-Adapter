/*
 * lodepng_shim.c — implementation of lodepng's allocator hooks plus a
 * one-shot bump arena.
 *
 * Sizing rationale (LODEPNG_ARENA_SIZE = 16 MB):
 *
 *   - Worst-case capture canvas: 1600×1200 32 bpp = 7.68 MB raw output
 *     for decode, 5.76 MB RGB input for encode.
 *   - Decode path needs the inflated raw stream (~6 MB) + the decoded
 *     RGB(A) buffer (5.76–7.68 MB) + small zlib/filter state.  ~14 MB
 *     ceiling.
 *   - Encode path needs filter scratch rows (~24 KB), deflate window
 *     (32 KB), and the growing output buffer (typically ~2 MB for a
 *     screen capture, can spike higher under incompressible content).
 *     ~3 MB ceiling.
 *
 * 16 MB covers both with a margin and stays static in BSS, so there
 * is no PMM dependency.  Adjust upward only after lodepng_arena_peak()
 * shows a real capture hitting the ceiling.
 */

#include <stdint.h>
#include <stddef.h>

#include "lodepng_shim.h"

#define LODEPNG_ARENA_SIZE  (16UL * 1024UL * 1024UL)

static uint8_t arena[LODEPNG_ARENA_SIZE] __attribute__((aligned(16)));
static size_t  arena_pos;
static size_t  arena_peak;

/* 16-byte alignment — lodepng allocates plain byte buffers, but we keep
 * the alignment generous so future SIMD use (if ever enabled) is safe. */
static size_t arena_align_up(size_t n)
{
    return (n + 15UL) & ~15UL;
}

static void *arena_alloc(size_t size)
{
    if (size == 0) return (void *)0;
    size_t aligned = arena_align_up(size);
    if (arena_pos + aligned > LODEPNG_ARENA_SIZE) return (void *)0;
    void *p = &arena[arena_pos];
    arena_pos += aligned;
    if (arena_pos > arena_peak) arena_peak = arena_pos;
    return p;
}

/* lodepng allocator hooks ------------------------------------------- */

void *lodepng_malloc(size_t size)
{
    return arena_alloc(size);
}

void *lodepng_realloc(void *ptr, size_t new_size)
{
    /* Bump-allocate fresh space, copy old contents up to the new size.
     * We don't track the old block's size, so we read what's there and
     * trust lodepng's "grow" usage pattern — any over-read stays inside
     * the same arena (no segfault risk). */
    if (new_size == 0) return (void *)0;
    void *np = arena_alloc(new_size);
    if (!np || !ptr) return np;

    /* Cap the copy so we never read past the end of the arena.  This
     * is paranoia — lodepng wouldn't realloc a pointer it didn't get
     * from us — but it's cheap. */
    uint8_t *src = (uint8_t *)ptr;
    uint8_t *end = arena + LODEPNG_ARENA_SIZE;
    size_t   avail = (src < end) ? (size_t)(end - src) : 0;
    size_t   copy_n = (avail < new_size) ? avail : new_size;

    uint8_t *dst = (uint8_t *)np;
    for (size_t i = 0; i < copy_n; i++) dst[i] = src[i];
    return np;
}

void lodepng_free(void *ptr) { (void)ptr; /* no-op — reset after call */ }

/* Shim API ---------------------------------------------------------- */

void   lodepng_arena_reset(void) { arena_pos = 0; arena_peak = 0; }
size_t lodepng_arena_peak (void) { return arena_peak; }
