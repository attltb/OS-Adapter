/*
 * tools/tests/device/cl46scn.c
 *
 * Cirrus Logic CL-GD5446 SCAN-OUT / CONTROL behaviour conformance — suite 4
 * of the Cirrus leg of the spec conformance track (docs/device/CONFORMANCE-
 * GD5446.md part A §7 clocks · §8 HW cursor · §9 SR7 LFB · §10 extended CRTC ·
 * §11 HDR pixel decode · §12 GRE/DPMS · §13 interrupts, and its «게스트 영향 순
 * 상위 10 공백» 1, 2, 5, 8, 10).  The readback suite (cl46rb) proves these
 * registers STORE; this one judges what they do to the PICTURE, the frame
 * period and the status the chip reports.
 *
 * The judge is the SPEC — CL-GD5446 Technical Reference Manual (1996-11,
 * docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt, "TRM NNNN" = a line there).
 * Never an emulator.  Pixels come from the 86Box Unit Tester (READ_RECT,
 * BGRX), so the same binary judges both axes.
 *
 * Row:  <id> PASS
 *       <id> FAIL x=<x> y=<y> got=BBGGRR want=BBGGRR nbad=<n>   (picture rows)
 *       <id> FAIL <key=value ...>                                (other rows)
 *       <id> SILENT <observation>  — the spec does not fix the result
 *
 * Colours.  No DAC curve enters a verdict.  Every expected colour is computed
 * from the TRM bit layout and compared on the bits every reading agrees on:
 *   - LUT colours (6-bit entries, TRM 13409-13411) on the TOP 6 bits of each
 *     gun (mask FCFCFC): v<<2, v<<2|v>>4 and round(v*255/63) = 4v + v/21 all
 *     have v in bits 7:2;
 *   - 5:5:5 / 5:6:5 direct colour on the top 5/6 bits (F8F8F8 / F8FCF8) — the
 *     5->8 expansion is not stated (Figures 9-7..9-10);
 *   - 3:3:2 on the top 3/3/2 bits (E0E0C0, Figure 9-5);
 *   - 8:8:8(:8) bytes go to the DACs unchanged (9.3.2.10-11): exact;
 *   - grey (9.3.2.2 «the byte is sent in parallel to all three DACs»): top 5.
 * The LUT is P(i) = (i&3F, ((i>>6)&3)*21, (i&3F)^2A) — never black, and
 * P(~i) = 63 - P(i) on every gun, so «the display background is inverted»
 * (TRM 16351) reads the same whether the pixel value or the DAC output is
 * inverted (255 - (4v+d) has 63-v in bits 7:2; same for 5/6-bit guns).
 *
 * VRAM.  Written through A0000 with the TRM's own single-page 16 KB banking
 * (SP_16K_Init / SP_16K_Set_Offset_Reg, TRM 16507-16540: GRB[5]=1, GRB[0]=0,
 * GR9 = (addr>>16)<<2) — the HW cursor lives in the top 16 KB of display memory
 * (SR13, TRM 11130), out of reach of the VBE 4 KB window.  Reaching the upper
 * 2 MB needs GR9[7] (Table 8-3 OFF[7] -> XMA[21] — the GR9/GRB texts disagree,
 * 11528 / 11651), so a write/read alias check runs first and rows that need it
 * go SILENT if it fails.  8-bpp VRAM content is a pure function of the address,
 * f8(a), so every picture of «what is at address a» is computable.
 *
 * Environment: the card's own VBIOS (video_bios = real) sets VBE 0x101
 * (640x480x8), 0x111 (640x480x16) and 0x112 (640x480x24) — fixture under
 * JEMMEX (V86): no flat addressing, no LGDT.  SR6 = 12h unlocks the
 * extensions after every mode set.  At the end INT 10h mode 3 and the rows
 * are replayed on the text screen.
 *
 * What is judged (and the TRM lines):
 *  1. HDR decode (§8.37 12630-12729, Table 9-8 13366-13392, 9.3.2.*):
 *     8 bpp 00h (LUT) · C8h grey · C9h 3:3:2 · C6h power-down DAC (12712, note
 *     c 12727-12729: IREF off -> black); 16 bpp, same VRAM: 80h Sierra · C0h
 *     5:5:5 (bit 15 = X, 13499-13500 — b15=1 pixels not judged) · C1h 5:6:5 ·
 *     D0h 5:5:5 + 256-colour mix (b4, 12685-12689, 13514-13549: b15=1 -> LUT
 *     entry = bits 7:0) · 4Ah clock-doubled 8 bpp with SR7=07h (12698, note a
 *     12722-12725: the 16-bit fetch goes through the LUT one byte at a time ->
 *     twice the pixels; Equation 9-1 13350 with PixelSize 1 places byte X at
 *     pixel X).  CAh SILENT: 13371/15857 call CAh the doubled mode, the HDR
 *     table (12716-12718: 1 1 1 0 1 X) calls it Reserved — no common reading.
 *     24 bpp C5h/SR7=5h and 32 bpp C5h/SR7=9h (SR7[3:1]=100, 13655-13658),
 *     pixels at Equation 9-1 (B,G,R[,A] from the lowest address).
 *  2. HW cursor (SR10-SR13 §8.7-8.10 10980-11136, §9.14.2 16339-16900):
 *     position = (X<<5)|10h / (Y<<5)|11h as one 16-bit OUT (11000, 16602-
 *     16612), 64x64 = 16 bytes per row, 8 of plane 0 then 8 of plane 1, MSB =
 *     leftmost (16552-16596, 16725-16745), 32x32 = 128 bytes plane 0 then 128
 *     plane 1, 4 bytes per row (the CODE, 16808-16818 — its comment 16793-16794
 *     repeats the 64x64 one and is not used), truth table plane0/plane1:
 *     00 transparent · 10 inverted · 01 extended entry 00h · 11 extended entry
 *     0Fh (16350-16354), extended entries through SR12[1] at 3C8 = 00h / 0Fh
 *     (11087-11092, 16618-16666) and NOT the display LUT entries 0/15, pattern
 *     0 at the top 16 KB (11130), SR12[0] off.
 *  3. Screen start A (Table 4-3 5501-5506, CR1B 12349-12370, CR1D 12492):
 *     the address unit is not stated anywhere, so it is MEASURED with CRD=1
 *     (1, 2, 4 or 8 bytes) and the high bits are judged in that unit; CR13 +
 *     CR1B[4] offset (Table 4-2 5494, 12346-12347) in the unit the VBIOS's own
 *     pitch/CR13 pair gives.  Interlace (CR1A[0]) SILENT — capture size rules
 *     are not spec.
 *  4. SR7[7:4] LFB (10645-10650, 13163-13166): LFB only — SILENT under V86.
 *  5. VCLK (SRB-SRE 10855-10883, SR1B-SR1E 11425-11444, Table 9-39 /
 *     Equations 9-6/9-7 15800-15843): period ratio between two programmed
 *     pairs of the VCLK MISC selects, f = 14.31818*N/(D*(P?2:1)), D 7 bits
 *     (b7-1) — pairs with D bit 5 (40) and D bit 6 (70).  MCLK as VCLK
 *     (SR1F[6], 11477-11486, Table 9-38 15783-15785, Equation 8-1 11490-11495):
 *     VCLK = MCLK = SR1F[5:0]*ref/8 and = MCLK/2 with SR1E[0].  ±3 %.
 *  6. GRE (§8.24 11800-11874): [2] / [1] put the DAC in power-down (11858-
 *     11868 — black, as HDR note c) · [4] (11821-11838, procedure followed):
 *     screen refresh disabled (black) and host access disabled — a VRAM write
 *     made while it is set is gone after power-up.  [3] not used.
 *  7. Vertical interrupt (CR11 6355-6362, FEAT[7] 4795-4808, §9.13 16164-
 *     16190): polled on 3C2 b7, GR17[2]=0 (16171-16173: INTR# held off) and
 *     the PCI line masked at the PIC.  CR11 b4=0 clears FEAT[7]; with b5=0
 *     b4=1 FEAT[7] stays 0 until the frame ends, sets, stays set, and clears
 *     on the b4=0 write.  Table 9-44 (16188-16190) names CR11[4] «Enable» and
 *     CR11[5] «Clear» — the opposite of the register page; only the states
 *     both make the same are judged (b5=0 b4=1 armed, b4=0 cleared); b5=1
 *     with b4=1 is SILENT (the page says only «INTR# never goes active»).
 *
 *   tools/verify-vga.sh cl46scn          (both axes)
 *   tools/verify-vga.sh --ours cl46scn   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46SCN] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F01h" "int 10h" "pop es" parm [cx] [di] value [ax] \
    modify [bx cx dx si di];

extern unsigned int vbe_ctl_info(void __near *buf);
#pragma aux vbe_ctl_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F00h" "int 10h" "pop es" parm [di] value [ax] \
    modify [bx cx dx si di];

#define SCR_W   640u
#define SCR_H   480u

/* ------------------------------------------------------------------ report */

