/*
 * tools/tests/device/cl46vap.c
 *
 * Cirrus Logic CL-GD5446 «video aperture» conformance — the fourth 4-MB
 * aperture at PCI10 + 12 MB (TRM 13169-13182, Table 9-6 13219) with
 * CR3F[4] = 1: YUV12 planar assist (CR3E[3:1] = 000) and RGB auto-decimation
 * (CR3E[3:1] = 100/101), plus the window decode of the planar-assist dword
 * order (Figure 9-12).
 *
 * ★The judge is the SPEC — CL-GD5446 Technical Reference Manual (1996-11,
 *   docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt; "NNNN" below is a line
 *   there).  No emulator output is ever a reference.  Our Cirrus is mostly an
 *   86Box port, so agreeing with 86Box is not independent evidence.
 *
 * Row:  <id> PASS
 *       <id> FAIL <key=value ...>   (VRAM rows: at= got= want= nbad=, plain= …;
 *                                    picture rows: x= y= got=BBGGRR want=BBGGRR nbad=)
 *       <id> SILENT <observation>   — the spec does not fix the result, or the
 *                                    row's precondition is missing
 *   VGAREP.TXT + port 0xE9; the screen gets the same text after mode 3.
 *
 * ── Environment ──────────────────────────────────────────────────────────
 * Real-mode fixture build/fixtures/cl46vap-rm.img (menu 4 = HIMEMX only):
 * every VRAM access is FLAT through the PCI10 aperture with t64res's unreal
 * mode (FS limit 4 GB, reloaded per access with IF = 0; a #GP stub on INT 0Dh
 * proves the 32-bit load works first).  V86 → every row SILENT.
 *   · PCI10 & ~0Fh = aperture 0 (no swap); + C00000h = aperture 3, the video
 *     aperture (Table 9-6 13219, «Revision B … first 16 Mbytes … three
 *     byte-swapping apertures … plus a video aperture», 13180-13182).
 *   · The card's own VBIOS sets VBE 0x101 (640x480x8, framebuffer 0-4AFFFh).
 *     Planar assist requires «configured for linear addressing» (13235-13236):
 *     SR7[7:4] ≠ 0 (13169-13170, 10646-10648) — if the VBIOS left it 0 the
 *     suite ORs F0h in (restored at the end).  The A0000 window is then not
 *     used at all.
 *   · VRAM size from VBE 4F00h TotalMemory (SR15 is logged only).  All test
 *     data lives off-screen: area 1 (1-2 MB) for YUV12, 640K-768K + 1-1.5 MB
 *     for decimation, 2 MB+ for the A21 row, 60000h-67FFFh for window sources.
 *   · Every VRAM row prefills its whole checked range with EEh through
 *     aperture 0 (no written pattern byte is EEh), writes through aperture 3,
 *     clears CR3F[4], then reads back through aperture 0.
 *
 * ── Rows and spec lines ──────────────────────────────────────────────────
 * A. YUV12 planar assist — CR3F[4] = 1, CR3E[3:1] = 000 (CR3F[4] 9173-9180,
 *    CR3E 9104-9111; §9.2.7.4 13230-13256, Table 9-7 13241-13249;
 *    §9.14.1 16203-16306, Equations 9-12..9-14 16265/16280/16296).
 *    «Each 1-Mbyte area in the fourth aperture accesses the same actual frame
 *    buffer memory as the corresponding Mbyte area» (13238-13240): area k of
 *    aperture 3 → VRAM k MB.  Inside the area, offset o:
 *        0-512K    Y  → VRAM area + 4*(o>>1) + ((o&1) ? 2 : 3)
 *        512K-768K V  → VRAM area + 4*(o-512K) + 1
 *        768K-1M   U  → VRAM area + 4*(o-768K) + 0
 *    (dword = U0 V0 Y1 Y0 from byte 0, Figure 9-12 13612-13627; Y offset =
 *    ScanLineBase/2, Eq. 9-12 16265-16273; U/V offset = ScanLineBase/4 +
 *    512K/768K, Eq. 9-13/9-14 16280-16300).  All writes are dwords (what a
 *    decoder does).  Bytes of the target dwords that the plane does NOT steer
 *    must stay untouched — the documented workflow writes Y, then V, then U
 *    into the same dwords (16255-16300), which only works if each plane leaves
 *    the others' lanes alone.  The «plain» place (VRAM = aperture offset) must
 *    stay untouched too.
 *      yuv12_y      16 Y bytes (4 dwords) at Y offset 10000h → VRAM 120000h-12001Fh, bytes 2/3.
 *      yuv12_v       8 V bytes (2 dwords) at 512K + 8000h → the same dwords, byte 1.
 *      yuv12_u       8 U bytes (2 dwords) at 768K + 8000h → the same dwords, byte 0.
 *      yuv12_off    contrast: CR3F[4] = 0, the same aperture-3 dword write is a
 *                   plain store (VRAM = area + o: 13175-13177 «Each aperture can
 *                   access all 4 Mbytes», 13238-13240 same memory).
 *    SILENT if VRAM < 2 MB (area 1 does not exist).
 * B. RGB auto-decimation — CR3F[4] = 1, CR3E[3:1] = 100/101 (9173-9179,
 *    CR3E 9119-9121, Table 9-20 14752-14753, CR3F[0] 9214-9216): «every high
 *    word (enabled by C/BE[3:2]) is ignored.  The address offset from the
 *    beginning of the aperture is divided by two» and CR3F[0] «replaces
 *    internal memory address A21».  A dword write at aperture offset o
 *    (o % 4 = 0) puts its low word at VRAM (CR3F[0]<<21) | (o>>1) and +1.
 *      decim_lo       RGB 5:5:5, 4 consecutive dwords at o = 140000h → their
 *                     low words packed at A0000h-A0007h.
 *      decim_hi_drop  one dword at o = 150000h: its high word is nowhere — not
 *                     at the halved place + 2..+15, not before it, not at the
 *                     plain place 150000h, not at the A21-flipped place (4 MB).
 *      decim_a21      RGB 5:6:5, CR3F[0] = 1, dword at o = 160000h → low word at
 *                     2B0000h, nothing at B0000h.  SILENT if VRAM < 4 MB.
 *      decim_word_hi  word write at o = 170002h (o % 4 = 2 = a high word, C/BE[3:2])
 *                     → dropped: B8000h-B8007h and the plain place untouched.
 *      decim_word_lo  word write at o = 178000h («word and dword writes are
 *                     supported», 9177-9178) → BC000h/1, BC002h-BC007h untouched.
 *    SILENT if VRAM < 2 MB (the plain places do not exist).
 * D. blt_rd_sys_lfb · pause_lfb_wr · pause_lfb_img — a system-to-screen BitBLT
 *    fed through the linear aperture: a read meanwhile returns valid data
 *    (8212, 13950-13954); with GR31[5] Pause a write is ordinary and does not
 *    enter the stream (8207-8216).  cl46res covers the A0000 side.
 * E. misc_b1_lfb · gre_b4_lfb — MISC b1 = 0 (4731-4733) / GRE[4] = 1 (11819-11823): a linear
 *    aperture write does not land.
 * C. Window decode of the planar-assist order — Figure 9-12 (13612-13627,
 *    «the same information as YUV 4:2:2, but the bytes within each dword are
 *    ordered differently»), Table 9-20 14744 («selects YUV planar assist if
 *    CR3F[4] = 1»), 13252-13254 («the display pipeline sorts this out»).
 *    Window programming copied from cl46ovl (CR31-CR3E, CR5D; TRM 8564-9134):
 *    16x8 window at (200,40), 1x zoom, line replication, pitch 64.  Source A =
 *    4:2:2 dwords U0 Y0 V0 Y1 (Figure 9-11, 13592-13602) shown with CR3F[4] = 0;
 *    source B = the same pixels as U0 V0 Y1 Y0 (Figure 9-12) shown with
 *    CR3F[4] = 1.  The two Unit Tester captures must be identical — no
 *    YUV→RGB formula is judged.  Precondition (else SILENT): picture A has
 *    at least 4 distinct colours (the window shows), and source B shown with
 *    CR3F[4] = 0 differs from A (the test can bite).
 *      vap_win_order      U = V = 80h, Y distinct per pixel (Y0/Y1 order).
 *      vap_win_order_uv   U ≠ V coloured, constant along each line (a U/V swap).
 *    SILENT if the Unit Tester is absent.
 *
 * ── Expected to FAIL on our axis before implementation ───────────────────
 *   yuv12_y · yuv12_v · yuv12_u · decim_lo · decim_hi_drop · decim_a21 ·
 *   decim_word_hi · decim_word_lo · vap_win_order · vap_win_order_uv.
 *   (yuv12_off is the contrast row — it should pass already.)
 *
 * ── Not judged ────────────────────────────────────────────────────────────
 *   · Byte writes under auto-decimation — «Byte writes are not supported»
 *     (9177): no row.
 *   · Byte/word writes into the YUV12 planes — only dwords are written.
 *   · AccuPak, 8-bit LUT video, chroma interpolation, X/Y zoom interpolation,
 *     absolute YUV→RGB colours (cl46ovl's ground).
 *   · V-Port capture into the video buffer, CR3F[7:5]/[2:1] (status / IRQ).
 *   · Reads through the video aperture (the TRM describes writes only).
 *   · 9.14.1.6 chrominance replication to odd lines — a software step.
 *
 * ── Spec wording doubts ───────────────────────────────────────────────────
 *   · 13234-13236 call the result «YYVU pixels»; Figure 9-12 is drawn bit 31
 *     → 0 as Y0 Y1 V0 U0, i.e. from byte 0 U0 V0 Y1 Y0 — the same thing read
 *     from the top.  This suite follows the figure.
 *   · Table 9-20 14744 says «CCIR YUYV» for 000 and 13232 «YUYV dwords»;
 *     Figure 9-11 (byte 0 → 3 = U0 Y0 V0 Y1) is the exact layout, and source
 *     A uses it (cl46ovl does the same).
 *   · 13236 «CR3F must be '1'» — read as CR3F[4] (9180).
 *
 * Registers restored: CR1D · CR31-CR3F (CR3F[7:6] are read-only) · CR5B ·
 * CR5D · CR5E · SR7 · SR6 · GDTR — and INT 10h mode 3 at the end.
 *
 *   tools/verify-vga.sh cl46vap          (both axes)
 *   tools/verify-vga.sh --ours cl46vap   (ours only)
 *
 * Build: 32-bit OUT (PCI CF8/CFC) and unreal-mode dword access — compile with
 * -3 like t64res.o (needs its own Makefile rule; the generic -0 rule fails).
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46VAP] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

extern unsigned int vbe_ctl_info(void __near *buf);
#pragma aux vbe_ctl_info = "push es" "push ds" "pop es" "mov ax, 4F00h" \
    "int 10h" "pop es" parm [di] value [ax] modify [bx cx dx si di];

/* ------------------------------------------------------------ 32-bit access */

