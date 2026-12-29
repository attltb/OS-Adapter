/*
 * mesapt_shadow.c — OSA §bo-shadow: a copy of a buffer object's contents in our own memory.  GPL-2.0-or-later (as qemu-3dfx).
 *
 * A guest's glMapBufferRange gets a copy of the buffer (One-copy — SPEC-GLIDE-PT §5), and what the guest does not write must
 * come back unchanged when it flushes (wined3d flushes the whole locked range), so the copy has to hold the real contents.
 * Reading them back from the GL on every map cost what the program had asked not to pay: it waits until the GPU is done
 * with the buffer even for an unsynchronized map, and graphics memory reads at ~100 MB/s (3DMark03: 1 KB × 52/s = 50 ms/s
 * waiting · 923 KB × 51/s = 490 ms/s copying → 23 frames/s with the GPU 15 % busy).  So we keep the contents: read back once
 * at the first map, then follow every write.
 *
 * Only for buffers the CPU alone writes: one that was ever bound where the GPU may write it (pixel pack · transform feedback ·
 * shader storage · …) is «taint» and goes the old way; a call that writes buffers by other paths (glCopyBufferSubData ·
 * the Named / Clear families · image stores) or a second context turns the whole thing off until the next first context.
 * MESAPT_BOSHADOW=0 — off · =2 — on, and compare with the GL's contents at every map.  GL thread only.
 */
#include "qmesa_osdep.h"
#include "mesagl_impl.h"
#include "mesapt_shadow.h"
#include "guest/glidept/mesapt_exec.h"
void serial_printf(const char *fmt, ...);      /* tools/serial.h wants efi.h, which this directory is built without */
#include <time.h>
#include <stdlib.h>
#include <string.h>

#define DPRINTF(fmt, ...) serial_printf("[mesapt] " fmt "\n", ## __VA_ARGS__)
#define UNKNOWN 0xFFFFFFFFu                        /* a binding changed in a way we do not follow */
#define SIZE_MAX_BO (64u << 20)
typedef struct bsh {
    uint32_t name, size, map_off;
    uint8_t *mem;
    uint8_t valid, taint, mapped, undef;           /* undef: glBufferData(NULL) and nothing written since */
    struct bsh *next;
} bsh_t;
static bsh_t *tab[256];
static uint32_t bind_arr, bind_elem;
static int off, mode = -1;
static uint64_t n_cmp, n_bad;
bufo_stat_t g_bufo_stat[3];

static uint64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
int bsh_class(uint32_t acc)
{
    return (acc & (GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_INVALIDATE_RANGE_BIT)) ? 0 : (acc & GL_MAP_UNSYNCHRONIZED_BIT) ? 1 : 2;
}

static void forget_all(void)
{
    for (int i = 0; i < 256; i++)
        for (bsh_t *e = tab[i], *n; e; e = n) { n = e->next; free(e->mem); free(e); }
    memset(tab, 0, sizeof tab);
}
void bsh_reset(void)                               /* a new first context: no buffers yet */
{
    if (mode < 0) { const char *v = getenv("MESAPT_BOSHADOW"); mode = v ? atoi(v) : 1; }
    forget_all(); bind_arr = bind_elem = 0; off = mode == 0; n_cmp = n_bad = 0;
}
void bsh_off(const char *why)
{
    if (off) return;
    off = 1; forget_all();
    DPRINTF("buffer shadow off: %s", why);
}
static bsh_t *find(uint32_t name, int create)
{
    bsh_t **h = &tab[name & 255], *e = *h;
    while (e && e->name != name) e = e->next;
    if (!e && create && (e = calloc(1, sizeof *e))) { e->name = name; e->next = *h; *h = e; }
    return e;
}
static void drop(bsh_t *e) { free(e->mem); e->mem = NULL; e->valid = e->undef = 0; }
static uint32_t bound(uint32_t target)
{
    return target == GL_ARRAY_BUFFER ? bind_arr : target == GL_ELEMENT_ARRAY_BUFFER ? bind_elem : UNKNOWN;
}
static bsh_t *at(uint32_t target, int create)
{
    const uint32_t n = bound(target);
    if (off || !n || n == UNKNOWN) return NULL;
    bsh_t *e = find(n, create);
    return e && !e->taint ? e : NULL;
}
static void taint(uint32_t name)
{
    bsh_t *e = name ? find(name, 1) : NULL;
    if (e && !e->taint) { drop(e); e->taint = 1; }
}
/* a write through a target whose buffer we cannot name: no contents can be trusted */
static void blind(uint32_t target)
{
    if ((target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER) && bound(target) == UNKNOWN)
        for (int i = 0; i < 256; i++) for (bsh_t *e = tab[i]; e; e = e->next) drop(e);
}