static char line[200];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[6144];
static unsigned int scr_n;

static void emit(char c)
{
    if (line_n < sizeof line - 1) line[line_n++] = c;
    if (scr_n < sizeof scr) scr[scr_n++] = c;
    log_char(c);
    if (c == '\n') {
        if (rep_h > 4u) dos_write(rep_h, line, line_n);
        line_n = 0;
    }
}
static void say(const char *s) { while (*s) emit(*s++); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}
static void dec(unsigned long v)
{
    char b[11]; int n = 0;
    do { b[n++] = (char)('0' + (unsigned int)(v % 10UL)); v /= 10UL; } while (v);
    while (n) emit(b[--n]);
}
static void kv(const char *k, unsigned long v, unsigned int d)
{ say(k); emit('='); hex(v, d); emit(' '); }
/* 0x00RRGGBB printed as BBGGRR (BGRX order) */
static void bgr(unsigned long c)
{
    hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2);
}

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }

/* -------------------------------------------------------------- registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }

static void unlock(void) { sr_w(0x06, 0x12); }

/* Hidden DAC (TRM 12645-12649): four reads of 3C6, the next access is the HDR.
 * A 3C8 read first so a half-counted sequence cannot be left armed. */
static unsigned char hdr_rd(void)
{
    unsigned int i;
    (void)in_byte(0x3C8);
    for (i = 0; i < 4u; i++) (void)in_byte(0x3C6);
    return in_byte(0x3C6);
}
static void hdr_wr(unsigned char v)
{
    unsigned int i;
    (void)in_byte(0x3C8);
    for (i = 0; i < 4u; i++) (void)in_byte(0x3C6);
    out_byte(0x3C6, v);
    (void)in_byte(0x3C8);
}

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

/* Latch reads must survive the optimiser: Watcom drops a discarded read even
 * through a volatile pointer. */
volatile unsigned char g_sink;

/* ------------------------------------------------- PCI mechanism #1 (32-bit) */

unsigned long g_v32;
extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

static unsigned long pci_addr;
static unsigned long pci_r32(unsigned int off)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC);
    return g_v32;
}
static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        if (pci_r32(0) == 0x00B81013UL) return 1;
    }
    pci_addr = 0;
    return 0;
}

/* --------------------------------------- VRAM: single-page 16 KB banking */

static unsigned long g_vram = 0x200000UL;   /* bytes, from AX=4F00h */
static unsigned long g_vmask = 0x1FFFFFUL;
static int g_hi_ok;                          /* upper 2 MB reachable (GR9[7]) */
static unsigned char grb0, gr9_0;
static unsigned int cur_bank = 0xFFFFu;

static void bank_init(void)
{
    grb0 = gr_r(0x0B); gr9_0 = gr_r(0x09);
    gr_w(0x0B, (unsigned char)((grb0 | 0x20) & ~0x01));   /* SP_16K_Init 16507-16518 */
    cur_bank = 0xFFFFu;
}
static void bank_done(void) { gr_w(0x09, gr9_0); gr_w(0x0B, grb0); cur_bank = 0xFFFFu; }
static void bank_sel(unsigned long a)
{
    unsigned int b = (unsigned int)(a >> 16);
    if (b != cur_bank) { gr_w(0x09, (unsigned char)(b << 2)); cur_bank = b; }
}
static void vput(unsigned long a, unsigned char v)
{
    bank_sel(a);
    *(unsigned char far *)MK_FP(0xA000, (unsigned int)a) = v;
}
static unsigned char vget(unsigned long a)
{
    bank_sel(a);
    g_sink = *(volatile unsigned char far *)MK_FP(0xA000, (unsigned int)a);
    return g_sink;
}

