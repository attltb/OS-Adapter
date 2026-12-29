/*
 * tools/tests/device/clvdump.c
 *
 * Cirrus GD5446 VBIOS register-programming extractor — the fact-gathering
 * pass for our own Cirrus VBIOS (vgasrc clext backend, table rewrite).
 * Runs under the REAL 5446bv.vbi ROM (`video_bios = real`) and dumps, per
 * video mode, the complete register file that ROM programmed:
 *
 *   - VBE 4F00 controller info: version, total memory, full mode list
 *   - VBE 4F01 per mode: attrs, window gran/size, pitch, geometry, bpp,
 *     memory model, PhysBasePtr
 *   - VBE 4F02 per mode, then the register file:
 *       MISC (3CC) / HDR (hidden DAC) / SR 00-1F / CR 00-2F (std + Cirrus
 *       ext, incl. the CR27 chip ID) / GR 00-1F / AR 00-14
 *   - native Cirrus INT10 AH=00 mode numbers (0x20-0x7F probe)
 *   - legacy INT10 modes 03h / 12h / 13h with the same register dump
 *     (the mode-switchback targets)
 *
 * WHY, over and above "clext already has tables".  clext's tables are
 * QEMU's, written against QEMU's Cirrus model, and the mode set they
 * perform is not the one the card's own ROM performs.  Measured
 * 2026-07-29: on an SVGA mode set clext touches the attribute controller
 * exactly twice — `attr_mask(0x10, 0x01, on)` then index 0x20 — so AR10
 * keeps the previous mode's bits (blink survives into packed 8bpp) and
 * AR13 is never written at all (the text pan value survives).  The real
 * ROM reprograms the file.  Same shape as the SR01 screen-off bit and the
 * SR07 aperture nibble before it: a firmware/device pair that only worked
 * while our renderer ignored the field.  The fix is not another one-field
 * patch — it is to program what the card's ROM programs, and this dump is
 * where those values come from.
 *
 * ★ AR is the reason this tool exists, so it is read with the flip-flop
 * discipline the attribute controller demands: 3DA to reset the latch,
 * 3C0 index write with PAS=0, 3C1 data read, then 3DA + 3C0<=0x20 to put
 * the display back on.  An odd number of 3C0 writes leaves the port in
 * data mode and the NEXT index write lands in a register — which is how a
 * probe corrupts AR13 and then reports the corruption as a finding.
 *
 * Register VALUES are facts about the hardware programming model — the
 * output feeds our own mode tables; no VBIOS code is copied.
 *
 * Run (our axis, real-ROM build):
 *   make build/fixtures/installed-clvdump.img
 *   tools/prun.sh start experiments/ini/video/clvdump.ini   ; read the 0xE9 log
 * The same .COM runs on 86Box (86run.sh) for cross-checking.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[CLVD] "

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

/* AX=4F00h ES:DI=buf — controller info (512B, 'VBE2' pre-signature). */
static unsigned char g_vib[512];
extern unsigned int vbe_ctrl_info(void __near *buf);
#pragma aux vbe_ctrl_info = \
    "push es"               \
    "mov ax, ds"            \
    "mov es, ax"            \
    "mov ax, 4F00h"         \
    "int 10h"               \
    "pop es"                \
    parm [di] value [ax] modify [];

/* AX=4F01h CX=mode ES:DI=buf — mode info block. */
static unsigned char g_mib[256];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = \
    "push es"               \
    "mov ax, ds"            \
    "mov es, ax"            \
    "mov ax, 4F01h"         \
    "int 10h"               \
    "pop es"                \
    parm [cx] [di] value [ax] modify [];

/* ---- register access ---- */

