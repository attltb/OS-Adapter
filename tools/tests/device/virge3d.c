/*
 * tools/tests/device/virge3d.c
 *
 * ViRGE/DX S3d 3D-ENGINE conformance suite — suite 5 of the spec conformance
 * track (docs/device/CONFORMANCE-VIRGE-DX.md §테스트 계획 ⑤ · part B §9-§13 ·
 * part DX §1.6 / §2.3).
 *
 * The judge is the SPEC.  "spec NNNN" is a line of
 * docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt (DB019-B), "delta NNNN" a
 * line of docs/ref/datasheets/S3-ViRGE-DX-GX-1997-04-delta.txt; where the two
 * differ the delta wins.  Every expected value is computed here from those
 * texts.  No emulator output is a reference.
 *
 * Only what the spec fixes EXACTLY is judged.  The 3D rasteriser leaves the
 * span/edge inclusion rule, the pixel centre and every rounding open (catalog
 * part B 요약 «주지 않는 곳»), so:
 *  - shapes are judged on their CORE only: a band two pixels wide around every
 *    nominal edge (the nominal edge pixel and its outside neighbour) is
 *    don't-care; pixels further out must keep the prefill (catches writes
 *    outside the shape);
 *  - all colour attributes are constant (every delta 0) and integer (S8.7
 *    fraction 0), so no interpolation rule enters;
 *  - into a 16 bpp destination only the 8-bit component values 00 and FF are
 *    used: 8 -> 5 bits gives 0 / 31 under truncation, rounding (saturating)
 *    and any sub-LSB dither alike.  24 bpp destinations take any value (no
 *    reduction).  Bit 15 of a 16 bpp colour pixel is masked except in the MUX
 *    cases, where the spec defines it (7023-7025);
 *  - Z is compared only against EXTREME Z-buffer contents (0000 / FFFF) with a
 *    constant source Z of 8000.0 (S16.15): whatever S16.15 -> 16-bit rule the
 *    engine uses, the stored value lies strictly between, so every compare
 *    code but 000 has one answer.  110 reads «≤» (6992/13325) or «<»
 *    (6995-6996) — the two agree whenever Zs ≠ Zzb, so 110 IS judged here;
 *    000 «never passes» (6986/13319) vs «z-buffering disabled» (6979-6980,
 *    7002-7003) is a real contradiction -> SILENT;
 *  - textures are UNIFORM (every texel the same) and wrapping is on with the
 *    border colour equal to the texel, so the texel address / nearest rounding
 *    / perspective divide cannot change the result.
 *
 * Row:  <id> PASS
 *       <id> FAIL x=<x> y=<y> got=<v> want=<v> nbad=<n> [plane=z|zchg]
 *       <id> SILENT <observation>       — the spec does not fix the result
 *       (a trailing " TMO" = the engine never reported idle; it was reset)
 *   plane=z    : a Z-buffer word that must be unchanged changed (want = prefill)
 *   plane=zchg : a Z-buffer word that must change still holds the prefill
 *
 * Environment.  VBE 0x110 (640x480, 1555 — the 3D 16 bpp format is ZRGB1555,
 * 13254) set by the card's own VBIOS (video_bios = real); 0x101 if 0x110 is
 * refused — the engine's DEST FORMAT does not depend on the display mode.
 * Extensions unlocked (CR38=48h, CR39=A5h, SR08=06h), CR40 bit 0 (S3d
 * registers, 18033-18034), CR66 bit 0 (S3d engine, 11424-11428).  Registers via
 * the old-MMIO window, CR53 bits 4-3 = 10 (5766-5780): the 3D triangle file is
 * A000:B400-B5FF (table 15-1 5832).  ★While old MMIO is on A0000 is not the
 * framebuffer — every prefill and readback happens with it off, through the
 * A0000 64 KB window paged by CR6A bits 5-0 (11596-11612; CR31 bit 0 = 1,
 * 10234-10240; CR35 3-0 / CR51 3-2 cleared so page 0 is page 0).
 *
 * VRAM layout (all < 2 MB, the smallest ViRGE/DX):
 *   000000  16 bpp destination, stride 1280 (the visible 0x110 screen)
 *   100000  24 bpp destination, stride 768
 *   140000   8 bpp destination, stride 256
 *   180000  Z buffer, stride 1280 (Z is always 16 bpp, 13052-13056)
 *   1C0000  texture (4 KB, refilled per case)
 *
 * Ordering and waits as virge2d: every register write waits for a free S3d
 * FIFO slot (MM8504 12-8, 15589-15594); every case waits for engine idle +
 * FIFO empty (MM8504 bit 13 = 1 idle per 15596-15598 — 5866 says the opposite
 * polarity; virgeirq reports that SILENT) before old MMIO goes off.  Bounded;
 * on timeout soft reset (MM8504 15-14, 15693-15699) and TMO.
 *
 * Rows go to VGAREP.TXT and port 0xE9 as produced, to the DOS screen only
 * after mode 3 is restored.
 *
 *   tools/verify-vga.sh virge3d          (both axes)
 *   tools/verify-vga.sh --ours virge3d   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGE3D] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

/* ------------------------------------------------------------------ report */

static char line[160];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[8192];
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
static void dec(unsigned int v)
{
    char b[6]; int n = 0;
    do { b[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) emit(b[--n]);
}

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }

/* ------------------------------------------------------------ VRAM access
 * Valid only while old MMIO is OFF.  64 KB page in CR6A bits 5-0 (11596-11612). */

static unsigned int g_page = 0xFFFFu;
static unsigned char far *vp(unsigned long a)
{
    unsigned int pg = (unsigned int)(a >> 16) & 0x3Fu;
    if (pg != g_page) { crtc_w(0x6A, (unsigned char)pg); g_page = pg; }
    return (unsigned char far *)MK_FP(0xA000, (unsigned int)(a & 0xFFFFUL));
}
static unsigned char vrd8(unsigned long a) { return *vp(a); }
static void vwr8(unsigned long a, unsigned char v) { *vp(a) = v; }
static unsigned int vrd16(unsigned long a) { return *(unsigned int far *)vp(a); }
static void vwr16(unsigned long a, unsigned int v) { *(unsigned int far *)vp(a) = v; }

#define VB_D16   0x000000UL
#define VB_D24   0x100000UL
#define VB_D8    0x140000UL
#define VB_Z     0x180000UL
#define VB_TEX   0x1C0000UL
#define STR16    1280u
#define STR24    768u
#define STR8     256u
#define STRZ     1280u

/* ---------------------------------------------------------------- MMIO */

unsigned long g_v32;

extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];
extern void mm_ld(unsigned int off);
#pragma aux mm_ld = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, es:[bx]" "mov g_v32, eax" "pop es" parm [bx] modify [ax];

static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    crtc_w(0x53, (unsigned char)((cr53_saved & ~0x38) | 0x10));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }

#define MM_SUBSYS 0x8504u
static unsigned int g_tmo_case;

