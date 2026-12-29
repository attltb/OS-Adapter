/*
 * tools/tests/device/t64blt.c
 *
 * S3 Trio64 (86C764) Enhanced Commands 엔진(8514/A 호환) 정확 픽셀 적합성 스위트 —
 * Trio64 레그의 스위트 ② (docs/device/CONFORMANCE-TRIO64.md 부 B «엔진»).
 *
 * ★판정자는 스펙이다.  아래의 모든 기대 픽셀은 이 프로그램이 S3 Trio32/Trio64
 *   데이터북 DB014-B (1995-03, docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-
 *   1995-03.txt — 아래 «spec NNNN» 은 그 파일의 줄 번호) 의 규칙에서 직접 계산하고,
 *   VRAM 을 되읽어 비교한다.  에뮬레이터 출력은 기준으로 쓰지 않는다.  우리 엔진은
 *   86Box vid_s3.c 의 포팅이라 86Box 와의 일치는 독립 증거가 아니다 (카탈로그 G2).
 *
 * 한 경우 한 줄 (VGAREP.TXT + 포트 0xE9):
 *   <id> PASS
 *   <id> FAIL x=<x> y=<y> got=<hh> want=<hh> nbad=<n>     (첫 불일치)
 *   <id> SILENT <관측>      — 스펙이 결과를 정하지 않는다, 관측만 적는다
 *   (끝의 " TMO" = 엔진이 유한 대기 안에 idle 이 안 됐다 — 소프트 리셋했다)
 * 검사 영역은 그려지는 사각형보다 몇 픽셀 넓다 — 밖에 쓰는 것도 잡는다.
 *
 * 환경.  VBE 0x101 (640x480x8) 을 카드 자신의 VBIOS 가 설정한다 (ini 가
 * video_bios = real).  그 뒤 스펙이 요구하는 Enhanced 진입을 확인·보충한다:
 *   CR38=48h / CR39=A5h 잠금 해제 (spec 10035, 10048-10050),
 *   CR40 bit0 = 1 — Enhanced 레지스터(x2E8) 접근 (spec 10198-10200, 11251-11252, 4947),
 *   4AE8 bit0 = 1 — Enhanced 기능 (spec 11391-11393, 4948),
 *   CR31 bit3 = 1 — Enhanced 메모리 매핑 (spec 9707-9713, 4963-4964, 5193-5195).
 * 이미 서 있으면 건드리지 않는다.  4AE8 bit5(MIO) 는 끈다 — 켜져 있으면 A0000 이
 * 프레임버퍼가 아니다 (spec 5370-5374).  4AE8 bit2 는 VBIOS 값을 그대로 둔다 —
 * 극성이 스펙 안에서 모순이다 (4979 vs 11397-11399).
 * 엔진은 PORT I/O(xxE8)로 몬다 — V86 에서도 된다.  MMIO 행(mm_*)만 CR53 bit4
 * (spec 10619-10623, 5367-5368) 로 구 MMIO 창을 잠깐 연다.
 * 엔진 피치는 CR50 bits 0,7,6 (spec 10531-10540) 에서 읽고, 화소 (x,y) 의 VRAM
 * 바이트 주소 = y*피치 + x 로 VBE 창(4F05, 4F01 의 입도)을 통해 되읽는다.
 *
 * 순서.  레지스터 쓰기마다 GP_STAT(9AE8 R) bit0 = 0 («≥ 8 슬롯 비어 있음»,
 * spec 11763-11778) 을 기다리고, VRAM 을 읽기 전 bit9 = 0 (not busy, 11791-11793)
 * 그리고 bit10 = 1 (FIFO 전부 빔, 11795-11797) 을 기다린다 — 유한 대기, 시간
 * 초과면 GE-RST 10 → 01 (11371-11375) 로 리셋하고 TMO 를 단다.
 *
 * 명령 워드.  bit0 = 1 (11833).  DRWG-DIR bit6 은 사각형·블릿·이미지에서 0 —
 * 표 11868-11877 과 예제 이진값 5749/5803/6013/6153 이 그렇다 (본문 5784·5977·6130
 * 의 «bit 6 = 1 이 X major» 와 모순, 카탈로그에 이미 적힘).  선에서는 bit6 = 1 이
 * Y major — 표와 5599 둘 다.
 *
 * 우리 축에서 FAIL 이 예상되는 행 (카탈로그 부 B 의 결함 후보):
 *   ext_clip · de0_blt_across · line_de0 · line_lpo · ssv_lpo · img_c16_swp0 ·
 *   img_cp32 · mm_err2 · dstbase16 · srcbase16
 *
 * 화면은 그래픽이라 행은 생성 즉시 VGAREP.TXT 와 0xE9 로, 화면에는 모드 3 복귀 뒤.
 *
 *   tools/verify-vga.sh t64blt          (양축)
 *   tools/verify-vga.sh --ours t64blt   (우리 축만)
 *
 * 빌드: 32 비트 OUT (E2E8 dword) 과 MMIO dword 쓰기 때문에 virge2d 처럼 -3 규칙이 든다.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[T64BLT] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

/* AX=4F05h BH=0 BL=0 (set window A) DX=position in granularity units. */
extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = "mov ax, 4F05h" "xor bx, bx" "int 10h" \
    parm [dx] value [ax] modify [bx cx dx si di];

/* AX=4F00h / 4F01h, ES:DI = buffer in DGROUP (small model: ES := DS). */
extern unsigned int vbe_ctl_info(void __near *buf);
#pragma aux vbe_ctl_info = "push es" "push ds" "pop es" "mov ax, 4F00h" \
    "int 10h" "pop es" parm [di] value [ax] modify [bx cx dx si di];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "push ds" "pop es" "mov ax, 4F01h" \
    "int 10h" "pop es" parm [cx] [di] value [ax] modify [bx cx dx si di];

/* Single 32-bit accesses (a C long store is two word writes). */
unsigned long g_v32;
extern void out32(unsigned int port);
#pragma aux out32 = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];

/* ------------------------------------------------------------------ report */

static char line[128];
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

/* ------------------------------------------------------- framebuffer (VBE)
 * Linear VRAM byte a is read/written through the VBE window at A0000. */

static unsigned long g_pitch;           /* engine pitch in bytes */
static unsigned int g_bank = 0xFFFFu;
static unsigned int g_wmul = 1;         /* window units per 64 KB */

static unsigned char far *fbp(unsigned long a)
{
    unsigned int b = (unsigned int)(a >> 16);
    if (b != g_bank) { vbe_set_window(b * g_wmul); g_bank = b; }
    return (unsigned char far *)MK_FP(0xA000, (unsigned int)(a & 0xFFFFu));
}
static unsigned char lrd(unsigned long a) { return *fbp(a); }
static void lwr(unsigned long a, unsigned char v) { *fbp(a) = v; }
static unsigned char fb_rd(unsigned int x, unsigned int y)
{ return lrd((unsigned long)y * g_pitch + x); }
static void fb_wr(unsigned int x, unsigned int y, unsigned char v)
{ lwr((unsigned long)y * g_pitch + x, v); }

/* Destination prefill.  Every 8th column holds AA/55 (rows y%4 = 0,1) and
 * CC/33 (rows y%4 = 2,3): a source row two above a destination row gives S=CC
 * over D=AA and S=33 over D=55, so one pixel evaluates every (S,D) bit pair of
 * a mix.  The other columns are a non-linear hash. */
static const unsigned char T4[4] = { 0xAA, 0x55, 0xCC, 0x33 };
static unsigned char dval(unsigned int x, unsigned int y)
{
    if (!(x & 7u)) return T4[y & 3u];
    return (unsigned char)(x * 37u + y * 101u + ((x ^ y) << 3) + 0x5Au);
}
typedef unsigned char (*preffn)(unsigned int x, unsigned int y);
static preffn g_pref = dval;
static unsigned char pv(unsigned int x, unsigned int y) { return g_pref(x, y); }
static unsigned char pref_zero(unsigned int x, unsigned int y) { (void)x; (void)y; return 0x00; }

static void prefill(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++)
            fb_wr(x, y, pv(x, y));
}

/* address-keyed prefill for the base cases */
static unsigned char lval(unsigned long a)
{
    return (unsigned char)((unsigned int)a * 37u + (unsigned int)(a >> 8) * 101u +
                           (unsigned int)(a >> 16) * 29u + 0x5Au);
}

/* ------------------------------------------------------------ engine ports */