/* 8-bpp content: a pure function of the VRAM address, different under every
 * shift by 1/2/4/8 bytes and by 256K/512K/1M/2M. */
static unsigned char f8(unsigned long a)
{
    unsigned int lo = (unsigned int)a & 0xFFu;
    unsigned int hi = (unsigned int)(a >> 8);
    return (unsigned char)((lo + hi * 0x9Du + (hi >> 7) * 0x3Bu) & 0xFFu);
}
static void write_f8(unsigned long base, unsigned int pitch, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    unsigned long a;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            a = (base + (unsigned long)y * pitch + x) & g_vmask;
            vput(a, f8(a));
        }
}

/* ------------------------------------------------------------- colours */

static unsigned char pr(unsigned int i) { return (unsigned char)(i & 63u); }
static unsigned char pg(unsigned int i) { return (unsigned char)(((i >> 6) & 3u) * 21u); }
static unsigned char pb(unsigned int i) { return (unsigned char)((i & 63u) ^ 0x2Au); }
static unsigned long x6(unsigned int r, unsigned int g, unsigned int b)
{
    return ((unsigned long)(r << 2) << 16) | ((unsigned long)(g << 2) << 8) | (b << 2);
}
static unsigned long lut(unsigned int i) { i &= 0xFFu; return x6(pr(i), pg(i), pb(i)); }
static void load_lut(void)
{
    unsigned int i;
    (void)in_byte(0x3C8);                     /* HDR sequence disarmed: 3C6 = pixel mask */
    out_byte(0x3C6, 0xFF);
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, pr(i)); out_byte(0x3C9, pg(i)); out_byte(0x3C9, pb(i));
    }
}
static unsigned long x555(unsigned int v)
{
    return ((unsigned long)(((v >> 10) & 31u) << 3) << 16)
         | ((unsigned long)(((v >> 5) & 31u) << 3) << 8) | ((v & 31u) << 3);
}
static unsigned long x565(unsigned int v)
{
    return ((unsigned long)((v >> 11) << 3) << 16)
         | ((unsigned long)(((v >> 5) & 63u) << 2) << 8) | ((v & 31u) << 3);
}

/* 16-bpp test words: every bit varies, b15 set on about half the pixels. */
static unsigned int w16(unsigned int x, unsigned int y)
{ return (x * 1093u) ^ (y * 7919u) ^ 0x5A3Cu; }
/* 24/32-bpp test bytes, k = 0 B, 1 G, 2 R, 3 A */
static unsigned char t24(unsigned int x, unsigned int y, unsigned int k)
{ return (unsigned char)((x * 37u + y * 101u + k * 71u + x * y * 3u + 0x11u) & 0xFFu); }

/* ---------------------------------------------------------- picture model */

#define K_PAL8   1
#define K_GREY   2
#define K_332    3
#define K_BLACK  4
#define K_555    5
#define K_MIX    6
#define K_565    7
#define K_DBL8   8
#define K_24     9
#define K_32     10
#define K_CUR    11

#define M6  0xFCFCFCUL
#define M5  0xF8F8F8UL
#define M565 0xF8FCF8UL

static unsigned int g_kind;
static unsigned long g_base;            /* K_PAL8 family: displayed address of (0,0) */
static unsigned int g_pitch;            /* bytes per row, model and VRAM writes */

/* cursor model */
#define S_A8   0x21u
#define S_B8   0x42u
#define S_A16  0x4A69u
#define S_B16  0x9CD3u
static int g_con, g_c16;
static unsigned int g_cx, g_cy, g_cs;
static unsigned char cbg[3] = { 5, 40, 20 }, cfg[3] = { 60, 10, 50 };

static unsigned int ccode(unsigned int px, unsigned int py)
{ return ((px >> 1) + (py >> 3)) & 3u; }   /* b0 = plane 0, b1 = plane 1 */

static unsigned long want(unsigned int x, unsigned int y, unsigned long *m)
{
    unsigned long a;
    unsigned int b, w;
    *m = M6;
    switch (g_kind) {
    case K_PAL8: case K_GREY: case K_332:
        a = (g_base + (unsigned long)y * g_pitch + x) & g_vmask;
        b = f8(a);
        if (g_kind == K_PAL8) return lut(b);
        if (g_kind == K_GREY) { *m = M5; return ((unsigned long)b << 16) | ((unsigned long)b << 8) | b; }
        *m = 0xE0E0C0UL;
        return ((unsigned long)(b & 0xE0u) << 16) | ((unsigned long)((b << 3) & 0xE0u) << 8) | ((b << 6) & 0xC0u);
    case K_BLACK:
        *m = 0xFFFFFFUL; return 0;
    case K_555: case K_MIX: case K_565:
        w = w16(x, y);
        if (g_kind == K_565) { *m = M565; return x565(w); }
        if (w & 0x8000u) {
            if (g_kind == K_555) { *m = 0; return 0; }     /* bit 15 = X: not judged */
            return lut(w & 0xFFu);                          /* Figure 9-9 */
        }
        *m = M5; return x555(w);
    case K_DBL8:
        w = w16(x >> 1, y);
        return lut((x & 1u) ? (w >> 8) : (w & 0xFFu));
    case K_24: case K_32:
        *m = 0xFFFFFFUL;
        return ((unsigned long)t24(x, y, 2) << 16) | ((unsigned long)t24(x, y, 1) << 8) | t24(x, y, 0);
    case K_CUR: {
        unsigned long s, inv;
        unsigned int c;
        if (!g_c16) {
            b = (x & 1u) ? S_B8 : S_A8;
            s = lut(b); inv = lut(~b & 0xFFu);
        } else {
            w = (x & 1u) ? S_B16 : S_A16;
            s = x565(w); inv = x565(~w); *m = M565;
        }
        if (!g_con || x < g_cx || y < g_cy || x >= g_cx + g_cs || y >= g_cy + g_cs) return s;
        c = ccode(x - g_cx, y - g_cy);
        if (c == 0) return s;
        if (c == 1) return inv;
        *m = M6;
        return c == 2 ? x6(cbg[0], cbg[1], cbg[2]) : x6(cfg[0], cfg[1], cfg[2]);
    }
    }
    *m = 0; return 0;
}

/* ---------------------------------------------------------------- capture */

static unsigned char g_px[1024];        /* up to 2 rows of 128 pixels, BGRX */
static unsigned int dims[6];

