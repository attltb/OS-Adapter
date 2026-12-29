/*
 * tools/tests/vbetest.c
 *
 * OS Adapter Layer 2 scenario S9 — VBE INT 10h API surface (BIOS-mediated)
 * + VBE-Dispi MMIO direct (device-mediated).
 *
 * Built as DOS .COM via OpenWatcom tiny model.  Reports via 0xE9 LOG +
 * 0x8A00 BREAK on the shared test_lib channel — same wiring as S8
 * XMS (tools/tests/xmstest.c).
 *
 * The test has two halves:
 *
 *   A. INT 10h AX=4F00/4F01/4F02/4F03 — exercises the SeaVGABIOS code
 *      (or Bochs's lgpl-vgabios on axis 2) on top of our VBE-Dispi
 *      emulation.  Axis 2 (Bochs) uses a different VGA BIOS so per-
 *      mode list / OEM strings / minor capabilities diverge — that's
 *      a BIOS-impl difference, not a device-emul bug.  Axis 1 (ours)
 *      vs Axis 3 (native QEMU+SeaVGABIOS) is the meaningful comparison.
 *
 *   B. VBE-Dispi MMIO ports 0x1CE/0x1CF direct — device-level read/
 *      write of DISPI_INDEX_ID / XRES / YRES / BPP / ENABLE.  This
 *      bypasses VGA BIOS entirely so all three axes are talking to
 *      the same protocol; divergences here are device emulation bugs.
 *
 * Halt logic: after mode-3 text restore + final log, OUT 0x8A00 BREAK
 * stops our/Bochs axes; native QEMU falls through to test_lib's HLT-
 * loop fallback.
 */

#include <i86.h>           /* MK_FP / FP_SEG / FP_OFF */
#include "test_lib.h"

/* =====================================================================
 * VBE-Dispi MMIO ports (Bochs DISPI extension, also implemented by
 * QEMU's std VGA and ours per src/guest/vga/vbe.c).
 * =====================================================================
 */

#define DISPI_IOPORT_INDEX      0x01CE
#define DISPI_IOPORT_DATA       0x01CF

#define DISPI_INDEX_ID          0x0
#define DISPI_INDEX_XRES        0x1
#define DISPI_INDEX_YRES        0x2
#define DISPI_INDEX_BPP         0x3
#define DISPI_INDEX_ENABLE      0x4
#define DISPI_INDEX_BANK        0x5
#define DISPI_INDEX_VIRT_WIDTH  0x6
#define DISPI_INDEX_VIRT_HEIGHT 0x7
#define DISPI_INDEX_X_OFFSET    0x8
#define DISPI_INDEX_Y_OFFSET    0x9

#define DISPI_ENABLED           0x01
#define DISPI_GETCAPS           0x02
#define DISPI_LFB_ENABLED       0x40
#define DISPI_NOCLEARMEM        0x80

/* IN word — sister to test_lib's out_word.  Inlined via pragma aux. */
extern unsigned int in_word(unsigned int port);
#pragma aux in_word = "in ax, dx" parm [dx] value [ax] modify exact [ax];

static void dispi_write(unsigned int idx, unsigned int val)
{
    out_word(DISPI_IOPORT_INDEX, idx);
    out_word(DISPI_IOPORT_DATA, val);
}

static unsigned int dispi_read(unsigned int idx)
{
    out_word(DISPI_IOPORT_INDEX, idx);
    return in_word(DISPI_IOPORT_DATA);
}

/* =====================================================================
 * VBE INT 10h dispatch helpers — pragma aux inlines at each call.
 *
 * AX=4F00h  Get VBE info               (ES:DI=buf, AX=status)
 * AX=4F01h  Get mode info  (CX=mode)   (ES:DI=buf, AX=status)
 * AX=4F02h  Set mode      (BX=mode)    (AX=status)
 * AX=4F03h  Get current mode           (BX=mode, AX=status)
 *
 * Status: AL=4F if supported, AH=00 success / 01 fail / 02 not supported /
 * 03 invalid in current state.
 * =====================================================================
 */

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

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode =      \
    "mov ax, 4F02h"              \
    "int 10h"                    \
    parm [bx]                    \
    value [ax]                   \
    modify [];