static unsigned long st_rd(void) { mm_ld(MM_SUBSYS); return g_v32; }
static unsigned int fifo_free(unsigned long st) { return (unsigned int)(st >> 8) & 0x1Fu; }
static void engine_reset(void)
{
    g_v32 = 0x8000UL; mm_st(MM_SUBSYS);
    g_v32 = 0x4000UL; mm_st(MM_SUBSYS);
}
static void w32(unsigned int off, unsigned long v)
{
    unsigned int t = 0;
    while (fifo_free(st_rd()) == 0u)
        if (++t == 0u) { g_tmo_case = 1; break; }
    g_v32 = v; mm_st(off);
}
static void wait_idle(void)
{
    unsigned int t = 0;
    unsigned long st;
    for (;;) {
        st = st_rd();
        if ((st & 0x2000UL) && fifo_free(st) == 16u) return;
        if (++t == 0u) break;
    }
    g_tmo_case = 1;
    engine_reset();
}

/* --------------------------------------------- S3d 3D triangle register file
 * §19.4 (spec 12887-14416), triangle view B4xx/B5xx (table 15-1 5832). */
#define T_ZBASE   0xB4D4u   /* 21-3                                12891-12911 */
#define T_DBASE   0xB4D8u   /* 21-3                                12915-12936 */
#define T_CLIPLR  0xB4DCu   /* §19: 10-0 RIGHT, 26-16 LEFT         12946-12969 */
#define T_CLIPTB  0xB4E0u   /* 10-0 BOTTOM, 26-16 TOP              12973-13005 */
#define T_STR     0xB4E4u   /* 27-16 dest, 11-0 flat texture       13009-13032 */
#define T_ZSTR    0xB4E8u   /* 11-0                                13036-13063 */
#define T_TBASE   0xB4ECu   /* 21-3                                13067-13087 */
#define T_TBDR    0xB4F0u   /* texture format                      13091-13128 */
#define T_FOG     0xB4F4u   /* RGB888 (13134 «B0F4» = B4F4 slip)   13132-13153 */
#define T_C0      0xB4F8u
#define T_C1      0xB4FCu
#define T_CMD     0xB500u
/* parameter block B504-B57C, index = (off - B504) / 4 */
#define P_TBV     0
#define P_TBU     1
#define P_DWDX    2
#define P_DWDY    3
#define P_WS      4
#define P_DDDX    5
#define P_DVDX    6
#define P_DUDX    7
#define P_DDDY    8
#define P_DVDY    9
#define P_DUDY    10
#define P_DS      11
#define P_VS      12
#define P_US      13
#define P_DGBDX   14
#define P_DARDX   15
#define P_DGBDY   16
#define P_DARDY   17
#define P_GSBS    18
#define P_ASRS    19
#define P_DZDX    20
#define P_DZDY    21
#define P_ZS      22
#define P_DXDY12  23
#define P_XEND12  24
#define P_DXDY01  25
#define P_XEND01  26
#define P_DXDY02  27
#define P_XS      28
#define P_YS      29
#define P_YCNT    30
#define NPARAM    31
#define P_OFF(i)  (0xB504u + (unsigned int)(i) * 4u)

/* CMD_SET (3D) bits, spec 13219-13375 */
#define K3_AE      0x00000001UL             /* 13230-13243 */
#define K3_HC      0x00000002UL             /* 13245-13250 */
#define DF(n)      ((unsigned long)(n) << 2)   /* 000 8 / 001 ZRGB1555 / 010 RGB888, 13252-13257 */
#define TCF(n)     ((unsigned long)(n) << 5)   /* 13259-13267 */
#define MIPS(n)    ((unsigned long)(n) << 8)   /* 13277-13282 */
#define FLT(n)     ((unsigned long)(n) << 12)  /* 13284-13296; 101 = Fast Bilinear on /DX (delta 1975-1980) */
#define TB(n)      ((unsigned long)(n) << 15)  /* 00 complex 01 modulate 10 decal, 13298-13302 */
#define K3_FE      0x00020000UL             /* 13304-13310 */
#define ABC(n)     ((unsigned long)(n) << 18)  /* 13312-13316 */
#define ZCMP(n)    ((unsigned long)(n) << 20)  /* 13318-13326 */
#define K3_ZUP     0x00800000UL             /* 13336-13338 */
#define ZMODE(n)   ((unsigned long)(n) << 24)  /* 13340-13344 */
#define K3_TWE     0x04000000UL             /* 13346-13350 */
#define CMD3(n)    ((unsigned long)(n) << 27)  /* 13352-13371 */
#define K3_23D     0x80000000UL             /* 13373-13375 */

#define C_GOUR     CMD3(0)
#define C_LIT      CMD3(1)
#define C_UNLIT    CMD3(2)
#define C_LITP     CMD3(5)
#define C_UNLITP   CMD3(6)
#define C_NOP      CMD3(15)
#define NOZ        ZMODE(3)                 /* «No Z-buffering» 13344 */

#define FMT8   0
#define FMT16  1
#define FMT24  2

#define XY(x, y) (((unsigned long)(x) << 16) | (unsigned long)(y))
#define S87(c)   ((unsigned long)(c) << 7)        /* S8.7, sign 0 (14092-14141) */
#define S1120(x) ((unsigned long)(x) << 20)       /* S11.20 (14215-14343) */

static unsigned long P[NPARAM];
static unsigned long g_tstr;         /* B4E4 11-0 */
static unsigned long g_tbdr, g_c0, g_c1, g_fog;
static unsigned long g_cmdx;         /* format bits merged into every command */

/* destination context */
static unsigned int g_fmt;
static unsigned long g_dbase;
static unsigned int g_dstr;

static void ctx(unsigned int fmt)
{
    g_fmt = fmt;
    if (fmt == FMT16) { g_dbase = VB_D16; g_dstr = STR16; }
    else if (fmt == FMT24) { g_dbase = VB_D24; g_dstr = STR24; }
    else { g_dbase = VB_D8; g_dstr = STR8; }
}
static unsigned long dfmt_bits(void) { return DF(g_fmt); }   /* FMT* = DEST FORMAT code */

static unsigned long px_addr(unsigned int x, unsigned int y)
{ return g_dbase + (unsigned long)y * g_dstr + (unsigned long)x * (g_fmt == FMT24 ? 3u : g_fmt == FMT16 ? 2u : 1u); }
static unsigned long px_rd(unsigned int x, unsigned int y)
{
    unsigned long a = px_addr(x, y);
    if (g_fmt == FMT16) return vrd16(a);
    if (g_fmt == FMT8) return vrd8(a);
    /* 24 bpp: blue lowest address, then green, red (11857-11860; DATA1 = blue,
     * 13106-13124) — value returned as R<<16 | G<<8 | B */
    return (unsigned long)vrd8(a) | ((unsigned long)vrd8(a + 1u) << 8) | ((unsigned long)vrd8(a + 2u) << 16);
}
static void px_wr(unsigned int x, unsigned int y, unsigned long v)
{
    unsigned long a = px_addr(x, y);
    if (g_fmt == FMT16) vwr16(a, (unsigned int)v);
    else if (g_fmt == FMT8) vwr8(a, (unsigned char)v);
    else { vwr8(a, (unsigned char)v); vwr8(a + 1u, (unsigned char)(v >> 8)); vwr8(a + 2u, (unsigned char)(v >> 16)); }
}
static unsigned long z_addr(unsigned int x, unsigned int y)
{ return VB_Z + (unsigned long)y * STRZ + (unsigned long)x * 2u; }