unsigned long g_v32;
unsigned long g_fa;                     /* flat address */
unsigned char g_gdt[16] = { 0, 0, 0, 0, 0, 0, 0, 0,
                            0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 };   /* 8: data, base 0, 4 GB */
unsigned char g_gdtr[6];
unsigned char g_gdtr_save[6];

extern void out32(unsigned int port);
#pragma aux out32 = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void in32(unsigned int port);
#pragma aux in32 = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

extern void flat_ld(void);
#pragma aux flat_ld = \
    "lgdt fword ptr g_gdtr" \
    "mov eax, cr0" "or al, 1" "mov cr0, eax" 0xEB 0x00 \
    "mov bx, 8" "mov fs, bx" \
    "and al, 0FEh" "mov cr0, eax" 0xEB 0x00 \
    "xor bx, bx" "mov fs, bx" \
    "mov ebx, g_fa" "mov eax, fs:[ebx]" "mov g_v32, eax" \
    modify [ax bx];
extern void flat_st(void);
#pragma aux flat_st = \
    "lgdt fword ptr g_gdtr" \
    "mov eax, cr0" "or al, 1" "mov cr0, eax" 0xEB 0x00 \
    "mov bx, 8" "mov fs, bx" \
    "and al, 0FEh" "mov cr0, eax" 0xEB 0x00 \
    "xor bx, bx" "mov fs, bx" \
    "mov ebx, g_fa" "mov eax, g_v32" "mov fs:[ebx], eax" \
    modify [ax bx];