extern unsigned int vbe_get_current_mode(void);
#pragma aux vbe_get_current_mode = \
    "mov ax, 4F03h"                 \
    "int 10h"                       \
    "mov ax, bx"                    \
    value [ax]                      \
    modify [ax bx];

/* Legacy mode-3 restore via INT 10h AH=00h.  Used after the VBE test
 * to leave the screen in a known text state. */
extern void int10_set_legacy_mode(unsigned char mode);
#pragma aux int10_set_legacy_mode = \
    "mov ah, 00h"                    \
    "int 10h"                        \
    parm [al]                        \
    modify [ax];

/* =====================================================================
 * VBE info-block + mode-info-block — accessed by byte offset rather
 * than packed structs to sidestep Watcom alignment surprises in tiny
 * model.  Field positions per VBE 3.0 spec.
 * =====================================================================
 */

#define VBI_SIG(b)         ((b))                          /* 4 bytes  */
#define VBI_VERSION(b)     (*(unsigned int*)((b) + 4))    /* BCD      */
#define VBI_OEM_FAR(b)     (*(unsigned long*)((b) + 6))   /* far ptr  */
#define VBI_CAPS(b)        (*(unsigned long*)((b) + 10))
#define VBI_MODELIST_FAR(b)(*(unsigned long*)((b) + 14))
#define VBI_TOTAL_MEM(b)   (*(unsigned int*)((b) + 18))   /* 64KB blks*/

#define VMI_ATTR(b)        (*(unsigned int*)((b) + 0))
#define VMI_BYTES_PER_LN(b)(*(unsigned int*)((b) + 16))
#define VMI_XRES(b)        (*(unsigned int*)((b) + 18))
#define VMI_YRES(b)        (*(unsigned int*)((b) + 20))
#define VMI_PLANES(b)      (*(unsigned char*)((b) + 24))
#define VMI_BPP(b)         (*(unsigned char*)((b) + 25))
#define VMI_MEMMODEL(b)    (*(unsigned char*)((b) + 27))
#define VMI_LFB_PHYS(b)    (*(unsigned long*)((b) + 40))

static char vbe_buf[512];

/* =====================================================================
 * Test scaffolding.
 * =====================================================================
 */

#define TAG "[VBETEST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* Read a NUL-terminated string from a real-mode far pointer.  Used
 * only for normalize-then-print of OEM strings; the diff script
 * masks the value out anyway. */
static void log_far_str(unsigned long far_ptr, unsigned int max)
{
    unsigned int seg = (unsigned int)(far_ptr >> 16);
    unsigned int off = (unsigned int)(far_ptr);
    char __far *p = MK_FP(seg, off);
    while (max-- && *p) { log_char(*p); p++; }
}

/* Walk the 4F00 VideoModePtr list and log every mode number until the
 * 0xFFFF terminator.  This is the *enumeration*, which is what a program
 * that picks a resolution off the list (Duke3D and friends) actually
 * sees — distinct from the 4F01 per-mode probes below, which only ask
 * about modes we name up front and so cannot catch a mode that should
 * not have been advertised at all.  Capped so a missing terminator on a
 * broken BIOS logs a bounded line instead of running off into VRAM. */
#define MODELIST_MAX 96

static void log_modelist(unsigned long far_ptr)
{
    unsigned int seg = (unsigned int)(far_ptr >> 16);
    unsigned int off = (unsigned int)(far_ptr);
    unsigned int __far *p = MK_FP(seg, off);
    unsigned int n = 0;

    while (n < MODELIST_MAX && *p != 0xFFFF) {
        if (n) log_char(',');
        log_hex16(*p);
        p++;
        n++;
    }
    log_str(" n="); log_dec(n);
    if (n == MODELIST_MAX) log_str(" TRUNCATED");
}

/* =====================================================================
 * main
 * =====================================================================
 */

/* Modes we probe via AX=4F01h.  Subset of the VBE 1.2+ standard list —
 * those most likely to be supported by both SeaVGABIOS and lgpl-vgabios.
 * Skipping 256-color packed modes that vary across BIOSes. */
