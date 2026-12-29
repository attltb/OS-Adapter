/*
 * freedos_disk.c — New Machine's FreeDOS C: at the disk's full size (freedos_disk.h).
 */

#define _GNU_SOURCE
#include "ui/freedos_disk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define SEC        512u
#define PART_LBA   63u          /* the first partition's start, as FDISK makes it (and as the bundle has it) */
#define FAT16_MAX  65524u       /* clusters; more is FAT32 by definition */
#define ROOT16     512u         /* FAT16 root directory entries */

static UINT16 r16(const UINT8 *p) { return (UINT16)(p[0] | p[1] << 8); }
static UINT32 r32(const UINT8 *p) { return r16(p) | (UINT32)r16(p + 2) << 16; }
static UINT64 r64(const UINT8 *p) { return r32(p) | (UINT64)r32(p + 4) << 32; }
static void   w16(UINT8 *p, UINT32 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); }
static void   w32(UINT8 *p, UINT32 v) { w16(p, v); w16(p + 2, v >> 16); }

/* ---- the bundle: an OSAD (tools/osad.py) read as the disk it holds ------------- */

typedef struct {
    FILE   *f;
    UINT64  total;
    UINT32  chunk, nruns;
    UINT8  *runs;               /* { u64 first chunk, u32 count } in order; what no run covers is zero */
    UINT64 *at;                 /* each run's place in the file */
} osad_t;

static void osad_close(osad_t *o) { if (o->f) fclose(o->f); free(o->runs); free(o->at); memset(o, 0, sizeof *o); }

static BOOLEAN osad_open(osad_t *o, const char *path)
{
    UINT8 b[90];
    memset(o, 0, sizeof *o);
    o->f = fopen(path, "rb");
    if (!o->f) return FALSE;
    if (fread(b, 1, sizeof b, o->f) != sizeof b || memcmp(b, "OSAD", 4) || r32(b + 4) != 1 || r32(b + 16) != 4096
        || r16(b + 88) != 0 /* a bundle has no parent */) { osad_close(o); return FALSE; }
    o->total = r64(b + 8); o->chunk = r32(b + 16); o->nruns = r32(b + 20);
    o->runs = malloc((size_t)o->nruns * 12 + 1);
    o->at = malloc(((size_t)o->nruns + 1) * sizeof *o->at);
    if (!o->runs || !o->at || fread(o->runs, 12, o->nruns, o->f) != o->nruns) { osad_close(o); return FALSE; }
    UINT64 pos = sizeof b + (UINT64)o->nruns * 12;
    for (UINT32 r = 0; r < o->nruns; r++) { o->at[r] = pos; pos += (UINT64)r32(o->runs + r * 12 + 8) * o->chunk; }
    return TRUE;
}

static BOOLEAN osad_read(osad_t *o, UINT64 off, void *out, size_t n)
{
    UINT8 *p = out;
    if (off + n > o->total) return FALSE;
    memset(p, 0, n);
    UINT32 lo = 0, hi = o->nruns;                        /* the first run that ends after off */
    while (lo < hi) {
        UINT32 m = (lo + hi) / 2;
        if ((r64(o->runs + m * 12) + r32(o->runs + m * 12 + 8)) * o->chunk > off) hi = m; else lo = m + 1;
    }
    for (UINT32 r = lo; r < o->nruns; r++) {
        UINT64 a = r64(o->runs + r * 12) * o->chunk, e = a + (UINT64)r32(o->runs + r * 12 + 8) * o->chunk;
        if (a >= off + n) break;
        UINT64 s = a > off ? a : off, t = e < off + n ? e : off + n;
        if (fseeko(o->f, (off_t)(o->at[r] + (s - a)), SEEK_SET) || fread(p + (s - off), 1, (size_t)(t - s), o->f) != t - s) return FALSE;
    }
    return TRUE;
}

UINT64 freedos_disk_min(const char *path)
{
    osad_t o;
    if (!osad_open(&o, path)) return 0;
    osad_close(&o);
    return 40ull << 20;         /* the smallest the wizard lists (devspec CLASSES); the files take about 15 MB there */
}

/* ---- the copy ------------------------------------------------------------------- */

typedef struct {
    /* from: the bundle's FAT16 */
    osad_t  o;
    UINT8   vbr[SEC];
    UINT64  s_data;             /* bytes on the bundle's disk */
    UINT32  s_csize, s_nfat;
    UINT8  *s_fat;
    /* to */
    int     fd;
    BOOLEAN f32;
    UINT32  spc, csize, clusters, fatsz, rsv;
    UINT64  fat, root, data;    /* bytes on the new disk */
    UINT32 *map;                /* the new FAT's used part: [cluster] = next */
    UINT32  next, cap;
    const char *blaster;
    const char *err;
} cp_t;