/* word store (C/BE[1:0] or C/BE[3:2] only, by address bit 1) */
extern void flat_st16(void);
#pragma aux flat_st16 = \
    "lgdt fword ptr g_gdtr" \
    "mov eax, cr0" "or al, 1" "mov cr0, eax" 0xEB 0x00 \
    "mov bx, 8" "mov fs, bx" \
    "and al, 0FEh" "mov cr0, eax" 0xEB 0x00 \
    "xor bx, bx" "mov fs, bx" \
    "mov ebx, g_fa" "mov ax, word ptr g_v32" "mov fs:[ebx], ax" \
    modify [ax bx];
extern void gdtr_save(void);
#pragma aux gdtr_save = "sgdt fword ptr g_gdtr_save" modify exact [];
extern void gdtr_restore(void);
#pragma aux gdtr_restore = "lgdt fword ptr g_gdtr_save" modify exact [];
extern unsigned int get_msw(void);
#pragma aux get_msw = "smsw ax" value [ax] modify exact [ax];

/* ------------------------------------------------------------------ report */

static char line[320];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[4096];
static unsigned int scr_n;

static void emit(char c)
{
    /* the newline always fits: a long row is cut, never merged into the next */
    if (c == '\n' || line_n < sizeof line - 1) line[line_n++] = c;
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
    do { b[n++] = (char)('0' + (unsigned int)(v % 10u)); v /= 10u; } while (v);
    while (n) emit(b[--n]);
}
static void kv(const char *k, unsigned long v, unsigned int d)
{ say(k); emit('='); hex(v, d); emit(' '); }
static void kd(const char *k, unsigned long v)
{ say(k); emit('='); dec(v); emit(' '); }
/* 0x00RRGGBB printed as BBGGRR (BGRX order) */
static void bgr(unsigned long c)
{ hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2); }

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }

/* -------------------------------------------------------------- registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }

/* ------------------------------------------------- PCI mechanism #1 (32-bit) */

static unsigned long pci_addr;
static unsigned long pci_r32(unsigned int off)
{ g_v32 = pci_addr | (off & 0xFCu); out32(0xCF8); in32(0xCFC); return g_v32; }
static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        if (pci_r32(0) == 0x00B81013UL) return 1;       /* Cirrus GD5446 */
    }
    pci_addr = 0;
    return 0;
}

/* ------------------------------------------------------------ flat access */

static unsigned char gp_stub[15] = {
    0x55, 0x8B, 0xEC, 0x83, 0x46, 0x02, 0x05,           /* push bp; mov bp,sp; add [bp+2],5 */
    0x2E, 0xC6, 0x06, 0x00, 0x00, 0x01, 0x5D, 0xCF      /* mov byte cs:[g_gp],1; pop bp; iret */
};
static volatile unsigned char g_gp;
static int g_gdt_saved;
static unsigned long g_ap0, g_ap3;                      /* aperture 0 / 3 bases */

static unsigned long fl_r(unsigned long a) { g_fa = a; irq_off(); flat_ld(); irq_on(); return g_v32; }
static void fl_w(unsigned long a, unsigned long v) { g_fa = a; g_v32 = v; irq_off(); flat_st(); irq_on(); }
static void fl_w16(unsigned long a, unsigned int v) { g_fa = a; g_v32 = v; irq_off(); flat_st16(); irq_on(); }

static const char *flat_init(unsigned long probe)
{
    unsigned long __far *iv = (unsigned long __far *)MK_FP(0, 0x0D * 4);
    unsigned long base, old;
    if (get_msw() & 1u) return "v86";
    base = ((unsigned long)read_ds() << 4) + (unsigned int)g_gdt;
    g_gdtr[0] = 15; g_gdtr[1] = 0;
    g_gdtr[2] = (unsigned char)base; g_gdtr[3] = (unsigned char)(base >> 8);
    g_gdtr[4] = (unsigned char)(base >> 16); g_gdtr[5] = (unsigned char)(base >> 24);
    gp_stub[10] = (unsigned char)(unsigned int)&g_gp;
    gp_stub[11] = (unsigned char)((unsigned int)&g_gp >> 8);
    g_gp = 0; g_fa = probe;
    irq_off();
    old = *iv;
    *iv = ((unsigned long)read_ds() << 16) | (unsigned int)gp_stub;
    flat_ld();
    *iv = old;
    irq_on();
    return g_gp ? "gp" : 0;
}

/* VRAM through aperture 0 (no swap) */
static unsigned long vr32(unsigned long a) { return fl_r(g_ap0 + a); }
static void vw32(unsigned long a, unsigned long v) { fl_w(g_ap0 + a, v); }
static unsigned char vr8(unsigned long a)
{ return (unsigned char)(vr32(a & ~3UL) >> (unsigned int)((a & 3UL) * 8u)); }

#define BG    0xEEu
#define BG32  0xEEEEEEEEUL
/* [a, a+n), a and n multiples of 4 */
static void fill_bg(unsigned long a, unsigned long n)
{
    unsigned long i;
    for (i = 0; i < n; i += 4u) vw32(a + i, BG32);
}

/* ------------------------------------------------------- VRAM row checking */