static const unsigned int probe_modes[] = {
    0x100,   /* 640x400x8  packed */
    0x101,   /* 640x480x8  packed */
    0x103,   /* 800x600x8  packed */
    0x110,   /* 640x480x15 direct */
    0x111,   /* 640x480x16 direct */
    0x114,   /* 800x600x16 direct */
    0x118,   /* 1024x768x24 direct */
    0x013,   /* 320x200x8 legacy — must be REJECTED (rc=014f).  It is absent
              * from the 4F00 list (see log_modelist) and has no VBE mode
              * info; the real GD5446 VBIOS answers 014f here too (86Box
              * oracle).  Axis 2 may differ; that is BIOS-impl. */
};
#define PROBE_MODES_N (sizeof(probe_modes) / sizeof(probe_modes[0]))

int main(void)
{
    unsigned int rc;
    unsigned int i;
    unsigned int saved_mode;
    unsigned int got_mode;
    unsigned int dispi_id;
    unsigned int caps_after_get;
    unsigned int xres_after_set;
    unsigned int yres_after_set;
    unsigned int bpp_after_set;
    unsigned int en_after_set;
    unsigned int en_after_disable;

    log_str(TAG); log_str("begin\n");

    /* ----- A. INT 10h AX=4F00h — VBE info ----- */
    {
        unsigned int j;
        for (j = 0; j < 4; j++) vbe_buf[j] = "VBE2"[j];   /* request VBE 2.0+ */
        for (j = 4; j < 512; j++) vbe_buf[j] = 0;
    }
    rc = vbe_get_info(read_ds(), (unsigned int)vbe_buf);
    log_tag("info");
    log_str("rc="); log_hex16(rc);
    log_str(" sig=");
    log_char(vbe_buf[0]); log_char(vbe_buf[1]);
    log_char(vbe_buf[2]); log_char(vbe_buf[3]);
    log_str(" ver="); log_hex16(VBI_VERSION(vbe_buf));
    log_str(" caps="); log_hex32(VBI_CAPS(vbe_buf));
    log_str(" mem_64k="); log_dec(VBI_TOTAL_MEM(vbe_buf));
    log_nl();
    /* OEM string — value varies across VGABIOS, log first 16 chars
     * separated so the host-side diff can mask out this line. */
    log_str(TAG); log_str("info_oem="); log_far_str(VBI_OEM_FAR(vbe_buf), 32);
    log_nl();
    /* Advertised mode list.  Ordering/content is BIOS-specific, so axis 2
     * (lgpl-vgabios) legitimately differs; the meaningful check is that no
     * mode below 0x100 appears — the real Cirrus VBIOS lists only its VESA
     * modes, and leaking the legacy VGA numbers here made mode 0x13 look
     * like a 320x200 linear-framebuffer VESA mode. */
    log_str(TAG); log_str("info_modes="); log_modelist(VBI_MODELIST_FAR(vbe_buf));
    log_nl();

    /* ----- A. INT 10h AX=4F01h — per-mode info ----- */
    for (i = 0; i < PROBE_MODES_N; i++) {
        unsigned int j;
        for (j = 0; j < 512; j++) vbe_buf[j] = 0;
        rc = vbe_get_mode_info(probe_modes[i], read_ds(), (unsigned int)vbe_buf);
        log_tag("mode_");
        log_hex16(probe_modes[i]);
        log_str(" rc="); log_hex16(rc);
        if ((rc & 0xFF00) == 0) {
            log_str(" attr="); log_hex16(VMI_ATTR(vbe_buf));
            log_str(" "); log_dec(VMI_XRES(vbe_buf));
            log_char('x'); log_dec(VMI_YRES(vbe_buf));
            log_char('x'); log_dec(VMI_BPP(vbe_buf));
            log_str(" planes="); log_dec(VMI_PLANES(vbe_buf));
            log_str(" memmodel="); log_hex8(VMI_MEMMODEL(vbe_buf));
            log_str(" bpl="); log_dec(VMI_BYTES_PER_LN(vbe_buf));
            log_str(" lfb="); log_hex32(VMI_LFB_PHYS(vbe_buf));
        }
        log_nl();
    }

    /* ----- A. INT 10h AX=4F03h — initial mode ----- */
    saved_mode = vbe_get_current_mode();
    log_tag("mode_initial"); log_str("="); log_hex16(saved_mode); log_nl();

    /* ----- A. INT 10h AX=4F02h — set mode 0x101 (640x480x8) ----- */
    rc = vbe_set_mode(0x101);
    log_tag("set_mode_0101"); log_str("rc="); log_hex16(rc); log_nl();

    /* AX=4F03h — verify */
    got_mode = vbe_get_current_mode();
    log_tag("after_set_0101"); log_str("current="); log_hex16(got_mode);
    log_str(" "); log_pass(got_mode == 0x101);
    log_nl();

    /* ----- A. AX=4F02h — restore mode 0x03 (text) ----- */
    rc = vbe_set_mode(0x03);
    log_tag("restore_text"); log_str("rc="); log_hex16(rc); log_nl();
    got_mode = vbe_get_current_mode();
    log_tag("after_restore"); log_str("current="); log_hex16(got_mode);
    log_str(" "); log_pass(got_mode == 0x03);
    log_nl();

    /* ----- B. VBE-Dispi MMIO direct ----- */

    /* DISPI_INDEX_ID — version marker.  Bochs DISPI returns 0xB0C0..
     * 0xB0C5 (B0C5 = current).  Our impl mirrors. */
    dispi_id = dispi_read(DISPI_INDEX_ID);
    log_tag("dispi_id"); log_str("="); log_hex16(dispi_id); log_nl();

    /* ENABLE = GETCAPS to read max-XRES/YRES/BPP from the same regs */
    dispi_write(DISPI_INDEX_ENABLE, DISPI_GETCAPS);
    caps_after_get = dispi_read(DISPI_INDEX_ENABLE);
    log_tag("dispi_getcaps_enable"); log_str("="); log_hex16(caps_after_get);
    log_nl();
    log_tag("dispi_max"); log_str("xres="); log_dec(dispi_read(DISPI_INDEX_XRES));
    log_str(" yres="); log_dec(dispi_read(DISPI_INDEX_YRES));
    log_str(" bpp="); log_dec(dispi_read(DISPI_INDEX_BPP));
    log_nl();

    /* Set up an 800x600x16 + LFB enable cycle.  Sequence per Bochs
     * VBE protocol: disable, set X/Y/BPP, then enable.            */
    dispi_write(DISPI_INDEX_ENABLE, 0);
    dispi_write(DISPI_INDEX_XRES,   800);
    dispi_write(DISPI_INDEX_YRES,   600);
    dispi_write(DISPI_INDEX_BPP,    16);
    dispi_write(DISPI_INDEX_ENABLE, DISPI_ENABLED | DISPI_LFB_ENABLED);
    xres_after_set = dispi_read(DISPI_INDEX_XRES);
    yres_after_set = dispi_read(DISPI_INDEX_YRES);
    bpp_after_set  = dispi_read(DISPI_INDEX_BPP);
    en_after_set   = dispi_read(DISPI_INDEX_ENABLE);
    log_tag("dispi_after_set");
    log_str("xres="); log_dec(xres_after_set);
    log_str(" yres="); log_dec(yres_after_set);
    log_str(" bpp="); log_dec(bpp_after_set);
    log_str(" enable="); log_hex16(en_after_set);
    log_str(" "); log_pass(xres_after_set == 800 &&
                            yres_after_set == 600 &&
                            bpp_after_set == 16 &&
                            (en_after_set & DISPI_ENABLED));
    log_nl();

    /* Disable VBE-Dispi, fall back to legacy VGA.  This also lets the
     * subsequent INT 10h AH=0 mode 3 restore work without DISPI side
     * effects. */
    dispi_write(DISPI_INDEX_ENABLE, 0);
    en_after_disable = dispi_read(DISPI_INDEX_ENABLE);
    log_tag("dispi_after_disable"); log_str("enable="); log_hex16(en_after_disable);
    log_str(" "); log_pass(en_after_disable == 0);
    log_nl();

    /* Legacy INT 10h text restore so screen ends in a known state. */
    int10_set_legacy_mode(0x03);

    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
