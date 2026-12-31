/* install/osi_import_int.h — what osi_import.c shares with osi_pkg.c (§machine-pkg): the reading of an install folder. */
#ifndef OSI_IMPORT_INT_H
#define OSI_IMPORT_INT_H
#include "osi.h"
#include <stdio.h>

/* One file that goes into the new pool.  rel = its place there as on the source; name = the one it gets (imp_settle).
 * sets = the media keys it was found under (bit = I->set, §machine-pkg). */
typedef struct { char *src, *rel, *name; uint64_t size, need, sets; int64_t mtime; int hdd, pooled, there, done, kept; } file_t;

typedef struct {
    char src[OSI_PATH_CAP], dst[OSI_PATH_CAP];
    char root[OSI_PATH_CAP], ref_gpt[64], ref_mbr[40];     /* the source volume: its mount point, how a reference names it */
    int  dense, fat;                                       /* the target knows no holes · takes no file of 4 GB */
    file_t *f; int nf, cf;
    char **hd; int nhd;                                    /* the hard disk images of every machine of the source */
    osi_import_progress_fn cb; void *ctx;
    uint64_t done, total;
    char what[256];
    int  move;                                             /* §ins-move */
    int  take;                                             /* §machine-pkg: the source is a package unpacked beside the target - renamed, not copied;
                                                            * someone else made it: nothing outside it is believed */
    int  set;                                              /* §machine-pkg: files added now belong to media key set-1 (0 = to none) */
    char old_abs[OSI_PATH_CAP], new_abs[OSI_PATH_CAP];     /* the folder as the computer's Linux sees it, before and after ("" = not known) */
    const char *mach;                                      /* the machine whose settings are read */
} imp_t;

typedef struct { int nuse, use[256]; int phys, gone, off_hdd, off_media, big; char miss[256]; } mach_t;

int  imp_open(imp_t *I, const char *src, const char *dst);
int  imp_all_hdds(imp_t *I);
int  imp_machine(imp_t *I, const char *name, mach_t *m);
int  imp_ini(imp_t *I, const char *path, mach_t *m, FILE *out);
int  imp_key_dir(const imp_t *I, const char *key, char *dir, size_t cap);
int  imp_media_walk(imp_t *I, const char *dir, int deep, int add, osi_import_media_t *x);
void imp_settle(imp_t *I);
uint64_t imp_tree_size(const char *dir, int top);
int  imp_is_ini(const char *n);
int  imp_skip(const char *n);
int  imp_osaw_text(const char *a, const char *b, char *out, size_t cap, size_t *n);
int  imp_take(const char *src, const char *dst, const char *const *names, int n, const char *const *media, int nmedia, char *err, size_t cap);
#endif
