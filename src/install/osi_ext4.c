/* osi_ext4.c — a READ-ONLY ext2/3/4 reader (§ext4-find · 2026-11-27 user): Windows' OS Adapter Setup looks into a Linux's
 * volume for an install folder made there (③ «the bundle only» — it cannot be used from Windows, but the user is told
 * where it is).  Nothing here ever writes: only a running Linux may write its volumes (DESIGN-INSTALL-LAYOUT.md
 * §grub-mark).  The volume comes as a read callback, so the same code reads a raw partition (Windows) or an image file.
 *
 * Enough of the format for small files and directories: the superblock · group descriptors (32/64-bit · meta_bg) ·
 * inodes · extent trees and the ext2/3 block map · linear directory blocks (an htree directory reads the same way: its
 * index blocks look like one empty entry).  Inline data: the part in the inode only.  Not: encrypted files · casefold
 * lookups (names compare exactly) · an external journal.  A journal that still needs recovery is reported (`dirty`):
 * what is read may be older than what that Linux last saw. */
#include "install/osi.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct osi_ext4 {
    osi_ext4_read_fn rd;
    void *ctx;
    uint32_t bs, ipg, bpg, first_data, inode_size, desc_size, first_meta_bg, ngroups;
    uint32_t incompat, ro_compat;
    uint64_t blocks;
    int dirty;
    char label[17];
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

#define INCOMPAT_RECOVER   0x0004u
#define INCOMPAT_JDEV      0x0008u
#define INCOMPAT_META_BG   0x0010u
#define INCOMPAT_EXTENTS   0x0040u
#define INCOMPAT_64BIT     0x0080u
#define INCOMPAT_DIRDATA   0x1000u
#define RO_SPARSE_SUPER    0x0001u
#define FL_EXTENTS         0x00080000u
#define FL_INLINE          0x10000000u
#define FL_ENCRYPT         0x00000800u

osi_ext4_t *osi_ext4_open(osi_ext4_read_fn rd, void *ctx, char *why, size_t wcap)
{
    uint8_t sb[1024];
    if (rd(ctx, 1024, sb, sizeof sb) != 0) { snprintf(why, wcap, "cannot read the superblock"); return NULL; }
    if (le16(sb + 0x38) != 0xEF53) { snprintf(why, wcap, "not ext2/3/4"); return NULL; }
    osi_ext4_t *e = calloc(1, sizeof *e);
    if (!e) { snprintf(why, wcap, "out of memory"); return NULL; }
    e->rd = rd; e->ctx = ctx;
    uint32_t lb = le32(sb + 0x18);
    if (lb > 6) { free(e); snprintf(why, wcap, "odd block size"); return NULL; }
    e->bs = 1024u << lb;
    e->first_data = le32(sb + 0x14);
    e->bpg = le32(sb + 0x20);
    e->ipg = le32(sb + 0x28);
    e->inode_size = le32(sb + 0x4C) >= 1 ? le16(sb + 0x58) : 128;
    e->incompat = le32(sb + 0x60);
    e->ro_compat = le32(sb + 0x64);
    e->desc_size = (e->incompat & INCOMPAT_64BIT) && le16(sb + 0xFE) >= 32 ? le16(sb + 0xFE) : 32;
    e->first_meta_bg = le32(sb + 0x104);
    e->blocks = le32(sb + 0x04) | ((e->incompat & INCOMPAT_64BIT) ? (uint64_t)le32(sb + 0x150) << 32 : 0);
    memcpy(e->label, sb + 0x78, 16);
    e->label[16] = 0;
    e->dirty = (e->incompat & INCOMPAT_RECOVER) != 0;
    if (!e->bpg || !e->ipg || e->inode_size < 128 || e->blocks <= e->first_data) { free(e); snprintf(why, wcap, "damaged superblock"); return NULL; }
    if (e->incompat & (INCOMPAT_JDEV | INCOMPAT_DIRDATA)) { free(e); snprintf(why, wcap, "an ext4 feature this reader does not know"); return NULL; }
    e->ngroups = (uint32_t)((e->blocks - e->first_data + e->bpg - 1) / e->bpg);
    return e;
}