static BOOLEAN put(cp_t *c, UINT64 off, const void *b, size_t n)
{
    const UINT8 *p = b;
    while (n) {
        ssize_t k = pwrite(c->fd, p, n, (off_t)off);
        if (k <= 0) { c->err = "Writing the disk image failed."; return FALSE; }
        p += k; off += (UINT64)k; n -= (size_t)k;
    }
    return TRUE;
}

/* n clusters in a row, chained; 0 = the volume is full */
static UINT32 take(cp_t *c, UINT32 n)
{
    UINT32 first = c->next;
    if (!n || n > c->clusters + 2 - first) { c->err = "The disk is too small for FreeDOS."; return 0; }
    if (first + n > c->cap) {
        UINT32 want = (first + n) * 2;
        UINT32 *m = realloc(c->map, (size_t)want * sizeof *m);
        if (!m) { c->err = "Not enough memory."; return 0; }
        c->map = m; c->cap = want;
    }
    for (UINT32 i = 0; i < n; i++) c->map[first + i] = i + 1 < n ? first + i + 1 : 0x0FFFFFFF;
    c->next += n;
    return first;
}

static UINT64 new_at(const cp_t *c, UINT32 cl) { return c->data + (UINT64)(cl - 2) * c->csize; }

/* A source chain's bytes (whole clusters); *n = how many. */
static UINT8 *chain_read(cp_t *c, UINT32 cl, size_t *n)
{
    UINT32 nc = 0;
    for (UINT32 x = cl; x >= 2 && x < 0xFFF8; x = r16(c->s_fat + x * 2))
        if (x >= c->s_nfat || ++nc > c->s_nfat) { c->err = "The FreeDOS disk is damaged."; return NULL; }
    UINT8 *b = malloc((size_t)nc * c->s_csize + 256);    /* + room for edit_blaster */
    if (!b) { c->err = "Not enough memory."; return NULL; }
    for (UINT32 i = 0; i < nc; i++, cl = r16(c->s_fat + cl * 2))
        if (!osad_read(&c->o, c->s_data + (UINT64)(cl - 2) * c->s_csize, b + (size_t)i * c->s_csize, c->s_csize)) {
            free(b); c->err = "The FreeDOS disk is unreadable."; return NULL;
        }
    *n = (size_t)nc * c->s_csize;
    return b;
}

/* Replace the line that starts with `set BLASTER=` (any case); the text grows by less than 256. */
static UINT32 edit_blaster(UINT8 *txt, UINT32 len, const char *line)
{
    UINT32 nl = (UINT32)strlen(line);
    for (UINT32 i = 0; i < len; ) {
        UINT32 e = i;
        while (e < len && txt[e] != '\r' && txt[e] != '\n') e++;
        if (e - i >= 12 && !strncasecmp((char *)txt + i, "set BLASTER=", 12)) {
            if (nl > 200) return len;
            memmove(txt + i + nl, txt + e, len - e);
            memcpy(txt + i, line, nl);
            return len - (e - i) + nl;
        }
        while (e < len && (txt[e] == '\r' || txt[e] == '\n')) e++;
        i = e;
    }
    return len;
}

static void de_cluster(UINT8 *de, UINT32 cl) { w16(de + 26, cl); w16(de + 20, cl >> 16); }

/* The entries in src (n bytes) and all below them.  parent = the new cluster for `..` (0 = the root); self = this
 * directory's (0 = make none: the FAT16 root, whose place is fixed).  Deleted entries are left out. */
static BOOLEAN dir_copy(cp_t *c, UINT8 *src, size_t n, UINT32 self, UINT32 parent, BOOLEAN root, int depth);

static BOOLEAN entry_copy(cp_t *c, UINT8 *de, UINT32 self, UINT32 parent, BOOLEAN root, int depth)
{
    if (de[11] == 0x0F || (de[11] & 0x08)) return TRUE;                 /* long name · volume label */
    if (!memcmp(de, ".          ", 11))  { de_cluster(de, self); return TRUE; }
    if (!memcmp(de, "..         ", 11))  { de_cluster(de, parent); return TRUE; }
    UINT32 cl = r16(de + 26), size = r32(de + 28), at = 0;
    size_t got = 0;
    if (!cl) return TRUE;                                               /* an empty file */
    UINT8 *b = chain_read(c, cl, &got);
    if (!b) return FALSE;
    BOOLEAN ok;
    if (de[11] & 0x10) {
        size_t used = 0, live = 0;
        for (; used < got && b[used]; used += 32) live += b[used] != 0xE5;
        at = take(c, (UINT32)((live * 32 + 32 + c->csize - 1) / c->csize));
        ok = at && depth < 16 && dir_copy(c, b, used, at, root ? 0 : self, FALSE, depth + 1);
    } else {
        if (size > got) { free(b); c->err = "The FreeDOS disk is damaged."; return FALSE; }
        if (root && !memcmp(de, "FDAUTO  BAT", 11)) { size = edit_blaster(b, size, c->blaster); w32(de + 28, size); }
        at = size ? take(c, (size + c->csize - 1) / c->csize) : 0;
        ok = !size || (at && put(c, new_at(c, at), b, size));
    }
    de_cluster(de, at);
    free(b);
    return ok;
}