#define P_SUBSYS 0x42E8u
#define P_ADVFN  0x4AE8u
#define P_CUR_Y  0x82E8u
#define P_CUR_X  0x86E8u
#define P_AXSTP  0x8AE8u        /* DESTY_AXSTP  (11526-11555) */
#define P_DIASTP 0x8EE8u        /* DESTX_DIASTP (11595-11621) */
#define P_ERR    0x92E8u
#define P_ERR2   0x92EAu
#define P_MAJ    0x96E8u
#define P_CMD    0x9AE8u        /* W: CMD (11820), R: GP_STAT (11750) */
#define P_SSV    0x9EE8u
#define P_BKCOL  0xA2E8u
#define P_FGCOL  0xA6E8u
#define P_WMASK  0xAAE8u
#define P_RMASK  0xAEE8u
#define P_CCMP   0xB2E8u
#define P_BKMIX  0xB6E8u
#define P_FGMIX  0xBAE8u
#define P_MF     0xBEE8u
#define P_PIX    0xE2E8u

static unsigned int g_tmo;              /* a wait in this case timed out */
static unsigned int n_pass, n_fail, n_silent, n_tmo;

static unsigned int gp(void) { return in_word(P_CMD); }

/* «A value of 0 read from any particular status bit position guarantees at
 * least as many open FIFO slots as the number of that status bit» (11765-11767):
 * status bit 8 = register bit 0 (11758) -> bit0 = 0 means >= 8 free. */
static void fifo_wait(void)
{
    unsigned int t = 0;
    if (g_tmo) return;
    while (gp() & 0x0001u)
        if (++t == 0u) { g_tmo = 1; break; }
}
static void w(unsigned int port, unsigned int v) { fifo_wait(); out_word(port, v); }
/* BEE8: index in 15-12, data in 11-0 (12270-12271) */
static void mf(unsigned int idx, unsigned int v) { w(P_MF, (idx << 12) | (v & 0x0FFFu)); }
static void pt8(unsigned char b) { fifo_wait(); out_byte(P_PIX, b); }
static void pt16(unsigned int v) { fifo_wait(); out_word(P_PIX, v); }
static void pt32(unsigned long v) { fifo_wait(); g_v32 = v; out32(P_PIX); }

static void engine_reset(void)
{
    out_word(P_SUBSYS, 0x8000u);         /* GE-RST 10 = reset   (11371-11375) */
    out_word(P_SUBSYS, 0x4000u);         /* GE-RST 01 = enabled */
}
static void wait_idle(void)
{
    unsigned int t = 0, st;
    for (;;) {
        st = gp();
        if (!(st & 0x0200u) && (st & 0x0400u)) return;
        if (++t == 0u) break;
    }
    g_tmo = 1;
    engine_reset();
}

/* Pixel update (Figure 13-1, 5240-5260; mix table 12233-12240): new colour =
 * MIX(current, new) where "new" is the colour source, "current" the bitmap. */
static unsigned char mixf(unsigned int m, unsigned char s, unsigned char d)
{
    switch (m & 15u) {
    case 0:  return (unsigned char)~d;
    case 1:  return 0x00;
    case 2:  return 0xFF;
    case 3:  return d;
    case 4:  return (unsigned char)~s;
    case 5:  return (unsigned char)(d ^ s);
    case 6:  return (unsigned char)~(d ^ s);
    case 7:  return s;
    case 8:  return (unsigned char)(~d | ~s);
    case 9:  return (unsigned char)(d | ~s);
    case 10: return (unsigned char)(~d | s);
    case 11: return (unsigned char)(d | s);
    case 12: return (unsigned char)(d & s);
    case 13: return (unsigned char)(~d & s);
    case 14: return (unsigned char)(d & ~s);
    default: return (unsigned char)(~d & ~s);
    }
}

/* ------------------------------------------------------------ judging */

typedef unsigned int (*wantfn)(unsigned int x, unsigned int y);

static unsigned int f_x, f_y, f_want, f_got;

static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w_, unsigned int h, wantfn f)
{
    unsigned int x, y, want, n = 0;
    unsigned char got;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w_; x++) {
            want = f(x, y);
            got = fb_rd(x, y);
            if (got != (unsigned char)want) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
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
        say(" got="); hex(f_got, 2); say(" want="); hex(f_want, 2);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_tmo) { say(" TMO"); n_tmo++; }
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w_, unsigned int h, wantfn f)
{
    verdict(id, scan(x0, y0, w_, h, f));
    emit('\n');
}
/* a readback row: got/want are register values */
static void judge_reg(const char *id, unsigned int got, unsigned int want)
{
    say(id);
    if (got == want) { say(" PASS"); n_pass++; }
    else { say(" FAIL got="); hex(got, 4); say(" want="); hex(want, 4); n_fail++; }
    if (g_tmo) { say(" TMO"); n_tmo++; }
    emit('\n');
}
/* a readback row with two values: PASS iff both match */
static void judge_reg2(const char *id, unsigned int g1, unsigned int g2,
                       unsigned int w1, unsigned int w2)
{
    say(id);
    if (g1 == w1 && g2 == w2) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL got="); hex(g1, 4); say(","); hex(g2, 4);
        say(" want="); hex(w1, 4); say(","); hex(w2, 4); n_fail++;
    }
    if (g_tmo) { say(" TMO"); n_tmo++; }
    emit('\n');
}
static void silent_end(void)
{
    if (g_tmo) say(" TMO");
    emit('\n'); n_silent++;
}

/* --------------------------------------------------------- case frame */

static void setup(void)
{
    mf(0x1, 0);                 /* SCISSORS_T  (12302-12314) */
    mf(0x2, 0);                 /* SCISSORS_L  (12318-12330) */
    mf(0x3, 0x7FF);             /* SCISSORS_B  (12342-12354) */
    mf(0x4, 0x7FF);             /* SCISSORS_R  (12358-12370) */
    mf(0xA, 0x000);             /* PIX_CNTL 00: FRGD_MIX always (12401-12402) */
    mf(0xD, 0x000);             /* MULT_MISC2: bases 0 (12421-12439) */
    mf(0xE, 0x000);             /* MULT_MISC: no compare, inside clip, 16-bit regs */
    w(P_WMASK, 0xFFFFu);        /* all planes written (5519-5520) */
    w(P_RMASK, 0xFFFFu);
    w(P_FGMIX, 0x27);           /* FRGD_COLOR, NEW (5610) */
    w(P_BKMIX, 0x07);
    w(P_FGCOL, 0);
    w(P_BKCOL, 0);
    w(P_CCMP, 0);
}
static void cbegin(unsigned int x0, unsigned int y0, unsigned int w_, unsigned int h)
{
    prefill(x0, y0, w_, h);
    g_tmo = 0;
    setup();
}
static void cend(void) { wait_idle(); }

/* Rectangle: CUR = corner, MAJ_AXIS_PCNT = W-1 (11710-11718), MIN_AXIS_PCNT
 * = H-1 (12290-12296) — the Rectangle Fill example 5743-5749. */
static void rect_par(unsigned int x, unsigned int y, unsigned int w_, unsigned int h)
{
    w(P_CUR_X, x); w(P_CUR_Y, y);
    w(P_MAJ, w_ - 1u); mf(0x0, h - 1u);
}
/* BitBLT / PatBLT: CUR = source (pattern), DESTX/DESTY = destination
 * (5984-6013, 6131-6153, 11531, 11600).  ★11438/11487 call CUR the BitBLT
 * DESTINATION corner — contradicted by 11531/11600 and the example 6007-6009. */
static void blt_par(unsigned int sx, unsigned int sy, unsigned int dx, unsigned int dy,
                    unsigned int w_, unsigned int h)
{
    w(P_CUR_X, sx); w(P_CUR_Y, sy);
    w(P_DIASTP, dx); w(P_AXSTP, dy);
    w(P_MAJ, w_ - 1u); mf(0x0, h - 1u);
}

#define C_FILL   0x40B1u        /* 0100 0000 1011 0001 (5749): fill, +Y, +X, draw */
#define C_BLT    0xC0B1u        /* BitBLT (6013) with D D = 1 */
#define C_PAT    0xE0B1u        /* PatBLT (6153) */
#define C_DRAW   0x0010u        /* bit 4 DRAW YES (11859-11861) */
#define C_PXMD   0x0002u        /* bit 1 across the plane (11835-11837) */
#define C_LPO    0x0004u        /* bit 2 last pixel off (11839-11841) */
#define C_SWP    0x1000u        /* bit 12 low byte first (11901-11903) */
#define C_WAIT   0x0100u        /* bit 8 wait for CPU data (11880-11882) */
#define C_BUS8   0x0000u        /* bits 10-9 (11884-11887) */
#define C_BUS16  0x0200u
#define C_BUS32  0x0400u

/* per-case parameters shared with the want functions */
static unsigned int g_x0, g_y0, g_w, g_h;
static int g_ox, g_oy;
static unsigned char g_col, g_fg, g_bg, g_s, g_wm;
static unsigned int g_m;

static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }
static void set_geo(unsigned int x, unsigned int y, unsigned int w_, unsigned int h)
{ g_x0 = x; g_y0 = y; g_w = w_; g_h = h; }