/* Destination prefill.  Never equal to an expected colour: 16 bpp keeps bits
 * 15, 14 and 9 = 0 (every judged 16 bpp colour has bit 14 = 1 (R top bit),
 * bit 9 = 1 (G top bit, 03E0) or bit 15 = 1 (MUX z word)); 8 and 24 bpp keep
 * bit 7 of every byte 0 (every expected byte has bit 7 = 1).  Bit 15 = 0 also
 * makes the prefill a MUX «colour» word (7026-7028). */
static unsigned long pre(unsigned int x, unsigned int y)
{
    unsigned int h = x * 37u + y * 101u + ((x ^ y) << 5);
    if (g_fmt == FMT16) return (unsigned long)(h & 0x3DFFu);
    if (g_fmt == FMT8) return (unsigned long)(h & 0x7Fu);
    return ((unsigned long)(h & 0x7Fu) << 16) | ((unsigned long)((h >> 3) & 0x7Fu) << 8) | (unsigned long)((h * 5u >> 2) & 0x7Fu);
}

/* ------------------------------------------------------------ geometry
 * A cell is 40x24 pixels (16 per 640-pixel row); the shape sits at (8,6)
 * size 24x12 inside it.  Cells are allocated in order per destination. */
#define CW 40u
#define CH 24u
static unsigned int g_cell[3];
static unsigned int g_cx, g_cy, g_cw;   /* current check region origin / width */
static unsigned int g_rx, g_ry, g_rw, g_rh;

static void cell_alloc(unsigned int ncells)
{
    unsigned int per = (g_fmt == FMT16) ? 16u : 6u;
    unsigned int k = g_cell[g_fmt];
    if (k % per + ncells > per) k = (k / per + 1u) * per;   /* do not wrap a wide cell */
    g_cx = (k % per) * CW; g_cy = (k / per) * CH; g_cw = CW * ncells;
    g_cell[g_fmt] = k + ncells;
    g_rx = g_cx + 8u; g_ry = g_cy + 6u; g_rw = 24u; g_rh = 12u;
}

/* The nominal rectangle [rx, rx+rw-1] x [ry, ry+rh-1] as a degenerate
 * triangle: side 02 vertical on the left (TXS, TdXdY02 = 0), side 01 vertical
 * on the right (TXEND01, TdXdY01 = 0), rendered bottom-up from TYS = the
 * bottom row (6869-6871, 14354-14367) for SCAN LINE COUNT 01 = rh lines
 * (14371-14398), left to right because 02 is on the left: L/R = 1
 * (14409-14416, 6872-6874; the B.4 field name 18437 says the opposite — the
 * chapter wins).  TXEND12 = TXEND01 and TdXdY12 = 0, so it makes no
 * difference which side an engine uses for which line.  TXEND = x of the
 * «last pixel drawn» (14240-14246, 14287-14293). */
static void geo_rect(unsigned int cnt01, unsigned int cnt12)
{
    P[P_XS] = S1120(g_rx);
    P[P_DXDY02] = 0;
    P[P_XEND01] = S1120(g_rx + g_rw - 1u);
    P[P_DXDY01] = 0;
    P[P_XEND12] = S1120(g_rx + g_rw - 1u);
    P[P_DXDY12] = 0;
    P[P_YS] = g_ry + g_rh - 1u;
    P[P_YCNT] = 0x80000000UL | ((unsigned long)cnt01 << 16) | cnt12;
}

static void par_defaults(void)
{
    unsigned int i;
    for (i = 0; i < NPARAM; i++) P[i] = 0;
    P[P_TBU] = 0;               /* bits 31-29 = 0xx: ViRGE-compatible mode (delta 1990-2003) */
    g_tstr = 0; g_tbdr = 0; g_c0 = 0; g_c1 = 0; g_fog = 0; g_cmdx = 0;
    geo_rect(12, 0);
}
static void set_col(unsigned int a, unsigned int r, unsigned int g, unsigned int b)
{
    P[P_GSBS] = (S87(g) << 16) | S87(b);      /* 14092-14111 */
    P[P_ASRS] = (S87(a) << 16) | S87(r);      /* 14122-14141 */
}

static unsigned long g_zbase_reg = VB_Z;
static unsigned int g_clip_l, g_clip_r, g_clip_t, g_clip_b;

static void setup3d(void)
{
    /* NOP with AE=0: disarms a stale autoexecute (13242-13243) */
    w32(T_CMD, K3_23D | C_NOP);
    w32(T_ZBASE, g_zbase_reg);
    w32(T_DBASE, g_dbase);
    w32(T_CLIPLR, XY(g_clip_l, g_clip_r));
    w32(T_CLIPTB, XY(g_clip_t, g_clip_b));
    w32(T_STR, ((unsigned long)g_dstr << 16) | g_tstr);
    w32(T_ZSTR, STRZ);
    w32(T_TBASE, VB_TEX);
    w32(T_TBDR, g_tbdr);
    w32(T_FOG, g_fog);
    w32(T_C0, g_c0);
    w32(T_C1, g_c1);
}
static void par_write(void)
{
    unsigned int i;
    for (i = 0; i < NPARAM; i++) w32(P_OFF(i), P[i]);
}
/* AE=0: parameters first, the command runs when CMD_SET is written
 * (13232-13233). */
static void tri(unsigned long cmd)
{
    par_write();
    w32(T_CMD, K3_23D | cmd | g_cmdx | dfmt_bits());
}

/* ------------------------------------------------------------ textures
 * Uniform 4 KB at VB_TEX.  Texel layouts: ARGB8888 = A 31-24 R 23-16 G 15-8
 * B 7-0 (blue at the lowest address, as the B4F0/COLOR registers: DATA1 =
 * blue 13106-13108); ARGB1555 = A 15, R 14-10, G 9-5, B 4-0; ARGB4444 = A
 * 15-12 ... B 3-0 (field order as named, 13260-13262, like ZRGB1555).  Flat
 * texture of side 2^s, s = 3 (13277-13282); stride 8 texels (13020-13023). */
static void tex_fill(unsigned int tcf, unsigned long texel)
{
    unsigned int i, bpp = (tcf == 0u) ? 4u : (tcf == 6u) ? 1u : 2u;
    for (i = 0; i < 4096u; i += bpp) {
        if (bpp == 4u) { vwr16(VB_TEX + i, (unsigned int)texel); vwr16(VB_TEX + i + 2u, (unsigned int)(texel >> 16)); }
        else if (bpp == 2u) vwr16(VB_TEX + i, (unsigned int)texel);
        else vwr8(VB_TEX + i, (unsigned char)texel);
    }
    g_tstr = 8u * bpp;
}
/* Non-perspective U/V: S12.8.11 (13792-13809, 13932-13981) -> 2.0 = 2 << 19.
 * Unlit texture, 1TPP (NEAREST), wrap on, border = texel.  TB = decal so a
 * reading that lights «unlit» triangles still gets the texel (7251-7252). */
