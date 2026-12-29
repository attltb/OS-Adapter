/*
 * ui/media_place.h — where the list of CD and floppy images opens (§media-place · 2026-12-30 user).
 *
 * The disk pool is for hard disk images.  A CD or floppy image is something the user got and put somewhere of their own, so its
 * list opens where one was last picked — in Setup's Picker or the Manager's new-machine wizard, one memory for both — and before
 * the first pick in OS Adapter's own folder.  Kept in <install>/manager/last-media.txt as a volume reference (fs/volume_ref.h): a
 * drive's mount point changes from start to start, its identity does not.
 */
#ifndef UI_MEDIA_PLACE_H
#define UI_MEDIA_PLACE_H
#include <efi.h>

/* A path of this computer as a reference on the volume it lies on (gpt: · mbr:).  The volumes must have been listed
 * (fs_volume_init).  *held (may be NULL): a volume holds it, though it may have no identity to name it by. */
BOOLEAN media_place_ref_of(const char *real, char *out, UINTN cap, BOOLEAN *held);
void    media_place_picked(const char *ref);              /* an image was picked: its folder is remembered */
BOOLEAN media_place_ref(char *out, UINTN cap, BOOLEAN or_own);   /* the folder to open, as a reference ending in '/' ·
                                                           * or_own: OS Adapter's own folder when none is remembered */
BOOLEAN media_place_host(char *out, UINTN cap);           /* the remembered folder in this system · FALSE = none, or not there now */
#endif
