/*
 * tools/tests/device/s3vdump.c
 *
 * S3 ViRGE VBIOS register-programming extractor — the fact-gathering pass
 * for the open S3 VBIOS (vgasrc s3virge backend).  Runs under the REAL
 * 86c375 VBIOS (dev-only embed) and dumps, per video mode, the complete
 * register file the VBIOS programmed:
 *
 *   - VBE 4F00 controller info: version, total memory, full mode list
 *   - VBE 4F01 per mode: attrs, window gran/size, pitch, geometry, bpp,
 *     memory model, PhysBasePtr
 *   - VBE 4F02 per mode, then the register file:
 *       MISC (3CC) / SR 00-1F / CR 00-18 / CR 30-70 (S3 ext) / GR 00-08 /
 *       AR 00-14
 *   - Legacy INT10 modes 03h / 12h / 13h with the same register dump
 *     (the mode-switchback targets)
 *
 * Register VALUES are facts about the hardware programming model — the
 * output feeds our own mode tables; no VBIOS code is copied.
 *
 * Run (our axis, real-VBIOS build):
 *   make build/fixtures/installed-s3vdump.img
 *   tools/prun.sh start experiments/ini/video/s3vdump.ini      ; read the 0xE9 log
 * The same .COM runs on 86Box (86run.sh) for cross-checking.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[S3VD] "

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
static void crtc_w(unsigned char idx, unsigned char val)
{
    out_byte(0x3D4, idx);
    out_byte(0x3D5, val);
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
    in_byte(0x3DA);              /* reset flip-flop */
    out_byte(0x3C0, idx);        /* index, PAS=0 (display off during read) */
    v = in_byte(0x3C1);
    in_byte(0x3DA);
    out_byte(0x3C0, 0x20);       /* re-enable display */
    return v;
}

static void s3_unlock(void)
{
    crtc_w(0x38, 0x48);          /* CR2D-3F unlock */
    crtc_w(0x39, 0xA5);          /* CR40-6F unlock */
    seq_w(0x08, 0x06);           /* SR09-1C unlock */
}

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
    s3_unlock();
    say(TAG); say("MISC="); log_hex8(in_byte(0x3CC)); log_nl();
    hex_row("SR ", 0x00, 0x20, seq_r);
    hex_row("CR ", 0x00, 0x19, crtc_r);
    hex_row("CX ", 0x30, 0x41, crtc_r);   /* S3 ext 0x30-0x70 */
    hex_row("GR ", 0x00, 0x09, gr_r);
    hex_row("AR ", 0x00, 0x15, ar_r);
}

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

/* ---- §s3-dpms: VBE/PM 4F10 BL=01 «set power state» — which registers the
 * card ROM writes for each state (BH 01 standby · 02 suspend · 04 off · 00 on),
 * and what 4F10 BL=02 reads back.  The full register file is dumped after each
 * set, so the diff against the «on» dump is the ROM's whole DPMS programming.
 * mode < 0x100 = legacy INT10 mode, else a VBE mode. */
