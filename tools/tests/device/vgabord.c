/*
 * tools/tests/device/vgabord.c — overscan (border) geometry, per mode (§border-edge).
 *
 * The border is what the CRT scans between BLANK and display enable, so its four
 * widths follow from the CRTC alone:
 *   vertical   first blank line = CR15 + 1        (DB014-B 8436 · DB019-B 8541: register = line - 1)
 *              last  blank line = CR16            (3dfx Voodoo3 spec 1894: end = (start line - 1) + width)
 *              -> bottom = CR15 + 1 - displayed,  top  = total - 1 - (line matching CR16)
 *   horizontal the same with CR02 / CR03+CR05, in characters.
 * Check: 640x480 (CR12 479, CR15 487, CR16 04, total 525) -> 8 / 8 lines, 8 / 8 dots.
 *
 * Every row prints what the unit tester reports (image · whole raster · image
 * origin), the four widths, the widths the registers ask for, and CRCs of the
 * four strips (a solid colour, so equal sizes give equal CRCs on both axes).
 * Needs overscan = on (86run.sh hands it to 86Box's enable_overscan).
 */
#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VGABORD] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void set_mode(unsigned char mode);
#pragma aux set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
extern unsigned int vbe_mode(unsigned int mode);
#pragma aux vbe_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

static char rep[8192];
static unsigned int rep_n;
static void emit(char c) { log_char(c); if (rep_n < sizeof(rep) - 1) rep[rep_n++] = c; }
static void say(const char *s) { while (*s) emit(*s++); }
static void hex(unsigned long v, unsigned int n)
{ static const char h[] = "0123456789ABCDEF"; while (n--) emit(h[(unsigned int)((v >> (n * 4)) & 15)]); }
static void dec(int v)
{
    char b[8]; int n = 0; unsigned int u;
    if (v < 0) { emit('-'); u = (unsigned int)-v; } else u = (unsigned int)v;
    do { b[n++] = (char)('0' + u % 10u); u /= 10u; } while (u);
    while (n--) emit(b[n]);
}
static void four(const char *k, int l, int r, int t, int b)
{ say(k); dec(l); emit(','); dec(r); emit(','); dec(t); emit(','); dec(b); }

static unsigned int crtc;
static unsigned char cr(unsigned char i) { out_byte(crtc, i); return in_byte(crtc + 1); }
static void cw(unsigned char i, unsigned char v) { out_byte(crtc, i); out_byte(crtc + 1, v); }

static unsigned int n_pass, n_fail;

static void row(const char *name)
{
    unsigned int d[6], cw8, i;
    int htot, hdisp, hbs, hbe, vtot, vdisp, vbs, vbe, el, er, et, eb, l, r, t, b;
    unsigned char c7, c9;
    unsigned long crc;

    out_byte(0x3C8, 1); out_byte(0x3C9, 63); out_byte(0x3C9, 0); out_byte(0x3C9, 63);
    (void)in_byte(crtc + 6);
    out_byte(0x3C0, 0x11); out_byte(0x3C0, 1);
    (void)in_byte(crtc + 6);
    out_byte(0x3C0, 0x20);
    ut_settle(12);

    say(name);
    if (!ut_capture(0x01, d)) { say(" FAIL capture\n"); n_fail++; return; }
    c7 = cr(7); c9 = cr(9);
    htot  = cr(0) + 5;  hdisp = cr(1) + 1;  hbs = cr(2);
    vtot  = (cr(6) | ((c7 & 1) << 8) | ((c7 & 0x20) << 4)) + 2;
    vdisp = (cr(0x12) | ((c7 & 2) << 7) | ((c7 & 0x40) << 3)) + 1;
    vbs   = cr(0x15) | ((c7 & 8) << 5) | ((c9 & 0x20) << 4);
    hbe   = (cr(3) & 0x1F) | ((cr(5) & 0x80) >> 2);
    hbe   = hbs + ((hbe - hbs) & 0x3F);
    vbe   = vbs + 2 + (((cr(0x16) & 0x7F) - vbs - 2) & 0x7F);
    cw8   = d[0] / (unsigned int)hdisp;             /* raster dots per character */
    er = hbs + 1 > hdisp ? (hbs + 1 - hdisp) * (int)cw8 : 0;
    el = htot - 1 > hbe  ? (htot - 1 - hbe) * (int)cw8  : 0;
    i  = d[1] / (unsigned int)vdisp;                /* 2 when interlaced: the CRTC counts one field */
    eb = vbs + 1 > vdisp ? (vbs + 1 - vdisp) * (int)i : 0;
    et = vtot - 1 > vbe  ? (vtot - 1 - vbe) * (int)i  : 0;
    l = (int)d[4]; r = (int)(d[2] - d[0]) - l;
    t = (int)d[5]; b = (int)(d[3] - d[1]) - t;

    if (l == el && r == er && t == et && b == eb) { say(" PASS"); n_pass++; }
    else { say(" FAIL"); n_fail++; }
    say(" img="); dec((int)d[0]); emit('x'); dec((int)d[1]);
    say(" over="); dec((int)d[2]); emit('x'); dec((int)d[3]);
    four(" lrtb=", l, r, t, b); four(" want=", el, er, et, eb);
    say(" crc=");
    for (i = 0; i < 4u; i++) {
        unsigned int w = i < 2u ? (unsigned int)(i ? r : l) : d[0];
        unsigned int h = i < 2u ? d[1] : (unsigned int)(i == 2u ? t : b);
        int x = i == 0 ? -l : i == 1u ? (int)d[0] : 0;
        int y = i == 2u ? -t : i == 3u ? (int)d[1] : 0;
        if (i) emit('/');
        if ((int)w <= 0 || (int)h <= 0) emit('-');
        else if (ut_crc(w, h, x, y, &crc)) hex(crc, 8);
        else emit('?');
    }
    say(" cr0-3,5,6,7,9,12,15,16,1b,33=");
    { static const unsigned char q[] = { 0,1,2,3,5,6,7,9,0x12,0x15,0x16,0x1B,0x33 };
      for (i = 0; i < sizeof q; i++) hex(cr(q[i]), 2); }
    emit('\n');
}