void osi_ext4_close(osi_ext4_t *e) { free(e); }
int osi_ext4_dirty(const osi_ext4_t *e) { return e->dirty; }
const char *osi_ext4_label(const osi_ext4_t *e) { return e->label; }

static int has_super(const osi_ext4_t *e, uint32_t g)
{
    if (!(e->ro_compat & RO_SPARSE_SUPER) || g <= 1) return 1;
    for (uint32_t b = 3; b <= 7; b += 2) {           /* powers of 3 · 5 · 7 */
        uint64_t p = b;
        while (p < g) p *= b;
        if (p == g) return 1;
    }
    return 0;
}

static int read_block(const osi_ext4_t *e, uint64_t blk, uint8_t *buf)
{
    if (blk >= e->blocks) return -1;
    return e->rd(e->ctx, blk * e->bs, buf, e->bs);
}

/* the inode table of group g */
static int inode_table(const osi_ext4_t *e, uint32_t g, uint64_t *out)
{
    uint32_t dpb = e->bs / e->desc_size, db = g / dpb;
    uint64_t blk;
    if (!(e->incompat & INCOMPAT_META_BG) || db < e->first_meta_bg) blk = (uint64_t)e->first_data + 1 + db;
    else {                                            /* meta_bg: the descriptors of a meta group sit in its first group */
        uint32_t g0 = db * dpb;
        blk = (uint64_t)e->first_data + (uint64_t)g0 * e->bpg + (has_super(e, g0) ? 1 : 0);
    }
    uint8_t *b = malloc(e->bs);
    if (!b) return -1;
    int rc = read_block(e, blk, b);
    if (rc == 0) {
        const uint8_t *d = b + (size_t)(g % dpb) * e->desc_size;
        *out = le32(d + 0x08) | (e->desc_size >= 64 ? (uint64_t)le32(d + 0x28) << 32 : 0);
    }
    free(b);
    return rc;
}

typedef struct { uint8_t raw[256]; uint32_t mode, flags; uint64_t size; } inode_t;

static int read_inode(const osi_ext4_t *e, uint32_t ino, inode_t *in)
{
    if (!ino || ino > (uint64_t)e->ipg * e->ngroups) return -1;
    uint32_t g = (ino - 1) / e->ipg, i = (ino - 1) % e->ipg;
    uint64_t tbl;
    if (inode_table(e, g, &tbl) != 0) return -1;
    size_t n = e->inode_size < sizeof in->raw ? e->inode_size : sizeof in->raw;
    if (e->rd(e->ctx, tbl * e->bs + (uint64_t)i * e->inode_size, in->raw, n) != 0) return -1;
    in->mode = le16(in->raw + 0x00);
    in->flags = le32(in->raw + 0x20);
    in->size = le32(in->raw + 0x04) | (uint64_t)le32(in->raw + 0x6C) << 32;
    return 0;
}