static BOOLEAN dir_copy(cp_t *c, UINT8 *src, size_t n, UINT32 self, UINT32 parent, BOOLEAN root, int depth)
{
    size_t w = 0;
    for (size_t i = 0; i < n && src[i]; i += 32) {
        if (src[i] == 0xE5) continue;
        if (w != i) memcpy(src + w, src + i, 32);
        if (!entry_copy(c, src + w, self, parent, root, depth)) return FALSE;
        w += 32;
    }
    return put(c, self ? new_at(c, self) : c->root, src, w);
}

/* The volume's shape for `total` sectors: FAT16 where it reaches, else FAT32.  Returns the sectors it uses. */
static UINT32 shape(cp_t *c, UINT64 bytes, UINT32 total)
{
    c->f32 = bytes > (2048ull << 20);
    if (!c->f32) {
        c->rsv = 1;
        for (c->spc = 4; ; c->spc *= 2) {
            UINT32 room = total - c->rsv - ROOT16 * 32 / SEC;
            if (c->spc == 64 && room / 64 > FAT16_MAX) room = FAT16_MAX * 64;       /* 2 GB: a few sectors short of the end */
            c->fatsz = ((room / c->spc + 2) * 2 + SEC - 1) / SEC;
            c->clusters = (room - 2 * c->fatsz) / c->spc;
            if (c->spc == 64 || c->clusters <= FAT16_MAX) { total = room + c->rsv + ROOT16 * 32 / SEC; break; }
        }
    } else {
        UINT64 gb = bytes >> 30;
        c->rsv = 32;
        c->spc = gb <= 8 ? 8 : gb <= 16 ? 16 : gb <= 32 ? 32 : 64;                 /* FORMAT's sizes */
        UINT32 room = total - c->rsv;
        c->fatsz = (UINT32)((((UINT64)room / c->spc + 2) * 4 + SEC - 1) / SEC);
        c->clusters = (room - 2 * c->fatsz) / c->spc;
    }
    c->csize = c->spc * SEC;
    c->fat  = (UINT64)(PART_LBA + c->rsv) * SEC;
    c->root = c->fat + 2ull * c->fatsz * SEC;
    c->data = c->root + (c->f32 ? 0 : ROOT16 * 32);
    return total;
}

/* A BIOS's translated heads for the size (63 sectors a track) — what DOS will be told the disk is. */
static UINT32 bios_heads(UINT64 sectors)
{
    for (UINT32 h = 16; h <= 128; h *= 2) if (sectors / (63 * h) <= 1024) return h;
    return 255;
}

static void chs(UINT8 *p, UINT32 lba, UINT32 heads)
{
    UINT32 cyl = lba / (63 * heads), h = lba / 63 % heads, s = lba % 63 + 1;
    if (cyl > 1023) { cyl = 1023; h = heads - 1; s = 63; }
    p[0] = (UINT8)h; p[1] = (UINT8)(s | (cyl >> 8) << 6); p[2] = (UINT8)cyl;
}

static BOOLEAN fat_write(cp_t *c)
{
    UINT32 w = c->f32 ? 4 : 2;
    size_t n = ((size_t)c->next * w + SEC - 1) / SEC * SEC;
    UINT8 *b = calloc(1, n);
    if (!b) { c->err = "Not enough memory."; return FALSE; }
    c->map[0] = 0x0FFFFFF8; c->map[1] = 0x0FFFFFFF;
    for (UINT32 i = 0; i < c->next; i++) { if (c->f32) w32(b + i * 4, c->map[i]); else w16(b + i * 2, c->map[i]); }
    BOOLEAN ok = put(c, c->fat, b, n) && put(c, c->fat + (UINT64)c->fatsz * SEC, b, n);
    free(b);
    return ok;
}

