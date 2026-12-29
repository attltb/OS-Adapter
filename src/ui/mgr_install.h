/*
 * ui/mgr_install.h — «Install on This Computer» of a Manager started from the boot USB (§bm-install ·
 * DESIGN-INSTALL-LAYOUT.md): the work behind its pages.  The disks, the copying and the firmware are `osa-install`'s
 * (install/osi_bare.c); it runs beside us and tells its progress line by line — nothing here waits for it.
 */
#ifndef UI_MGR_INSTALL_H
#define UI_MGR_INSTALL_H
#include <efi.h>

#define MI_MAX_VOLS 24
#define MI_MAX_MACH 32
#define MI_MAX_DISKS 16
#define MI_MAX_MEDIA 32

typedef struct {
    char   dev[64], fs[16], label[64], disk[96], os[96], dest[300], why[160];   /* why: not possible (empty = fine) */
    UINT64 size, avail;
    BOOLEAN installed;                  /* OS Adapter is there already */
    BOOLEAN taken;                      /* `why` is only that OS Adapter is installed elsewhere in this computer: it can move here */
    UINT64 used;                        /* installed: what its folder takes */
} mi_vol_t;

typedef struct {
    char    name[64], why[128], note[128];
    UINT64  own, disk_bytes[MI_MAX_DISKS];
    int     disk[MI_MAX_DISKS], ndisks;  /* machines that share an image have its number in common */
    BOOLEAN pick;
} mi_mach_t;

/* CD and floppy images the user keeps on the USB drive, in no drive now: a folder, or those lying loose */
typedef struct { char key[264], name[80]; UINT64 bytes; int images; BOOLEAN pick; } mi_media_t;

typedef enum { MI_IDLE, MI_VOLUMES, MI_MACHINES, MI_INSTALLING, MI_FORGETTING,
               MI_PKG_LIST, MI_EXPORTING, MI_IMPORTING, MI_PKG_CLEAN } mi_job_t;     /* §machine-pkg */

typedef struct {
    mi_vol_t  vol[MI_MAX_VOLS];   int nvol, cur;      /* cur = the chosen volume */
    mi_mach_t mach[MI_MAX_MACH];  int nmach;
    mi_media_t media[MI_MAX_MEDIA]; int nmedia;
    mi_job_t  job;                                    /* running now */
    BOOLEAN   failed, stopping;
    char      error[300], what[128];
    BOOLEAN   move, forgot;                           /* §ins-move: the install on vol[old] goes to vol[cur] · its old folder is deleted */
    int       old;
    char      old_dir[300], new_dir[300], note[200];  /* moved: from · to · what else to know */
    UINT64    done, total, t0_ms, ms;                 /* installing: bytes · since when · now */
} mi_t;

extern mi_t mi;

BOOLEAN mi_offered(void);                             /* started from a USB drive we can read and write */
BOOLEAN mi_scan(const char *tool, const char *install);                    /* → mi.vol */
BOOLEAN mi_list(const char *tool, const char *install);                    /* → mi.mach · mi.media */
BOOLEAN mi_install(const char *tool, const char *install);                 /* mi.cur + the picked machines and media */
BOOLEAN mi_move(const char *tool, const char *install);                    /* mi.old → mi.cur */
BOOLEAN mi_forget(const char *tool, const char *install);                  /* the old folder, after a move */
/* §machine-pkg — machines as one file: mi.mach · mi.media are what the install has (export: mi_list) or the package (mi_pkg_list) */
BOOLEAN mi_pkg_list(const char *tool, const char *install, const char *file);
BOOLEAN mi_export(const char *tool, const char *install, const char *file);            /* the picked ones → file */
BOOLEAN mi_import(const char *tool, const char *install, const char *file);            /* the picked ones of file → the install */
BOOLEAN mi_pkg_clean(const char *tool, const char *install);                          /* what a cut-off import left */
void    mi_cancel(void);
BOOLEAN mi_poll(void);                                /* TRUE = something changed (mi.job == MI_IDLE: it has ended) */
UINT64  mi_need(BOOLEAN media);                             /* bytes the picked machines and media take, a shared disk once */
void    mi_size(UINT64 bytes, char *out, UINTN cap);
#endif