static int grab(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    ut_settle(4);
    if (!ut_capture(0x01, dims)) return 0;
    return ut_read_rect(w, h, (int)x0, (int)y0);
}
static void grab_row(unsigned char *p, unsigned int w) { ut_read_bytes(p, w * 4u); }
static unsigned long got(const unsigned char *p, unsigned int i)
{
    return ((unsigned long)p[i * 4u + 2u] << 16)
         | ((unsigned long)p[i * 4u + 1u] << 8) | p[i * 4u];
}

static unsigned int g_dw, g_dh;         /* nonzero: dims the row requires */

/* Judge a w x h rectangle (w <= 128) against the model on one capture. */
static int judge(const char *id, unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y, n = 0, fx = 0, fy = 0;
    unsigned long g, wv, m, fg = 0, fw = 0;
    say(id);
    if (!grab(x0, y0, w, h)) { say(" FAIL capture\n"); n_fail++; g_dw = g_dh = 0; return 0; }
    if (g_dw && (dims[0] != g_dw || dims[1] != g_dh)) {
        say(" FAIL dims="); dec(dims[0]); emit('x'); dec(dims[1]);
        say(" want="); dec(g_dw); emit('x'); dec(g_dh); emit('\n');
        n_fail++; g_dw = g_dh = 0;
        return 0;
    }
    for (y = y0; y < y0 + h; y++) {
        grab_row(g_px, w);
        for (x = x0; x < x0 + w; x++) {
            g = got(g_px, x - x0); wv = want(x, y, &m);
            if (m && (g & m) != (wv & m)) {
                if (!n) { fx = x; fy = y; fg = g; fw = wv; }
                n++;
            }
        }
    }
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(fx); say(" y="); dec(fy);
        say(" got="); bgr(fg); say(" want="); bgr(fw);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_dw) { say(" dims="); dec(dims[0]); emit('x'); dec(dims[1]); }
    emit('\n');
    g_dw = g_dh = 0;
    return n == 0;
}
static void silent_px(const char *id, const char *what, unsigned int x, unsigned int y, unsigned int n)
{
    unsigned int i;
    r_silent(id); say(what);
    if (!grab(x, y, n, 1)) say(" capture-failed");
    else {
        grab_row(g_px, n);
        say(" dims="); dec(dims[0]); emit('x'); dec(dims[1]); emit(':');
        for (i = 0; i < n; i++) { emit(' '); bgr(got(g_px, i)); }
    }
    emit('\n');
}

/* ------------------------------------------------------------ mode set */

static unsigned char mi[256];
static unsigned char vi[512];

static int set_mode(unsigned int mode, const char *id)
{
    unsigned int rc = vbe_set_mode(mode);
    if (rc != 0x004Fu) { r_silent(id); kv("rc", rc, 4); say("(cases of this mode not run)\n"); return 0; }
    g_pitch = 0;
    if (vbe_mode_info(mode, mi) == 0x004Fu) g_pitch = mi[16] | (mi[17] << 8);
    unlock();
    bank_init();
    say(TAG); say("mode="); hex(mode, 4); say(" pitch="); dec(g_pitch);
    kv(" SR7", sr_r(0x07), 2); kv("HDR", hdr_rd(), 2); kv("GRB", grb0, 2);
    kv("CR13", crtc_r(0x13), 2); kv("CR1B", crtc_r(0x1B), 2); kv("CR1D", crtc_r(0x1D), 2);
    kv("MISC", in_byte(0x3CC), 2); emit('\n');
    return g_pitch != 0;
}

/* ================================================================== cases */

/* 1a. HDR in 8 bpp (VBE 0x101, SR7 = 01h as Table 9-8 lists for 00h/C8h/C9h). */
static void case_hdr8(void)
{
    unsigned char h0 = hdr_rd();
    write_f8(0, g_pitch, 64, 8);
    g_base = 0;
    g_kind = K_PAL8;  hdr_wr(0x00); judge("hdr_00_lut", 0, 0, 64, 8);
    g_kind = K_GREY;  hdr_wr(0xC8); judge("hdr_c8_grey", 0, 0, 64, 8);      /* 9.3.2.2 */
    g_kind = K_332;   hdr_wr(0xC9); judge("hdr_c9_332", 0, 0, 64, 8);       /* 9.3.2.3 */
    g_kind = K_BLACK; hdr_wr(0xC6); judge("hdr_c6_dac_off", 0, 0, 64, 8);   /* 12712, note c */
    hdr_wr(h0);
}

