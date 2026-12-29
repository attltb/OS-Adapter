/*
 * ui/mgr_files.h — the Manager's file list (§machine-pkg · 2026-12-21 user: Setup's Picker is Setup's look, the Manager needs
 * its own): what the rows are and where one goes.  How they look is the Manager's page (ui_manager.c, ui_vmenu).
 *
 * The first level is the places: Downloads and the home folder (on a desktop) and this computer's drives; below it, folders and
 * the files of one extension.  Every opening looks at the drives anew, so a USB stick put in meanwhile is there.  Drives are
 * mounted read-only (on a desktop: as the desktop does); who writes there makes it writable for that (osa-install pkg-export).
 */
#ifndef UI_MGR_FILES_H
#define UI_MGR_FILES_H
#include <efi.h>

#define MF_MAX 390
typedef enum { MF_UP, MF_FOLDER, MF_DRIVE, MF_FILE } mf_kind_t;
typedef struct { char name[256], info[48]; mf_kind_t kind; UINT64 bytes; } mf_row_t;

void        mf_open(const char *ext);              /* files shown: «.osapkg» · where it was left last, else the places */
void        mf_open_media(const char *ext, const char *install, const char *start, UINT64 max_bytes);   /* §os-preset ·
                                                   * §media-place — CD / floppy images: several extensions («.iso;.cue»), OS Adapter's
                                                   * folder as the first place, open at `start` (a folder of this system; "" = in OS
                                                   * Adapter's folder), files up to max_bytes (0 = any) · a CD in several files shows
                                                   * as its .cue / .ccd / .mds */
void        mf_close(void);                        /* lets go of the drive */
int         mf_count(void);
const mf_row_t *mf_row(int i);
BOOLEAN     mf_more(void);                         /* there is more here than the rows hold */
int         mf_enter(int i);                       /* a folder or a drive → the row to select · -1 = it cannot be opened */
int         mf_up(void);                           /* → the row it came from · -1 = these are the places */
const char *mf_dir(void);                          /* the folder's path in this system · "" = the places */
const char *mf_where(void);                        /* the same, for reading */
#endif