static unsigned char crtc_r(unsigned char idx)
{
    out_byte(0x3D4, idx);
    return in_byte(0x3D5);
}
static unsigned char seq_r(unsigned char idx)
{
    out_byte(0x3C4, idx);
    return in_byte(0x3C5);
}
static void seq_w(unsigned char idx, unsigned char val)
{
    out_byte(0x3C4, idx);
    out_byte(0x3C5, val);
}
static unsigned char gr_r(unsigned char idx)
{
    out_byte(0x3CE, idx);
    return in_byte(0x3CF);
}
static unsigned char ar_r(unsigned char idx)
{
    unsigned char v;
    in_byte(0x3DA);              /* reset flip-flop to INDEX */
    out_byte(0x3C0, idx);        /* index, PAS=0 (display off during read) */
    v = in_byte(0x3C1);
    in_byte(0x3DA);
    out_byte(0x3C0, 0x20);       /* re-enable display, flip-flop balanced */
    return v;
}

/* Hidden DAC / pixel-format register: four consecutive reads of 0x3C6 arm
 * it and the NEXT access reaches it (GD5446 TRM 12646-12649 / 13297-13299 —
 * what our vga_regs.c models; 86Box returns it on the fourth read instead).
 * This tool runs on our axis, so it reads the fifth: with the fourth, every
 * dump since the device took the TRM rule read the pixel mask (HDR=ff on all
 * 18 modes of the GD5428 dump, 2026-11-20).  Any 0x3C8/0x3C9 access resets the
 * arm, so the read is bracketed by one to leave the port in a known state
 * rather than armed for whatever runs next. */
static unsigned char hdr_r(void)
{
    unsigned char v;
    (void)in_byte(0x3C8);        /* reset the arm counter */
    (void)in_byte(0x3C6);
    (void)in_byte(0x3C6);
    (void)in_byte(0x3C6);
    (void)in_byte(0x3C6);
    v = in_byte(0x3C6);
    (void)in_byte(0x3C8);        /* disarm */
    return v;
}

/* SR06 = the Cirrus extension lock.  0x12 unlocks SR07-SR1F (and the
 * extended GR/CR); anything else locks them and the extended file reads
 * back as 0xff / aliases.  Read it BEFORE unlocking (below) — whether the
 * ROM leaves the extensions unlocked at the end of a mode set is itself a
 * fact our backend has to match. */
static void cirrus_unlock(void) { seq_w(0x06, 0x12); }

/* ---- dump helpers ---- */

static void say(const char *s) { log_str(s); }

static void hex_row(const char *name, unsigned char base,
                    unsigned char count, unsigned char (*rd)(unsigned char))
{
    unsigned char i;
    for (i = 0; i < count; i++) {
        if ((i & 15) == 0) {
            if (i) log_nl();
            say(TAG); say(name); log_hex8((unsigned char)(base + i));
            say(":");
        }
        log_char(' ');
        log_hex8(rd((unsigned char)(base + i)));
    }
    log_nl();
}

static void dump_regs(void)
{
    unsigned char sr06_pre = seq_r(0x06);
    cirrus_unlock();
    say(TAG); say("MISC="); log_hex8(in_byte(0x3CC));
    say(" HDR="); log_hex8(hdr_r());
    say(" SR06pre="); log_hex8(sr06_pre);
    log_nl();
    hex_row("SR ", 0x00, 0x20, seq_r);
    hex_row("CR ", 0x00, 0x30, crtc_r);   /* std 00-18 + Cirrus ext + CR27 id */
    hex_row("GR ", 0x00, 0x20, gr_r);
    hex_row("AR ", 0x00, 0x15, ar_r);
}

/* ---- main ---- */

static unsigned int g_modes[64];
static unsigned int g_nmodes;

/* AX=4F<fn>h BL/CX/DX as given, ES:DI=buf — «does the ROM answer this VBE
 * function, and with what» (AX back, BX into *bxo).  Probed: the functions past
 * VBE 1.2 (09 palette · 0A PM interface · 0B), the separate specs (10 VBE/PM ·
 * 15 VBE/DDC, incl. reading EDID block 0), and one number no spec defines (20)
 * — the ROM's own «not supported» answer.  §rom-size: the open VBIOS keeps only
 * what the card ROM answers, and answers it the same way. */