/* logical block → physical (0 = a hole or unwritten) · -1 = damaged */
static int64_t ext_map(const osi_ext4_t *e, const uint8_t *node, size_t nodelen, uint32_t lb, int depth_left)
{
    if (nodelen < 12 || le16(node) != 0xF30A || depth_left < 0) return -1;
    uint16_t n = le16(node + 2), depth = le16(node + 6);
    if (12 + (size_t)n * 12 > nodelen) return -1;
    if (depth == 0) {
        for (uint16_t k = 0; k < n; k++) {
            const uint8_t *x = node + 12 + k * 12;
            uint32_t b0 = le32(x);
            uint16_t len = le16(x + 4);
            int unwritten = len > 32768;
            if (unwritten) len -= 32768;
            if (lb >= b0 && lb < b0 + len) {
                if (unwritten) return 0;
                uint64_t st = (uint64_t)le16(x + 6) << 32 | le32(x + 8);
                return (int64_t)(st + (lb - b0));
            }
        }
        return 0;
    }
    int pick = -1;
    for (uint16_t k = 0; k < n; k++) if (le32(node + 12 + k * 12) <= lb) pick = k;
    if (pick < 0) return 0;
    const uint8_t *x = node + 12 + pick * 12;
    uint64_t child = (uint64_t)le16(x + 8) << 32 | le32(x + 4);
    uint8_t *b = malloc(e->bs);
    if (!b) return -1;
    int64_t r = read_block(e, child, b) == 0 ? ext_map(e, b, e->bs, lb, depth_left - 1) : -1;
    free(b);
    return r;
}

static int64_t map_block(const osi_ext4_t *e, const inode_t *in, uint32_t lb)
{
    const uint8_t *ib = in->raw + 0x28;
    if (in->flags & FL_EXTENTS) return ext_map(e, ib, 60, lb, 5);
    uint32_t per = e->bs / 4;                         /* ext2/3: 12 direct · single · double · triple indirect */
    if (lb < 12) return le32(ib + lb * 4);
    lb -= 12;
    uint64_t span = 1;
    for (int lvl = 0; lvl < 3; lvl++) {
        span *= per;
        if (lb < span) {
            uint32_t blk = le32(ib + (12 + lvl) * 4);
            uint8_t *b = malloc(e->bs);
            if (!b) return -1;
            for (int d = lvl; d >= 0 && blk; d--) {
                uint64_t sub = 1;
                for (int k = 0; k < d; k++) sub *= per;
                if (read_block(e, blk, b) != 0) { free(b); return -1; }
                blk = le32(b + (lb / sub) * 4);
                lb %= (uint32_t)sub;
            }
            free(b);
            return blk;
        }
        lb -= (uint32_t)span;
    }
    return -1;
}

/* the whole content of a small file / directory (cap bytes at most) */
static int read_all(const osi_ext4_t *e, const inode_t *in, uint8_t *buf, size_t cap, size_t *n)
{
    if (in->flags & FL_ENCRYPT) return -1;
    if (in->size > cap) return -1;
    size_t sz = (size_t)in->size;
    if (in->flags & FL_INLINE) {                      /* the first 60 bytes live in the inode itself */
        if (sz > 60) return -1;
        memcpy(buf, in->raw + 0x28, sz);
        *n = sz;
        return 0;
    }
    uint8_t *b = malloc(e->bs);
    if (!b) return -1;
    for (size_t off = 0; off < sz; off += e->bs) {
        int64_t p = map_block(e, in, (uint32_t)(off / e->bs));
        size_t k = sz - off < e->bs ? sz - off : e->bs;
        if (p < 0) { free(b); return -1; }
        if (p == 0) memset(buf + off, 0, k);
        else { if (read_block(e, (uint64_t)p, b) != 0) { free(b); return -1; } memcpy(buf + off, b, k); }
    }
    free(b);
    *n = sz;
    return 0;
}

#define S_DIR 0x4000u
#define S_REG 0x8000u
#define S_FMT 0xF000u
#define DIR_CAP (4u << 20)                            /* a directory bigger than this is not one we look into */

/* name in directory inode `dir` → its inode (0 = none) */
static uint32_t dir_find(const osi_ext4_t *e, uint32_t dir, const char *name, size_t nl)
{
    inode_t in;
    if (read_inode(e, dir, &in) != 0 || (in.mode & S_FMT) != S_DIR || in.size > DIR_CAP) return 0;
    uint8_t *d = malloc((size_t)in.size + 1);
    size_t n = 0;
    uint32_t found = 0;
    if (d && read_all(e, &in, d, (size_t)in.size, &n) == 0)
        for (size_t o = 0; o + 8 <= n; ) {
            uint32_t ino = le32(d + o);
            uint16_t rl = le16(d + o + 4);
            uint8_t l = d[o + 6];
            if (rl < 8 || o + rl > n) break;
            if (ino && l == nl && o + 8 + l <= n && !memcmp(d + o + 8, name, nl)) { found = ino; break; }
            o += rl;
        }
    free(d);
    return found;
}