static void tex_params(unsigned int tcf, unsigned long bdr)
{
    P[P_US] = 2UL << 19; P[P_VS] = 2UL << 19;
    g_tbdr = bdr;
    g_cmdx = TCF(tcf) | MIPS(3) | FLT(4) | TB(2) | K3_TWE;
}

/* ------------------------------------------------------------ judging */

#define SH_NONE  0     /* nothing may change                        */
#define SH_RECT  1     /* core = want                               */
#define SH_CLIP  2     /* core inside the clip box = want, else pre */
#define SH_RTRI  3     /* right triangle, see case_rtri             */
#define SH_CORE_PRE 4  /* rectangle geometry, but the core must keep the prefill */

static unsigned int g_shape;
static unsigned long g_want, g_mask;
static unsigned int g_cl, g_cr, g_ct, g_cb;   /* SH_CLIP box, inclusive */
static unsigned int g_zjudge, g_zchg;          /* Z plane: judge? core must change? */
static unsigned int g_zfill;

static unsigned int n_pass, n_fail, n_silent, n_tmo;
static unsigned int f_x, f_y, f_plane;
static unsigned long f_got, f_want;

/* 0 = outside (must keep prefill), 1 = core, 2 = don't care */
static unsigned int cls(unsigned int x, unsigned int y)
{
    unsigned int x0 = g_rx, y0 = g_ry, x1 = g_rx + g_rw - 1u, y1 = g_ry + g_rh - 1u;
    if (g_shape == SH_NONE) return 0;
    if (g_shape == SH_RTRI) {
        /* rows k = y1 - y (0 = bottom).  Edge A: x <= x1 - 2k; edge B: x <= x1 + 2k. */
        unsigned int k;
        if (y > y1 + 1u || y + 1u < y0 || x + 1u < x0) return 0;
        if (y > y1) return (x <= x1 + 2u) ? 2 : 0;
        if (y < y0) return (x <= x1 + 2u * g_rh) ? 2 : 0;
        k = y1 - y;
        if (x >= x1 + 2u * k + 2u) return 0;
        if (y < y1 && y > y0 && x > x0 && x + 2u * k + 2u <= x1) return 1;
        return 2;
    }
    if (x + 1u >= x0 && x <= x1 + 1u && y + 1u >= y0 && y <= y1 + 1u) {
        if (x > x0 && x < x1 && y > y0 && y < y1) return 1;
        return 2;
    }
    return 0;
}

static unsigned int digits(void) { return g_fmt == FMT24 ? 6u : g_fmt == FMT16 ? 4u : 2u; }

static unsigned int scan_col(void)
{
    unsigned int x, y, n = 0, c;
    unsigned long got, want, m;
    for (y = g_cy; y < g_cy + CH; y++)
        for (x = g_cx; x < g_cx + g_cw; x++) {
            c = cls(x, y);
            if (c == 2u) continue;
            got = px_rd(x, y);
            m = 0xFFFFFFUL;
            want = pre(x, y);
            if (c == 1u) {
                if (g_shape == SH_RECT || g_shape == SH_RTRI) { want = g_want; m = g_mask; }
                else if (g_shape == SH_CLIP) {
                    if (x >= g_cl && x <= g_cr && y >= g_ct && y <= g_cb) { want = g_want; m = g_mask; }
                }
            }
            if ((got & m) != (want & m)) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want & m; f_plane = 0; }
                n++;
            }
        }
    return n;
}
static unsigned int scan_z(void)
{
    unsigned int x, y, n = 0, c, z;
    for (y = g_cy; y < g_cy + CH; y++)
        for (x = g_cx; x < g_cx + g_cw; x++) {
            c = cls(x, y);
            if (c == 2u) continue;
            z = vrd16(z_addr(x, y));
            if (c == 1u && g_zchg) {
                if (z == g_zfill) { if (!n) { f_x = x; f_y = y; f_got = z; f_want = g_zfill; f_plane = 2; } n++; }
            } else if (z != g_zfill) {
                if (!n) { f_x = x; f_y = y; f_got = z; f_want = g_zfill; f_plane = 1; }
                n++;
            }
        }
    return n;
}
static void verdict(const char *id, unsigned int n)
{
    say(id);
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(f_x); say(" y="); dec(f_y);
        if (f_plane == 0u) {
            say(" got="); hex(f_got, digits()); say(" want="); hex(f_want, digits());
        } else {
            say(" got="); hex(f_got, 4);
            say(f_plane == 2u ? " want=!" : " want="); hex(f_want, 4);
        }
        say(" nbad="); dec(n);
        if (f_plane == 1u) say(" plane=z");
        if (f_plane == 2u) say(" plane=zchg");
        n_fail++;
    }
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
    emit('\n');
}
/* colour plane first; the Z plane's first mismatch is shown only when the
 * colour plane has none */
static void judge(const char *id)
{
    unsigned int n1, n2 = 0, sx, sy, sp;
    unsigned long sg, sw;
    n1 = scan_col();
    sx = f_x; sy = f_y; sp = f_plane; sg = f_got; sw = f_want;
    if (g_zjudge) n2 = scan_z();
    if (n1) { f_x = sx; f_y = sy; f_plane = sp; f_got = sg; f_want = sw; }
    verdict(id, n1 + n2);
}

/* SILENT: centre pixel, a core corner pixel, how many core pixels changed. */
static void silent(const char *id)
{
    unsigned int x, y, chg = 0, core = 0, d = digits();
    for (y = g_ry + 1u; y + 1u < g_ry + g_rh; y++)
        for (x = g_rx + 1u; x + 1u < g_rx + g_rw; x++) {
            core++;
            if (px_rd(x, y) != pre(x, y)) chg++;
        }
    say(id); say(" SILENT c="); hex(px_rd(g_rx + g_rw / 2u, g_ry + g_rh / 2u), d);
    say(" l="); hex(px_rd(g_rx + 2u, g_ry + g_rh / 2u), d);
    say(" r="); hex(px_rd(g_rx + g_rw - 3u, g_ry + g_rh / 2u), d);
    say(" chg="); dec(chg); say("/"); dec(core);
    if (g_tmo_case) say(" TMO");
    n_silent++;
}

/* --------------------------------------------------------- case frame */

static void prefill_cell(void)
{
    unsigned int x, y;
    for (y = g_cy; y < g_cy + CH; y++)
        for (x = g_cx; x < g_cx + g_cw; x++)
            px_wr(x, y, pre(x, y));
}
static void zfill_cell(unsigned int v)
{
    unsigned int x, y;
    for (y = g_cy; y < g_cy + CH; y++)
        for (x = g_cx; x < g_cx + g_cw; x++)
            vwr16(z_addr(x, y), v);
}
/* allocate, prefill, defaults; MMIO is left OFF so the case can fill a
 * texture, then go() turns it on and writes the frame registers. */