/* Expected bytes of one checked range; first mismatch is reported. */
#define CHK_MAX 64u
static unsigned char g_exp[CHK_MAX];
static unsigned long g_ca;              /* VRAM address of g_exp[0] */
static unsigned int g_cn;               /* bytes */
static void chk_begin(unsigned long a, unsigned int n)
{
    unsigned int i;
    g_ca = a; g_cn = n;
    for (i = 0; i < n; i++) g_exp[i] = BG;
}
static void chk_set(unsigned long vram, unsigned char v)
{
    if (vram >= g_ca && vram < g_ca + g_cn) g_exp[(unsigned int)(vram - g_ca)] = v;
}
struct bad { unsigned long at; unsigned char got, want; unsigned int n; };
static unsigned int chk_scan(struct bad *b)
{
    unsigned int i, k;
    unsigned long d;
    unsigned char g;
    b->n = 0;
    for (i = 0; i < g_cn; i += 4u) {
        d = vr32(g_ca + i);
        for (k = 0; k < 4u; k++) {
            g = (unsigned char)(d >> (k * 8u));
            if (g != g_exp[i + k]) {
                if (!b->n) { b->at = g_ca + i + k; b->got = g; b->want = g_exp[i + k]; }
                b->n++;
            }
        }
    }
    return b->n;
}
/* untouched (all BG) — returns the number of non-BG bytes */
static unsigned int bg_scan(unsigned long a, unsigned int n, struct bad *b)
{
    chk_begin(a, n);
    return chk_scan(b);
}
/* "<what>at=… got=… want=… nbad=…" — nothing if b->n = 0 */
static void say_bad(const char *what, const struct bad *b)
{
    if (!b->n) return;
    say(what); kv("at", b->at, 6); kv("got", b->got, 2); kv("want", b->want, 2); kd("nbad", b->n);
}

/* ------------------------------------------------- video aperture control */

static unsigned char sv3e, sv3f;
static void vap_mode(unsigned char cr3e, unsigned char cr3f)
{
    crtc_w(0x3E, cr3e);
    crtc_w(0x3F, cr3f);
}
static void vap_off(void) { crtc_w(0x3F, 0x00); crtc_w(0x3E, 0x00); }

static unsigned long g_vram;

/* ==================================================== A. YUV12 planar assist */

#define AREA    0x100000UL              /* area 1 of the video aperture = VRAM 1-2 MB */
#define Y_OFF   0x010000UL              /* Y offset inside the area */
#define V_OFF   0x088000UL              /* 512K + 8000h */
#define U_OFF   0x0C8000UL              /* 768K + 8000h */
#define TGT     (AREA + 0x20000UL)      /* VRAM dwords all three planes land in */
#define WIN0    (TGT - 16UL)            /* checked range: 16 guard + 32 + 16 guard */
#define WINN    64u

/* Table 9-7 / Figure 9-12 / Eq. 9-12..9-14 */
static unsigned long steer(unsigned long o)
{
    if (o < 0x80000UL) return AREA + 4UL * (o >> 1) + ((o & 1UL) ? 2UL : 3UL);
    if (o < 0xC0000UL) return AREA + 4UL * (o - 0x80000UL) + 1UL;
    return AREA + 4UL * (o - 0xC0000UL);
}

/* nbytes plane bytes p0 + step*i written as dwords at area offset off */
static void yuv12_row(const char *id, unsigned long off, unsigned int nbytes,
                      unsigned char p0, unsigned char step)
{
    unsigned int i;
    unsigned long d;
    struct bad bt, bp;

    fill_bg(WIN0, WINN);
    fill_bg(AREA + off, nbytes);                        /* plain place */
    vap_mode(0x00, 0x10);                               /* YUV 4:2:2, window off; CR3F[4] = 1 */
    for (i = 0; i < nbytes; i += 4u) {
        d = (unsigned long)(unsigned char)(p0 + step * i)
          | (unsigned long)(unsigned char)(p0 + step * (i + 1u)) << 8
          | (unsigned long)(unsigned char)(p0 + step * (i + 2u)) << 16
          | (unsigned long)(unsigned char)(p0 + step * (i + 3u)) << 24;
        fl_w(g_ap3 + AREA + off + i, d);
    }
    vap_off();

    bg_scan(AREA + off, nbytes, &bp);
    chk_begin(WIN0, WINN);
    for (i = 0; i < nbytes; i++) chk_set(steer(off + i), (unsigned char)(p0 + step * i));
    chk_scan(&bt);
    if (!bt.n && !bp.n) { r_pass(id); return; }
    r_fail(id);
    say_bad("", &bt);
    if (bp.n) { say_bad("plain:", &bp); say("(stored unsteered)"); }
    emit('\n');
}

static void case_yuv12(void)
{
    struct bad bp, bt;
    if (g_vram < 0x200000UL) {
        static const char *const ids[] = { "yuv12_y", "yuv12_v", "yuv12_u", "yuv12_off" };
        unsigned int i;
        for (i = 0; i < 4u; i++) { r_silent(ids[i]); say("(VRAM < 2 MB: area 1 absent)\n"); }
        return;
    }
    yuv12_row("yuv12_y", Y_OFF, 16, 0x10, 9);           /* 10 19 22 … 97 */
    yuv12_row("yuv12_v", V_OFF, 8, 0x60, 5);            /* 60 65 … 83 */
    yuv12_row("yuv12_u", U_OFF, 8, 0xA0, 3);            /* A0 A3 … B5 */

    /* contrast: CR3F[4] = 0 → plain store at area + o */
    fill_bg(AREA + Y_OFF, 16);
    fill_bg(WIN0, WINN);
    vap_mode(0x00, 0x00);
    fl_w(g_ap3 + AREA + Y_OFF + 4u, 0x5A6B7C8DUL);
    vap_off();
    chk_begin(AREA + Y_OFF, 16);
    chk_set(AREA + Y_OFF + 4u, 0x8D); chk_set(AREA + Y_OFF + 5u, 0x7C);
    chk_set(AREA + Y_OFF + 6u, 0x6B); chk_set(AREA + Y_OFF + 7u, 0x5A);
    chk_scan(&bp);
    bg_scan(WIN0, WINN, &bt);
    if (!bp.n && !bt.n) { r_pass("yuv12_off"); return; }
    r_fail("yuv12_off");
    say_bad("", &bp);
    if (bt.n) { say_bad("steered:", &bt); say("(steered with CR3F[4]=0)"); }
    emit('\n');
}