static unsigned int want_same(unsigned int x, unsigned int y) { return pv(x, y); }
static unsigned int want_fill(unsigned int x, unsigned int y)
{ return in_rect(x, y) ? g_col : pv(x, y); }
static unsigned int want_copy(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return pv(x, y);
    return pv((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy));
}
/* fill through the write mask: (MIX & WM) | (D & ~WM)  (12131-12133) */
static unsigned int want_fillmix(unsigned int x, unsigned int y)
{
    unsigned char d = pv(x, y);
    if (!in_rect(x, y)) return d;
    return (unsigned char)((mixf(g_m, g_s, d) & g_wm) | (d & ~g_wm));
}

/* =================================================================== 1
 * 16 mixes x 4 colour sources (rows 1-6).  Mix = bits 3-0, colour source =
 * bits 6-5 of the selected mix register (12217-12249); PIX_CNTL 00 selects
 * FRGD_MIX for every pixel (12402, 5335-5337).  Cell m = 8x2 at (8m, 4).
 *   mix16_frgd: rectangle fill, CLR-SRC 01 = FRGD_COLOR (12247), S = CC.
 *   mix16_bkgd: rectangle fill, CLR-SRC 00 = BKGD_COLOR (12246), S = CC, while
 *               FRGD_COLOR holds 5A so taking the wrong register shows.
 *   mix16_vram: BitBLT, CLR-SRC 11 = display memory (12249, 6003): S is the
 *               pixel two rows above (CC over AA, 33 over 55 at x%8 = 0).
 *   mix16_cpu:  image transfer through the plane, CLR-SRC 10 = CPU (12248,
 *               5791): 16-bit bus, swap ON, 4 words per line (5845).
 */
static unsigned int a_cell(unsigned int x, unsigned int y) { return y >= 4u && y <= 5u && x < 128u; }
static unsigned int want_mix_reg(unsigned int x, unsigned int y)
{ return a_cell(x, y) ? mixf(x >> 3, g_s, pv(x, y)) : pv(x, y); }
static unsigned int want_mix_vram(unsigned int x, unsigned int y)
{ return a_cell(x, y) ? mixf(x >> 3, pv(x, y - 2u), pv(x, y)) : pv(x, y); }
static unsigned char imgb(unsigned int k) { return (unsigned char)(k * 0x3Bu + 0x11u); }
static unsigned char cpu_s(unsigned int x, unsigned int y)
{
    if (!(x & 7u)) return T4[(y & 1u) + 2u];        /* CC on row 4, 33 on row 5 */
    return imgb(x * 3u + y * 7u);
}
static unsigned int want_mix_cpu(unsigned int x, unsigned int y)
{ return a_cell(x, y) ? mixf(x >> 3, cpu_s(x, y), pv(x, y)) : pv(x, y); }

static void mix_row(const char *id, wantfn f)
{
    unsigned int m, bad = 0, first = 0;
    for (m = 0; m < 16u; m++)
        if (scan(m * 8u, 4, 8, 2, f)) { if (!bad) first = m; bad++; }
    verdict(id, scan(0, 1, 136, 6, f));
    if (bad) { say(" mix="); hex(first, 1); say(" badmix="); dec(bad); }
    emit('\n');
}
static void case_mix(void)
{
    unsigned int m, r, k;

    cbegin(0, 1, 136, 6);
    w(P_FGCOL, 0xCC);
    for (m = 0; m < 16u; m++) { w(P_FGMIX, 0x20u | m); rect_par(m * 8u, 4, 8, 2); w(P_CMD, C_FILL); }
    cend(); g_s = 0xCC;
    mix_row("mix16_frgd", want_mix_reg);

    cbegin(0, 1, 136, 6);
    w(P_BKCOL, 0xCC); w(P_FGCOL, 0x5A);
    for (m = 0; m < 16u; m++) { w(P_FGMIX, 0x00u | m); rect_par(m * 8u, 4, 8, 2); w(P_CMD, C_FILL); }
    cend(); g_s = 0xCC;
    mix_row("mix16_bkgd", want_mix_reg);

    cbegin(0, 1, 136, 6);
    for (m = 0; m < 16u; m++) { w(P_FGMIX, 0x60u | m); blt_par(m * 8u, 2, m * 8u, 4, 8, 2); w(P_CMD, C_BLT); }
    cend();
    mix_row("mix16_vram", want_mix_vram);

    cbegin(0, 1, 136, 6);
    for (m = 0; m < 16u; m++) {
        w(P_FGMIX, 0x40u | m);
        rect_par(m * 8u, 4, 8, 2);
        w(P_CMD, C_FILL | C_SWP | C_BUS16 | C_WAIT);
        for (r = 0; r < 2u; r++)
            for (k = 0; k < 4u; k++)       /* swap ON: low byte = first pixel (5782-5783) */
                pt16(cpu_s(m * 8u + 2u * k, 4u + r) | ((unsigned int)cpu_s(m * 8u + 2u * k + 1u, 4u + r) << 8));
    }
    cend();
    mix_row("mix16_cpu", want_mix_cpu);
}

/* =================================================================== 2
 * Write mask (12120-12141): bit i = 0 leaves plane i.  Fill 16x8 at (24,24).
 */
static void case_wmask(void)
{
    set_geo(24, 24, 16, 8);
    cbegin(21, 21, 22, 14);
    w(P_WMASK, 0x0F); w(P_FGCOL, 0xA5); w(P_FGMIX, 0x27);
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL);
    cend(); g_m = 7; g_s = 0xA5; g_wm = 0x0F;
    judge("wmask_new", 21, 21, 22, 14, want_fillmix);

    cbegin(21, 21, 22, 14);
    w(P_WMASK, 0x3C); w(P_FGCOL, 0xFF); w(P_FGMIX, 0x25);   /* FRGD XOR (5563) */
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL);
    cend(); g_m = 5; g_s = 0xFF; g_wm = 0x3C;
    judge("wmask_xor", 21, 21, 22, 14, want_fillmix);
}

/* =================================================================== 3
 * Scissors (12302-12370): T/L are "the lowest Y/X value that will be drawn",
 * B/R "the highest" — inclusive.  "All bitmap updates are affected by the
 * settings in the clipping registers" (5511-5513).  EXT CLIP = 1 draws only
 * pixels OUTSIDE the clipping rectangle (12487-12489).  Fill 16x8 at (40,40)
 * colour C3; clip_blt copies 16x8 from (40,60) with the clip box inside.
 */
static unsigned int g_cl, g_cr, g_ct, g_cb, g_ext;
static int in_clip(unsigned int x, unsigned int y)
{ return x >= g_cl && x <= g_cr && y >= g_ct && y <= g_cb; }
static unsigned int want_clip(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return pv(x, y);
    if (g_ext ? in_clip(x, y) : !in_clip(x, y)) return pv(x, y);
    return g_col;
}
static unsigned int want_clip_blt(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y) || !in_clip(x, y)) return pv(x, y);
    return pv(x, y + 20u);
}
static void case_clip(void)
{
    static const char *const ID[7] = { "clip_top", "clip_left", "clip_bottom", "clip_right",
                                       "clip_point", "clip_outside", "ext_clip" };
    unsigned int k;
    for (k = 0; k < 7u; k++) {
        g_cl = 0; g_cr = 0x7FF; g_ct = 0; g_cb = 0x7FF; g_ext = 0;
        switch (k) {
        case 0: g_ct = 43; break;
        case 1: g_cl = 45; break;
        case 2: g_cb = 44; break;
        case 3: g_cr = 50; break;
        case 4: g_cl = g_cr = 47; g_ct = g_cb = 43; break;
        case 5: g_cl = 600; break;                  /* the rectangle lies left of it */
        case 6: g_cl = 44; g_cr = 50; g_ct = 42; g_cb = 45; g_ext = 1; break;
        }
        set_geo(40, 40, 16, 8); g_col = 0xC3;
        cbegin(37, 37, 22, 14);
        mf(0x1, g_ct); mf(0x2, g_cl); mf(0x3, g_cb); mf(0x4, g_cr);
        if (g_ext) mf(0xE, 0x020);                  /* MULT_MISC bit 5 */
        w(P_FGCOL, g_col);
        rect_par(40, 40, 16, 8); w(P_CMD, C_FILL);
        cend();
        judge(ID[k], 37, 37, 22, 14, want_clip);
    }

    g_cl = 45; g_cr = 50; g_ct = 41; g_cb = 46;
    set_geo(40, 40, 16, 8);
    cbegin(37, 37, 22, 34);
    mf(0x1, g_ct); mf(0x2, g_cl); mf(0x3, g_cb); mf(0x4, g_cr);
    w(P_FGMIX, 0x67);
    blt_par(40, 60, 40, 40, 16, 8); w(P_CMD, C_BLT);
    cend();
    judge("clip_blt", 37, 37, 22, 34, want_clip_blt);
}

