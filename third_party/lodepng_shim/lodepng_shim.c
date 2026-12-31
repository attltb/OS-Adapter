/*
 * lodepng_shim.c — lodepng's allocator hooks (LODEPNG_NO_COMPILE_ALLOCATORS): ordinary heap memory, and everything still
 * held is given back at once by lodepng_arena_reset (the callers' «arena» contract: a pointer is good until then).
 *
 * It was a 16 MB bump arena, never reused within a call — a detailed picture grows lodepng's output buffer step by step, and
 * every step stayed in it: a game's painted 1024x768 screen was «PNG encoder ran out of memory» (2026-12-31 user).
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include "lodepng_shim.h"

typedef struct block { struct block *prev, *next; size_t size, pad; } block_t;      /* 32 bytes: what follows stays 16-aligned */

static block_t *g_all;
static size_t   g_used, g_peak;

static void link_in(block_t *b)
{
    b->prev = NULL; b->next = g_all;
    if (g_all) g_all->prev = b;
    g_all = b;
    g_used += b->size;
    if (g_used > g_peak) g_peak = g_used;
}
static void unlink_it(block_t *b)
{
    if (b->prev) b->prev->next = b->next; else g_all = b->next;
    if (b->next) b->next->prev = b->prev;
    g_used -= b->size;
}

void *lodepng_malloc(size_t size)
{
    if (size == 0 || size > SIZE_MAX - sizeof(block_t)) return NULL;
    block_t *b = malloc(sizeof *b + size);
    if (!b) return NULL;
    b->size = size;
    link_in(b);
    return b + 1;
}
void *lodepng_realloc(void *ptr, size_t new_size)
{
    if (!ptr) return lodepng_malloc(new_size);
    if (new_size == 0 || new_size > SIZE_MAX - sizeof(block_t)) return NULL;
    block_t *b = (block_t *)ptr - 1;
    unlink_it(b);
    block_t *n = realloc(b, sizeof *b + new_size);
    if (!n) { link_in(b); return NULL; }                    /* the old one is still there */
    n->size = new_size;
    link_in(n);
    return n + 1;
}
void lodepng_free(void *ptr)
{
    if (!ptr) return;
    block_t *b = (block_t *)ptr - 1;
    unlink_it(b);
    free(b);
}

void lodepng_arena_reset(void)
{
    while (g_all) { block_t *n = g_all->next; free(g_all); g_all = n; }
    g_used = g_peak = 0;
}
size_t lodepng_arena_peak(void) { return g_peak; }