static void bios(const char *n, unsigned char m) { set_mode(m); crtc = (in_byte(0x3CC) & 1) ? 0x3D4 : 0x3B4; row(n); }
static void vesa(const char *n, unsigned int m)
{ if (vbe_mode(m) != 0x004F) { say(n); say(" SKIP no mode\n"); return; } crtc = 0x3D4; row(n); }

/* §border-color — on a still picture, change ONLY the border colour: every change must reach the screen, and stay when the
 * picture is then drawn again (a frame that only repainted the border used to be dropped, and the other buffers of the
 * rotation kept the old colour).  Judged by the top strip: its CRC follows the colour alone, so colour k must give the same
 * number each time and colours must differ. */
static void still(const char *name, unsigned char mode)
{
    unsigned int d[6], i, k, bad = 0, first = 0;
    unsigned long c, ref[2];
    unsigned char __far *v = (unsigned char __far *)MK_FP(0xA000, 0);
    set_mode(mode); crtc = 0x3D4;
    out_byte(0x3C8, 1); out_byte(0x3C9, 63); out_byte(0x3C9, 0); out_byte(0x3C9, 63);
    out_byte(0x3C9, 0); out_byte(0x3C9, 63); out_byte(0x3C9, 0);
    ref[0] = ref[1] = 0;
    for (i = 0; i < 24u; i++) {
        k = i & 1u;
        (void)in_byte(0x3DA); out_byte(0x3C0, 0x11); out_byte(0x3C0, (unsigned char)(1u + k));
        (void)in_byte(0x3DA); out_byte(0x3C0, 0x20);
        ut_settle(8);
        if (i >= 12u) { v[i] ^= 0x0F; ut_settle(1u + i % 5u); }      /* second half: then a redraw or few */
        if (!ut_capture(0x01, d) || !d[5] || !ut_crc(d[0], d[5], 0, -(int)d[5], &c)) { bad = 99u; break; }
        if (i < 2u) ref[k] = c;
        else if (c != ref[k]) { if (!bad) first = i; bad++; }
    }
    if (ref[0] == ref[1]) bad += 50u;
    say(name);
    if (!bad) { say(" PASS"); n_pass++; }
    else { say(" FAIL bad="); dec((int)bad); say(" first="); dec((int)first); n_fail++; }
    say(" crc="); hex(ref[0], 8); emit('/'); hex(ref[1], 8); emit('\n');
}

int main(void)
{
    unsigned int i, h;
    say(TAG "begin\n");
    if (!ut_arm()) say(TAG "SKIP unit tester absent\n");
    else {
        bios("m03", 0x03); bios("m0D", 0x0D); bios("m10", 0x10); bios("m12", 0x12); bios("m13", 0x13);
        /* one edge moved at a time, from 640x480 */
        set_mode(0x12); crtc = 0x3D4; cw(0x11, (unsigned char)(cr(0x11) & 0x7F)); cw(0x15, (unsigned char)(cr(0x15) + 3)); row("m12_cr15+3");
        set_mode(0x12); cw(0x11, (unsigned char)(cr(0x11) & 0x7F)); cw(0x16, (unsigned char)(cr(0x16) - 2)); row("m12_cr16-2");
        set_mode(0x12); cw(0x11, (unsigned char)(cr(0x11) & 0x7F)); cw(0x02, (unsigned char)(cr(0x02) + 1)); row("m12_cr02+1");
        set_mode(0x12); cw(0x11, (unsigned char)(cr(0x11) & 0x7F)); cw(0x03, (unsigned char)(cr(0x03) - 1)); row("m12_cr03-1");
        vesa("v101", 0x101); vesa("v103", 0x103); vesa("v105", 0x105);
        still("still_m13", 0x13); still("still_m12", 0x12); still("still_m0D", 0x0D);
        set_mode(0x03);
    }
    say(TAG "pass="); dec((int)n_pass); say(" fail="); dec((int)n_fail); emit('\n');
    for (i = 0; i < rep_n; i++) { if (rep[i] == '\n') dos_putch('\r'); dos_putch(rep[i]); }
    h = report_to_file("C:\\VGAREP.TXT", rep, rep_n);
    (void)h;
    log_str(TAG "] end\n");           /* after the close: verify-vga.sh stops our axis on this line */
    return 0;
}