/* =================================================================== 4
 * Colour compare (MULT_MISC bit 8 = enable, bit 7 = SRC NE; 12500-12518,
 * 5240-5253).  SRC NE = 0: no update when the compare colour EQUALS the
 * source; SRC NE = 1: no update when it does NOT equal (12501-12504; 5247-5250
 * say the same).
 * ★What is compared is contradictory: "the source color is used, as opposed
 *   to the destination (bitmap) color" (5251-5253, 12502 "source bitmap") vs
 *   "compared against the current bitmap color" (12183-12185), and 5245/5255
 *   call it the "new color".  With mix NEW the new colour IS the source, and
 *   the prefill puts K in the destination exactly where the source holds K —
 *   so source, new and destination readings give the same pixels.
 * BitBLT 16x4 from (40,60) to (40,40), FRGD_MIX 67 (memory, NEW), K = 6B.
 */
#define KCMP 0x6Bu
static unsigned char pref_cmp(unsigned int x, unsigned int y)
{
    unsigned char v;
    if (x >= 40u && x < 56u && ((y >= 40u && y < 44u) || (y >= 60u && y < 64u)))
        if ((((x - 40u) + (y & 3u)) % 3u) == 0u) return KCMP;
    v = dval(x, y);
    if (v == KCMP) v ^= 1u;
    return v;
}
static unsigned int g_srcne;
static unsigned int want_cmp(unsigned int x, unsigned int y)
{
    unsigned char s, d = pv(x, y);
    if (!in_rect(x, y)) return d;
    s = pv(x, y + 20u);
    if (g_srcne) return (s == KCMP) ? s : d;
    return (s != KCMP) ? s : d;
}
static void case_cmp(void)
{
    unsigned int k;
    g_pref = pref_cmp;
    for (k = 0; k < 2u; k++) {
        g_srcne = k;
        set_geo(40, 40, 16, 4);
        cbegin(37, 37, 22, 30);
        w(P_CCMP, KCMP);
        mf(0xE, k ? 0x180 : 0x100);
        w(P_FGMIX, 0x67);
        blt_par(40, 60, 40, 40, 16, 4); w(P_CMD, C_BLT);
        cend();
        judge(k ? "cmp_srcne1" : "cmp_srcne0", 37, 37, 22, 30, want_cmp);
    }
    g_pref = dval;
}

/* =================================================================== 5
 * Overlapping BitBLT, the four cases of 5986-6000: "If x1 > x2 then X
 * Positive, Srcx = x1, Destx = x2, else Srcx = x1+WIDTH-1, Destx = x2+WIDTH-1
 * (X Negative)", likewise for y.  The destination must hold the ORIGINAL
 * source.  W=12, H=6, 3 columns / 2 rows apart.  Rows 80-93.
 */
static void case_overlap(void)
{
    static const char *const ID[4] = { "blt_ovl_xpyp", "blt_ovl_xnyn", "blt_ovl_xnyp", "blt_ovl_xpyn" };
    static const unsigned char X1[4] = { 8, 5, 5, 8 }, Y1[4] = { 84, 82, 84, 82 };
    static const unsigned char X2[4] = { 5, 8, 8, 5 }, Y2[4] = { 82, 84, 82, 84 };
    unsigned int c, b, x1, y1, x2, y2, xp, yp, sx, sy, dx, dy;
    const unsigned int W = 12, H = 6;

    for (c = 0; c < 4u; c++) {
        b = c * 40u;
        x1 = b + X1[c]; y1 = Y1[c]; x2 = b + X2[c]; y2 = Y2[c];
        xp = x1 > x2; yp = y1 > y2;
        sx = xp ? x1 : x1 + W - 1u;  sy = yp ? y1 : y1 + H - 1u;
        dx = xp ? x2 : x2 + W - 1u;  dy = yp ? y2 : y2 + H - 1u;
        cbegin(b, 80, 32, 14);
        w(P_FGMIX, 0x67);
        blt_par(sx, sy, dx, dy, W, H);
        w(P_CMD, 0xC011u | (xp ? 0x20u : 0u) | (yp ? 0x80u : 0u));
        cend();
        set_geo(x2, y2, W, H);
        g_ox = (int)x1 - (int)x2; g_oy = (int)y1 - (int)y2;
        judge(ID[c], b, 80, 32, 14, want_copy);
    }
}

/* =================================================================== 6
 * PatBLT (6122-6153, 11940-11945).  An 8x8 pattern at (0,48) — x on an 8-pixel
 * boundary as 11943-11945 asks — tiled into the destination.  "Each copy is
 * aligned to an 8-pixel boundary (x coordinate = 0, 8, etc.)" (6126-6127):
 * destination pixel x takes pattern column x & 7.  The rule names only x, so
 * judged destinations start on a y multiple of 8, where the two row readings
 * (y & 7, or y - top) coincide; pat_yalign reports which one holds, unjudged.
 * pat_mono is the across-the-plane PatBLT (6165-6211): PIX_CNTL 11, read
 * plane 0, foreground/background colours as 6209-6211.
 */
static unsigned int pat_p(unsigned int px, unsigned int py) { return pv(px & 7u, 48u + (py & 7u)); }
static unsigned int want_pat(unsigned int x, unsigned int y)
{ return in_rect(x, y) ? mixf(g_m, (unsigned char)pat_p(x, y), pv(x, y)) : pv(x, y); }
static unsigned int want_pat_mono(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return pv(x, y);
    return (pat_p(x, y) & 1u) ? g_fg : g_bg;
}
static void case_pat(void)
{
    unsigned int x, y, ra = 0, rr = 0;
    unsigned char got;

    cbegin(0, 45, 40, 30);
    w(P_FGMIX, 0x67);
    blt_par(0, 48, 13, 64, 21, 8); w(P_CMD, C_PAT);
    cend(); set_geo(13, 64, 21, 8); g_m = 7;
    judge("pat_xalign", 0, 45, 40, 30, want_pat);

    cbegin(0, 45, 40, 30);
    w(P_FGMIX, 0x65);                                   /* memory, XOR */
    blt_par(0, 48, 16, 64, 16, 8); w(P_CMD, C_PAT);
    cend(); set_geo(16, 64, 16, 8); g_m = 5;
    judge("pat_xor", 0, 45, 40, 30, want_pat);

    g_fg = 0x4C; g_bg = 0x93;
    cbegin(0, 45, 40, 30);
    mf(0xA, 0x0C0); w(P_RMASK, 0x01);
    w(P_FGCOL, g_fg); w(P_BKCOL, g_bg); w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    blt_par(0, 48, 13, 64, 21, 8); w(P_CMD, C_PAT | C_PXMD);
    cend(); set_geo(13, 64, 21, 8);
    judge("pat_mono", 0, 45, 40, 30, want_pat_mono);

    /* SILENT: destination top at y = 67 */
    cbegin(0, 45, 40, 30);
    w(P_FGMIX, 0x67);
    blt_par(0, 48, 13, 67, 21, 5); w(P_CMD, C_PAT);
    cend();
    for (y = 67; y < 72u; y++)
        for (x = 13; x < 34u; x++) {
            got = fb_rd(x, y);
            if (got == (unsigned char)pat_p(x, y)) ra++;            /* row = y & 7 */
            if (got == (unsigned char)pat_p(x, y - 67u)) rr++;      /* row = y - top */
        }
    say("pat_yalign SILENT abs="); dec(ra); say(" rel="); dec(rr); say(" of=105");
    silent_end();
}

/* =================================================================== 7
 * Mono expansion through PIX_CNTL (5325-5352, 12401-12405).
 *
 * CPU mask (PIX_CNTL 10, 5339-5344; Image Transfer Across the Plane 5873-5959):
 * bit 1 -> FRGD_MIX, bit 0 -> BKGD_MIX, CMD bits 8 and 1 set, every line
 * starts with a fresh transfer unit, the rest of the last unit is discarded
 * (5916-5923, 5942-5944; 11887-11888 for the dword bus).  BYTE SWP decides which
 * byte of a word comes first (11901-11903).  The order of the bits INSIDE a
 * byte is not stated anywhere (catalog part B §8), so every byte used is a
 * bit-palindrome and the expected pixels hold for MSB-first and LSB-first;
 * every dword repeats one byte (byte order inside a dword is not stated).
 *
 * Display-memory mask (PIX_CNTL 11, 5346-5352, 6026-6110): "When all bits of
 * the read-enabled planes for a pixel are a 1, the mask bit 'ONE' is generated".
 */
static const unsigned char PAL[12] = { 0x81, 0xE7, 0xA5, 0x3C, 0x5A, 0x99, 0x66, 0x18, 0xDB, 0x24, 0xC3, 0x7E };
static unsigned char g_img[64];
static unsigned int g_lstride;          /* bytes of stream per line */
static unsigned int g_mono_wm;          /* 1: the single-plane write (5958-5959) */
static unsigned int g_bgxor;            /* 1: BKGD_MIX = BKGD XOR (5892-5893) */