extern unsigned int vbe_probe(unsigned int ax, unsigned int bx, unsigned int cx,
                              unsigned int dx, void __near *buf,
                              unsigned int __near *bxo);
#pragma aux vbe_probe = \
    "push es"               \
    "push ds"               \
    "pop es"                \
    "push si"               \
    "int 10h"               \
    "pop si"                \
    "mov [si], bx"          \
    "pop es"                \
    parm [ax] [bx] [cx] [dx] [di] [si] value [ax] modify [bx cx dx];

static unsigned char g_pbuf[256];
static unsigned int g_pbx;

static void probe(const char *name, unsigned int ax, unsigned int bx,
                  unsigned int cx, unsigned int dx)
{
    unsigned int i, rc;
    for (i = 0; i < 8; i++) g_pbuf[i] = 0xEE;
    g_pbx = 0xEEEE;
    rc = vbe_probe(ax, bx, cx, dx, g_pbuf, &g_pbx);
    say(TAG); say("probe "); say(name); say(" ax="); log_hex16(rc);
    say(" bx="); log_hex16(g_pbx); say(" buf=");
    for (i = 0; i < 8; i++) log_hex8(g_pbuf[i]);
    log_nl();
}

static void probe_all(void)
{
    int10_set_mode(0x03);
    probe("4F03", 0x4F03u, 0, 0, 0);
    probe("4F09/01", 0x4F09u, 0x0001u, 1, 0);
    probe("4F0A/00", 0x4F0Au, 0, 0, 0);
    probe("4F0B/00", 0x4F0Bu, 0, 0, 0);
    probe("4F10/00", 0x4F10u, 0, 0, 0);
    probe("4F15/00", 0x4F15u, 0, 0, 0);
    probe("4F15/01", 0x4F15u, 0x0001u, 0, 0);
    probe("4F20", 0x4F20u, 0, 0, 0);
}

/* ---- §vbios-hc: the int10 services the open VBIOS hands to the VMM ----
 * DAC block set/read (1012h/1017h), grey-scale summing (101Bh) and the video
 * state save/restore (1C00h-02h).  Every byte they produce is printed, so a
 * dump of the ROM before and after the move must agree to the byte. */
static unsigned char g_sr[2048];

static void dump_bytes(const char *name, const unsigned char *p, unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++) {
        if ((i & 15) == 0) { say(TAG); say(name); say(" "); log_hex16(i); say(":"); }
        say(" "); log_hex8(p[i]);
        if ((i & 15) == 15 || i + 1 == n) log_nl();
    }
}

static void int10x(unsigned int ax, unsigned int bx, unsigned int cx,
                   unsigned int dx, void __near *buf, union REGS *out)
{
    union REGS r;
    struct SREGS sr;
    segread(&sr);
    sr.es = sr.ds;
    r.w.ax = ax; r.w.bx = bx; r.w.cx = cx; r.w.dx = dx;
    if (buf) { if (ax == 0x1C01u || ax == 0x1C02u) r.w.bx = (unsigned int)buf;
               else r.w.dx = (unsigned int)buf; }
    int86x(0x10, &r, out, &sr);
}

