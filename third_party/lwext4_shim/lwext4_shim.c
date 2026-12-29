/*
 * lwext4_shim.c — freestanding libc subset for lwext4 + bump-arena
 * malloc.
 *
 * Memory model:
 *   ext4_user_malloc/calloc/realloc bumps from a static arena.
 *   ext4_user_free is a no-op.
 *   fs_ext.c calls lwext4_arena_reset() after fs_ext_close so the arena
 *   is reusable across picker sessions.
 *
 * The arena lives in BSS (no PMM dependency).  Sized for one open
 * volume + small file reads — bcache + mountpoint + a handful of
 * inodes/dirs.  If a session needs more, bump LWEXT4_ARENA_SIZE.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#include "string.h"
#include "stdlib.h"
#include "stdio.h"

/* ================================================================== */
/* mem* — memcpy / memset come from libefi (gnu-efi exports them).     */
/* memmove / memcmp are not in libefi, so we provide them here.        */
/* ================================================================== */

void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dest;
}

int memcmp(const void *s1, const void *s2, size_t n)
{
    const uint8_t *a = (const uint8_t *)s1;
    const uint8_t *b = (const uint8_t *)s2;
    while (n--) {
        if (*a != *b) return (int)*a - (int)*b;
        a++; b++;
    }
    return 0;
}

/* ================================================================== */
/* str*                                                                 */
/* ================================================================== */

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

size_t strnlen(const char *s, size_t maxlen)
{
    size_t n = 0;
    while (n < maxlen && s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strcpy(char *dest, const char *src)
{
    char *d = dest;
    while ((*d++ = *src++)) ;
    return dest;
}

char *strncpy(char *dest, const char *src, size_t n)
{
    char *d = dest;
    while (n && (*d++ = *src++)) n--;
    while (n--) *d++ = 0;
    return dest;
}

char *strchr(const char *s, int c)
{
    while (*s) {
        if (*s == (char)c) return (char *)s;
        s++;
    }
    return (c == 0) ? (char *)s : (char *)0;
}

char *strrchr(const char *s, int c)
{
    const char *last = (c == 0) ? s + strlen(s) : (const char *)0;
    while (*s) {
        if (*s == (char)c) last = s;
        s++;
    }
    return (char *)last;
}

char *strstr(const char *haystack, const char *needle)
{
    if (!*needle) return (char *)haystack;
    for (; *haystack; haystack++) {
        const char *h = haystack, *n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char *)haystack;
    }
    return (char *)0;
}

char *strerror(int errnum)
{
    (void)errnum;
    return "lwext4 error";
}

char *strcat(char *dest, const char *src)
{
    char *d = dest;
    while (*d) d++;
    while ((*d++ = *src++)) ;
    return dest;
}

/* ================================================================== */
/* stdio — debug printf is compiled out via -DCONFIG_DEBUG_PRINTF=0.   */
/* These stubs exist solely to satisfy direct includes/links.          */
/* ================================================================== */

FILE *stdout = (FILE *)0;
FILE *stderr = (FILE *)0;

int printf(const char *fmt, ...)               { (void)fmt; return 0; }
int fprintf(FILE *s, const char *fmt, ...)     { (void)s; (void)fmt; return 0; }
int snprintf(char *buf, size_t n, const char *fmt, ...)
{
    (void)fmt;
    if (buf && n) buf[0] = 0;
    return 0;
}
int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    (void)fmt; (void)ap;
    if (buf && n) buf[0] = 0;
    return 0;
}

/* ================================================================== */
/* abort / abs                                                          */
/* ================================================================== */

void abort(void)
{
    /* lwext4 only calls this on internal-invariant violation; we have
     * no way to recover from there.  Hang. */
    for (;;) __asm__ volatile("hlt");
}

int abs(int n) { return n < 0 ? -n : n; }

/* Insertion sort — simple and stable, sufficient for the few dozen
 * directory hash entries lwext4 sorts.  Avoids quicksort's stack /
 * recursion concerns in our freestanding environment. */