/* 3. Screen start A and offset extensions (8 bpp). */
static void start_set(unsigned long s)
{
    unsigned char c1b = crtc_r(0x1B), c1d = crtc_r(0x1D);
    crtc_w(0x0C, (unsigned char)(s >> 8));
    crtc_w(0x0D, (unsigned char)s);
    crtc_w(0x1B, (unsigned char)((c1b & ~0x0D) | ((s >> 16) & 1u) | (((s >> 17) & 3u) << 2)));
    crtc_w(0x1D, (unsigned char)((c1d & 0x7F) | (((s >> 19) & 1u) << 7)));
}
static void case_start(void)
{
    static const unsigned char us[4] = { 1, 2, 4, 8 };
    static const char *const nm[4] = { "start_b16", "start_b17", "start_b18", "start_b19" };
    unsigned char c0c = crtc_r(0x0C), c0d = crtc_r(0x0D), c13 = crtc_r(0x13);
    unsigned char c1b = crtc_r(0x1B), c1d = crtc_r(0x1D), c1a;
    unsigned int k, x, u = 0, pu;
    unsigned long base;

    if (c0c || c0d || (c1b & 0x0D) || (c1d & 0x80)) {
        r_silent("start_unit"); say("(VBIOS start address not 0: start rows not run)\n");
        return;
    }
    write_f8(0, g_pitch, 128, 2);
    start_set(1);
    if (!grab(0, 0, 64, 2)) { r_fail("start_unit"); say("capture\n"); start_set(0); return; }
    grab_row(g_px, 64); grab_row(g_px + 256, 64);
    for (k = 0; k < 4u && !u; k++) {
        unsigned long m;
        int ok = 1;
        g_kind = K_PAL8; g_base = us[k];
        for (x = 0; x < 64u && ok; x++) {
            if ((got(g_px, x) & M6) != (want(x, 0, &m) & M6)) ok = 0;
            if ((got(g_px + 256, x) & M6) != (want(x, 1, &m) & M6)) ok = 0;
        }
        if (ok) u = us[k];
    }
    if (!u) {
        r_fail("start_unit"); say("start=1 matches no unit of 1/2/4/8 bytes: x0=");
        bgr(got(g_px, 0)); say(" x1="); bgr(got(g_px, 1)); emit('\n');
        start_set(0);
        return;
    }
    say(TAG); say("start unit = "); dec(u); say(" bytes (TRM silent; measured)\n");

    /* low 16 bits CRC/CRD */
    base = 0x1234UL * u;
    write_f8(base, g_pitch, 64, 8);
    start_set(0x1234UL); g_base = base; g_kind = K_PAL8;
    judge("start_lo16", 0, 0, 64, 8);

    /* Table 4-3: 16 = CR1B[0], 18:17 = CR1B[3:2], 19 = CR1D[7] */
    for (k = 0; k < 4u; k++) {
        base = ((1UL << (16 + k)) * u) & g_vmask;
        if (base >= 0x200000UL && !g_hi_ok) {
            r_silent(nm[k]); say("(address >= 2 MB not writable through GR9: not run)\n");
            continue;
        }
        write_f8(base, g_pitch, 64, 8);
        start_set(1UL << (16 + k)); g_base = base;
        judge(nm[k], 0, 0, 64, 8);
    }
    start_set(0);
    g_base = 0;

    /* offset bit 8 = CR1B[4] (Table 4-2), unit from the VBIOS pair */
    if (!c13 || (g_pitch % c13) || (c1b & 0x10)) {
        r_silent("offset_b8"); kv("cr13", c13, 2); kv("cr1b", c1b, 2); say("(pitch unit not derivable)\n");
    } else {
        unsigned int p0 = g_pitch;
        pu = g_pitch / c13;
        g_pitch = 0x110u * pu;
        write_f8(0, g_pitch, 64, 8);
        crtc_w(0x13, 0x10);
        crtc_w(0x1B, (unsigned char)(crtc_r(0x1B) | 0x10));
        judge("offset_b8", 0, 0, 64, 8);
        crtc_w(0x1B, (unsigned char)(crtc_r(0x1B) & ~0x10));
        crtc_w(0x13, c13);
        g_pitch = p0;
    }

    /* interlace (CR1A[0], 12273-12279): what a capture of it is, is not spec */
    c1a = crtc_r(0x1A);
    crtc_w(0x1A, (unsigned char)(c1a | 0x01));
    silent_px("cr1a_interlace", "CR1A[0]=1 row0:", 0, 0, 2);
    crtc_w(0x1A, c1a);

    crtc_w(0x0C, c0c); crtc_w(0x0D, c0d); crtc_w(0x1B, c1b); crtc_w(0x1D, c1d);
}

/* 2. Hardware cursor. */
static unsigned long g_cbase;

static void cur_pos(unsigned int x, unsigned int y)
{
    out_word(0x3C4, (x << 5) | 0x10u);       /* 16602-16612 */
    out_word(0x3C4, (y << 5) | 0x11u);
    g_cx = x; g_cy = y;
}
static void cur_colours(void)
{
    unsigned char s12 = sr_r(0x12);
    sr_w(0x12, (unsigned char)(s12 | 0x02));  /* SR12[1]: extended entries (11087) */
    out_byte(0x3C8, 0x00);
    out_byte(0x3C9, cbg[0]); out_byte(0x3C9, cbg[1]); out_byte(0x3C9, cbg[2]);
    out_byte(0x3C8, 0x0F);
    out_byte(0x3C9, cfg[0]); out_byte(0x3C9, cfg[1]); out_byte(0x3C9, cfg[2]);
    sr_w(0x12, (unsigned char)(s12 & ~0x02));
}
static void cur_pat(unsigned int size)
{
    unsigned int py, b, k, c;
    unsigned char p0, p1;
    unsigned int nb = size / 8u;
    for (py = 0; py < size; py++)
        for (b = 0; b < nb; b++) {
            p0 = p1 = 0;
            for (k = 0; k < 8u; k++) {
                c = ccode(b * 8u + k, py);
                if (c & 1u) p0 |= (unsigned char)(0x80u >> k);
                if (c & 2u) p1 |= (unsigned char)(0x80u >> k);
            }
            if (size == 64u) {                /* 16725-16745 */
                vput(g_cbase + py * 16u + b, p0);
                vput(g_cbase + py * 16u + 8u + b, p1);
            } else {                          /* 16808-16818 */
                vput(g_cbase + py * 4u + b, p0);
                vput(g_cbase + 128u + py * 4u + b, p1);
            }
        }
}
static void cur_screen(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y, v;
    unsigned long a;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            a = (unsigned long)y * g_pitch + (unsigned long)x * (g_c16 ? 2u : 1u);
            if (!g_c16) vput(a, (unsigned char)((x & 1u) ? S_B8 : S_A8));
            else { v = (x & 1u) ? S_B16 : S_A16; vput(a, (unsigned char)v); vput(a + 1u, (unsigned char)(v >> 8)); }
        }
}
static int cur_setup(void)
{
    g_cbase = g_vram - 0x4000UL;              /* top 16 KB, pattern 0 (11130) */
    if (g_cbase >= 0x200000UL && !g_hi_ok) return 0;
    return 1;
}