static void svc_tests(void)
{
    union REGS o;
    unsigned int i;

    int10_set_mode(0x03);
    for (i = 0; i < 96; i++) g_sr[i] = (unsigned char)((i * 7 + 3) & 0x3F);
    int10x(0x1012u, 0x10, 32, 0, g_sr, &o);                    /* set 32 entries @10h */
    for (i = 0; i < 768; i++) g_sr[i] = 0xEE;
    int10x(0x1017u, 0, 256, 0, g_sr, &o);                      /* read all 256 */
    dump_bytes("dac", g_sr, 768);
    int10x(0x101Bu, 0x10, 16, 0, 0, &o);                       /* grey 10h-1Fh */
    for (i = 0; i < 96; i++) g_sr[i] = 0xEE;
    int10x(0x1017u, 0x10, 32, 0, g_sr, &o);
    dump_bytes("grey", g_sr, 96);

    int10x(0x1C00u, 0, 7, 0, 0, &o);
    say(TAG); say("1C00 ax="); log_hex16(o.w.ax); say(" bx="); log_hex16(o.w.bx); log_nl();
    for (i = 0; i < sizeof(g_sr); i++) g_sr[i] = 0xEE;
    int10x(0x1C01u, 0, 7, 0, g_sr, &o);
    say(TAG); say("1C01 ax="); log_hex16(o.w.ax); log_nl();
    dump_bytes("save", g_sr, 1024);

    int10_set_mode(0x13);                                      /* disturb everything */
    int10x(0x1C02u, 0, 7, 0, g_sr, &o);
    say(TAG); say("1C02 ax="); log_hex16(o.w.ax); log_nl();
    say(TAG); say("after 1C02 (mode 03 state restored over mode 13)"); log_nl();
    dump_regs();
    for (i = 0; i < 96; i++) g_sr[i] = 0xEE;
    int10x(0x1017u, 0x10, 32, 0, g_sr, &o);
    dump_bytes("dac-after", g_sr, 96);
}