/* every GL call, before it runs.  names = glDeleteBuffers' list */
void bsh_call(int FEnum, const uint32_t *arg, const uintptr_t *parg, const uint32_t *names)
{
    bsh_t *e;
    if (off) return;
    switch (FEnum) {
        case FEnum_glBindBuffer:
        case FEnum_glBindBufferARB:
            if (arg[0] == GL_ARRAY_BUFFER) bind_arr = arg[1];
            else if (arg[0] == GL_ELEMENT_ARRAY_BUFFER) bind_elem = arg[1];
            else taint(arg[1]);
            break;
        case FEnum_glBindBufferBase:   case FEnum_glBindBufferBaseEXT:   case FEnum_glBindBufferBaseNV:
        case FEnum_glBindBufferRange:  case FEnum_glBindBufferRangeEXT:  case FEnum_glBindBufferRangeNV:
        case FEnum_glBindBufferOffsetEXT: case FEnum_glBindBufferOffsetNV:
            if (arg[0] != GL_UNIFORM_BUFFER) taint(arg[2]);
            break;
        case FEnum_glBindVertexArray:  case FEnum_glBindVertexArrayAPPLE: case FEnum_glVertexArrayElementBuffer:
            bind_elem = UNKNOWN;
            break;
        case FEnum_glPopClientAttrib:  case FEnum_glPushClientAttribDefaultEXT:
            bind_arr = bind_elem = UNKNOWN;
            break;
        case FEnum_glDeleteBuffers:
        case FEnum_glDeleteBuffersARB:
            for (uint32_t i = 0; i < arg[0]; i++) {
                const uint32_t n = names[i];
                if (!n) continue;
                if (n == bind_arr) bind_arr = 0;
                if (n == bind_elem) bind_elem = 0;
                for (bsh_t **h = &tab[n & 255]; *h; h = &(*h)->next)
                    if ((*h)->name == n) { e = *h; *h = e->next; free(e->mem); free(e); break; }
            }
            break;
        case FEnum_glBufferData:
        case FEnum_glBufferDataARB:
            blind(arg[0]);
            if (!(e = at(arg[0], 1))) break;
            if (arg[1] > SIZE_MAX_BO || !e->mapped) { drop(e); e->size = arg[1] > SIZE_MAX_BO ? 0 : arg[1]; e->undef = !parg[2]; break; }
            if (!e->mem || e->size != arg[1]) { drop(e); e->size = arg[1]; e->mem = calloc(1, arg[1] ? arg[1] : 1); }
            e->valid = e->mem != NULL; e->undef = 0;
            if (e->valid && parg[2]) memcpy(e->mem, (const void *)parg[2], arg[1]);
            break;
        case FEnum_glBufferSubData:
        case FEnum_glBufferSubDataARB:
            blind(arg[0]);
            if (!(e = at(arg[0], 0))) break;
            e->undef = 0;
            if (e->valid && (uint64_t)arg[1] + arg[2] <= e->size && parg[3]) memcpy(e->mem + arg[1], (const void *)parg[3], arg[2]);
            break;
        case FEnum_glBufferStorage:                /* may be mapped for good */
            if (bound(arg[0]) != UNKNOWN) taint(bound(arg[0]));
            else bsh_off("glBufferStorage on an untracked binding");
            break;
        case FEnum_glCopyBufferSubData:  case FEnum_glCopyNamedBufferSubData: case FEnum_glNamedCopyBufferSubDataEXT:
        case FEnum_glClearBufferData:    case FEnum_glClearBufferSubData:
        case FEnum_glClearNamedBufferData: case FEnum_glClearNamedBufferDataEXT:
        case FEnum_glClearNamedBufferSubData: case FEnum_glClearNamedBufferSubDataEXT:
        case FEnum_glNamedBufferData:    case FEnum_glNamedBufferDataEXT:
        case FEnum_glNamedBufferSubData: case FEnum_glNamedBufferSubDataEXT:
        case FEnum_glNamedBufferStorage: case FEnum_glNamedBufferStorageEXT:
        case FEnum_glMapNamedBuffer:     case FEnum_glMapNamedBufferEXT:
        case FEnum_glMapNamedBufferRange: case FEnum_glMapNamedBufferRangeEXT:
        case FEnum_glBindBuffersBase:    case FEnum_glBindBuffersRange:
        case FEnum_glBindImageTexture:   case FEnum_glBindImageTextureEXT: case FEnum_glBindImageTextures:
        case FEnum_glMakeBufferResidentNV: case FEnum_glMakeNamedBufferResidentNV:
            bsh_off(getGLFuncStr(FEnum) ? getGLFuncStr(FEnum) : "a call that writes buffers elsewhere");
            break;
        default:
            break;
    }
}