/* ===================================================== B. RGB auto-decimation */

#define CR3E_555 0x08u                  /* CR3E[3:1] = 100, window off */
#define CR3E_565 0x0Au                  /* CR3E[3:1] = 101 */

static void case_decim(void)
{
    unsigned int k;
    unsigned long o, p;
    unsigned char l0, l1;
    struct bad b1, b2, b3;
    int have4 = g_vram >= 0x400000UL;

    if (g_vram < 0x200000UL) {
        static const char *const ids[] = { "decim_lo", "decim_hi_drop", "decim_a21",
                                           "decim_word_hi", "decim_word_lo" };
        unsigned int i;
        for (i = 0; i < 5u; i++) { r_silent(ids[i]); say("(VRAM < 2 MB)\n"); }
        return;
    }

    /* decim_lo: RGB 5:5:5, 4 dwords at o = 140000h → low words at A0000h-A0007h */
    o = 0x140000UL; p = o >> 1;
    fill_bg(p, 16);
    fill_bg(o, 16);
    vap_mode(CR3E_555, 0x10);
    for (k = 0; k < 4u; k++)
        fl_w(g_ap3 + o + 4u * k, ((0xC0B0UL + 0x0101UL * k) << 16) | (0x3412UL + 0x1111UL * k));
    vap_off();
    chk_begin(p, 8);
    for (k = 0; k < 4u; k++) {
        chk_set(p + 2u * k, (unsigned char)(0x12u + 0x11u * k));
        chk_set(p + 2u * k + 1u, (unsigned char)(0x34u + 0x11u * k));
    }
    chk_scan(&b1);
    if (!b1.n) r_pass("decim_lo");
    else {
        r_fail("decim_lo"); say_bad("", &b1);
        bg_scan(o, 16, &b2);
        say(b2.n ? "(plain place written)" : "(plain place untouched)");
        emit('\n');
    }

    /* decim_hi_drop: one dword at o = 150000h (halved place A8000h).  The low
     * word is decim_lo's business — whatever is at A8000h/1 is accepted. */
    o = 0x150000UL; p = o >> 1;
    fill_bg(p - 16u, 32);
    fill_bg(o, 4);
    if (have4) fill_bg(p | 0x200000UL, 4);
    vap_mode(CR3E_555, 0x10);
    fl_w(g_ap3 + o, 0xC5B54A3AUL);
    vap_off();
    l0 = vr8(p); l1 = vr8(p + 1u);
    chk_begin(p - 16u, 32);
    chk_set(p, l0); chk_set(p + 1u, l1);
    chk_scan(&b1);
    bg_scan(o, 4, &b2);
    b3.n = 0;
    if (have4) bg_scan(p | 0x200000UL, 4, &b3);
    if (!b1.n && !b2.n && !b3.n) {
        say("decim_hi_drop PASS lo="); hex(l0, 2); hex(l1, 2); emit('\n'); n_pass++;
    } else {
        r_fail("decim_hi_drop");
        say_bad("halved:", &b1); say_bad("plain:", &b2); say_bad("a21:", &b3);
        say("(high word landed)\n");
    }

    /* decim_a21: RGB 5:6:5, CR3F[0] = 1, dword at o = 160000h → 2B0000h */
    if (!have4) { r_silent("decim_a21"); say("(VRAM < 4 MB)\n"); }
    else {
        o = 0x160000UL; p = o >> 1;
        fill_bg(p | 0x200000UL, 8);
        fill_bg(p, 8);
        vap_mode(CR3E_565, 0x11);
        fl_w(g_ap3 + o, 0xD6C65B4BUL);
        vap_off();
        chk_begin(p | 0x200000UL, 8);
        chk_set(p | 0x200000UL, 0x4B); chk_set((p | 0x200000UL) + 1u, 0x5B);
        chk_scan(&b1);
        bg_scan(p, 8, &b2);
        if (!b1.n && !b2.n) r_pass("decim_a21");
        else { r_fail("decim_a21"); say_bad("up:", &b1); say_bad("a21=0:", &b2); emit('\n'); }
    }

    /* decim_word_hi: word at o = 170002h (a high word, C/BE[3:2]) → dropped */
    o = 0x170000UL; p = o >> 1;
    fill_bg(p, 8);
    fill_bg(o, 4);
    vap_mode(CR3E_555, 0x10);
    fl_w16(g_ap3 + o + 2u, 0x6D5Du);
    vap_off();
    bg_scan(p, 8, &b1);
    bg_scan(o, 4, &b2);
    if (!b1.n && !b2.n) r_pass("decim_word_hi");
    else { r_fail("decim_word_hi"); say_bad("halved:", &b1); say_bad("plain:", &b2); say("(high word landed)\n"); }

    /* decim_word_lo: word at o = 178000h → BC000h/1 */
    o = 0x178000UL; p = o >> 1;
    fill_bg(p, 8);
    fill_bg(o, 4);
    vap_mode(CR3E_555, 0x10);
    fl_w16(g_ap3 + o, 0x7E6Eu);
    vap_off();
    chk_begin(p, 8);
    chk_set(p, 0x6E); chk_set(p + 1u, 0x7E);
    chk_scan(&b1);
    if (!b1.n) r_pass("decim_word_lo");
    else {
        r_fail("decim_word_lo"); say_bad("", &b1);
        bg_scan(o, 4, &b2);
        if (b2.n) say("(plain place written)");
        emit('\n');
    }
}