static void case_cursor8(void)
{
    unsigned char s12 = sr_r(0x12), s13 = sr_r(0x13);
    unsigned int x;

    if (!cur_setup()) { r_silent("hwc"); say("(top 16 KB not writable through GR9: cursor rows not run)\n"); return; }
    g_c16 = 0; g_kind = K_CUR; g_con = 0;
    cur_screen(195, 97, 88, 72);
    cur_screen(442, 329, 88, 72);
    cur_pat(64);
    cur_colours();
    sr_w(0x13, 0x00);

    cur_pos(203, 101); g_cs = 64;
    sr_w(0x12, (unsigned char)((s12 & ~0x07) | 0x05)); g_con = 1;   /* 16672-16682 */
    judge("hwc64", 199, 99, 72, 68);
    cur_pos(450, 333);
    judge("hwc64_pos", 446, 331, 72, 68);
    cur_pos(203, 101);
    sr_w(0x12, (unsigned char)((s12 & ~0x07) | 0x04)); g_con = 0;     /* 16688-16707 */
    judge("hwc_off", 199, 99, 72, 68);

    /* the extended entries are not the display LUT entries 0 / 15 */
    for (x = 0; x < 32u; x++) {
        vput(300UL * g_pitch + x, (unsigned char)(x < 16u ? 0x00 : 0x0F));
        vput(301UL * g_pitch + x, (unsigned char)(x < 16u ? 0x00 : 0x0F));
    }
    {
        unsigned long m, g, wv;
        unsigned int bad = 0, i;
        say("extlut_apart");
        if (!grab(0, 300, 32, 1)) { say(" FAIL capture\n"); n_fail++; }
        else {
            grab_row(g_px, 32);
            for (i = 0; i < 32u && !bad; i++) {
                g = got(g_px, i); wv = lut(i < 16u ? 0 : 0x0F); m = M6;
                if ((g & m) != (wv & m)) { bad = 1; say(" FAIL x="); dec(i); say(" got="); bgr(g); say(" want="); bgr(wv); }
            }
            if (!bad) { say(" PASS"); n_pass++; } else n_fail++;
            emit('\n');
        }
    }

    /* 32x32: SR12[2] = 0, pattern 0 = 256 bytes at the top 16 KB */
    cur_pat(32);
    g_cs = 32;
    sr_w(0x12, (unsigned char)((s12 & ~0x07) | 0x01)); g_con = 1;   /* 16753-16771 */
    judge("hwc32", 199, 99, 72, 68);

    sr_w(0x12, s12); sr_w(0x13, s13);
    g_con = 0;
}

/* 6. GRE power management. */
static void wait_de(unsigned int n)
{
    unsigned int t0 = ticks(), last = in_byte(0x3DA) & 1u, s;
    while (n) {
        s = in_byte(0x3DA) & 1u;
        if (s && !last) n--;
        last = s;
        if ((unsigned int)(ticks() - t0) > 20u) return;
    }
}
static void case_gre(void)
{
    unsigned char g0 = gr_r(0x0E), v;
    const unsigned long A = 0x3F000UL;

    g_kind = K_PAL8; g_base = 0;
    write_f8(0, g_pitch, 64, 8);
    if (g0 & 0x1E) { r_silent("gre"); kv("gre", g0, 2); say("(VBIOS left GRE[4:1] set: not run)\n"); return; }

    g_kind = K_BLACK;
    gr_w(0x0E, (unsigned char)(g0 | 0x04)); judge("gre_b2_dac_off", 0, 0, 64, 8);   /* 11858-11862 */
    gr_w(0x0E, g0);
    gr_w(0x0E, (unsigned char)(g0 | 0x02)); judge("gre_b1_dac_off", 0, 0, 64, 8);   /* 11864-11868 */
    gr_w(0x0E, g0);

    /* GRE[4] — the power-down / power-up procedure of 11826-11838 */
    vput(A, 0x5A);
    if (vget(A) != 0x5A) {
        r_silent("gre_b4_host_off"); say("(VRAM byte did not read back before the case: GRE[4] rows not run)\n");
        g_kind = K_PAL8;
        return;
    }
    bank_sel(A);
    gr_w(0x0E, (unsigned char)((g0 & ~0x08) | 0x10));
    wait_de(2);
    judge("gre_b4_refresh_off", 0, 0, 64, 8);
    *(unsigned char far *)MK_FP(0xA000, (unsigned int)A) = 0xA5;
    gr_w(0x0E, (unsigned char)(g0 | 0x10));      /* GRE[3] = 0, GRE[4] = 1 */
    gr_w(0x0E, g0);
    wait_de(2);
    v = vget(A);
    if (v == 0x5A) r_pass("gre_b4_host_off");
    else { r_fail("gre_b4_host_off"); kv("got", v, 2); kv("want", 0x5A, 2); say("(write made with GRE[4]=1 landed)\n"); }
    gr_w(0x0E, g0);
    g_kind = K_PAL8;
}

/* 7. Vertical interrupt status, polled. */
static int wait_vs(unsigned int level)
{
    unsigned int t0 = ticks();
    while (((in_byte(0x3DA) & 0x08) ? 1u : 0u) != level)
        if ((unsigned int)(ticks() - t0) > 20u) return 0;
    return 1;
}
static void feat_row(const char *id, unsigned char f, unsigned int want_b7, const char *why)
{
    if (((f >> 7) & 1u) == want_b7) r_pass(id);
    else { r_fail(id); kv("3c2", f, 2); kv("want_b7", want_b7, 1); say(why); emit('\n'); }
}
static void case_irq(void)
{
    unsigned char c11 = crtc_r(0x11), g17 = gr_r(0x17), m1 = in_byte(0x21), m2 = in_byte(0xA1);
    unsigned char f, f2;
    unsigned int pl = 0xFFu, i;

    if (pci_find_vga()) pl = (unsigned int)(pci_r32(0x3C) & 0xFFUL);
    say(TAG); kv("pci3c_line", pl, 2); kv("gr17", g17, 2); kv("cr11", c11, 2); emit('\n');
    /* belt and braces: the line (if any) and IRQ 2/9 masked at the PIC */
    if (pl >= 3u && pl < 8u) out_byte(0x21, (unsigned char)(m1 | (1u << pl)));
    if (pl >= 8u && pl < 16u) out_byte(0xA1, (unsigned char)(m2 | (1u << (pl - 8u))));
    out_byte(0xA1, (unsigned char)(in_byte(0xA1) | 0x02));
    gr_w(0x17, (unsigned char)(g17 & ~0x04));               /* INTR# held off (16171) */

    crtc_w(0x11, (unsigned char)(c11 & ~0x30));             /* b5 = 0, b4 = 0: clear */
    wait_vs(0); wait_vs(1); wait_vs(0); wait_vs(1);
    feat_row("irq_b4_0_clear", in_byte(0x3C2), 0, " (CR11[4]=0 must hold FEAT[7] at 0, 6359-6360)");

    if (!wait_vs(0)) { r_silent("irq_armed_idle"); say("(no vertical retrace on 3DA[3]: irq rows not run)\n"); goto out; }
    crtc_w(0x11, (unsigned char)((c11 & ~0x30) | 0x10));   /* armed */
    f = in_byte(0x3C2);
    feat_row("irq_armed_idle", f, 0, " (set before the frame ended)");
    wait_vs(1);
    f = 0;
    for (i = 0; i < 8u; i++) f |= in_byte(0x3C2);
    feat_row("irq_sets", f, 1, " (no pending bit after the frame ended)");
    wait_vs(0);
    feat_row("irq_holds", in_byte(0x3C2), 1, " (pending bit gone before the clear)");
    crtc_w(0x11, (unsigned char)(c11 & ~0x30));
    feat_row("irq_clear_write", in_byte(0x3C2), 0, " (CR11[4]=0 write did not clear)");

    /* b5 = 1, b4 = 1: «INTR# never goes active» — FEAT[7] not stated */
    crtc_w(0x11, (unsigned char)((c11 & ~0x30) | 0x30));
    wait_vs(0); wait_vs(1);
    f2 = in_byte(0x3C2);
    r_silent("irq_b5_status"); kv("3c2", f2, 2);
    say("(CR11[5]=1 disables INTR# only, 6352-6354; Table 9-44 calls CR11[5] Clear)\n");
out:
    crtc_w(0x11, c11);
    gr_w(0x17, g17);
    out_byte(0x21, m1); out_byte(0xA1, m2);
}