static int read_back(uint32_t target, uint32_t from, uint32_t len, uint8_t *to, int cls)
{
    MESA_PFN(PFNGLMAPBUFFERRANGEPROC, glMapBufferRange);
    MESA_PFN(PFNGLUNMAPBUFFERPROC, glUnmapBuffer);
    const uint64_t t0 = ns();
    const void *src = PFN_CALL(glMapBufferRange(target, from, len, GL_MAP_READ_BIT));
    if (!src) return 0;
    const uint64_t t1 = ns();
    memcpy(to, src, len);
    bufo_stat_t *st = &g_bufo_stat[cls];
    st->n++; st->bytes += len; st->wait_ns += t1 - t0; st->copy_ns += ns() - t1;
    PFN_CALL(glUnmapBuffer(target));
    return 1;
}

/* before a map: put the buffer's contents [from, from+len) at dst.  0 = not ours, the caller reads them back */
int bsh_fill(uint32_t target, uint8_t *dst, uint32_t from, uint32_t len, uint32_t acc)
{
    const int cls = bsh_class(acc);
    bsh_t *e = at(target, 0);
    if (!e || !e->size || (uint64_t)from + len > e->size) return 0;
    e->mapped = 1; e->map_off = from;
    if (!e->mem && !(e->mem = calloc(1, e->size))) return 0;
    if (!e->valid) {
        const int whole = (acc & GL_MAP_INVALIDATE_BUFFER_BIT) || ((acc & GL_MAP_INVALIDATE_RANGE_BIT) && !from && len == e->size);
        if (!whole && !e->undef && !read_back(target, 0, e->size, e->mem, cls)) return 0;
        e->valid = 1; e->undef = 0;
    } else if (mode == 2) {
        uint8_t *t = malloc(len);
        if (t && read_back(target, from, len, t, cls)) {
            n_cmp++;
            if (memcmp(t, e->mem + from, len)) {
                uint32_t i = 0, k = 0;
                while (t[i] == e->mem[from + i]) i++;
                for (uint32_t j = i; j < len; j++) k += t[j] != e->mem[from + j];
                if (n_bad++ < 40) DPRINTF("buffer shadow differs: buffer %lu target %lx size %lu map %lu+%lu acc %lx — %lu bytes, first at %lu",
                                           (uint64_t)e->name, (uint64_t)target, (uint64_t)e->size, (uint64_t)from, (uint64_t)len, (uint64_t)acc, (uint64_t)k, (uint64_t)from + i);
            }
            if (!(n_cmp % 2000)) DPRINTF("buffer shadow: %lu maps compared, %lu differ", n_cmp, n_bad);
        }
        free(t);
    }
    memcpy(dst, e->mem + from, len);
    return 1;
}
/* what the guest wrote goes to the GL: follow it (at = offset in the mapping) */
void bsh_flush(uint32_t target, const uint8_t *src, uint32_t pos, uint32_t len)
{
    blind(target);
    bsh_t *e = at(target, 0);
    if (!e || !e->valid) return;
    if ((uint64_t)e->map_off + pos + len <= e->size) memcpy(e->mem + e->map_off + pos, src, len);
    else drop(e);
}
void bsh_lost(uint32_t target)                     /* glUnmapBuffer said the contents are gone */
{
    bsh_t *e = at(target, 0);
    if (e) drop(e);
}
void bsh_slotted(uint32_t target)                  /* §bufslot keeps this buffer from here on: a later map of ours reads it back once */
{
    bsh_t *e = at(target, 0);
    if (e) { drop(e); e->mapped = 0; }
}