/* ============================================ C. window decode (Unit Tester) */

#define WX  200u
#define WY  40u
#define WW  16u
#define WH  8u
#define R1  (WX / 4u)
#define R2  (WW / 4u)
#define SP  64u
#define SRC_GA 0x60000UL                /* grey, 4:2:2 (Figure 9-11) */
#define SRC_GB 0x62000UL                /* grey, planar assist (Figure 9-12) */
#define SRC_CA 0x64000UL                /* coloured, 4:2:2 */
#define SRC_CB 0x66000UL                /* coloured, planar assist */
#define E_YUV  0x11u                    /* CR3E: YUV 4:2:2, line replication, enable */

/* copied from cl46ovl.c ovl_prog (TRM 8564-9134) */
static void ovl_prog(unsigned char cr3e, unsigned int r1sz, unsigned int r1adj,
                     unsigned int r2sz, unsigned int r2adj, unsigned int sdsz,
                     unsigned int wvs, unsigned int wve, unsigned long addr,
                     unsigned int pitch, unsigned char hz, unsigned char vz)
{
    unsigned long a = addr >> 2;
    crtc_w(0x31, hz);                                   /* TRM 8564-8597 */
    crtc_w(0x32, vz);                                   /* TRM 8608-8645 */
    crtc_w(0x33, (unsigned char)r1sz);                  /* TRM 8655-8700 */
    crtc_w(0x34, (unsigned char)r2sz);                  /* TRM 8705-8750 */
    crtc_w(0x35, (unsigned char)sdsz);                  /* TRM 8754-8790 */
    crtc_w(0x36, (unsigned char)((((sdsz >> 8) & 3u) << 4)
                               | (((r2sz >> 8) & 3u) << 2) | ((r1sz >> 8) & 3u)));
    crtc_w(0x37, (unsigned char)wvs);                   /* TRM 8832-8857 */
    crtc_w(0x38, (unsigned char)wve);                   /* TRM 8863-8885 */
    crtc_w(0x39, (unsigned char)((((wve >> 8) & 3u) << 2) | ((wvs >> 8) & 3u)));
    crtc_w(0x3A, (unsigned char)a);                     /* [9:2]   */
    crtc_w(0x3B, (unsigned char)(a >> 8));              /* [17:10] */
    crtc_w(0x3C, (unsigned char)(((a >> 16) & 0x0FUL)   /* [21:18] */
                               | ((unsigned long)((pitch >> 11) & 1u) << 5)));
    crtc_w(0x3D, (unsigned char)(pitch >> 3));          /* [10:3]  */
    crtc_w(0x5D, (unsigned char)((r2adj << 4) | ((unsigned int)(addr & 3UL) << 2) | r1adj));
    crtc_w(0x3E, cr3e);
}
/* 16x8 window at (WX,WY), 1x, over a pitch-64 source: sdsz = W/2 (Eq. 9-4) */
static void std_win(unsigned long src) { ovl_prog(E_YUV, R1, 0, R2, 0, WW / 2u, WY, WY + WH - 1u, src, SP, 0, 0); }

static unsigned char py(unsigned int x, unsigned int l) { return (unsigned char)(0x30u + x * 8u + l * 4u); }
static const unsigned char uvU[WH] = { 0xC0, 0x50, 0xA8, 0x60, 0x90, 0x40, 0xB8, 0x70 };
static const unsigned char uvV[WH] = { 0x58, 0xB0, 0x48, 0xC8, 0x68, 0xA0, 0x78, 0xD0 };

/* both sources of one sub-case: A = U0 Y0 V0 Y1, B = U0 V0 Y1 Y0 */
static void fill_src(unsigned long sa, unsigned long sb, int colour)
{
    unsigned int l, k;
    unsigned long u, v, y0, y1;
    for (l = 0; l < WH; l++)
        for (k = 0; k < WW / 2u; k++) {
            u = colour ? uvU[l] : 0x80; v = colour ? uvV[l] : 0x80;
            y0 = py(2u * k, l); y1 = py(2u * k + 1u, l);
            vw32(sa + (unsigned long)l * SP + 4u * k, u | (y0 << 8) | (v << 16) | (y1 << 24));
            vw32(sb + (unsigned long)l * SP + 4u * k, u | (v << 8) | (y1 << 16) | (y0 << 24));
        }
}

static unsigned char g_px[WW * 4u];
static unsigned int dims[6];
static unsigned long g_ref[WW * WH];
static unsigned long g_pic[WW * WH];
static int g_ut;

static int grab(unsigned long *dst)
{
    unsigned int y, x;
    ut_settle(4);
    if (!ut_capture(0x01, dims)) return 0;
    if (!ut_read_rect(WW, WH, (int)WX, (int)WY)) return 0;
    for (y = 0; y < WH; y++) {
        ut_read_bytes(g_px, WW * 4u);
        for (x = 0; x < WW; x++)
            dst[y * WW + x] = ((unsigned long)g_px[x * 4u + 2u] << 16)
                            | ((unsigned long)g_px[x * 4u + 1u] << 8) | g_px[x * 4u];
    }
    return 1;
}
static unsigned int distinct(const unsigned long *p)
{
    unsigned int i, j, n = 0;
    for (i = 0; i < WW * WH && n < 8u; i++) {
        for (j = 0; j < i; j++) if (p[j] == p[i]) break;
        if (j == i) n++;
    }
    return n;
}

