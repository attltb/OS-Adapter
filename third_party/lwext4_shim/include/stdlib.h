/*
 * Minimal <stdlib.h> shim for lwext4 (CONFIG_USE_USER_MALLOC=1 routes
 * lwext4_malloc/free/calloc/realloc to ext4_user_*; the standard names
 * here are mostly placeholders so direct includes compile).
 */

#ifndef LWEXT4_SHIM_STDLIB_H
#define LWEXT4_SHIM_STDLIB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif

void *malloc(size_t n);
void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
void  free(void *ptr);

void  abort(void) __attribute__((noreturn));
int   abs(int n);

void  qsort(void *base, size_t nmemb, size_t size,
            int (*compar)(const void *, const void *));

/* lwext4's user-malloc hooks — implemented in lwext4_shim.c using a
 * bump arena that resets on filesystem unmount. */
void *ext4_user_malloc (size_t size);
void *ext4_user_calloc (size_t nmemb, size_t size);
void *ext4_user_realloc(void *ptr, size_t size);
void  ext4_user_free   (void *ptr);

/* Reset the bump arena.  Called by fs_ext.c on volume close — safe
 * because all lwext4 allocations belong to the just-closed mount.
 * Calling while a mount is still active corrupts in-flight pointers. */
void  lwext4_arena_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* LWEXT4_SHIM_STDLIB_H */