static void pm_pass(unsigned int mode)
{
    static const unsigned char st[5] = { 0x00, 0x01, 0x02, 0x04, 0x00 };
    unsigned int i;
    if (mode < 0x100u) int10_set_mode((unsigned char)mode);
    else vbe_set_mode(mode);
    for (i = 0; i < 5; i++) {
        probe("4F10/01", 0x4F10u, (unsigned int)(st[i] << 8) | 0x01u, 0, 0);
        probe("4F10/02", 0x4F10u, 0x0002u, 0, 0);
        say(TAG); say("pm mode="); log_hex16(mode); say(" bh="); log_hex8(st[i]); log_nl();
        dump_regs();
    }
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

/* ---- main ---- */

static unsigned int g_modes[64];
static unsigned int g_nmodes;

int main(void)
{
    unsigned int rc, i;

    say(TAG); say("begin"); log_nl();

    /* Chip identity (needs the unlock — power-on state is locked). */
    s3_unlock();
    say(TAG); say("id CR2D="); log_hex8(crtc_r(0x2D));
    say(" CR2E="); log_hex8(crtc_r(0x2E));
    say(" CR2F="); log_hex8(crtc_r(0x2F));
    say(" CR30="); log_hex8(crtc_r(0x30));
    say(" CR36="); log_hex8(crtc_r(0x36));
    say(" CR37="); log_hex8(crtc_r(0x37));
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

    /* ---- per-mode: 4F02 set + full register dump ---- */
    for (i = 0; i < g_nmodes; i++) {
        unsigned int m = g_modes[i];
        rc = vbe_set_mode(m);
        say(TAG); say("set mode="); log_hex16(m);
        say(" rc="); log_hex16(rc); log_nl();
        if (rc == 0x004Fu)
            dump_regs();
    }

    /* ---- UNADVERTISED VBE mode probe (4F01/4F02 outside the 4F00 list) ----
     *
     * The mode LIST is not the mode SET.  This ROM answers OEM numbers it
     * never puts in 4F00's list, and drivers written for the chip call them by
     * number: measured 2026-08-01, the Windows 3.1 S3 driver enters 1152x864
     * with 4F02 BX=0x8207 — mode 0x207, which appears nowhere in the list this
     * program printed above.  A replacement VBIOS built only from the
     * advertised list therefore refuses the mode, and the driver leaves the
     * card wherever its failed attempt left it (measured: a garbled 720x400).
     *
     * So sweep the whole VBE number space and let the ROM say what it has.
     * 4F01 is the existence test (cheap, no mode change); a mode it answers
     * gets the same 4F02-and-dump treatment as an advertised one, so the
     * generator cannot tell them apart and neither can the table. */
    {
        unsigned int m;
        for (m = 0x100u; m <= 0x2FFu; m++) {
            unsigned int j, known = 0;
            for (j = 0; j < g_nmodes; j++)
                if (g_modes[j] == m) { known = 1; break; }
            if (known)
                continue;
            if (vbe_mode_info(m, g_mib) != 0x004Fu)
                continue;
            say(TAG); say("mib mode="); log_hex16(m);
            say(" rc="); log_hex16(0x004Fu);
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
            log_nl();

            rc = vbe_set_mode(m);
            say(TAG); say("set mode="); log_hex16(m);
            say(" rc="); log_hex16(rc); log_nl();
            if (rc == 0x004Fu)
                dump_regs();
            int10_set_mode(0x03);
        }
    }

    /* ---- native S3 mode-number probe (INT10 AH=00, AL=0x20-0x7F) ----
     * AH=00 returns no status; detect "mode exists" by register signature
     * change against a mode-3 baseline.  The real VBIOS's native numbers
     * are what era software (S3-aware games, drivers' DOS boxes) may call
     * with AH=00, so the replacement VBIOS should answer the same ones.
     *
     * ★AND THE SIGNATURE ALONE IS NOT ENOUGH.  It was, for as long as every
     * native number turned out to be an alias of a VESA mode whose full
     * register file the pass above already recorded — the generator matches
     * them by signature and reuses that file.  The ones that match NOTHING
     * are the ones that need their own table, and for those a nine-register
     * signature cannot build one.  Measured 2026-08-01: the Windows 3.1 S3
     * driver reaches 1152x864 through native 0x4E, which has no VESA number
     * on this ROM at all, and a VBIOS without it puts the card in a state
     * that ends as a garbled 720x400 screen.
     *
     * So dump the WHOLE file for every native mode that exists, exactly as
     * the VESA pass does, under a header the generator parses the same way.
     * The cost is ~30 more register dumps in a log that is read by machine. */
    {
        unsigned char al;
        unsigned char b01, b12, b13, b3a, b67;
        int10_set_mode(0x03);
        s3_unlock();
        b01 = crtc_r(0x01); b12 = crtc_r(0x12); b13 = crtc_r(0x13);
        b3a = crtc_r(0x3A); b67 = crtc_r(0x67);
        for (al = 0x20; al < 0x80u; al++) {
            unsigned char c01, c07, c12, c13, c3a, c67, c31, cs1;
            int10_set_mode(al);
            s3_unlock();
            c01 = crtc_r(0x01); c07 = crtc_r(0x07); c12 = crtc_r(0x12);
            c13 = crtc_r(0x13); c3a = crtc_r(0x3A); c67 = crtc_r(0x67);
            c31 = crtc_r(0x31); cs1 = seq_r(0x01);
            if (c01 != b01 || c12 != b12 || c13 != b13
                || c3a != b3a || c67 != b67) {
                say(TAG); say("native al="); log_hex8(al);
                say(" CR01="); log_hex8(c01);
                say(" CR07="); log_hex8(c07);
                say(" CR12="); log_hex8(c12);
                say(" CR13="); log_hex8(c13);
                say(" CR31="); log_hex8(c31);
                say(" CR3A="); log_hex8(c3a);
                say(" CR67="); log_hex8(c67);
                say(" SR01="); log_hex8(cs1);
                say(" MISC="); log_hex8(in_byte(0x3CC));
                log_nl();
                /* Re-enter it cleanly (the reads above left the file
                 * unlocked but touched nothing) and dump everything. */
                say(TAG); say("set mode=00"); log_hex8(al);
                say(" (native)"); log_nl();
                dump_regs();
            }
            int10_set_mode(0x03);
        }
    }

    /* ---- refresh variants (§refresh) ----
     *
     * The ROM picks each mode's CRTC/PLL timing from a per-resolution 3-bit
     * index it reads out of CR41/CR52 at mode set (86c764x1 c000:10c9): 640 =
     * CR52[6:4] · 800 = CR52[7] | CR41[1:0]<<1 · 1024 = CR41[4:2] · 1280 =
     * CR41[7:5], taking the highest table entry whose index is <= the one
     * asked for.  The passes above ran with CR41 = CR52 = 0 (its POST clears
     * them), so they recorded only the base timing — 87 Hz INTERLACED for
     * 1024x768.  Put the same k in every field, k = 0..6, and dump every mode
     * 4F01 answers (advertised AND the unadvertised OEM numbers — the Windows
     * 3.1 driver calls those by number): that covers every entry of every list.
     * k = 0 is dumped again here so each variant has a baseline taken in the
     * same run — the generator stores a variant as its difference from it. */
    {
        unsigned int k, m;
        for (k = 0; k <= 6; k++) {
            unsigned char c52 = (unsigned char)(((k & 7) << 4) | ((k & 1) << 7));
            unsigned char c41 = (unsigned char)(((k >> 1) & 3) | ((k & 7) << 2) | ((k & 7) << 5));
            for (m = 0x100u; m <= 0x2FFu; m++) {
                if (vbe_mode_info(m, g_mib) != 0x004Fu)
                    continue;
                int10_set_mode(0x03);
                s3_unlock();
                crtc_w(0x41, c41);
                crtc_w(0x52, c52);
                rc = vbe_set_mode(m);
                say(TAG); say("rset mode="); log_hex16(m);
                say(" k="); log_hex8((unsigned char)k);
                say(" CR41="); log_hex8(c41); say(" CR52="); log_hex8(c52);
                say(" rc="); log_hex16(rc); log_nl();
                if (rc == 0x004Fu)
                    dump_regs();
            }
        }
        int10_set_mode(0x03);
        s3_unlock();
        crtc_w(0x41, 0x00);
        crtc_w(0x52, 0x00);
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

    probe_all();
    svc_tests();
    pm_pass(0x0003u);
    pm_pass(0x0101u);
    int10_set_mode(0x03);

    say(TAG); say("end"); log_nl();
    return 0;
}
