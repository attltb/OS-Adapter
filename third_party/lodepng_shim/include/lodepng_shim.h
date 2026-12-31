/*
 * lodepng_shim — the allocator (heap, given back all at once) backing lodepng's
 * `lodepng_malloc` / `lodepng_realloc` / `lodepng_free` hooks
 * (enabled via `-DLODEPNG_NO_COMPILE_ALLOCATORS`).
 *
 * Lifecycle: the arena holds only the working memory for one top-level
 * lodepng_encode/decode call.  Callers (src/tools/png.c wrapper) must
 * copy any output bytes they want to keep into a caller-owned buffer
 * before calling lodepng_arena_reset() — every pointer returned by
 * lodepng_malloc/realloc becomes invalid at reset time.
 */

#ifndef LODEPNG_SHIM_H
#define LODEPNG_SHIM_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Allocator hooks lodepng calls (LODEPNG_NO_COMPILE_ALLOCATORS).  Exposed
 * here so the wrapper (src/tools/png.c) can co-allocate staging buffers
 * in the same arena before kicking off encode/decode. */
void  *lodepng_malloc (size_t size);
void  *lodepng_realloc(void *ptr, size_t new_size);
void   lodepng_free   (void *ptr);

/* Give everything back.  Call after each top-level lodepng call
 * returns and after the wrapper has copied any output it needs. */
void   lodepng_arena_reset(void);

/* Peak bytes used since the last reset.  Useful for tuning the arena
 * size — log it after a worst-case capture to verify headroom. */
size_t lodepng_arena_peak(void);

#ifdef __cplusplus
}
#endif

#endif /* LODEPNG_SHIM_H */
