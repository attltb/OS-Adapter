/*
 * tools/tests/device/vbemodes.c
 *
 * VBE mode-ADVERTISEMENT oracle probe — what does the VGA BIOS claim to
 * support?  Prints to the SCREEN via INT 21h rather than the 0xE9 LOG
 * channel, because the axis this test exists for is 86Box, and 86Box has
 * no port-0xE9 debug console (source-checked: no 0xE9 io handler).  The
 * only way to read a guest's output there is the monitor screenshot, so
 * everything must land on an 80x25 text screen and stay there.
 *
 * What it answers: our SeaVGABIOS clext path builds the 4F00 mode list
 * and the 4F01 mode-info block in C, while 86Box runs the REAL Cirrus
 * GD5446 VBIOS ROM (roms/video/cirruslogic/5446bv.vbi).  Where the two
 * disagree, the ROM is right -- it is the part we are pretending to be.
 *
 * Usage: boot experiments/ini/video/vbemodes.ini on any axis, screenshot, compare.
 *   tools/prun.sh  start experiments/ini/video/vbemodes.ini   (ours)
 *   tools/86run.sh --config experiments/ini/video/vbemodes.ini --headless  (oracle)
 * Ends on a key wait so the screen survives for the capture.
 */

#include <i86.h>           /* MK_FP */

/* ---------------------------------------------------------------------
 * DOS console output.  INT 21h AH=02h (one char) is enough and avoids
 * any $-terminated string juggling.
 * --------------------------------------------------------------------- */

extern void dos_putch(char c);
#pragma aux dos_putch =         \
    "mov ah, 02h"                \
    "int 21h"                    \
    parm [dl]                    \
    modify [ax];

/* INT 16h AH=00h — block until a key.  Keeps the text screen up for the
 * screenshot on every axis (86Box has no BREAK port either). */
extern void wait_key(void);
#pragma aux wait_key =          \
    "xor ah, ah"                 \
    "int 16h"                    \
    modify [ax];

/* ---------------------------------------------------------------------
 * VBE INT 10h.
 * --------------------------------------------------------------------- */

extern unsigned int vbe_get_info(unsigned int es_seg, unsigned int di_off);
#pragma aux vbe_get_info =      \
    "mov es, bx"                 \
    "mov ax, 4F00h"              \
    "int 10h"                    \
    parm [bx] [di]               \
    value [ax]                   \
    modify [es];

extern unsigned int vbe_get_mode_info(unsigned int mode,
                                      unsigned int es_seg,
                                      unsigned int di_off);
#pragma aux vbe_get_mode_info = \
    "mov es, bx"                 \
    "mov ax, 4F01h"              \
    "int 10h"                    \
    parm [cx] [bx] [di]          \
    value [ax]                   \
    modify [es];

extern unsigned int read_ds(void);
#pragma aux read_ds = "mov ax, ds" value [ax] modify [ax];

/* VBE info block / mode info block — by byte offset (VBE 3.0 spec). */
#define VBI_VERSION(b)     (*(unsigned int*)((b) + 4))
#define VBI_MODELIST_FAR(b)(*(unsigned long*)((b) + 14))
#define VBI_TOTAL_MEM(b)   (*(unsigned int*)((b) + 18))

#define VMI_ATTR(b)        (*(unsigned int*)((b) + 0))
#define VMI_BYTES_PER_LN(b)(*(unsigned int*)((b) + 16))
#define VMI_XRES(b)        (*(unsigned int*)((b) + 18))
#define VMI_YRES(b)        (*(unsigned int*)((b) + 20))
#define VMI_BPP(b)         (*(unsigned char*)((b) + 25))
#define VMI_MEMMODEL(b)    (*(unsigned char*)((b) + 27))
#define VMI_LFB_PHYS(b)    (*(unsigned long*)((b) + 40))

static char buf[512];

static void puts_(const char *s)
{
    while (*s) dos_putch(*s++);
}

static void nl(void)
{
    dos_putch('\r');
    dos_putch('\n');
}

static void puthex(unsigned long v, unsigned int digits)
{
    static const char hex[] = "0123456789ABCDEF";
    while (digits--)
        dos_putch(hex[(unsigned int)((v >> (digits * 4)) & 0x0F)]);
}

/* Modes probed individually.  The point is not "does it work" but "does
 * the BIOS admit this mode exists" -- especially 0x13, which our clext
 * path answers out of the stdvga fallback even though it is (correctly)
 * absent from the 4F00 list. */
static const unsigned int probe[] = { 0x0013, 0x006A, 0x0100, 0x0101, 0x010D, 0x0111 };
#define PROBE_N (sizeof(probe) / sizeof(probe[0]))

int main(void)
{
    unsigned int rc, i, n;
    unsigned int __far *p;
    unsigned long ml;

    puts_("VBEMODES"); nl();

    /* ---- 4F00: the advertised mode list ---- */
    for (i = 0; i < 4; i++) buf[i] = "VBE2"[i];
    for (i = 4; i < 512; i++) buf[i] = 0;
    rc = vbe_get_info(read_ds(), (unsigned int)buf);

    puts_("4F00 rc="); puthex(rc, 4);
    puts_(" ver="); puthex(VBI_VERSION(buf), 4);
    puts_(" mem64k="); puthex(VBI_TOTAL_MEM(buf), 4);
    nl();

    if ((rc & 0xFF00) == 0) {
        ml = VBI_MODELIST_FAR(buf);
        p = MK_FP((unsigned int)(ml >> 16), (unsigned int)ml);
        puts_("modes:"); nl();
        n = 0;
        while (n < 96 && *p != 0xFFFF) {
            puthex(*p, 4);
            dos_putch(' ');
            p++;
            n++;
            if ((n % 16) == 0) nl();       /* 16 per row fits 80 cols */
        }
        if (n % 16) nl();
        puts_("n="); puthex(n, 4); nl();
    }

    /* ---- 4F01: per-mode claims ---- */
    for (i = 0; i < PROBE_N; i++) {
        for (n = 0; n < 512; n++) buf[n] = 0;
        rc = vbe_get_mode_info(probe[i], read_ds(), (unsigned int)buf);
        puthex(probe[i], 4);
        puts_(" rc="); puthex(rc, 4);
        if ((rc & 0xFF00) == 0) {
            puts_(" at="); puthex(VMI_ATTR(buf), 4);
            dos_putch(' ');  puthex(VMI_XRES(buf), 4);
            dos_putch('x');  puthex(VMI_YRES(buf), 4);
            dos_putch('x');  puthex(VMI_BPP(buf), 2);
            puts_(" mm="); puthex(VMI_MEMMODEL(buf), 2);
            puts_(" bpl="); puthex(VMI_BYTES_PER_LN(buf), 4);
            puts_(" lfb="); puthex(VMI_LFB_PHYS(buf), 8);
        }
        nl();
    }

    puts_("END - press a key"); nl();
    wait_key();
    return 0;
}
