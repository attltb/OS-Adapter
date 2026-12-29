#ifndef HOST_DISK_OPTICAL_H
#define HOST_DISK_OPTICAL_H

#include <efi.h>
#include "guest/disk/topology.h"     /* cd_type_t */

/* This computer's own CD/DVD drives, built in or USB — host/disk_optical.c (§cd-live). */
typedef struct {
    UINT32  sectors;                /* up to the last lead-out; 0 = no disc */
    UINT8   ntracks;                /* 0 = one data track over the whole disc (a DVD, a plain file) */
    struct { UINT8 number, adr_ctrl; UINT32 start, length; } track[99];
    UINT8   sessions;               /* ≥ 1 */
    UINT8   last_session_track;     /* the first track of the last session (its number) */
    BOOLEAN blank;                  /* sectors = 0, but it can be written (the guest's drive is a writer) */
    UINT8   needs;                  /* the least drive (cd_type_t) that can do all it is for: a DVD · one that can be written */
    BOOLEAN raw;                    /* 2352-byte frames can be read (a CD in a real drive) */
    char    label[40];              /* the volume's name · «Audio CD» · «Disc» */
} host_optical_disc_t;

/*   start       begin to look for drives and follow them (its own thread); waits a moment for a disc that is in already
 *   take_change TRUE once per change that thread saw — cheap, BSP-timer side
 *   present     is there a disc now (what the thread saw last)?
 *   same_disc   … the one that is in already: the guest has only written to it
 *   apply       adopt it, guest stopped and reads drained (never waits for the drive: not while packet_busy)
 *   read · read_raw   2048-byte sectors / 2352-byte frames of the adopted disc; can take seconds — a worker's job */
void       host_optical_start(BOOLEAN writer);
BOOLEAN    host_optical_take_change(void);
BOOLEAN    host_optical_present(void);
cd_type_t  host_optical_needs(void);
BOOLEAN    host_optical_blank(void);
BOOLEAN    host_optical_same_disc(void);
void       host_optical_apply(host_optical_disc_t *out);
/* §cd-tray — the guest ejects (or loads) the disc: the drive's own tray moves.  Returns at once; the thread does it, and the
 * disc then goes as if by the button.  Any thread. */
void       host_optical_tray(BOOLEAN open);
typedef enum { HOST_TRAY_DONE = 0, HOST_TRAY_BUSY, HOST_TRAY_REFUSED } host_tray_t;
host_tray_t host_optical_tray_state(void);         /* of the last request */
/* The tray stayed shut: why, for the user, once.  The disc is where it was. */
BOOLEAN    host_optical_take_refusal(char *out, UINT32 cap);
EFI_STATUS host_optical_read(UINT64 lba, UINTN count, void *buf);
EFI_STATUS host_optical_read_raw(UINT64 lba, UINTN count, void *buf);

/* §cd-pass — a command of the guest's own, as it is, to the adopted disc's drive.  One at a time: FALSE = the last one is
 * still under way.  Returns at once; `done` is set when it is over (a disc being blanked: many minutes).  buf and the packet
 * stay put until then.  A command that writes takes the disc from the desktop first — in use there = 07/27, and the user is told. */
typedef struct {
    UINT8   cdb[16]; UINT8 ncdb;
    BOOLEAN out;                    /* to the drive */
    UINT8  *buf; UINT32 len;
    int     ms;
    UINT32  err, got;               /* 0 · sense key << 8 | ASC · 0xFF00 = the drive is gone; bytes moved */
    UINT8   sense[32];
    int     done;
} host_optical_pkt_t;
BOOLEAN    host_optical_can_packet(void);
BOOLEAN    host_optical_packet(host_optical_pkt_t *p);
BOOLEAN    host_optical_packet_busy(void);

#endif /* HOST_DISK_OPTICAL_H */