static void win_row(const char *id, unsigned long sa, unsigned long sb, int colour)
{
    unsigned int i, n = 0, fi = 0, nd;

    fill_src(sa, sb, colour);
    crtc_w(0x3F, 0x00);
    std_win(sa);
    if (!grab(g_ref)) { r_fail(id); say("capture A\n"); return; }
    nd = distinct(g_ref);
    if (nd < 4u) {
        r_silent(id); kd("distinct", nd); say("(4:2:2 window not visible) px0="); bgr(g_ref[0]); emit('\n');
        return;
    }
    std_win(sb);                                        /* B with CR3F[4] = 0: must differ */
    if (!grab(g_pic)) { r_fail(id); say("capture B0\n"); return; }
    for (i = 0; i < WW * WH; i++) if (g_pic[i] != g_ref[i]) n++;
    if (!n) { r_silent(id); say("(planar source shown as 4:2:2 equals the 4:2:2 picture: not discriminating)\n"); return; }

    crtc_w(0x3F, 0x10);                                 /* CR3F[4] = 1, CR3E[3:1] = 000 */
    std_win(sb);
    if (!grab(g_pic)) { crtc_w(0x3F, 0x00); r_fail(id); say("capture B1\n"); return; }
    crtc_w(0x3F, 0x00);
    n = 0;
    for (i = 0; i < WW * WH; i++)
        if (g_pic[i] != g_ref[i]) { if (!n) fi = i; n++; }
    if (!n) { r_pass(id); return; }
    r_fail(id); kd("x", WX + fi % WW); kd("y", WY + fi / WW);
    say("got="); bgr(g_pic[fi]); say(" want="); bgr(g_ref[fi]); emit(' '); kd("nbad", n);
    emit('\n');
}

static void case_window(void)
{
    if (!g_ut) {
        r_silent("vap_win_order"); say("(unittester absent)\n");
        r_silent("vap_win_order_uv"); say("(unittester absent)\n");
        return;
    }
    win_row("vap_win_order", SRC_GA, SRC_GB, 0);
    win_row("vap_win_order_uv", SRC_CA, SRC_CB, 1);
    crtc_w(0x3E, 0x00);
    crtc_w(0x3F, 0x00);
}

/* ================================================================== main */

static unsigned char vbuf[512];
static unsigned char sv1d, sv5b, sv5d, sv5e, sv_sr7, sv_sr6;
static unsigned char sv3x[13];          /* CR31-CR3D */

/* ---- system-to-screen BitBLT through the LINEAR aperture (TRM 8207-8216,
 *      13950-13954): while a stream waits for data, a read of display memory
 *      returns valid data; with GR31[5] (Pause) a write is an ordinary write the
 *      engine ignores — through aperture 0 as through A0000 (cl46res covers the
 *      A0000 side).  8x2 bytes, SRCCOPY, destination pitch 8. */
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void case_lfbblt(void)
{
    static const unsigned long D[4] = { 0x44332211UL, 0x88776655UL, 0xCCBBAA99UL, 0x00FFEEDDUL };
    const unsigned long DST = 0x130000UL, P = 0x138000UL, P2 = 0x138010UL, STR = 0x1F0000UL;
    unsigned char sr2 = sr_r(0x02), grb = gr_r(0x0B);
    unsigned long r, w2;
    unsigned int k, t, bad = 0;
    if (g_vram < 0x200000UL) {
        r_silent("blt_rd_sys_lfb"); say("(VRAM < 2 MB)\n");
        r_silent("pause_lfb_wr"); say("(VRAM < 2 MB)\n");
        r_silent("pause_lfb_img"); say("(VRAM < 2 MB)\n");
        return;
    }
    for (k = 0; k < 4u; k++) vw32(DST + 4UL * k, 0xEEEEEEEEUL);
    vw32(P, 0x5A5A5A5AUL); vw32(P2, 0x11111111UL);
    sr_w(0x02, 0xFF); gr_w(0x0B, (unsigned char)(grb | 0x04));
    gr_w(0x20, 7); gr_w(0x21, 0); gr_w(0x22, 1); gr_w(0x23, 0);
    gr_w(0x24, 8); gr_w(0x25, 0); gr_w(0x26, 0); gr_w(0x27, 0);
    gr_w(0x28, (unsigned char)DST); gr_w(0x29, (unsigned char)(DST >> 8)); gr_w(0x2A, (unsigned char)(DST >> 16));
    gr_w(0x2C, 0); gr_w(0x2D, 0); gr_w(0x2E, 0); gr_w(0x2F, 0);
    gr_w(0x30, 0x04); gr_w(0x32, 0x0D);
    gr_w(0x31, 0x02);
    vw32(STR, D[0]);                                   /* stream: the address does not matter */
    r = vr32(P);                                       /* read during the stream */
    gr_w(0x31, 0x20);                                  /* Pause (bit 1 = 0, 8215-8216) */
    vw32(P2, 0xC3C3C3C3UL);
    gr_w(0x31, 0x00);
    for (k = 1; k < 4u; k++) vw32(STR + 4UL * k, D[k]);
    for (t = 1; t && (gr_r(0x31) & 0x03u); t++) ;
    gr_w(0x0B, grb); sr_w(0x02, sr2);
    w2 = vr32(P2);
    if (r == 0x5A5A5A5AUL) r_pass("blt_rd_sys_lfb");
    else { r_fail("blt_rd_sys_lfb"); kv("got", r, 8); say(" want=5A5A5A5A (reads return valid data, 8212)\n"); }
    if (w2 == 0xC3C3C3C3UL) r_pass("pause_lfb_wr");
    else { r_fail("pause_lfb_wr"); kv("got", w2, 8); say(" want=C3C3C3C3 (GR31[5]=1: ordinary write, 8207-8211)\n"); }
    for (k = 0; k < 4u; k++) if (vr32(DST + 4UL * k) != D[k]) bad++;
    if (!bad && !t) bad = 99;
    if (!bad) r_pass("pause_lfb_img");
    else { r_fail("pause_lfb_img"); kd("bad_dw", bad); kv("dw0", vr32(DST), 8); kv("dw3", vr32(DST + 12UL), 8);
           say(" (the paused write must not enter the stream)\n"); }
}

/* MISC b1 = 0 / GRE[4] = 1: no response to display-memory accesses (4731-4733,
 * 11819-11823) — through the linear aperture too. */