static unsigned int mbit(unsigned int x, unsigned int y)
{
    unsigned int i = x - g_x0;
    return (g_img[(y - g_y0) * g_lstride + (i >> 3)] >> (7u - (i & 7u))) & 1u;
}
static unsigned int want_mono_cpu(unsigned int x, unsigned int y)
{
    unsigned char d = pv(x, y);
    if (!in_rect(x, y)) return d;
    if (g_mono_wm) return (unsigned char)((d & ~0x04u) | (mbit(x, y) ? 0x04u : 0u));
    if (mbit(x, y)) return g_fg;
    return g_bgxor ? (unsigned char)(d ^ g_bg) : g_bg;
}
static void mono_fill_img(unsigned int lines, unsigned int stride, unsigned int rep4)
{
    unsigned int k;
    g_lstride = stride;
    for (k = 0; k < lines * stride; k++)
        g_img[k] = PAL[(rep4 ? (k >> 2) : k) % 12u];
}
/* bus: 8 / 16 / 32; swp 0/1 */
static void mono_cpu_case(const char *id, unsigned int bus, unsigned int swp, unsigned int w_, unsigned int h)
{
    unsigned int k, n;
    unsigned int cmd = C_FILL | C_WAIT | C_PXMD | (swp ? C_SWP : 0u) |
                       (bus == 8u ? C_BUS8 : bus == 16u ? C_BUS16 : C_BUS32);
    set_geo(24, 24, w_, h);
    cbegin(21, 21, w_ + 6u, h + 6u);
    mf(0xA, 0x080);
    w(P_FGCOL, g_fg); w(P_BKCOL, g_bg);
    if (g_mono_wm) { w(P_FGMIX, 0x02); w(P_BKMIX, 0x01); w(P_WMASK, 0x04); }
    else { w(P_FGMIX, 0x27); w(P_BKMIX, g_bgxor ? 0x05 : 0x07); }
    rect_par(24, 24, w_, h);
    w(P_CMD, cmd);
    n = h * g_lstride;
    if (bus == 8u)
        for (k = 0; k < n; k++) pt8(g_img[k]);
    else if (bus == 16u)
        for (k = 0; k < n; k += 2u)
            pt16(swp ? (g_img[k] | ((unsigned int)g_img[k + 1u] << 8))
                     : (((unsigned int)g_img[k] << 8) | g_img[k + 1u]));
    else
        for (k = 0; k < n; k += 4u)
            pt32(g_img[k] | ((unsigned long)g_img[k + 1u] << 8) |
                 ((unsigned long)g_img[k + 2u] << 16) | ((unsigned long)g_img[k + 3u] << 24));
    cend();
    judge(id, 21, 21, w_ + 6u, h + 6u, want_mono_cpu);
}

static unsigned int g_rm;
static unsigned int want_mono_vram(unsigned int x, unsigned int y)
{
    unsigned char d = pv(x, y), s;
    unsigned int one;
    if (!in_rect(x, y)) return d;
    s = pv(x, y + 20u);
    one = (s & g_rm) == g_rm;
    if (g_mono_wm) return (unsigned char)((d & ~0x04u) | (one ? 0x04u : 0u));
    return one ? g_fg : g_bg;
}
static void mono_vram_case(const char *id, unsigned int rm, unsigned int draw)
{
    g_rm = rm;
    set_geo(40, 40, 16, 8);
    cbegin(37, 37, 22, 34);
    mf(0xA, 0x0C0);
    w(P_RMASK, rm);
    w(P_FGCOL, g_fg); w(P_BKCOL, g_bg);
    if (g_mono_wm) { w(P_FGMIX, 0x02); w(P_BKMIX, 0x01); w(P_WMASK, 0x04); }
    else { w(P_FGMIX, 0x27); w(P_BKMIX, 0x07); }
    blt_par(40, 60, 40, 40, 16, 8);
    w(P_CMD, (C_BLT | C_PXMD) & (draw ? 0xFFFFu : ~C_DRAW));
    cend();
    judge(id, 37, 37, 22, 34, draw ? want_mono_vram : want_same);
}

static void case_mono(void)
{
    g_fg = 0x4C; g_bg = 0x93; g_mono_wm = 0; g_bgxor = 0;
    /* W=20 on a 16-bit bus: (20+15)/16 = 2 words per line (5943) */
    mono_fill_img(3, 4, 0); mono_cpu_case("mono_cpu16_swp1", 16, 1, 20, 3);
    mono_fill_img(3, 4, 0); mono_cpu_case("mono_cpu16_swp0", 16, 0, 20, 3);
    /* W=12 on an 8-bit bus: (12+7)/8 = 2 bytes per line (5942) */
    mono_fill_img(3, 2, 0); mono_cpu_case("mono_cpu8", 8, 1, 12, 3);
    /* W=40 on a 32-bit bus: (40+31)/32 = 2 dwords per line (5944) */
    mono_fill_img(2, 8, 1); mono_cpu_case("mono_cpu32", 32, 1, 40, 2);
    /* the 5892-5895 mixes: FRGD NEW colour 4, BKGD XOR colour 0F */
    g_fg = 0x04; g_bg = 0x0F; g_bgxor = 1;
    mono_fill_img(3, 4, 0); mono_cpu_case("mono_cpu_bgxor", 16, 1, 20, 3);
    g_bgxor = 0;
    /* single-plane write 5958-5959: FRGD logical one, BKGD logical zero, WRT_MASK 4 */
    g_mono_wm = 1;
    mono_fill_img(3, 4, 0); mono_cpu_case("mono_cpu_plane", 16, 1, 20, 3);
    g_mono_wm = 0;

    g_fg = 0x4C; g_bg = 0x93;
    mono_vram_case("mono_vram_rm01", 0x01, 1);
    mono_vram_case("mono_vram_rm81", 0x81, 1);
    g_mono_wm = 1;
    mono_vram_case("mono_vram_plane", 0x01, 1);     /* the example 6063-6069 */
    g_mono_wm = 0;
    mono_vram_case("de0_blt_across", 0x01, 0);      /* DRAW YES = 0 (11859-11861) */
}

/* =================================================================== 8
 * Image transfer through the plane (5775-5861).  FRGD_MIX 47 (CPU, NEW),
 * PIX_CNTL 00, 8 bpp.  Every line starts with a fresh unit, padding is
 * discarded (5812-5823); COUNT = W*H bytes, (W+1)/2*H words, (W+3)/4*H dwords
 * (5842-5846).  The image is a row-major byte array (5779-5780) sent as an
 * Intel CPU loads it (MOVSW/MOVSD, 5372): with swap ON "for Intel-type
 * architectures" (5782-5783) the low byte is the first pixel.  img_c16_swp0
 * packs the words the other way round with swap OFF ("high byte first",
 * 11902) — the same pixels must result.  W=5, H=3 at (24,24).
 */
static unsigned int want_img(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return pv(x, y);
    return imgb((y - g_y0) * g_lstride + (x - g_x0));
}
static void img_case(const char *id, unsigned int bus, unsigned int swp)
{
    unsigned int k, n;
    unsigned int cmd = C_FILL | C_WAIT | (swp ? C_SWP : 0u) |
                       (bus == 8u ? C_BUS8 : bus == 16u ? C_BUS16 : C_BUS32);
    g_lstride = bus == 8u ? 5u : bus == 16u ? 6u : 8u;
    n = 3u * g_lstride;
    set_geo(24, 24, 5, 3);
    cbegin(21, 21, 11, 9);
    w(P_FGMIX, 0x47);
    rect_par(24, 24, 5, 3);
    w(P_CMD, cmd);
    if (bus == 8u)
        for (k = 0; k < n; k++) pt8(imgb(k));
    else if (bus == 16u)
        for (k = 0; k < n; k += 2u)
            pt16(swp ? (imgb(k) | ((unsigned int)imgb(k + 1u) << 8))
                     : (((unsigned int)imgb(k) << 8) | imgb(k + 1u)));
    else
        for (k = 0; k < n; k += 4u)
            pt32(imgb(k) | ((unsigned long)imgb(k + 1u) << 8) |
                 ((unsigned long)imgb(k + 2u) << 16) | ((unsigned long)imgb(k + 3u) << 24));
    cend();
    judge(id, 21, 21, 11, 9, want_img);
}
static void case_img(void)
{
    unsigned int cx, cy, k, st1, st2, st3;

    img_case("img_c8", 8, 1);
    img_case("img_c16_swp1", 16, 1);
    img_case("img_c16_swp0", 16, 0);
    img_case("img_c32", 32, 1);
    /* BUS 10: "The current drawing position ends up one pixel below the lower
     * left hand corner of the image rectangle" (11888-11889, 5951-5952);
     * CUR_X/CUR_Y read back the current position (11439-11440, 11489). */
    cx = in_word(P_CUR_X) & 0x0FFFu;
    cy = in_word(P_CUR_Y) & 0x0FFFu;
    judge_reg2("img_cp32", cx, cy, 24u, 27u);

    /* SILENT: HDW BSY while the command waits for its last word — 11793 says
     * "busy - graphics command is executing", not whether waiting counts. */
    g_lstride = 6;
    set_geo(24, 24, 5, 3);
    cbegin(21, 21, 11, 9);
    w(P_FGMIX, 0x47);
    rect_par(24, 24, 5, 3);
    w(P_CMD, C_FILL | C_WAIT | C_SWP | C_BUS16);
    for (k = 0; k < 16u; k += 2u) pt16(imgb(k) | ((unsigned int)imgb(k + 1u) << 8));
    st1 = gp(); st2 = gp();
    pt16(imgb(16) | ((unsigned int)imgb(17) << 8));
    cend();
    st3 = gp();
    say("busy_mid_xfer SILENT gp_mid="); hex(st1, 4); say(","); hex(st2, 4);
    say(" gp_end="); hex(st3, 4);
    say(scan(21, 21, 11, 9, want_img) ? " pixels=bad" : " pixels=ok");
    silent_end();
}