#define S_LNK 0xA000u

/* a path from the root, symbolic links followed (Ubuntu's /etc/os-release → ../usr/lib/os-release) — inside this
 * volume only: a link into another mount finds nothing, as it should */
static uint32_t lookup(const osi_ext4_t *e, const char *path)
{
    char cur[OSI_PATH_CAP * 2], done[OSI_PATH_CAP * 2] = "";
    snprintf(cur, sizeof cur, "%s", path);
    uint32_t ino = 2;                                 /* the root directory */
    int hops = 0;
    for (const char *p = cur; *p; ) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = strchr(p, '/');
        size_t l = s ? (size_t)(s - p) : strlen(p);
        uint32_t ci = dir_find(e, ino, p, l);
        if (!ci) return 0;
        inode_t in;
        if (read_inode(e, ci, &in) != 0) return 0;
        if ((in.mode & S_FMT) == S_LNK) {
            if (++hops > 8 || in.size == 0 || in.size >= OSI_PATH_CAP) return 0;
            char tgt[OSI_PATH_CAP];
            size_t tn = 0;
            if (in.size < 60 && !(in.flags & FL_EXTENTS)) { memcpy(tgt, in.raw + 0x28, (size_t)in.size); tn = (size_t)in.size; }
            else if (read_all(e, &in, (uint8_t *)tgt, sizeof tgt - 1, &tn) != 0) return 0;
            tgt[tn] = 0;
            char next[OSI_PATH_CAP * 2];
            /* the rest of the path after this component, appended to the link's target (relative = from `done`) */
            snprintf(next, sizeof next, "%s%s%s%s", tgt[0] == '/' ? "" : done, tgt[0] == '/' ? "" : "/", tgt, p + l);
            snprintf(cur, sizeof cur, "%s", next);
            /* «..» and «.»: resolved textually — every directory on the way is a real one */
            char norm[OSI_PATH_CAP * 2] = "";
            for (const char *q = cur; *q; ) {
                while (*q == '/') q++;
                if (!*q) break;
                const char *qs = strchr(q, '/');
                size_t ql = qs ? (size_t)(qs - q) : strlen(q);
                if (ql == 2 && q[0] == '.' && q[1] == '.') { char *ls = strrchr(norm, '/'); if (ls) *ls = 0; }
                else if (!(ql == 1 && q[0] == '.')) {
                    size_t nl2 = strlen(norm);
                    if (nl2 + 1 + ql >= sizeof norm) return 0;
                    norm[nl2] = '/';
                    memcpy(norm + nl2 + 1, q, ql);
                    norm[nl2 + 1 + ql] = 0;
                }
                q += ql;
            }
            snprintf(cur, sizeof cur, "%s", norm);
            ino = 2; done[0] = 0; p = cur;
            continue;
        }
        size_t dl = strlen(done);
        if (dl + 1 + l < sizeof done) { done[dl] = '/'; memcpy(done + dl + 1, p, l); done[dl + 1 + l] = 0; }
        ino = ci;
        p += l;
    }
    return ino;
}

int osi_ext4_read_file(osi_ext4_t *e, const char *path, char *buf, size_t cap, size_t *n)
{
    inode_t in;
    uint32_t ino = lookup(e, path);
    if (!ino || read_inode(e, ino, &in) != 0 || (in.mode & S_FMT) != S_REG || cap == 0) return -1;
    size_t got = 0;
    if (read_all(e, &in, (uint8_t *)buf, cap - 1, &got) != 0) return -1;
    buf[got] = 0;
    if (n) *n = got;
    return 0;
}