static void case_dispmem(void)
{
    const unsigned long A = 0x150100UL;
    unsigned char m = in_byte(0x3CC), gre = gr_r(0x0E);
    unsigned long r;
    if (g_vram < 0x200000UL) { r_silent("misc_b1_lfb"); say("(VRAM < 2 MB)\n"); r_silent("gre_b4_lfb"); say("(VRAM < 2 MB)\n"); return; }
    vw32(A, 0x11223344UL);
    out_byte(0x3C2, (unsigned char)(m & ~0x02));
    vw32(A, 0x55667788UL);
    out_byte(0x3C2, m);
    r = vr32(A);
    if (r == 0x11223344UL) r_pass("misc_b1_lfb");
    else { r_fail("misc_b1_lfb"); kv("got", r, 8); say(" want=11223344 (write with MISC b1=0 landed)\n"); }
    gr_w(0x0E, (unsigned char)(gre | 0x10));
    vw32(A, 0x99AABBCCUL);
    gr_w(0x0E, gre);
    r = vr32(A);
    if (r == 0x11223344UL) r_pass("gre_b4_lfb");
    else { r_fail("gre_b4_lfb"); kv("got", r, 8); say(" want=11223344 (write with GRE[4]=1 landed)\n"); }
}

static void silent_all(const char *why)
{
    static const char *const ids[] = { "yuv12_y", "yuv12_v", "yuv12_u", "yuv12_off",
                                       "decim_lo", "decim_hi_drop", "decim_a21",
                                       "decim_word_hi", "decim_word_lo",
                                       "vap_win_order", "vap_win_order_uv",
                                       "blt_rd_sys_lfb", "pause_lfb_wr", "pause_lfb_img",
                                       "misc_b1_lfb", "gre_b4_lfb" };
    unsigned int i;
    for (i = 0; i < 16u; i++) { r_silent(ids[i]); say("(not run: "); say(why); say(")\n"); }
}

int main(void)
{
    unsigned int i;
    unsigned long bar0 = 0, c4 = 0;
    const char *flat = 0;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");
    sv_sr6 = sr_r(0x06);
    sr_w(0x06, 0x12);                                   /* SR6 key (10597-10620) */
    g_ut = ut_arm();

    vbuf[0] = 'V'; vbuf[1] = 'B'; vbuf[2] = 'E'; vbuf[3] = '2';
    if (vbe_ctl_info(vbuf) == 0x004Fu)
        g_vram = (unsigned long)(vbuf[0x12] | ((unsigned int)vbuf[0x13] << 8)) << 16;

    if (!pci_find_vga()) flat = "GD5446 not on PCI bus 0";
    else {
        bar0 = pci_r32(0x10) & 0xFFFFFFF0UL;
        c4 = pci_r32(0x04) & 0xFFFFUL;
        if (!(c4 & 0x02UL)) flat = "PCI04[1] memory off";
        else if (bar0 < 0x100000UL) flat = "PCI10 not a high base";
    }

    if (vbe_set_mode(0x101) != 0x004Fu) {
        say(TAG); say("FAIL mode set 0101\n"); n_fail++;
    } else {
        sr_w(0x06, 0x12);
        sv_sr7 = sr_r(0x07);
        sv1d = crtc_r(0x1D); sv5b = crtc_r(0x5B); sv5d = crtc_r(0x5D); sv5e = crtc_r(0x5E);
        for (i = 0; i < 13u; i++) sv3x[i] = crtc_r((unsigned char)(0x31u + i));
        sv3e = crtc_r(0x3E); sv3f = crtc_r(0x3F);

        /* window off, no decimation/YUV12, no brightness, buffer 1, colour key off (cl46ovl) */
        crtc_w(0x3E, 0x00);
        crtc_w(0x3F, 0x00);
        crtc_w(0x5B, 0x00);
        crtc_w(0x5E, (unsigned char)(sv5e & ~0x30u));
        crtc_w(0x1D, (unsigned char)(sv1d & ~0x38u));
        if (!(sv_sr7 & 0xF0u)) sr_w(0x07, (unsigned char)(sv_sr7 | 0xF0u));   /* linear (13169) */

        if (!flat) {
            if (get_msw() & 1u) flat = "v86";
            else { gdtr_save(); g_gdt_saved = 1; flat = flat_init(bar0); }
        }
        g_ap0 = bar0; g_ap3 = bar0 + 0xC00000UL;
        say(TAG); kv("pci10", bar0, 8); kv("pci04", c4, 4); kv("sr6", sv_sr6, 2);
        kv("sr7", sv_sr7, 2); kv("sr7now", sr_r(0x07), 2); kv("sr15", sr_r(0x15), 2);
        kv("cr3e", sv3e, 2); kv("cr3f", sv3f, 2);
        kd("vram", g_vram); kd("ut", g_ut); say("flat="); say(flat ? flat : "ok"); emit('\n');

        if (flat) silent_all(flat);
        else {
            case_yuv12();
            case_decim();
            case_window();
            case_lfbblt();
            case_dispmem();
        }

        crtc_w(0x3E, 0x00);
        crtc_w(0x3F, (unsigned char)(sv3f & 0x3Fu));    /* b7-6 read-only */
        for (i = 0; i < 13u; i++) crtc_w((unsigned char)(0x31u + i), sv3x[i]);
        crtc_w(0x5D, sv5d); crtc_w(0x5B, sv5b); crtc_w(0x5E, sv5e); crtc_w(0x1D, sv1d);
        crtc_w(0x3E, sv3e);
        sr_w(0x07, sv_sr7);
    }
    if (g_gdt_saved) gdtr_restore();

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);

    int10_set_mode(0x03);
    if (sv_sr6 != 0x12) sr_w(0x06, 0x0F);
    for (i = 0; i < scr_n; i++) {
        if (scr[i] == '\n') dos_putch('\r');
        dos_putch(scr[i]);
    }
    halt_guest();
    return 0;
}