/* =================================================================== 9
 * Short stroke vectors (6224-6257, 12017-12049) and radial lines (11924-11925).
 * A NOP sets the parameters (6228, 6246: 00010010XXX11111b = swap, 16-bit,
 * draw, radial, LPO, multi-pixel); each 9EE8 byte = direction 7-5 (0 deg = +X,
 * counterclockwise as seen on the screen, 12039-12047 with "110 = 315" read as
 * 111), bit 4 draw/move, bits 3-0 = pixels - 1 (12032-12033).  Two vectors per
 * word, low byte first with swap ON (12022-12023, 6252-6253).  The first pixel
 * is at CUR (11435-11436).  The second vector of every word here is a MOVE, so
 * where a vector leaves the current position (spec-silent) never matters.
 * Radial line: CMD 0001 with bit 3, length MAJ_AXIS_PCNT = pixels - 1 (11718).
 */
static const signed char DXV[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
static const signed char DYV[8] = { 0, -1, -1, -1, 0, 1, 1, 1 };
static unsigned int g_np;
static unsigned int g_px[40], g_py[40];
static unsigned int want_list(unsigned int x, unsigned int y)
{
    unsigned int i;
    for (i = 0; i < g_np; i++)
        if (g_px[i] == x && g_py[i] == y) return g_col;
    return pv(x, y);
}
static void list_vec(unsigned int x, unsigned int y, int dx, int dy, unsigned int n)
{
    unsigned int k;
    for (k = 0; k < n && g_np < 40u; k++, g_np++) {
        g_px[g_np] = (unsigned int)((int)x + (int)k * dx);
        g_py[g_np] = (unsigned int)((int)y + (int)k * dy);
    }
}
#define VCX(d) (30u + 12u * (d))
#define VCY    44u
/* kind: 0 axis dirs, 1 diagonal dirs, 2 all with swap OFF, 3 all with LPO, 4 move only */
static void ssv_case(const char *id, unsigned int kind)
{
    unsigned int d, wd, draw;
    unsigned int cmd = 0x0001u | C_PXMD | 0x0008u | C_DRAW | C_BUS16 | C_SWP;  /* NOP, radial */
    if (kind == 2u) cmd &= ~C_SWP;
    if (kind == 3u) cmd |= C_LPO;
    g_col = 0xE1; g_np = 0;
    cbegin(22, 38, 104, 13);
    w(P_FGCOL, g_col);
    w(P_CMD, cmd);
    for (d = 0; d < 8u; d++) {
        if (kind == 0u && (d & 1u)) continue;
        if (kind == 1u && !(d & 1u)) continue;
        draw = (d << 5) | 0x10u | 3u;           /* 4 pixels */
        w(P_CUR_X, VCX(d)); w(P_CUR_Y, VCY);
        if (kind == 4u) wd = 0x0005u;           /* move 6, then move 1 */
        else if (kind == 2u) wd = draw << 8;    /* high byte first: draw, then move */
        else wd = draw;                         /* low byte first: draw, then move */
        w(P_SSV, wd);
        if (kind != 4u) list_vec(VCX(d), VCY, DXV[d], DYV[d], kind == 3u ? 3u : 4u);
    }
    cend();
    judge(id, 22, 38, 104, 13, want_list);
}
static void case_ssv(void)
{
    unsigned int d;
    ssv_case("ssv_axis", 0);
    ssv_case("ssv_diag", 1);
    ssv_case("ssv_swp0", 2);
    ssv_case("ssv_move", 4);
    ssv_case("ssv_lpo", 3);

    g_col = 0xE1; g_np = 0;
    cbegin(22, 38, 104, 13);
    w(P_FGCOL, g_col);
    for (d = 0; d < 8u; d++) {
        w(P_CUR_X, VCX(d)); w(P_CUR_Y, VCY); w(P_MAJ, 3);
        w(P_CMD, 0x2000u | (d << 5) | 0x0008u | C_DRAW | 0x0001u);
        list_vec(VCX(d), VCY, DXV[d], DYV[d], 4);
    }
    cend();
    judge("line_radial8", 22, 38, 104, 13, want_list);
}

/* ================================================================== 10
 * Axial (Bresenham) lines (5577-5626, 11526-11669, 11705-11718).
 * AXSTP = 2*MIN, DIASTP = 2*(MIN-MAX), ERR = 2*MIN-MAX (-1 for X negative per
 * 5621-5624; 11661-11662 put the -1 on the other side), MAJ = MAX-1 as the
 * example programs it (5618), which by 11717-11718 is MAX pixels.  Every step
 * advances the major axis by one pixel, one pixel per step (5579 "one pixel
 * wide"; 11864-11866).  The step DECISION rule is not written anywhere, so only
 * lines whose pixels no rule can change are judged exactly: horizontal,
 * vertical, 45 deg (from P1 toward P2 there is one straight path).  Negative
 * step/error values are written as 14-bit two's complement (bits 13-0,
 * 11553/11619/11667 — the book never names the encoding; the 8514/A one).
 * A generic slope is judged only structurally (line_struct); its interior is
 * reported against the classic err >= 0 rule, unjudged (line_seq).
 * Prefill 00, colour E1.  Rows 36-63.
 */
static void line_go(unsigned int x1, unsigned int y1, int ax, int dg, int err,
                    unsigned int maj, unsigned int cmd)
{
    w(P_CUR_X, x1); w(P_CUR_Y, y1);
    w(P_AXSTP, (unsigned int)ax & 0x3FFFu);
    w(P_DIASTP, (unsigned int)dg & 0x3FFFu);
    w(P_ERR, (unsigned int)err & 0x3FFFu);
    w(P_MAJ, maj);
    w(P_CMD, cmd);
}
static void line_case(const char *id, unsigned int x1, unsigned int y1, int ax, int dg, int err,
                      unsigned int maj, unsigned int cmd, int dx, int dy, unsigned int n)
{
    g_col = 0xE1; g_np = 0;
    cbegin(16, 36, 170, 28);
    w(P_FGCOL, g_col);
    line_go(x1, y1, ax, dg, err, maj, cmd);
    cend();
    list_vec(x1, y1, dx, dy, n);
    judge(id, 16, 36, 170, 28, want_list);
}
static void case_lines(void)
{
    unsigned int x, y, cnt, yy, prevy = 0, bad = 0, bx = 0, ok = 0, diag = 0;
    int err;
    static unsigned char ys[40];

    g_pref = pref_zero;
    /* (20,50)->(50,50): MAX 30 MIN 0; DDD 101 = +Y, X maj, +X */
    line_case("line_horiz", 20, 50, 0, -60, -30, 29, 0x20B1u, 1, 0, 30);
    /* (60,40)->(60,60): Y major (bit 6 = 1, 5599 + table 11868-11877), DDD 111 */
    line_case("line_vert", 60, 40, 0, -40, -20, 19, 0x20F1u, 0, 1, 20);
    /* (80,40)->(100,60): MAX = MIN = 20, ERR 20 (5622; 19 by 11661 — both > 0) */
    line_case("line_diag45", 80, 40, 40, 0, 20, 19, 0x20B1u, 1, 1, 20);
    /* (120,40)->(100,60): X negative, ERR 19 (5624; 20 by 11662), DDD 100 */
    line_case("line_diag45_nx", 120, 40, 40, 0, 19, 19, 0x2091u, -1, 1, 20);
    /* DRAW YES = 0: "Move the current position only - don't draw" (11859-11861) */
    line_case("line_de0", 20, 50, 0, -60, -30, 29, 0x20A1u, 1, 0, 0);
    /* LAST POF: "Last pixel of line ... will not be drawn" (11839-11841) */
    line_case("line_lpo", 20, 50, 0, -60, -30, 29, 0x20B5u, 1, 0, 29);

    /* (140,40)->(170,49): MAX 30 MIN 9, MAJ 29 -> 30 pixels, x = 140..169.
     * Judged: exactly one E1 pixel in every column 140..169 and none
     * elsewhere; the first at (140,40); y never decreases, steps by 0 or 1,
     * stays in 40..49; nothing else changes.  */
    g_col = 0xE1;
    cbegin(16, 36, 170, 28);
    w(P_FGCOL, g_col);
    line_go(140, 40, 18, -42, -12, 29, 0x20B1u);
    cend();
    for (x = 16; x < 186u && !bad; x++) {
        cnt = 0; yy = 0;
        for (y = 36; y < 64u; y++) {
            unsigned char g = fb_rd(x, y);
            if (g == 0xE1) { cnt++; yy = y; }
            else if (g != 0x00) { bad = 1; bx = x; }
        }
        if (bad) break;
        if (x < 140u || x > 169u) { if (cnt) { bad = 2; bx = x; } continue; }
        if (cnt != 1u) { bad = 3; bx = x; break; }
        if (yy < 40u || yy > 49u || (x == 140u && yy != 40u) ||
            (x > 140u && yy != prevy && yy != prevy + 1u)) { bad = 4; bx = x; break; }
        ys[x - 140u] = (unsigned char)yy;
        prevy = yy;
    }
    say("line_struct");
    if (!bad) { say(" PASS"); n_pass++; }
    else { say(" FAIL x="); dec(bx); say(" why="); dec(bad); n_fail++; }
    if (g_tmo) { say(" TMO"); n_tmo++; }
    emit('\n');

    /* SILENT: the same line against the classic rule (draw, then step:
     * err >= 0 -> diagonal, err += DIASTP, else err += AXSTP). */
    if (!bad) {
        err = -12; yy = 40;
        for (x = 0; x < 30u; x++) {
            if (ys[x] == yy) ok++;
            if (x && ys[x] != ys[x - 1u]) diag++;
            if (err >= 0) { yy++; err -= 42; } else err += 18;
        }
        say("line_seq SILENT classic_match="); dec(ok); say(" of=30 diag="); dec(diag);
        say(" last_y="); dec(ys[29]);
    } else say("line_seq SILENT n/a");
    silent_end();
    g_pref = dval;
}

/* ================================================================== 11
 * Rectangle corners, DRAW YES = 0, NOP.
 * "The rectangle can be defined by specifying any one of the four corners and
 * setting bits 7-5 accordingly" (5753-5761): the same 16x8 set of pixels.
 */
static void case_misc(void)
{
    static const char *const ID[4] = { "fill_corner_tl", "fill_corner_tr", "fill_corner_bl", "fill_corner_br" };
    static const unsigned char CX[4] = { 24, 39, 24, 39 }, CY[4] = { 24, 24, 31, 31 };
    static const unsigned int CM[4] = { 0x40B1u, 0x4091u, 0x4031u, 0x4011u };
    unsigned int k;

    for (k = 0; k < 4u; k++) {
        set_geo(24, 24, 16, 8); g_col = 0x3E;
        cbegin(21, 21, 22, 14);
        w(P_FGCOL, g_col);
        rect_par(CX[k], CY[k], 16, 8); w(P_CMD, CM[k]);
        cend();
        judge(ID[k], 21, 21, 22, 14, want_fill);
    }

    cbegin(21, 21, 22, 14);
    w(P_FGCOL, 0x99);
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL & ~C_DRAW);
    cend();
    judge("de0_fill", 21, 21, 22, 14, want_same);

    cbegin(37, 37, 22, 34);
    w(P_FGMIX, 0x67);
    blt_par(40, 60, 40, 40, 16, 8); w(P_CMD, C_BLT & ~C_DRAW);
    cend();
    judge("de0_blt", 37, 37, 22, 34, want_same);

    /* 0000 = NOP "without writing a pixel" (11921) */
    cbegin(21, 21, 22, 14);
    w(P_FGCOL, 0x99);
    rect_par(24, 24, 16, 8); w(P_CMD, 0x00B1u);
    cend();
    judge("nop_nodraw", 21, 21, 22, 14, want_same);
}