/* 5. VCLK / MCLK — PIT 2 period over 6 frames. */
static unsigned int pit2(void)
{
    unsigned int lo;
    out_byte(0x43, 0x80);
    lo = in_byte(0x42);
    return lo | ((unsigned int)in_byte(0x42) << 8);
}
#define NFR 6u
static unsigned long vper(void)
{
    unsigned int t0 = ticks(), e = 0, s, last, prev, cur;
    unsigned long acc = 0;
    last = in_byte(0x3DA) & 8u;
    while (e < 2u) {
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 40u) return 0;
    }
    e = 0; prev = pit2();
    while (e < NFR) {
        cur = pit2(); acc += (unsigned int)(prev - cur); prev = cur;
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 80u) return 0;
    }
    return acc;
}
static void judge_ratio(const char *id, unsigned long before, unsigned long after, unsigned long exp1000)
{
    unsigned long r, tol = exp1000 * 3u / 100u;
    if (!before || !after) {
        r_fail(id); say("tmo "); kv("before", before, 8); kv("after", after, 8); emit('\n');
        return;
    }
    r = after * 1000UL / before;
    if (r + tol >= exp1000 && r <= exp1000 + tol) { r_pass(id); return; }
    r_fail(id); say("ratio="); dec(r); say(" want="); dec(exp1000);
    say(" before="); dec(before); say(" after="); dec(after); emit('\n');
}

/* A pair: N, D, P -> register values.  f ∝ N / (D * (P ? 2 : 1)). */
struct vck { unsigned char n, d, p; };
static const struct vck VA  = {  66, 19, 1 };   /* 24.87 MHz, D < 32 */
static const struct vck VA2 = {  91, 23, 1 };   /* 28.33 MHz (VCLK1 reset pair, 10880) */
static const struct vck VB  = { 100, 40, 0 };   /* 35.80 MHz, D bit 5 */
static const struct vck VC  = { 127, 70, 0 };   /* 25.98 MHz, D bit 6 */

static unsigned char sel;                       /* MISC[3:2] */
static void vck_set(const struct vck *v)
{
    wait_vs(1);
    sr_w((unsigned char)(0x0B + sel), v->n);
    sr_w((unsigned char)(0x1B + sel), (unsigned char)((v->d << 1) | v->p));
}
/* period(after)/period(before) * 1000 = f(before)/f(after) * 1000 */
static unsigned long vck_exp(const struct vck *b, const struct vck *a)
{
    return 1000UL * b->n * a->d * (a->p ? 2u : 1u) / ((unsigned long)b->d * (b->p ? 2u : 1u) * a->n);
}
static void case_clock(void)
{
    unsigned char p61 = in_byte(0x61);
    unsigned char nb, db, s1e, s1f;
    unsigned long pa, p;

    sel = (unsigned char)((in_byte(0x3CC) >> 2) & 3u);
    nb = sr_r((unsigned char)(0x0B + sel)); db = sr_r((unsigned char)(0x1B + sel));
    s1e = sr_r(0x1E); s1f = sr_r(0x1F);
    say(TAG); kv("vclk_sel", sel, 1); kv("N", nb, 2); kv("DP", db, 2); kv("SR1E", s1e, 2); kv("SR1F", s1f, 2); emit('\n');

    out_byte(0x61, (unsigned char)((p61 & ~0x02) | 0x01));
    out_byte(0x43, 0xB4); out_byte(0x42, 0); out_byte(0x42, 0);

    vck_set(&VA);  pa = vper();
    vck_set(&VA2); p = vper(); judge_ratio("vclk_pair", pa, p, vck_exp(&VA, &VA2));
    vck_set(&VB);  p = vper(); judge_ratio("vclk_d_b5", pa, p, vck_exp(&VA, &VB));
    vck_set(&VC);  p = vper(); judge_ratio("vclk_d_b6", pa, p, vck_exp(&VA, &VC));

    /* MCLK as VCLK: Table 9-38 rows 15783-15785 (EDCLK# = 1 board strap) */
    vck_set(&VA);
    if (sel == 3u || (s1f & 0x40) || !(s1f & 0x3F)) {
        r_silent("mclk_as_vclk"); kv("sel", sel, 1); kv("sr1f", s1f, 2); say("(SR1E[0] is the selected pair's P, or SR1F unusable)\n");
    } else {
        unsigned long pm, pm2;
        unsigned int m = s1f & 0x3Fu;
        wait_vs(1);
        sr_w(0x1E, (unsigned char)(s1e & ~0x01));
        sr_w(0x1F, (unsigned char)((s1f & 0x3F) | 0x40));
        pm = vper();
        judge_ratio("mclk_as_vclk", pa, pm, 8000UL * VA.n / ((unsigned long)VA.d * (VA.p ? 2u : 1u) * m));
        wait_vs(1);
        sr_w(0x1E, (unsigned char)(s1e | 0x01));
        pm2 = vper();
        judge_ratio("mclk_div2", pm, pm2, 2000UL);
        wait_vs(1);
        sr_w(0x1F, s1f);
        sr_w(0x1E, s1e);
    }

    wait_vs(1);
    sr_w((unsigned char)(0x0B + sel), nb);
    sr_w((unsigned char)(0x1B + sel), db);
    sr_w(0x1E, s1e); sr_w(0x1F, s1f);
    out_byte(0x61, p61);
}

/* ---------------------------------------------------------------- runs */

