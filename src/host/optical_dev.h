#ifndef HOST_OPTICAL_DEV_H
#define HOST_OPTICAL_DEV_H
/*
 * host/optical_dev.h — one CD/DVD drive of this computer, spoken to in MMC commands: what disk_optical.c needs of the host
 * OS.  Linux = optical_dev_linux.c (SG_IO) · Windows = win/optical_dev_win.c (SCSI pass-through) · a software drive that
 * burns into a file, for tests = optical_sim.c («sim:<kind>:<file>»; each call below asks it first).
 */
#include <efi.h>

enum { ODEV_NONE = 0, ODEV_IN, ODEV_OUT };             /* data direction */
enum { ODEV_READ = 0, ODEV_WRITE, ODEV_WRITE_EXCL };   /* how it is opened; EXCL: nobody else mounts or burns meanwhile */

typedef struct { UINT8 sense[32]; UINT8 nsense; UINT32 got; } odev_res_t;      /* got = bytes moved */

int     odev_open(const char *path, int how);           /* < 0: errno (EBUSY = another program has it) */
void    odev_close(int h);
/* 0 = done · else sense key << 8 | ASC (0xFF00 = the drive is gone).  «Recovered» counts as done.  res may be NULL. */
UINT32  odev_cmd(int h, const UINT8 *cdb, UINT8 ncdb, int dir, void *buf, UINT32 len, int ms, odev_res_t *res);
BOOLEAN odev_here(int h);                               /* the drive is still plugged in */
BOOLEAN odev_has_disc(int h);
BOOLEAN odev_changed(int h);                            /* the disc was changed since the last call on this handle */
int     odev_scan(char (*path)[280], int max);          /* the drives there are */
int     odev_eject(int h, BOOLEAN open, char *why, UINT32 cap);         /* the host OS's own way; 0 = done */
/* Take the disc from the desktop (unmount it, never by force).  FALSE = in use, `who` = by which program («» = not known). */
BOOLEAN odev_release(const char *path, char *who, UINT32 cap);

/* optical_sim.c */
BOOLEAN osim_path(const char *path);
BOOLEAN osim_handle(int h);
int     osim_open(const char *path);
UINT32  osim_cmd(const UINT8 *cdb, int dir, UINT8 *buf, UINT32 len, odev_res_t *res);
BOOLEAN osim_has_disc(void);
BOOLEAN osim_changed(void);

#endif
