/*
 * tools/tests/device/vga_rep.h — write the report to a FILE on the guest disk.
 *
 * WHY.  The 86Box axis has no console, so its report has only ever existed as
 * pixels, and every way of getting numbers off a screen is fragile in its own
 * way: long lines wrap, tall reports scroll off the top, a capture lands a
 * frame early, and a font change quietly breaks the decoder.  Each of those
 * cost a run of tens of minutes to discover.
 *
 * A file has none of those failure modes.  The guest writes the same buffer it
 * prints, the emulator's disk backend puts it in the image, and the image is
 * still there afterwards — the result no longer depends on when or how anything
 * was photographed.  Extraction is `tools/read-guest-report.sh <image>`.
 *
 * The screen output stays: it is what a human looks at while a run is going,
 * and it costs nothing.  It just is not the channel the table is built from.
 */

#ifndef VGA_REP_H
#define VGA_REP_H

/* DOS 3Ch/40h/3Eh.  Small model, so a near pointer is already DS-relative. */
extern unsigned int dos_creat(const char __near *name);
#pragma aux dos_creat = "mov ah, 3Ch" "xor cx, cx" "int 21h" \
    parm [dx] value [ax] modify [ax cx];

extern void dos_write(unsigned int handle, const char __near *buf, unsigned int len);
#pragma aux dos_write = "mov ah, 40h" "int 21h" \
    parm [bx] [dx] [cx] modify [ax];

extern void dos_close(unsigned int handle);
#pragma aux dos_close = "mov ah, 3Eh" "int 21h" parm [bx] modify [ax];

/* Errors are deliberately silent: if the file cannot be written the extraction
 * step finds nothing and says so, which is the same signal one step later and
 * avoids a failed write turning into a hang inside a scenario run. */
/* Returns the DOS handle, or the error code if the create failed — the caller
 * prints it.  Swallowing that was a mistake once already: the file simply did
 * not appear and there was nothing to say why. */
static unsigned int report_to_file(const char __near *path,
                                   const char __near *buf, unsigned int len)
{
    unsigned int h = dos_creat(path);
    if (h > 4u) {          /* 0-4 are the standard handles; a create returns >4 */
        dos_write(h, buf, len);
        dos_close(h);
    }
    return h;
}

#endif /* VGA_REP_H */