/* ================================================================== 12
 * DST-BASE / SRC-BASE (MULT_MISC2 bits 2-0 / 6-4, 12421-12439; MULT_MISC
 * bits 1-0, 12465-12472): "First destination memory address is in the 2nd
 * MByte of display memory" — pixel (0,0) of the destination is VRAM byte
 * 100000h, whatever the pixel size.  Needs >= 2 MB of VRAM.
 * Check boxes: x 12..27 (bytes) at rows 1..10 of the 1st and 2nd MByte (and in
 * 16 bpp also of 80000h, where a base divided by the pixel size would land).
 */
#define MB1 0x100000UL
static unsigned int g_bpp;              /* bytes per pixel of the current mode */
static unsigned long g_lb[3];
static unsigned int g_nlb;
static unsigned long g_rx0;             /* rect: byte x0 .. x0+bw-1, rows ry0..ry0+rh-1 */
static unsigned int g_rbw, g_ry0, g_rh;
static unsigned long g_rbase;           /* where the rect must land */
static unsigned int g_kind;             /* 0 fill (byte g_col), 1 copy from (src base, rows-6) */
static unsigned long g_sbase;

static void lin_prefill(void)
{
    unsigned int i, y, x;
    for (i = 0; i < g_nlb; i++)
        for (y = 1; y < 11u; y++)
            for (x = 12u * g_bpp; x < 28u * g_bpp; x++)
                lwr(g_lb[i] + y * g_pitch + x, lval(g_lb[i] + y * g_pitch + x));
}
static void lin_judge(const char *id)
{
    unsigned int i, y, x, n = 0;
    unsigned long a;
    unsigned char got, want;
    for (i = 0; i < g_nlb; i++)
        for (y = 1; y < 11u; y++)
            for (x = 12u * g_bpp; x < 28u * g_bpp; x++) {
                a = g_lb[i] + y * g_pitch + x;
                want = lval(a);
                if (g_lb[i] == g_rbase && y >= g_ry0 && y < g_ry0 + g_rh &&
                    x >= g_rx0 && x < g_rx0 + g_rbw)
                    want = g_kind ? lval(g_sbase + (y - 6u) * g_pitch + x) : g_col;
                got = lrd(a);
                if (got != want) {
                    if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                    n++;
                }
            }
    verdict(id, n);
    if (n) { say(" mb="); hex(g_lb[0] >> 16, 2); }
    emit('\n');
}
/* how: 0 MULT_MISC2 DST-BASE, 1 MULT_MISC DEST-BA, 2 MULT_MISC2 SRC-BASE */
static void base_case(const char *id, unsigned int how)
{
    lin_prefill();
    g_tmo = 0;
    setup();
    g_col = 0x5A;
    w(P_FGCOL, g_bpp == 2u ? 0x5A5Au : 0x5Au);       /* both bytes equal: byte order moot */
    if (how == 0u) mf(0xD, 0x001);
    if (how == 1u) mf(0xE, 0x001);
    if (how == 2u) mf(0xD, 0x010);
    if (how < 2u) {
        rect_par(16, 2, 4, 2); w(P_CMD, C_FILL);
        g_kind = 0; g_rbase = MB1; g_ry0 = 2;
    } else {
        w(P_FGMIX, 0x67);
        blt_par(16, 2, 16, 8, 4, 2); w(P_CMD, C_BLT);
        g_kind = 1; g_rbase = 0; g_ry0 = 8; g_sbase = MB1;
    }
    cend();
    mf(0xD, 0); mf(0xE, 0);
    g_rx0 = 16u * g_bpp; g_rbw = 4u * g_bpp; g_rh = 2;
    lin_judge(id);
}

/* ================================================================== 13
 * Readback / status / MMIO.
 */
static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    /* bit 4 ENB MMIO; bits 3-1 and 5 are reserved (10617, 10625) -> written 0 */
    crtc_w(0x53, (unsigned char)((cr53_saved & 0x41u) | 0x10u));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }

static void case_status(void)
{
    unsigned int st, r1, r2, r7;

    /* idle GP_STAT: FIFO bits 7-0 = 0 (8 free, 11770) and 15-11 = 0 (13 free,
     * 11803), bit 9 = 0 (not busy), bit 10 = 1 (all empty); bit 8 reserved. */
    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    st = gp();
    judge_reg("gpstat_idle", st & 0xFEFFu, 0x0400u);

    /* READ_SEL (12534-12558): index 1 = SCISSORS_T, 2 = SCISSORS_L, the index
     * increments with each read.  NOP after the BEE8 writes (12265-12268).
     * Only data bits 11-0 are compared (whether 15-12 echo the index: silent). */
    g_tmo = 0; setup();
    mf(0x1, 0x012); mf(0x2, 0x034);
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x001);
    r1 = in_word(P_MF); r2 = in_word(P_MF);
    judge_reg2("rdsel_autoinc", r1 & 0x0FFFu, r2 & 0x0FFFu, 0x012u, 0x034u);

    /* SILENT: READ_SEL 7 = "9AE8H (Bits 15-13 of the read data are forced to 0)"
     * (12553) — 9AE8 is CMD when written and GP_STAT when read; which one is
     * returned is not said.  Report the value and which reading it matches. */
    g_tmo = 0; setup();
    w(P_CMD, 0x1211u); wait_idle();             /* NOP, swap, 16-bit bus, draw */
    st = gp();
    mf(0xF, 0x007);
    r7 = in_word(P_MF);
    say("rdsel7 SILENT v="); hex(r7, 4);
    say((r7 & 0xE000u) ? " b15_13=set" : " b15_13=0");
    if (r7 == 0x1211u) say(" =cmd");
    else if (r7 == (0x1211u & 0x0FFFu)) say(" =cmd_b12_cleared");
    if (!(r7 & 0xE000u) && (r7 & 0x1EFFu) == (st & 0x1EFFu)) say(" =gpstat");
    silent_end();
}

static void case_mmio(void)
{
    unsigned int e1, e2;

    /* mm_packed_fill — packed MMIO (5420-5425, Table 13-1 5391-5418, examples
     * 5743-5749): ALT_CURXY 8100 (y low, x high, 5465-5467), ALT_PCNT 8148
     * (MIN low, MAJ high, 5747), ALT_MIX 8134 (BKGD low, FRGD high, 5656),
     * FRGD_COLOR 8124, ALT_CMD 8118 (CMD low, CMD2 high).  "Only 32-bit writes
     * (bit 9 of BEE8H_E set to 1) are supported" (5386-5387) — 12525-12526 call
     * the bit don't-care for MMIO; it is set, which satisfies both. */
    set_geo(24, 24, 16, 8); g_col = 0xC3;
    cbegin(21, 21, 22, 14);
    mf(0xE, 0x200);
    mmio_on();
    fifo_wait(); g_v32 = (24UL << 16) | 24UL;             mm_st(0x8100u);
    fifo_wait(); g_v32 = ((16UL - 1UL) << 16) | (8UL - 1UL); mm_st(0x8148u);
    fifo_wait(); g_v32 = (0x27UL << 16) | 0x07UL;         mm_st(0x8134u);
    fifo_wait(); g_v32 = 0xC3UL;                          mm_st(0x8124u);
    fifo_wait(); g_v32 = (unsigned long)C_FILL;           mm_st(0x8118u);
    wait_idle();
    mmio_off();
    mf(0xE, 0x000);
    cend();
    judge("mm_packed_fill", 21, 21, 22, 14, want_fill);

    /* mm_err2 — ALT_ERR 8110 = ERR_TERM (low) + ERR_TERM2 (high) (5400);
     * both read back through the ports, R/W (11652, 11685), bits 13-0. */
    g_tmo = 0; setup();
    mf(0xE, 0x200);
    mmio_on();
    fifo_wait(); g_v32 = (0x0456UL << 16) | 0x0123UL; mm_st(0x8110u);
    wait_idle();
    mmio_off();
    mf(0xE, 0x000);
    e1 = in_word(P_ERR) & 0x3FFFu;
    e2 = in_word(P_ERR2) & 0x3FFFu;
    judge_reg2("mm_err2", e1, e2, 0x0123u, 0x0456u);
}

/* ================================================================== main */

static unsigned char vbuf[512];
static unsigned int g_vram_kb;

static int mode_set(unsigned int mode)
{
    unsigned int gran;
    if (vbe_set_mode(mode) != 0x004Fu) return 0;
    gran = 64;
    if (vbe_mode_info(mode, vbuf) == 0x004Fu) gran = vbuf[4] | ((unsigned int)vbuf[5] << 8);
    g_wmul = (gran && gran <= 64u) ? 64u / gran : 1u;
    g_bank = 0xFFFFu;
    return 1;
}

/* Enhanced mode entry as the book requires; returns the CR50 width or 0. */
static unsigned int g_adv0;
static unsigned int engage(unsigned int want_pl)
{
    unsigned char cr31, cr40, cr50, cr53;
    unsigned int adv, code, wid;
    static const unsigned int WID[8] = { 1024, 640, 800, 1280, 1152, 0, 1600, 0 };

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5);
    cr40 = crtc_r(0x40);
    if (!(cr40 & 0x01)) crtc_w(0x40, (unsigned char)(cr40 | 0x01));
    adv = in_word(P_ADVFN);
    g_adv0 = adv;
    if (!(adv & 0x01u) || (adv & 0x20u)) out_word(P_ADVFN, ((adv | 0x01u) & ~0x20u) & 0x00FFu);
    cr31 = crtc_r(0x31);
    if (!(cr31 & 0x08)) crtc_w(0x31, (unsigned char)(cr31 | 0x08));
    cr50 = crtc_r(0x50);
    cr53 = crtc_r(0x53);
    say(TAG); say("CR40="); hex(cr40, 2); say(" 4AE8="); hex(adv, 4);
    say(" CR31="); hex(cr31, 2); say(" CR50="); hex(cr50, 2); say(" CR53="); hex(cr53, 2);
    say(" CR3A="); hex(crtc_r(0x3A), 2);
    say(" -> CR40="); hex(crtc_r(0x40), 2); say(" 4AE8="); hex(in_word(P_ADVFN), 4);
    say(" CR31="); hex(crtc_r(0x31), 2); emit('\n');
    if (cr53 & 0x10) crtc_w(0x53, (unsigned char)(cr53 & ~0x10));

    code = ((cr50 & 1u) << 2) | ((cr50 >> 6) & 3u);            /* 10531-10540 */
    wid = WID[code];
    if (code == 0u && (crtc_r(0x31) & 0x02)) wid = 2048;
    if (((cr50 >> 4) & 3u) != want_pl || !wid) {
        say(TAG); say("FAIL precondition CR50="); hex(cr50, 2); say(" (pixel length/width)\n");
        n_fail++;
        return 0;
    }
    return wid;
}

static void finish(void)
{
    unsigned int i;
    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); say(" tmo="); dec(n_tmo); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    int10_set_mode(0x03);
    for (i = 0; i < scr_n; i++) {
        if (scr[i] == '\n') dos_putch('\r');
        dos_putch(scr[i]);
    }
    halt_guest();
}

int main(void)
{
    unsigned int wid;
    int big;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    g_vram_kb = 0;
    vbuf[0] = 'V'; vbuf[1] = 'B'; vbuf[2] = 'E'; vbuf[3] = '2';
    if (vbe_ctl_info(vbuf) == 0x004Fu) g_vram_kb = (vbuf[0x12] | ((unsigned int)vbuf[0x13] << 8)) * 64u;
    big = g_vram_kb >= 2048u;

    if (!mode_set(0x101)) {
        say(TAG); say("FAIL mode set 0101\n"); n_fail++;
        finish(); return 1;
    }
    wid = engage(0);
    if (!wid) { finish(); return 1; }
    g_pitch = wid; g_bpp = 1;
    say(TAG); say("mode=0101 pitch="); dec(wid); say(" vram_kb="); dec(g_vram_kb);
    say(" gran_mul="); dec(g_wmul); emit('\n');

    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    if (g_tmo) { say(TAG); say("engine not idle at start (reset)\n"); }

    case_mix();
    case_wmask();
    case_clip();
    case_cmp();
    case_overlap();
    case_pat();
    case_mono();
    case_img();
    case_ssv();
    case_lines();
    case_misc();
    case_status();
    case_mmio();

    if (big) {
        g_nlb = 2; g_lb[0] = 0; g_lb[1] = MB1;
        base_case("dstbase_8", 0);
        base_case("dstba_e_8", 1);
        base_case("srcbase_8", 2);
    } else { say("dstbase_8 SILENT vram<2MB"); silent_end(); }

    /* 16 bpp: the unit of the base is a MByte of memory, not of pixels. */
    if (big && mode_set(0x111)) {
        wid = engage(1);
        if (wid) {
            g_pitch = (unsigned long)wid * 2UL; g_bpp = 2;
            say(TAG); say("mode=0111 pitch="); dec((unsigned int)g_pitch); emit('\n');
            g_nlb = 3; g_lb[0] = 0; g_lb[1] = 0x80000UL; g_lb[2] = MB1;
            base_case("dstbase16", 0);
            base_case("srcbase16", 2);
        }
    } else { say("dstbase16 SILENT mode 0111 or vram<2MB unavailable"); silent_end(); }

    finish();
    return 0;
}