static void run8(void)
{
    unsigned char s7;

    if (!set_mode(0x101, "vbe_0101")) return;
    load_lut();

    /* GR9[7] reach (Table 8-3 OFF[7] -> XMA[21]; 11528 / 11651 disagree) */
    g_hi_ok = 0;
    if (g_vram > 0x200000UL) {
        vput(0x300000UL, 0x3C); vput(0x100000UL, 0xC3);
        g_hi_ok = (vget(0x300000UL) == 0x3C && vget(0x100000UL) == 0xC3);
    }
    say(TAG); say("vram="); dec(g_vram >> 10); say("K hi2M="); dec((unsigned long)g_hi_ok);
    say(" dims check:");
    if (grab(0, 0, 1, 1)) { grab_row(g_px, 1); emit(' '); dec(dims[0]); emit('x'); dec(dims[1]); }
    emit('\n');

    case_hdr8();
    case_start();
    case_cursor8();
    case_gre();
    case_irq();
    case_clock();

    s7 = sr_r(0x07);
    r_silent("sr7_lfb"); kv("sr7", s7, 2);
    say("(SR7[7:4] gates the PCI10 linear space only, 10645-10650 — not reachable under V86)\n");
    bank_done();
}

static void run16(void)
{
    unsigned char h0, s7;
    unsigned int x, y, v;
    unsigned long a;

    if (!set_mode(0x111, "vbe_0111")) return;
    load_lut();
    h0 = hdr_rd(); s7 = sr_r(0x07);

    for (y = 0; y < 8u; y++)
        for (x = 0; x < 64u; x++) {
            a = (unsigned long)y * g_pitch + x * 2u;
            v = w16(x, y);
            vput(a, (unsigned char)v); vput(a + 1u, (unsigned char)(v >> 8));
        }
    if ((s7 & 0x0F) != 0x07) {
        r_silent("hdr16"); kv("sr7", s7, 2); say("(SR7[3:0] != 7h as Table 9-8 lists: 16-bpp rows not run)\n");
    } else {
        g_kind = K_555; hdr_wr(0x80); judge("hdr_80_sierra", 0, 0, 64, 8);   /* 12657-12658 */
        g_kind = K_555; hdr_wr(0xC0); judge("hdr_c0_555", 0, 0, 64, 8);      /* 9.3.2.5 */
        g_kind = K_565; hdr_wr(0xC1); judge("hdr_c1_565", 0, 0, 64, 8);      /* 9.3.2.7 */
        g_kind = K_MIX; hdr_wr(0xD0); judge("hdr_d0_mix", 0, 0, 64, 8);      /* 9.3.2.6 */
        /* 4Ah: same VRAM, one LUT pixel per byte, twice the pixels per row */
        g_kind = K_DBL8; hdr_wr(0x4A);
        g_dw = 2u * (mi[18] | (mi[19] << 8)); g_dh = mi[20] | (mi[21] << 8);
        if (!g_dw || g_pitch != g_dw) {
            g_dw = g_dh = 0;
            r_silent("hdr_4a_dbl8"); say("(mode info width/pitch unusable)\n");
        } else judge("hdr_4a_dbl8", 0, 0, 128, 8);
        hdr_wr(0xCA);
        silent_px("hdr_ca_dbl8", "(13371/15857 CAh = doubled; 12716-12718 = Reserved) row0:", 0, 0, 4);
        hdr_wr(h0);
    }

    /* hardware cursor over 5:6:5 */
    if (h0 == 0xC1 && cur_setup()) {
        unsigned char s12 = sr_r(0x12), s13 = sr_r(0x13);
        g_c16 = 1; g_kind = K_CUR; g_con = 0;
        cur_screen(193, 97, 88, 72);
        cur_pat(64);
        cur_colours();
        sr_w(0x13, 0x00);
        cur_pos(201, 101); g_cs = 64;
        sr_w(0x12, (unsigned char)((s12 & ~0x07) | 0x05)); g_con = 1;
        judge("hwc64_565", 197, 99, 72, 68);
        sr_w(0x12, s12); sr_w(0x13, s13);
        g_con = 0; g_c16 = 0;
    } else { r_silent("hwc64_565"); kv("hdr", h0, 2); say("(not 5:6:5 or top 16 KB unreachable)\n"); }
    bank_done();
}

static void run24(void)
{
    unsigned char h0, s7;
    unsigned int x, y, k;

    if (!set_mode(0x112, "vbe_0112")) return;
    h0 = hdr_rd(); s7 = sr_r(0x07);
    if ((s7 & 0x0F) != 0x05) {
        r_silent("hdr_c5_24"); kv("sr7", s7, 2); say("(SR7[3:0] != 5h: 24/32-bpp rows not run)\n");
        bank_done(); return;
    }
    for (y = 0; y < 8u; y++)
        for (x = 0; x < 64u; x++)
            for (k = 0; k < 3u; k++)
                vput((unsigned long)y * g_pitch + x * 3u + k, t24(x, y, k));
    g_kind = K_24; hdr_wr(0xC5); judge("hdr_c5_24", 0, 0, 64, 8);           /* 9.3.2.10 */

    for (y = 0; y < 8u; y++)
        for (x = 0; x < 64u; x++)
            for (k = 0; k < 4u; k++)
                vput((unsigned long)y * g_pitch + x * 4u + k, t24(x, y, k));
    sr_w(0x07, (unsigned char)((s7 & 0xF0) | 0x09));                        /* 13655-13658 */
    g_kind = K_32; judge("hdr_c5_32", 0, 0, 64, 8);                          /* 9.3.2.11 */
    sr_w(0x07, s7);
    hdr_wr(h0);
    bank_done();
}

/* ================================================================== main */

int main(void)
{
    unsigned int i, tm;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    if (!ut_arm()) {
        say(TAG); say("FAIL unittester absent\n");
        say(TAG); say("end\n");
        if (rep_h > 4u) dos_close(rep_h);
        halt_guest();
        return 1;
    }
    if (vbe_ctl_info(vi) == 0x004Fu) {
        tm = vi[18] | (vi[19] << 8);
        if (tm) { g_vram = (unsigned long)tm << 16; g_vmask = g_vram - 1UL; }
    }

    run8();
    run16();
    run24();

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    int10_set_mode(0x03);
    for (i = 0; i < scr_n; i++) {
        if (scr[i] == '\n') dos_putch('\r');
        dos_putch(scr[i]);
    }
    halt_guest();
    return 0;
}
