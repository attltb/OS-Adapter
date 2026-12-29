/* selfupdate.h — the self-update as the Manager and Setup see it (docs/platform/DESIGN-SELF-UPDATE.md §5).
 *
 * Never automatic: the appliance only CHECKS in the background (appliance-init → manager/UPDATE.INI);
 * the UI reads that at the next start and asks.  «Yes» starts `osa-install update-fetch` (a process of
 * its own — it outlives a VMM re-exec, e.g. a machine started meanwhile); appliance-init swaps the
 * verified boot.new in at power-off.  Every state is read from the install folder's files, so a
 * re-exec'd VMM sees the same thing:
 *   SU_NONE       no install folder / no newer release noted / no osa-install
 *   SU_AVAILABLE  UPDATE.INI names a version newer than boot/VERSION
 *   SU_RUNNING    the fetch process (.update/fetch.pid) is alive — su_progress
 *   SU_READY      boot.new/.staged — it starts from the next start
 *   SU_FAILED     the fetch ended without staging — su_error (the last line it said) */
#ifndef HOST_SELFUPDATE_H
#define HOST_SELFUPDATE_H

typedef enum { SU_NONE, SU_AVAILABLE, SU_RUNNING, SU_READY, SU_FAILED } su_state_t;

su_state_t  su_state(void);                 /* re-read from the files (cheap: a few stat/reads) */
const char *su_version(void);               /* the newer version ("" = none) */
const char *su_installed(void);             /* boot/VERSION */
unsigned    su_size_mb(void);               /* what this folder downloads (MB, UPDATE.INI — only the pieces it lacks) */
unsigned    su_progress_mb(void);           /* MB received so far (SU_RUNNING) */
const char *su_error(void);                 /* SU_FAILED: why */
int         su_start(void);                 /* «yes»: start the fetch — 0 = started */
void        su_dismiss(void);               /* «not now»: this session asks no more (Manager) */
int         su_dismissed(void);

/* §own-grub: the machine names a Linux's GRUB reads on the EFI system partition renewed after `inst`'s (the appliance only) */
void su_boot_place_sync(const char *inst);

#endif