void qsort(void *base, size_t nmemb, size_t size,
           int (*compar)(const void *, const void *))
{
    if (nmemb < 2 || !base || !compar) return;
    uint8_t *a = (uint8_t *)base;
    /* Temporary slot for swaps — sized at the largest reasonable
     * element lwext4 sorts (a dir index entry, ~16 B).  64 B cap. */
    uint8_t tmp[64];
    if (size > sizeof(tmp)) {
        /* Larger element than expected — degrade to swap-by-bytes
         * inline (slower but correct). */
        for (size_t i = 1; i < nmemb; i++) {
            for (size_t j = i; j > 0 &&
                 compar(a + (j - 1) * size, a + j * size) > 0; j--) {
                uint8_t *p = a + (j - 1) * size;
                uint8_t *q = a + j * size;
                for (size_t k = 0; k < size; k++) {
                    uint8_t t = p[k]; p[k] = q[k]; q[k] = t;
                }
            }
        }
        return;
    }
    for (size_t i = 1; i < nmemb; i++) {
        memcpy(tmp, a + i * size, size);
        size_t j = i;
        while (j > 0 && compar(a + (j - 1) * size, tmp) > 0) {
            memcpy(a + j * size, a + (j - 1) * size, size);
            j--;
        }
        memcpy(a + j * size, tmp, size);
    }
}

/* ================================================================== */
/* Bump arena — backs ext4_user_malloc/calloc/realloc/free.            */
/* ================================================================== */

#define LWEXT4_ARENA_SIZE  (4UL * 1024UL * 1024UL)   /* 4 MB */

static uint8_t arena[LWEXT4_ARENA_SIZE] __attribute__((aligned(8)));
static size_t  arena_pos;

/* 8-byte alignment is enough for our use (no SIMD types in lwext4). */
static size_t arena_align_up(size_t n)
{
    return (n + 7UL) & ~7UL;
}

void *ext4_user_malloc(size_t size)
{
    if (size == 0) return (void *)0;
    size_t aligned = arena_align_up(size);
    if (arena_pos + aligned > LWEXT4_ARENA_SIZE) return (void *)0;
    void *p = &arena[arena_pos];
    arena_pos += aligned;
    return p;
}

void *ext4_user_calloc(size_t nmemb, size_t size)
{
    /* Caller-side overflow on nmemb*size: not a concern in practice
     * (lwext4 calls with small sizes); skip the check. */
    size_t total = nmemb * size;
    void *p = ext4_user_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void *ext4_user_realloc(void *ptr, size_t size)
{
    /* Bump-allocate a new region, copy the old contents.  Old block
     * is leaked until lwext4_arena_reset.  We don't know the old size
     * here, but lwext4's realloc usage pattern is "grow", so copying
     * up to the new size from the old pointer is at worst reading
     * stale arena data — still safe (same arena). */
    if (!size) return (void *)0;
    void *np = ext4_user_malloc(size);
    if (!np) return (void *)0;
    if (ptr) {
        /* Copy whatever was there, but stay inside the arena.  Worst
         * case the source block was smaller than `size` and we copy
         * some neighboring bytes — the caller treats those as
         * uninitialized (which is what realloc semantics say anyway). */
        size_t avail = (uint8_t *)np - (uint8_t *)ptr;
        size_t copy_n = (avail < size) ? avail : size;
        memcpy(np, ptr, copy_n);
    }
    return np;
}

void ext4_user_free(void *ptr) { (void)ptr;  /* no-op — reset on close */ }

void lwext4_arena_reset(void) { arena_pos = 0; }

/* malloc/free aliases — lwext4 + any other freestanding code that ends
 * up linking against these.  Same arena. */
void *malloc (size_t n)             { return ext4_user_malloc(n); }
void *calloc (size_t a, size_t b)   { return ext4_user_calloc(a, b); }
void *realloc(void *p, size_t n)    { return ext4_user_realloc(p, n); }
void  free   (void *p)              { ext4_user_free(p); }