int main(void)
{
    unsigned int rc, i;

    say(TAG); say("begin"); log_nl();

    /* Chip identity.  CR27 is the Cirrus chip ID (read-only); SR17 carries
     * the bus/config strap and SR0F/SR15 the memory size the ROM sizes the
     * card from — all three decide what a replacement BIOS may assume. */
    cirrus_unlock();
    say(TAG); say("id CR27="); log_hex8(crtc_r(0x27));
    say(" SR0F="); log_hex8(seq_r(0x0F));
    say(" SR15="); log_hex8(seq_r(0x15));
    say(" SR17="); log_hex8(seq_r(0x17));
    log_nl();

    /* ---- 4F00 controller info ---- */
    g_vib[0] = 'V'; g_vib[1] = 'B'; g_vib[2] = 'E'; g_vib[3] = '2';
    rc = vbe_ctrl_info(g_vib);
    say(TAG); say("4F00 rc="); log_hex16(rc); log_nl();
    if (rc == 0x004Fu) {
        unsigned int ml_off = (unsigned int)g_vib[0x0E]
                            | ((unsigned int)g_vib[0x0F] << 8);
        unsigned int ml_seg = (unsigned int)g_vib[0x10]
                            | ((unsigned int)g_vib[0x11] << 8);
        unsigned int far *ml = (unsigned int far *)MK_FP(ml_seg, ml_off);
        say(TAG); say("ver="); log_hex8(g_vib[5]); log_hex8(g_vib[4]);
        say(" caps="); log_hex8(g_vib[0x0A]);
        say(" totmem64k="); log_hex16((unsigned int)g_vib[0x12]
                                     | ((unsigned int)g_vib[0x13] << 8));
        log_nl();
        say(TAG); say("modes:");
        g_nmodes = 0;
        while (g_nmodes < 64u && *ml != 0xFFFFu) {
            g_modes[g_nmodes++] = *ml++;
            log_char(' ');
            log_hex16(g_modes[g_nmodes - 1]);
        }
        log_nl();
    }

    /* ---- per-mode: 4F01 info ---- */
    for (i = 0; i < g_nmodes; i++) {
        unsigned int m = g_modes[i];
        rc = vbe_mode_info(m, g_mib);
        say(TAG); say("mib mode="); log_hex16(m);
        say(" rc="); log_hex16(rc);
        if (rc == 0x004Fu) {
            say(" attr="); log_hex16((unsigned int)g_mib[0]
                                    | ((unsigned int)g_mib[1] << 8));
            say(" winA="); log_hex8(g_mib[2]);
            say(" gran="); log_hex16((unsigned int)g_mib[4]
                                    | ((unsigned int)g_mib[5] << 8));
            say(" wsz="); log_hex16((unsigned int)g_mib[6]
                                   | ((unsigned int)g_mib[7] << 8));
            say(" segA="); log_hex16((unsigned int)g_mib[8]
                                    | ((unsigned int)g_mib[9] << 8));
            say(" pitch="); log_hex16((unsigned int)g_mib[0x10]
                                     | ((unsigned int)g_mib[0x11] << 8));
            say(" res="); log_hex16((unsigned int)g_mib[0x12]
                                   | ((unsigned int)g_mib[0x13] << 8));
            say("x"); log_hex16((unsigned int)g_mib[0x14]
                               | ((unsigned int)g_mib[0x15] << 8));
            say(" bpp="); log_hex8(g_mib[0x19]);
            say(" banks="); log_hex8(g_mib[0x1A]);
            say(" mm="); log_hex8(g_mib[0x1B]);
            say(" phys=");
            log_hex32(((unsigned long)g_mib[0x2B] << 24)
                    | ((unsigned long)g_mib[0x2A] << 16)
                    | ((unsigned long)g_mib[0x29] << 8)
                    |  (unsigned long)g_mib[0x28]);
        }
        log_nl();
    }

    /* ---- per-mode: 4F02 set + full register dump ----
     * Bit 15 clear = clear display memory, which is how the drivers these
     * tables serve actually enter the mode. */
    for (i = 0; i < g_nmodes; i++) {
        unsigned int m = g_modes[i];
        rc = vbe_set_mode(m);
        say(TAG); say("set mode="); log_hex16(m);
        say(" rc="); log_hex16(rc); log_nl();
        if (rc == 0x004Fu)
            dump_regs();
    }

    /* ---- native Cirrus mode-number probe (INT10 AH=00, AL=0x20-0x7F) ----
     * AH=00 returns no status, so "mode exists" is detected as a register
     * signature change against a mode-3 baseline.  clext's table claims
     * native numbers (0x5e/0x5f/0x60/0x64...) next to every VESA number and
     * answers AH=00 on them; whether the real ROM answers the SAME set is a
     * fact, not something to inherit from QEMU's table. */
    {
        unsigned char al;
        unsigned char b01, b12, b13, bs7, bhd;
        int10_set_mode(0x03);
        cirrus_unlock();
        b01 = crtc_r(0x01); b12 = crtc_r(0x12); b13 = crtc_r(0x13);
        bs7 = seq_r(0x07);  bhd = hdr_r();
        for (al = 0x20; al < 0x80u; al++) {
            unsigned char c01, c07, c12, c13, cs7, chd, cs1, c1b;
            int10_set_mode(al);
            cirrus_unlock();
            c01 = crtc_r(0x01); c07 = crtc_r(0x07); c12 = crtc_r(0x12);
            c13 = crtc_r(0x13); c1b = crtc_r(0x1B);
            cs1 = seq_r(0x01);  cs7 = seq_r(0x07);  chd = hdr_r();
            if (c01 != b01 || c12 != b12 || c13 != b13
                || cs7 != bs7 || chd != bhd) {
                say(TAG); say("native al="); log_hex8(al);
                say(" CR01="); log_hex8(c01);
                say(" CR07="); log_hex8(c07);
                say(" CR12="); log_hex8(c12);
                say(" CR13="); log_hex8(c13);
                say(" CR1B="); log_hex8(c1b);
                say(" SR01="); log_hex8(cs1);
                say(" SR07="); log_hex8(cs7);
                say(" HDR="); log_hex8(chd);
                say(" MISC="); log_hex8(in_byte(0x3CC));
                log_nl();
            }
            int10_set_mode(0x03);
        }
    }

    /* ---- legacy switchback targets ---- */
    int10_set_mode(0x03);
    say(TAG); say("set mode=0003 (legacy)"); log_nl();
    dump_regs();
    int10_set_mode(0x12);
    say(TAG); say("set mode=0012 (legacy)"); log_nl();
    dump_regs();
    int10_set_mode(0x13);
    say(TAG); say("set mode=0013 (legacy)"); log_nl();
    dump_regs();

    int10_set_mode(0x03);
    probe_all();
    svc_tests();
    int10_set_mode(0x03);

    say(TAG); say("end"); log_nl();
    return 0;
}
