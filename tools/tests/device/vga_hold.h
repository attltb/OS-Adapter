/*
 * tools/tests/device/vga_hold.h — stop a scenario at step K and hold the frame.
 *
 * WHY.  A CRC says two screens differ; only the picture says how.  Getting the
 * picture used to mean writing a whole new binary that set up the same state
 * and then spun — svgaimg, textimg, gr06img, svgasol were all that, four
 * near-copies of a runner that already visits those states.  Each one cost a
 * compile, an image build and two boots to answer one question.
 *
 * A scenario already walks its states in order and numbers them.  So: read a
 * step number from a file on the guest disk, and when the run reaches it,
 * freeze the display state and stop there.  The harness drops that file in with
 * mcopy — no compile, no image rebuild — so "show me step 7" costs one boot.
 *
 * Absent file (the normal case) = -1 = never hold, run to the end.
 */

#ifndef VGA_HOLD_H
#define VGA_HOLD_H

extern unsigned int dos_open_ro(const char __near *name);
#pragma aux dos_open_ro = "mov ax, 3D00h" "int 21h" "jnc ok" "xor ax, ax" "ok:" \
    parm [dx] value [ax] modify [ax];

extern unsigned int dos_read(unsigned int handle, char __near *buf, unsigned int len);
#pragma aux dos_read = "mov ah, 3Fh" "int 21h" "jnc ok2" "xor ax, ax" "ok2:" \
    parm [bx] [dx] [cx] value [ax] modify [ax];

extern void dos_close_ro(unsigned int handle);
#pragma aux dos_close_ro = "mov ah, 3Eh" "int 21h" parm [bx] modify [ax];

/* Read once, cache.  A missing or unparsable file means "do not hold", which is
 * what every ordinary run wants. */
static int vga_hold_index(void)
{
    static int cached = -2;
    char buf[8];
    unsigned int h, n, i;
    int v;

    if (cached != -2) return cached;
    cached = -1;

    h = dos_open_ro("HOLD.TXT");
    if (h > 4u) {
        n = dos_read(h, buf, sizeof buf - 1);
        dos_close_ro(h);
        if (n) {
            buf[n] = 0;
            v = 0;
            for (i = 0; i < n; i++) {
                if (buf[i] < '0' || buf[i] > '9') break;
                v = v * 10 + (buf[i] - '0');
            }
            if (i) cached = v;
        }
    }
    return cached;
}

/* Call with the step number just reported.  Holds forever if it matches — the
 * harness detects "the screen stopped changing" and photographs it. */
static void vga_hold_if(unsigned int step)
{
    if (vga_hold_index() == (int)step) {
        vga_freeze_blink();
        for (;;) ;
    }
}

#endif /* VGA_HOLD_H */