static void cbegin(unsigned int fmt, unsigned int ncells)
{
    ctx(fmt);
    cell_alloc(ncells);
    prefill_cell();
    par_defaults();
    g_clip_l = 0; g_clip_r = 2047; g_clip_t = 0; g_clip_b = 2047;
    g_shape = SH_RECT; g_mask = (fmt == FMT16) ? 0x7FFFUL : 0xFFFFFFUL;
    g_zjudge = 0; g_zchg = 0;
    g_tmo_case = 0;
}
static void go(void) { mmio_on(); setup3d(); }
static void cend(void) { wait_idle(); mmio_off(); }

/* the colours used below */
#define C16_MAG  0x7C1FUL   /* R=FF G=00 B=FF in ZRGB1555 */
#define C16_GRN  0x03E0UL   /* G=FF                      */
#define C16_RED  0x7C00UL
#define C16_YEL  0x7FE0UL

/* =================================================================== 1
 * Y counts 0: «Either this field or the SCAN LINE COUNT 01 field … must be
 * non-zero for the S3d Engine to draw a triangle» (14386-14388, 14396-14398).
 */
static void case_ycnt0(void)
{
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    geo_rect(0, 0);
    go(); tri(C_GOUR | NOZ); cend();
    g_shape = SH_NONE; judge("tri_ycnt0");

    /* the same with autoexecute: the B57C write is the trigger (13234-13240) */
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    geo_rect(0, 0);
    go();
    w32(T_CMD, K3_23D | C_GOUR | NOZ | DF(1) | K3_AE);
    par_write();
    w32(T_CMD, K3_23D | C_NOP);
    cend();
    g_shape = SH_NONE; judge("tri_ycnt0_ae");
}

/* =================================================================== 2
 * Gouraud triangle, every colour delta 0 (13353; 14092-14141).  Constant
 * integer colour -> the same colour on every drawn pixel.
 */