int osi_ext4_list_dirs(osi_ext4_t *e, const char *path, char (*names)[256], int cap)
{
    inode_t in;
    uint32_t ino = lookup(e, path);
    if (!ino || read_inode(e, ino, &in) != 0 || (in.mode & S_FMT) != S_DIR || in.size > DIR_CAP) return -1;
    uint8_t *d = malloc((size_t)in.size + 1);
    size_t n = 0;
    int k = 0;
    if (!d || read_all(e, &in, d, (size_t)in.size, &n) != 0) { free(d); return -1; }
    for (size_t o = 0; o + 8 <= n && k < cap; ) {
        uint32_t ci = le32(d + o);
        uint16_t rl = le16(d + o + 4);
        uint8_t l = d[o + 6], ft = d[o + 7];
        if (rl < 8 || o + rl > n) break;
        if (ci && l && o + 8 + l <= n && ft == 2 &&     /* 2 = a directory (the filetype feature — every ext4) */
            !(l == 1 && d[o + 8] == '.') && !(l == 2 && d[o + 8] == '.' && d[o + 9] == '.')) {
            memcpy(names[k], d + o + 8, l);
            names[k][l] = 0;
            k++;
        }
        o += rl;
    }
    free(d);
    return k;
}

/* ---- install folders in a Linux volume ------------------------------------------------ */

static void conf_val(const char *t, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        while (*l == ' ' || *l == '\t') l++;
        if (strncmp(l, key, kl) || l[kl] != '=') continue;
        const char *v = l + kl + 1;
        char q = (*v == '\'' || *v == '"') ? *v++ : 0;
        size_t n = q ? strcspn(v, q == '\'' ? "'\n" : "\"\n") : strcspn(v, " \t\r\n#");
        snprintf(out, cap, "%.*s", (int)n, v);
        return;
    }
}

int osi_ext4_find_installs(osi_ext4_t *e, osi_ext4_install_t *out, int cap, char *os, size_t ocap)
{
    static char t[16384];
    size_t n = 0;
    int k = 0;
    if (os && ocap) {
        os[0] = 0;
        if (osi_ext4_read_file(e, "/etc/os-release", t, sizeof t, &n) == 0) conf_val(t, "PRETTY_NAME", os, ocap);
    }
    /* where to look: the folder its installer recorded · the default · each top-level folder (a data volume) */
    static char cand[260][OSI_PATH_CAP];
    int nc = 0;
    if (osi_ext4_read_file(e, "/etc/default/os-adapter", t, sizeof t, &n) == 0) {
        conf_val(t, "OSA_INSTALL_DIR", cand[nc], sizeof cand[nc]);
        if (cand[nc][0] == '/') nc++;
    }
    snprintf(cand[nc++], OSI_PATH_CAP, "/var/lib/os-adapter");
    snprintf(cand[nc++], OSI_PATH_CAP, "/");
    static char names[256][256];
    int nn = osi_ext4_list_dirs(e, "/", names, 256);
    for (int i = 0; i < nn && nc < 260; i++) snprintf(cand[nc++], OSI_PATH_CAP, "/%s", names[i]);
    for (int i = 0; i < nc && k < cap; i++) {
        int dup = 0;
        for (int j = 0; j < k; j++) if (!strcmp(out[j].path, cand[i])) dup = 1;
        char mp[OSI_PATH_CAP + 32];
        snprintf(mp, sizeof mp, "%s/%s", strcmp(cand[i], "/") ? cand[i] : "", OSI_MARKER);
        if (dup || osi_ext4_read_file(e, mp, t, sizeof t, &n) != 0) continue;
        if (osi_marker_parse(t, out[k].id, sizeof out[k].id, out[k].ver, sizeof out[k].ver) != 0) continue;
        snprintf(out[k].path, sizeof out[k].path, "%s", cand[i]);
        k++;
    }
    return k;
}