static BOOLEAN boot_write(cp_t *c, UINT8 *mbr, const char *boot32, UINT32 total, UINT32 heads)
{
    const UINT64 part = (UINT64)PART_LBA * SEC;
    UINT8 v[SEC];
    if (!c->f32) {
        memcpy(v, c->vbr, SEC);                          /* FreeDOS's own, with this volume's numbers */
        w16(v + 22, c->fatsz);
    } else {
        FILE *f = fopen(boot32, "rb");
        size_t n = f ? fread(v, 1, SEC, f) : 0;
        if (f) fclose(f);
        if (n != SEC || r16(v + 510) != 0xAA55 || memcmp(v + 0x52, "FAT32   ", 8)) { c->err = "The FreeDOS boot sector is not available."; return FALSE; }
        w16(v + 11, SEC); v[16] = 2; w16(v + 17, 0); v[21] = 0xF8; w16(v + 22, 0);
        w32(v + 36, c->fatsz); w32(v + 40, 0); w32(v + 44, 2); w16(v + 48, 1); w16(v + 50, 6);
        memset(v + 52, 0, 12);
        memcpy(v + 64, c->vbr + 36, 26 - 8);             /* drive · 29h · serial · label: the bundle's */
    }
    v[13] = (UINT8)c->spc; w16(v + 14, c->rsv); w16(v + 19, 0);
    w16(v + 24, 63); w16(v + 26, heads); w32(v + 28, PART_LBA); w32(v + 32, total);
    if (!put(c, part, v, SEC)) return FALSE;
    if (c->f32) {
        UINT8 i[SEC] = { 0 };
        w32(i, 0x41615252); w32(i + 484, 0x61417272);
        w32(i + 488, c->clusters - (c->next - 2)); w32(i + 492, c->next - 1);
        w32(i + 508, 0xAA550000);
        if (!put(c, part + SEC, i, SEC) || !put(c, part + 6 * SEC, v, SEC) || !put(c, part + 7 * SEC, i, SEC)) return FALSE;
    }
    UINT8 *pe = mbr + 0x1BE;
    pe[0] = 0x80; pe[4] = c->f32 ? 0x0C : 0x0E;
    chs(pe + 1, PART_LBA, heads); chs(pe + 5, PART_LBA + total - 1, heads);
    w32(pe + 8, PART_LBA); w32(pe + 12, total);
    return put(c, 0, mbr, SEC);                          /* last: what makes the disk bootable */
}

static BOOLEAN make(cp_t *c, UINT64 bytes, const char *osad, const char *boot32)
{
    UINT8 mbr[SEC];
    c->err = "The FreeDOS disk is unreadable.";
    if (!osad_open(&c->o, osad) || !osad_read(&c->o, 0, mbr, SEC)) return FALSE;
    UINT64 part = (UINT64)r32(mbr + 0x1BE + 8) * SEC;
    if (!osad_read(&c->o, part, c->vbr, SEC)) return FALSE;
    UINT32 rsv = r16(c->vbr + 14), fatsz = r16(c->vbr + 22), ents = r16(c->vbr + 17);
    if (r16(c->vbr + 11) != SEC || !c->vbr[13] || !fatsz || ents != ROOT16) return FALSE;                  /* FAT16 */
    UINT64 fat = part + (UINT64)rsv * SEC, root = fat + (UINT64)c->vbr[16] * fatsz * SEC;
    c->s_data = root + ents * 32; c->s_csize = c->vbr[13] * SEC; c->s_nfat = fatsz * SEC / 2;
    UINT8 dir[ROOT16 * 32 + 32] = { 0 };
    c->s_fat = malloc((size_t)fatsz * SEC);
    if (!c->s_fat || !osad_read(&c->o, fat, c->s_fat, (size_t)fatsz * SEC) || !osad_read(&c->o, root, dir, ROOT16 * 32)) return FALSE;

    UINT64 sectors = bytes / SEC;
    if (sectors > 0xFFFFFFFFull) sectors = 0xFFFFFFFFull;                /* an MBR disk */
    UINT32 total = shape(c, bytes, (UINT32)(sectors - PART_LBA)), self = 0;
    c->err = NULL;
    c->next = 2; c->cap = 16384;
    c->map = malloc((size_t)c->cap * sizeof *c->map);
    if (!c->map) { c->err = "Not enough memory."; return FALSE; }
    if (c->f32 && !(self = take(c, (ROOT16 * 32 + c->csize - 1) / c->csize))) return FALSE;       /* cluster 2 */
    return dir_copy(c, dir, ROOT16 * 32, self, 0, TRUE, 0) && fat_write(c) && boot_write(c, mbr, boot32, total, bios_heads(sectors));
}

BOOLEAN freedos_disk_make(int fd, UINT64 bytes, const char *osad, const char *boot32, const char *blaster, const char **err)
{
    cp_t c = { .fd = fd, .blaster = blaster };
    BOOLEAN ok = make(&c, bytes, osad, boot32);
    if (!ok) *err = c.err ? c.err : "The FreeDOS disk is damaged.";
    osad_close(&c.o); free(c.s_fat); free(c.map);
    return ok;
}