static void case_gouraud(void)
{
    unsigned int b15;

    /* gour_rect16 — R=FF G=00 B=FF -> 7C1F (bits 14-0; bit 15 SILENT below) */
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    go(); tri(C_GOUR | NOZ); cend();
    g_want = C16_MAG; judge("gour_rect16");
    /* bit 15 of a colour word: 7023-7025 says «bit 15 = 0 … RGB555» but in
     * the MUX paragraph; for normal drawing it is not stated. */
    b15 = (unsigned int)(px_rd(g_rx + g_rw / 2u, g_ry + g_rh / 2u) >> 15) & 1u;
    say("gour_bit15 SILENT bit15="); dec(b15); emit('\n'); n_silent++;

    cbegin(FMT16, 1);
    set_col(0xFF, 0x00, 0xFF, 0x00);
    go(); tri(C_GOUR | NOZ); cend();
    g_want = C16_GRN; judge("gour_rect16_g");

    /* split over the two parts: 6 lines of side 01 then 6 of side 12 */
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    geo_rect(6, 6);
    go(); tri(C_GOUR | NOZ); cend();
    g_want = C16_MAG; judge("gour_split16");

    /* 24 bpp destination (RGB888, 13255): no bit reduction -> any value */
    cbegin(FMT24, 1);
    set_col(0xFF, 0x9A, 0xBC, 0xDE);
    go(); tri(C_GOUR | NOZ); cend();
    g_want = 0x9ABCDEUL; judge("gour_rect24");

    /* 8 bpp palettized destination (13253): how an RGB colour becomes an
     * index is not stated. */
    cbegin(FMT8, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    go(); tri(C_GOUR | NOZ); cend();
    silent("gour_rect8"); emit('\n');

    /* gradient: dR/dX = +4.0 per pixel — sample position / truncation silent */
    cbegin(FMT16, 1);
    set_col(0xFF, 0x00, 0x00, 0x00);
    P[P_DARDX] = S87(4);
    go(); tri(C_GOUR | NOZ); cend();
    silent("gour_grad"); emit('\n');
}

/* =================================================================== 2b
 * Right triangle: v0 = bottom-left, v1 = bottom-right (same row, side 01 has
 * 0 lines), v2 = top-left; side 02 vertical at x0, side 12 from (x1, y1) up
 * to (x0, y0) with |dX/dY| = 2.  Whether TdXdY12 is per +Y or per rendered
 * (upward) line is not stated, so +2.0 gives edge A (x1 - 2k, the right
 * triangle) under one reading and edge B (x1 + 2k) under the other.  Judged:
 * the core of A (inside both shapes) = colour; everything outside A ∪ B
 * (with the 2-pixel band) = prefill.  Two cells wide.
 */
static void case_rtri(void)
{
    cbegin(FMT16, 2);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    P[P_XS] = S1120(g_rx);
    P[P_DXDY02] = 0;
    P[P_XEND12] = S1120(g_rx + g_rw - 1u);
    P[P_DXDY12] = S1120(2);
    P[P_XEND01] = S1120(g_rx + g_rw - 1u);
    P[P_DXDY01] = 0;
    P[P_YS] = g_ry + g_rh - 1u;
    P[P_YCNT] = 0x80000000UL | g_rh;           /* count01 = 0, count12 = 12 */
    go(); tri(C_GOUR | NOZ); cend();
    g_shape = SH_RTRI; g_want = C16_MAG; judge("gour_rtri16");
}

/* =================================================================== 2c
 * Autoexecute and NOP (13230-13243, 13368-13371).
 */
static void case_ae(void)
{
    unsigned int n, n2, sx, fx, fy;
    unsigned long fg, fw;

    /* tri_ae_repeat: AE=1, then two B57C writes with new X in between —
     * each draws (13234-13240).  Two cells; the second rectangle is the
     * first moved one cell (40 px) right. */
    cbegin(FMT16, 2);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    go();
    w32(T_CMD, K3_23D | C_GOUR | NOZ | DF(1) | K3_AE);
    par_write();                                  /* ends with B57C: first */
    g_rx += CW;
    geo_rect(12, 0);
    w32(P_OFF(P_XEND12), P[P_XEND12]);
    w32(P_OFF(P_XEND01), P[P_XEND01]);
    w32(P_OFF(P_XS), P[P_XS]);
    w32(P_OFF(P_YCNT), P[P_YCNT]);                /* second */
    w32(T_CMD, K3_23D | C_NOP);
    cend();
    g_want = C16_MAG;
    sx = g_cx;
    g_cw = CW; g_cx = sx + CW;                    /* right cell, second rectangle */
    n2 = scan_col();
    fx = f_x; fy = f_y; fg = f_got; fw = f_want;
    g_cx = sx; g_rx -= CW;                        /* left cell, first rectangle */
    n = scan_col();
    if (!n && n2) { f_x = fx; f_y = fy; f_got = fg; f_want = fw; f_plane = 0; }
    verdict("tri_ae_repeat", n + n2);

    /* tri_ae_nop: «To turn off autoexecute without executing a command, write
     * … bit cleared to 0 and bits 30-27 = 1111b» (13242-13243); a later B57C
     * write must draw nothing. */
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    go();
    w32(T_CMD, K3_23D | C_GOUR | NOZ | DF(1) | K3_AE);
    w32(T_CMD, K3_23D | C_NOP);
    par_write();
    cend();
    g_shape = SH_NONE; judge("tri_ae_nop");

    /* tri_nop: full parameters, then CMD_SET = NOP with AE=0 (13368). */
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    go(); tri(C_NOP | NOZ); cend();
    g_shape = SH_NONE; judge("tri_nop");
}

/* =================================================================== 5
 * Hardware clipping (13245-13250; 12946-13005): with HC=1 a pixel is drawn
 * only if LEFT <= x <= RIGHT and TOP <= y <= BOTTOM (first / last pixel /
 * line to be drawn).  Field layout per §19 (10-0 RIGHT, 26-16 LEFT; B.4
 * 18225-18227 has it the other way — the chapter wins, as in virge2d).  The
 * clip lines lie inside the core, so their pixels are exact.
 */
static void case_clip(void)
{
    static const char *const ID[5] = { "clip3d_left", "clip3d_right", "clip3d_top", "clip3d_bottom", "clip3d_hc0" };
    unsigned int k;
    for (k = 0; k < 5u; k++) {
        cbegin(FMT16, 1);
        set_col(0xFF, 0xFF, 0x00, 0xFF);
        g_cl = 0; g_cr = 2047; g_ct = 0; g_cb = 2047;
        switch (k) {
        case 0: g_cl = g_rx + 9u; break;
        case 1: g_cr = g_rx + 13u; break;
        case 2: g_ct = g_ry + 4u; break;
        case 3: g_cb = g_ry + 6u; break;
        case 4: break;
        }
        g_clip_l = g_cl; g_clip_r = g_cr; g_clip_t = g_ct; g_clip_b = g_cb;
        if (k == 4u) { g_clip_l = g_clip_r = g_rx + 11u; g_clip_t = g_clip_b = g_ry + 5u; }
        go(); tri(C_GOUR | NOZ | (k == 4u ? 0 : K3_HC)); cend();
        g_shape = SH_CLIP; g_want = C16_MAG;
        judge(ID[k]);
    }
}

/* =================================================================== 3
 * Z buffer (§15.4.6 6976-7003; CMD_SET 22-20, 23, 25-24).  Mode 00 normal.
 * Z buffer word for (x,y) at Z_BASE + y*Z_STRIDE + 2x (12891-12911,
 * 13036-13056, 6981-6983).  Source Z constant 8000.0 (S16.15, 14188-14204).
 * Colour drawn iff the compare passes (7001-7002); with ZUP=1 the Z word is
 * replaced iff it passes (13336-13338) — the stored VALUE (S16.15 -> 16 bit)
 * is not stated, only that it is the source Z, which is neither 0000 nor
 * FFFF under any reading; so «changed» is judged, the value is SILENT.
 */
static unsigned int zpass(unsigned int code, unsigned int zb)
{
    /* Zs strictly between 0000 and FFFF */
    switch (code) {
    case 1: return zb == 0u;        /* Zs >  Zzb */
    case 2: return 0;               /* Zs =  Zzb never at the extremes */
    case 3: return zb == 0u;        /* Zs >= Zzb */
    case 4: return zb != 0u;        /* Zs <  Zzb */
    case 5: return 1;               /* Zs != Zzb */
    case 6: return zb != 0u;        /* Zs <= Zzb (and < : the same here) */
    case 7: return 1;
    }
    return 0;
}
static void zcase(const char *id, unsigned int code, unsigned int zb, unsigned int zup, unsigned long dxmode)
{
    cbegin(FMT16, 1);
    zfill_cell(zb);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    P[P_ZS] = 0x8000UL << 15;
    P[P_TBU] = dxmode;
    go(); tri(C_GOUR | ZMODE(0) | ZCMP(code) | (zup ? K3_ZUP : 0)); cend();
    g_zfill = zb; g_zjudge = 1;
    if (zpass(code, zb)) { g_shape = SH_RECT; g_want = C16_MAG; g_zchg = zup; }
    else { g_shape = SH_CORE_PRE; g_zchg = 0; }
    judge(id);
}
static void case_z(void)
{
    static const char *const ID[16] = {
        0, 0, "zcmp1_z0000", "zcmp1_zFFFF", "zcmp2_z0000", "zcmp2_zFFFF", "zcmp3_z0000", "zcmp3_zFFFF",
        "zcmp4_z0000", "zcmp4_zFFFF", "zcmp5_z0000", "zcmp5_zFFFF", "zcmp6_z0000", "zcmp6_zFFFF",
        "zcmp7_z0000", "zcmp7_zFFFF" };
    unsigned int code, h, zchg, x, y;
    unsigned int zv = 0;

    for (code = 1; code < 8u; code++)
        for (h = 0; h < 2u; h++)
            zcase(ID[code * 2u + h], code, h ? 0xFFFFu : 0x0000u, 1, 0);

    /* the stored Z value for Zs = 8000.0 (zcmp7_zFFFF just ran with ZUP=1;
     * g_rx/g_ry still name its rectangle) */
    zv = vrd16(z_addr(g_rx + g_rw / 2u, g_ry + g_rh / 2u));
    say("z_store SILENT zs=8000.0 stored="); hex(zv, 4); emit('\n'); n_silent++;

    /* 000: «never passes» (6986, 13319) vs «enabled when 22-20 ≠ 000» /
     * «effectively disabled» (6979-6980, 7002-7003) */
    for (h = 0; h < 2u; h++) {
        cbegin(FMT16, 1);
        zfill_cell(h ? 0xFFFFu : 0u);
        set_col(0xFF, 0xFF, 0x00, 0xFF);
        P[P_ZS] = 0x8000UL << 15;
        go(); tri(C_GOUR | ZMODE(0) | ZCMP(0) | K3_ZUP); cend();
        zchg = 0;
        for (y = g_ry + 1u; y + 1u < g_ry + g_rh; y++)
            for (x = g_rx + 1u; x + 1u < g_rx + g_rw; x++)
                if (vrd16(z_addr(x, y)) != (h ? 0xFFFFu : 0u)) zchg++;
        silent(h ? "zcmp0_zFFFF" : "zcmp0_z0000");
        say(" zchg="); dec(zchg); emit('\n');
    }

    /* ZUP = 0: «Never update z-buffer» (13336) — compare always passes */
    zcase("zup0_always", 7, 0x0000u, 0, 0);
    zcase("zup0_cmp4", 4, 0xFFFFu, 0, 0);

    /* ZB MODE 11 «No Z-buffering» (13344): drawn although compare 001 with
     * Zzb = FFFF would fail.  Whether the Z word is touched: SILENT. */
    cbegin(FMT16, 1);
    zfill_cell(0xFFFFu);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    P[P_ZS] = 0x8000UL << 15;
    go(); tri(C_GOUR | ZMODE(3) | ZCMP(1) | K3_ZUP); cend();
    g_shape = SH_RECT; g_want = C16_MAG; judge("zmode11_off");
    zchg = 0;
    for (y = g_ry + 1u; y + 1u < g_ry + g_rh; y++)
        for (x = g_rx + 1u; x + 1u < g_rx + g_rw; x++)
            if (vrd16(z_addr(x, y)) != 0xFFFFu) zchg++;
    say("zmode11_zbuf SILENT zchg="); dec(zchg); emit('\n'); n_silent++;
}

/* =================================================================== 3b
 * MUX buffering (§15.4.7 7006-7051): 16 bpp, no alpha blending, ZUP = 1
 * (7022-7031).  The draw buffer holds colours (bit 15 = 0, the prefill).
 * Pass 1 (ZB MODE 01): a destination colour is always replaced by the source
 * z value, marked bit 15 = 1 (7024, 7034-7038).  Pass 2 (ZB MODE 10), same
 * primitive: destination z equal to the source z -> source colour replaces it
 * (7044-7050), so the core ends as the colour with bit 15 = 0 (7023-7025);
 * pixels that held colours stay (7045-7046).  Compare code 111 both passes.
 */
static void case_mux(void)
{
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    P[P_ZS] = 0x8000UL << 15;
    go(); tri(C_GOUR | ZMODE(1) | ZCMP(7) | K3_ZUP); cend();
    g_shape = SH_RECT; g_want = 0x8000UL; g_mask = 0x8000UL;
    judge("mux_zpass");

    /* same cell, no new prefill */
    g_tmo_case = 0;
    go(); tri(C_GOUR | ZMODE(2) | ZCMP(7) | K3_ZUP); cend();
    g_shape = SH_RECT; g_want = C16_MAG; g_mask = 0xFFFFUL;
    judge("mux_draw");
}

/* =================================================================== 4
 * Textures (§15.4.8.1 7084-7099, CMD_SET 7-5): unlit texture triangle
 * (13355: the lighting step is «used only when a lit triangle is specified»,
 * 7237-7238), 1TPP «the texel nearest … is chosen» (7173, 13289), wrap on,
 * border = texel.  Uniform texture -> every pixel = the texel colour in the
 * destination format.
 */
static void texcase(const char *id, unsigned int fmt, unsigned int tcf, unsigned long texel,
                    unsigned long want, unsigned long mask, unsigned long cmd, unsigned long dxmode)
{
    cbegin(fmt, 1);
    tex_fill(tcf, texel);
    set_col(0xFF, 0x00, 0xFF, 0x00);          /* a source colour unlike the texel */
    tex_params(tcf, (tcf == 0u) ? (texel & 0xFFFFFFUL) : texel);
    P[P_TBU] = dxmode;
    if (cmd == C_UNLITP || cmd == C_LITP) {
        /* perspective: W = 1.0 (S12.19, 13747-13763); U, V = 2.0 in
         * S(4+s).(27-s) = S7.24 (13792-13809), or U23.8 in /DX mode
         * (delta 2314-2321).  Uniform texture: the divide cannot matter. */
        P[P_WS] = 1UL << 19;
        P[P_US] = P[P_VS] = dxmode ? (2UL << 8) : (2UL << 24);
    }
    go(); tri(cmd | NOZ); cend();
    g_want = want; g_mask = mask;
    judge(id);
}
static void case_tex(void)
{
    unsigned long v;

    /* ARGB8888 FF,FF,00,FF -> 7C1F */
    texcase("tex8888_d16", FMT16, 0, 0xFFFF00FFUL, C16_MAG, 0x7FFFUL, C_UNLIT, 0);
    /* ARGB1555 1,31,0,31 = FC1F -> 7C1F (5 -> 5 at the extremes under any 5->8->5) */
    texcase("tex1555_d16", FMT16, 2, 0xFC1FUL, C16_MAG, 0x7FFFUL, C_UNLIT, 0);
    /* ARGB4444 F,F,0,F = FF0F: 4 -> 5 bits unstated (F -> 1E or 1F): judge the
     * top 4 bits of each field, the low bit SILENT */
    texcase("tex4444_d16", FMT16, 1, 0xFF0FUL, 0x781EUL, 0x7BDEUL, C_UNLIT, 0);
    v = px_rd(g_rx + g_rw / 2u, g_ry + g_rh / 2u);
    say("tex4444_lsb SILENT c="); hex(v, 4); emit('\n'); n_silent++;
    /* ARGB8888 -> RGB888: lossless, any value */
    texcase("tex8888_d24", FMT24, 0, 0xFF9ABCDEUL, 0x9ABCDEUL, 0xFFFFFFUL, C_UNLIT, 0);
    /* palettized 8 -> 8 bpp, 1TPP + decal (7207-7210, 13294-13296) */
    texcase("texpal8_d8", FMT8, 6, 0xA7UL, 0xA7UL, 0xFFUL, C_UNLIT, 0);
    /* lit texture, TB = decal: «replaces the source pixel color with the
     * texel color» (7251-7252, 13301) */
    texcase("tex_lit_decal", FMT16, 0, 0xFFFF00FFUL, C16_MAG, 0x7FFFUL, C_LIT, 0);
    /* perspective, unlit (13359; compatible mode) */
    texcase("tex_persp", FMT16, 0, 0xFFFF00FFUL, C16_MAG, 0x7FFFUL, C_UNLITP, 0);
}

/* =================================================================== 4b
 * Lighting at the extremes (§15.4.8.3 7235-7252): colours normalised, 0 =
 * black, 1 = white (7245).  Complex reflection adds with a maximum of 1
 * (7245-7246); modulate multiplies (7248).  With components 00 / FF only:
 * 1·1 = 1, 1·0 = 0·1 = 0; 1+1 -> 1, 1+0 = 1, 0+0 = 0 — the 8-bit rounding
 * rule cannot move a result off 0 / 31 in 1555.
 */
static void litcase(const char *id, unsigned int tb, unsigned long texel,
                    unsigned int r, unsigned int g, unsigned int b, unsigned long want)
{
    cbegin(FMT16, 1);
    tex_fill(0, texel);
    tex_params(0, texel & 0xFFFFFFUL);
    g_cmdx = (g_cmdx & ~TB(3)) | TB(tb);
    set_col(0xFF, r, g, b);
    go(); tri(C_LIT | NOZ); cend();
    g_want = want;
    judge(id);
}
static void case_lit(void)
{
    /* texel (R FF, G FF, B 00) x source (R FF, G 00, B FF) = (FF, 00, 00) */
    litcase("lit_modulate_ext", 1, 0xFFFFFF00UL, 0xFF, 0x00, 0xFF, C16_RED);
    /* texel (R FF, G FF, B 00) + source (R FF, G 00, B 00) = (FF sat, FF, 00) */
    litcase("lit_complex_ext", 0, 0xFFFFFF00UL, 0xFF, 0x00, 0x00, C16_YEL);
}

/* =================================================================== 4c
 * Texture border colour (7254-7257, 13091-13098): wrap off and the texture
 * smaller than the area -> «the texel color is taken from the Texture Border
 * Color register … for all pixels beyond the texture».  U = V = 3000.0 is
 * beyond any texture (largest is 512, s ≤ 9, 13280-13282).  Texel green,
 * border (no alpha field: bits 31-24 reserved, 13124-13128) magenta.
 * Compatible mode only — in /DX mode B4F0 is meaningless (delta 2004-2007).
 */
static void case_border(void)
{
    cbegin(FMT16, 1);
    tex_fill(0, 0xFF00FF00UL);
    tex_params(0, 0x00FF00FFUL);
    g_cmdx &= ~K3_TWE;
    P[P_US] = P[P_VS] = 3000UL << 19;
    set_col(0xFF, 0x00, 0x00, 0x00);
    go(); tri(C_UNLIT | NOZ); cend();
    g_want = C16_MAG;
    judge("tex_border");
}

/* =================================================================== 7
 * /DX mode, MMB508 31-29 = 100 («without D change», delta 1990-2003,
 * 2309-2313).  Only the texture coordinate formats change (delta 2004-2008,
 * 2291-2321); Gouraud and Z are as before.  Non-perspective texture commands
 * are reserved there (2005-2006, 2288-2290), so the texture row is 0110 with
 * wrap on.
 */
#define DXMODE 0x80000000UL
static void case_dx(void)
{
    cbegin(FMT16, 1);
    set_col(0xFF, 0xFF, 0x00, 0xFF);
    P[P_TBU] = DXMODE;
    go(); tri(C_GOUR | NOZ); cend();
    g_want = C16_MAG; judge("dx_gour_rect16");

    texcase("dx_tex_persp", FMT16, 0, 0xFFFF00FFUL, C16_MAG, 0x7FFFUL, C_UNLITP, DXMODE);
    zcase("dx_zcmp4_zFFFF", 4, 0xFFFFu, 1, DXMODE);
}

/* =================================================================== 6
 * Spec-silent formulas — observed, not judged.
 */
static void silent_tex(const char *id, unsigned long texel, unsigned long cmdset, unsigned long cmd,
                       unsigned int a, unsigned int r, unsigned int g, unsigned int b)
{
    cbegin(FMT16, 1);
    tex_fill(0, texel);
    tex_params(0, texel & 0xFFFFFFUL);
    g_cmdx = cmdset;
    if (cmd & CMD3(4)) {                      /* 0101 / 0110: perspective, as texcase */
        P[P_WS] = 1UL << 19;
        P[P_US] = P[P_VS] = 2UL << 24;
    }
    set_col(a, r, g, b);
    g_fog = 0x0000FF00UL;
    go(); tri(cmd); cend();
    silent(id); emit('\n');
}
static void case_silent(void)
{
    unsigned long base = TCF(0) | MIPS(3) | TB(2) | K3_TWE;

    /* bilinear on a uniform texture — weights unstated («8 filter bits») */
    silent_tex("fltr_4tpp", 0xFFFF00FFUL, base | FLT(6), C_UNLIT | NOZ, 0xFF, 0, 0xFF, 0);
    /* 101 = Fast Bilinear on /DX (delta 1975-1980, 2287) — no B508_31 condition */
    silent_tex("fltr_fastbil", 0xFFFF00FFUL, base | FLT(5), C_UNLITP | NOZ, 0xFF, 0, 0xFF, 0);
    /* mipmapped nearest: level layout in memory unstated */
    silent_tex("fltr_m1tpp", 0xFFFF00FFUL, base | FLT(0), C_UNLIT | NOZ, 0xFF, 0, 0xFF, 0);
    /* alpha blending: formula unstated, only «smaller alpha -> destination
     * dominates» (7284-7285) */
    silent_tex("alpha_tex80", 0x80FF00FFUL, base | FLT(4) | ABC(2), C_UNLIT | NOZ, 0xFF, 0, 0xFF, 0);
    silent_tex("alpha_src80", 0xFFFF00FFUL, base | FLT(4) | ABC(3), C_UNLIT | NOZ, 0x80, 0, 0xFF, 0);
    /* fog: which end alpha selects and the formula are unstated (7268-7274) */
    silent_tex("fog_a80", 0xFFFF00FFUL, base | FLT(4) | K3_FE, C_UNLIT | NOZ, 0x80, 0, 0xFF, 0);
    /* Blend4 low nibble 0: which COLOR is index 0 is unstated (7213-7222) */
    {
        cbegin(FMT16, 1);
        tex_fill(6, 0x00UL);   /* 8-bit texels, nibbles 0 */
        tex_params(4, 0);
        g_c0 = 0x00FF00FFUL; g_c1 = 0x0000FF00UL;
        set_col(0xFF, 0, 0, 0);
        go(); tri(C_UNLIT | NOZ); cend();
        silent("blend4_lo0"); emit('\n');
    }
}

/* ================================================================== main */

int main(void)
{
    unsigned int rc, mode = 0x110;
    unsigned char cr40, cr66, cr31, cr35, cr51, cr6a;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    rc = vbe_set_mode(0x110);
    if (rc != 0x004Fu) { mode = 0x101; rc = vbe_set_mode(0x101); }
    if (rc != 0x004Fu) {
        say(TAG); say("FAIL mode set 0110/0101 rc="); hex(rc, 4); emit('\n');
        say(TAG); say("end\n");
        if (rep_h > 4u) dos_close(rep_h);
        int10_set_mode(0x03);
        halt_guest();
        return 1;
    }

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); ir_w(0x3C4, 0x08, 0x06);
    cr40 = crtc_r(0x40); crtc_w(0x40, (unsigned char)(cr40 | 0x01));
    cr66 = crtc_r(0x66); crtc_w(0x66, (unsigned char)(cr66 | 0x01));
    cr31 = crtc_r(0x31); cr35 = crtc_r(0x35); cr51 = crtc_r(0x51); cr6a = crtc_r(0x6A);
    crtc_w(0x31, (unsigned char)(cr31 | 0x01));
    crtc_w(0x35, (unsigned char)(cr35 & 0xF0));
    crtc_w(0x51, (unsigned char)(cr51 & 0xF3));
    say(TAG); say("mode="); hex(mode, 4); say(" CR31="); hex(cr31, 2);
    say(" CR53="); hex(crtc_r(0x53), 2); say(" CR40="); hex(cr40, 2);
    say(" CR66="); hex(cr66, 2); say(" CR6A="); hex(cr6a, 2); emit('\n');

    g_tmo_case = 0;
    mmio_on(); w32(T_CMD, K3_23D | C_NOP); wait_idle(); mmio_off();
    if (g_tmo_case) { say(TAG); say("engine not idle at start (reset)\n"); }

    case_ycnt0();
    case_gouraud();
    case_rtri();
    case_ae();
    case_clip();
    case_z();
    case_mux();
    case_tex();
    case_lit();
    case_border();
    case_dx();
    case_silent();

    mmio_on(); w32(T_CMD, K3_23D | C_NOP); wait_idle(); mmio_off();
    crtc_w(0x6A, cr6a); crtc_w(0x51, cr51); crtc_w(0x35, cr35); crtc_w(0x31, cr31);
    crtc_w(0x66, cr66); crtc_w(0x40, cr40);

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); say(" tmo="); dec(n_tmo); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);

    int10_set_mode(0x03);
    for (rc = 0; rc < scr_n; rc++) {
        if (scr[rc] == '\n') dos_putch('\r');
        dos_putch(scr[rc]);
    }
    halt_guest();
    return 0;
}
