/*
 * tools/tests/device/t64eng.c
 *
 * S3 Trio64 (86C764) Enhanced Commands 엔진 «나머지» 정확 픽셀 적합성 스위트 —
 * Trio64 레그의 스위트 ④ (docs/device/CONFORMANCE-TRIO64.md 부 B).  스위트 ②
 * (t64blt) 가 다루지 않은 것만 본다:
 *   Trio64 전용 레지스터 되읽기(82EA/86EA/8AEA/8EEA/92EA/96EA · PAT_Y/PAT_X EAE8/EAEA) ·
 *   READ_SEL 나머지 인덱스 · MULT_MISC 나머지 비트(SRC-BA · SLW RMW · D 가 E 를 대체 ·
 *   3/4 MB) · GP_STAT FIFO 필드 형식과 명령 뒤 AE · Polyline/2-point line ·
 *   다각형 채우기(단색 · 색 패턴 · 단색 패턴 · 여러 단계 · 시저 · DRAW YES=0) ·
 *   4-point / Bresenham 사다리꼴 채우기(단색 · 패턴) · packed MMIO 8104-816A ·
 *   16 bpp(VBE 0x111) 와 32 bpp(VBE 0x112, 4F01 이 32 라고 할 때만) 의 사각형 ·
 *   시저 · BitBLT · 단색 확장.
 *
 * ★판정자는 스펙이다.  기대값은 모두 S3 Trio32/Trio64 데이터북 DB014-B (1995-03,
 *   docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt — 아래 «spec NNNN» 은 그
 *   파일의 줄 번호) 에서 이 프로그램이 직접 계산한다.  에뮬레이터 출력은 기준이 아니다.
 *   우리 엔진은 86Box vid_s3.c 포팅이라 86Box 와의 일치는 독립 증거가 아니다 (카탈로그 G2).
 *
 * 한 경우 한 줄 (VGAREP.TXT + 포트 0xE9) — t64blt 와 같은 형식:
 *   <id> PASS
 *   <id> FAIL x=<x> y=<y> got=<hh> want=<hh> nbad=<n>     (첫 불일치)
 *   <id> SILENT <관측>      — 스펙이 결과를 정하지 않는다, 관측만 적는다
 *   (끝의 " TMO" = 엔진이 유한 대기 안에 idle 이 안 됐다 — 소프트 리셋했다;
 *    " edge_chg=a/b" = 판정하지 않은 가장자리 화소 b 개 중 바뀐 것 a 개 — 정보일 뿐)
 *
 * 스펙이 정하지 않는 것은 판정하지 않는다:
 *   · 다각형·사다리꼴의 스팬 포함 규칙(가장자리 화소, 꼭짓점, 첫·끝 줄) — 스펙은 방향
 *     규칙만 준다(6402-6418).  판정 = 이상적인 변에서 M 화소 넘게 안쪽은 채움, M 화소
 *     넘게 바깥은 불변.  수직 변은 M=1, 기운 변은 M=2.  두 단계가 만나는 줄은 침묵.
 *   · Polyline 의 끝점 — «Bresenham parameters are fixed in hardware» (6298), 끝점이
 *     선에 드는지(LAST POF 11839-11841 과의 관계) 침묵.  판정 = P1 부터 끝점 바로 앞까지
 *     (LAST POF=1 이면 그 앞까지), 그리고 이어진 선의 꼭짓점(뒤 선분의 첫 화소).
 *   · 패턴의 행 위상(PatBLT 처럼 x 만 «8 화소 경계» 6435, 6544, 6658) — 도형 윗줄과
 *     PAT_Y 를 8 의 배수에 두어 두 해석이 겹치게 한다.
 *   · 32 bpp 화소의 최상위 바이트 — «the upper byte is a dummy byte providing padding»
 *     (5860-5861) — 32 bpp 에서는 하위 24 비트만 비교한다.
 *   · READ_SEL 필드 폭(«bits 2-0» 12260·12542 vs 값 1010 까지 12546-12556) — 인덱스 A 는 침묵.
 *   · packed 8146 이 READ_SEL 인지(표 13-1 은 MULT_MISC·READ_SEL 을 8144 하나로, 5412) — 침묵.
 *   · FIFO 의 «몇 칸» (타이밍) — 판정은 13 비트 필드가 표(11770-11778, 11803-11816)의
 *     온도계 형식인가 하나뿐.
 *
 * 스펙 안의 모순(이 스위트가 부딪히는 것):
 *   · 다각형 패턴 명령 이진값 6455 (17 자리) · 4-point 색 패턴 6564 = 1011 (다각형) vs 6582
 *     1100 · Bresenham 색 패턴 6679 에 bit1 — 이 스위트는 목록 11950-11959 의 4 비트 값과
 *     단색판(6473·6582·6698)만 bit1 을 켠다.
 *   · Bresenham 사다리꼴 ERR 의 −1: 6621-6624·6630-6633 (X 음수면 −1) vs 11661-11662 ·
 *     11693-11694 (시작 X < 끝 X 면 −1) — 여유 M=2 가 둘 다 덮는다.  6631 edge 2 «ERR_TERM»
 *     (→ ERR_TERM2), 6620 «(MIN-MAX)» (2· 누락).
 *   · 5386-5387 «16-bit reads and writes are supported. Only 32-bit writes (bit 9 of BEE8H_E)»
 *     vs 12525-12526 (bit9 는 MMIO 에 무관) — t64blt 처럼 bit9 를 켜고 dword 로만 쓴다.
 *   · 표 13-1 5409 «SCISSORS T. SCISSORS R … BEE8 1. BEE8 2» (→ L).  packed 다기능 레지스터
 *     값에 인덱스 니블이 드는지 침묵 — BEE8 형식(인덱스 15-12)으로 써서 두 해석을 다 맞춘다.
 *   · 12262 «Indices 0H to 0EH … can be read» vs 12546-12556 (0-4·A·E·D 만).
 *
 * 환경·진입은 t64blt 그대로 (VBE 0x101 을 카드 자신의 VBIOS 가 설정, CR38/39 잠금 해제,
 * CR40 b0, 4AE8 b0, CR31 b3, 4AE8 b5 끔 · 엔진은 PORT I/O · mm_* 행만 CR53 b4 로 구 MMIO 창).
 *
 * 우리 축에서 FAIL 이 예상되는 행 (카탈로그 부 B G5·§2·§3 결함 후보):
 *   rb_cur_y2 · rb_cur_x2 · rb_y2 · rb_x2 · rb_maj2 · rb_pat_y · rb_pat_x (되읽기 없음/미디코드) ·
 *   gp_ae_poly · gp_ae_trap4 · gp_ae_trapb (명령 3/4/5 뒤 AE=0) ·
 *   poly_pat · poly_pat_mono · mm_pat (패턴 원점을 PAT_Y/PAT_X 가 아니라 직전 PatBLT 에서) ·
 *   trap4_solid · trap4_pat · trapb_solid · trapb_pat · mm_trapb (명령 없음).
 *   (그 행들과 그 뒤 몇 행에 TMO 가 붙는 것도 같은 AE 결함이다.)
 *
 * 화면은 그래픽이라 행은 생성 즉시 VGAREP.TXT 와 0xE9 로, 화면에는 모드 3 복귀 뒤.
 *
 *   tools/verify-vga.sh t64eng          (양축)
 *   tools/verify-vga.sh --ours t64eng   (우리 축만)
 *
 * 빌드: 32 비트 OUT (색 레지스터 · E2E8 dword) 과 MMIO dword 쓰기 때문에 t64blt 처럼 -3 규칙이 든다.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[T64ENG] "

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
static unsigned int g_bpp = 1;          /* bytes per pixel of the current mode */
static unsigned long g_cmpm = 0xFFUL;   /* compared bits of a pixel */
static unsigned int g_e32;              /* MULT_MISC bit 9 (CMR 32B) in 32 bpp */

static unsigned char far *fbp(unsigned long a)
{
    unsigned int b = (unsigned int)(a >> 16);
    if (b != g_bank) { vbe_set_window(b * g_wmul); g_bank = b; }
    return (unsigned char far *)MK_FP(0xA000, (unsigned int)(a & 0xFFFFu));
}
static unsigned char lrd(unsigned long a) { return *fbp(a); }
static void lwr(unsigned long a, unsigned char v) { *fbp(a) = v; }

/* A pixel is g_bpp bytes, lowest byte first (the CPU's own view of the
 * packed-pixel frame buffer). */
static unsigned long px_rd(unsigned int x, unsigned int y)
{
    unsigned long a = (unsigned long)y * g_pitch + (unsigned long)x * g_bpp;
    unsigned long v = lrd(a);
    if (g_bpp >= 2u) v |= (unsigned long)lrd(a + 1UL) << 8;
    if (g_bpp == 4u) {
        v |= (unsigned long)lrd(a + 2UL) << 16;
        v |= (unsigned long)lrd(a + 3UL) << 24;
    }
    return v;
}
static void px_wr(unsigned int x, unsigned int y, unsigned long v)
{
    unsigned long a = (unsigned long)y * g_pitch + (unsigned long)x * g_bpp;
    lwr(a, (unsigned char)v);
    if (g_bpp >= 2u) lwr(a + 1UL, (unsigned char)(v >> 8));
    if (g_bpp == 4u) {
        lwr(a + 2UL, (unsigned char)(v >> 16));
        lwr(a + 3UL, (unsigned char)(v >> 24));
    }
}

/* Destination prefill (t64blt): every 8th column AA/55/CC/33, the rest a
 * non-linear hash.  Wider pixels take further bytes of the hash elsewhere. */
static const unsigned char T4[4] = { 0xAA, 0x55, 0xCC, 0x33 };
static unsigned char dval(unsigned int x, unsigned int y)
{
    if (!(x & 7u)) return T4[y & 3u];
    return (unsigned char)(x * 37u + y * 101u + ((x ^ y) << 3) + 0x5Au);
}
typedef unsigned char (*preffn)(unsigned int x, unsigned int y);
static preffn g_pref = dval;
static unsigned char pref_zero(unsigned int x, unsigned int y) { (void)x; (void)y; return 0x00; }
static unsigned long pv(unsigned int x, unsigned int y)
{
    unsigned long v = g_pref(x, y);
    if (g_bpp >= 2u) v |= (unsigned long)g_pref(x + 211u, y + 13u) << 8;
    if (g_bpp == 4u) {
        v |= (unsigned long)g_pref(x + 97u, y + 151u) << 16;
        v |= (unsigned long)g_pref(x + 389u, y + 71u) << 24;
    }
    return v;
}

static void prefill(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++)
            px_wr(x, y, pv(x, y));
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
#define P_CUR_Y2 0x82EAu        /* Trio64 (11451-11465) */
#define P_CUR_X  0x86E8u
#define P_CUR_X2 0x86EAu        /* Trio64 (11500-11514) */
#define P_AXSTP  0x8AE8u        /* DESTY_AXSTP  (11526-11555) */
#define P_Y2     0x8AEAu        /* Y2_AXSTP2, Trio64 (11559-11591) */
#define P_DIASTP 0x8EE8u        /* DESTX_DIASTP (11595-11621) */
#define P_X2     0x8EEAu        /* X2 / DIASTP2, Trio64 (11632-11646) */
#define P_ERR    0x92E8u
#define P_ERR2   0x92EAu        /* Trio64 (11683-11701) */
#define P_MAJ    0x96E8u
#define P_MAJ2   0x96EAu        /* Trio64 (11732-11746) */
#define P_CMD    0x9AE8u        /* W: CMD (11820), R: GP_STAT (11750) */
#define P_CMD2   0x9AEAu        /* Trio64 (11973-12004) */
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
#define P_PATY   0xEAE8u        /* Trio64 (12602-12616) */
#define P_PATX   0xEAEAu        /* Trio64 (12628-12642) */

static unsigned int g_tmo;              /* a wait in this case timed out */
static unsigned int n_pass, n_fail, n_silent, n_tmo;
static unsigned int g_st;               /* the last GP_STAT wait_idle read */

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
static void pt16(unsigned int v) { fifo_wait(); out_word(P_PIX, v); }
static void w32(unsigned int port, unsigned long v) { fifo_wait(); g_v32 = v; out32(port); }
/* A2E8/A6E8/AAE8/AEE8/B2E8: 32-bit registers when MULT_MISC bit 9 = 1, «byte
 * and word accesses cannot be made» (12520-12523) — used in 32 bpp only. */
static void wc(unsigned int port, unsigned long v)
{
    if (g_e32) w32(port, v); else w(port, (unsigned int)v);
}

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
        g_st = st;
        if (!(st & 0x0200u) && (st & 0x0400u)) return;
        if (++t == 0u) break;
    }
    g_tmo = 1;
    engine_reset();
}

/* Pixel update (Figure 13-1, 5240-5260; mix table 12233-12240). */
static unsigned long mixl(unsigned int m, unsigned long s, unsigned long d)
{
    switch (m & 15u) {
    case 0:  return ~d;
    case 1:  return 0UL;
    case 2:  return ~0UL;
    case 3:  return d;
    case 4:  return ~s;
    case 5:  return d ^ s;
    case 6:  return ~(d ^ s);
    case 7:  return s;
    case 8:  return ~d | ~s;
    case 9:  return d | ~s;
    case 10: return ~d | s;
    case 11: return d | s;
    case 12: return d & s;
    case 13: return ~d & s;
    case 14: return d & ~s;
    default: return ~d & ~s;
    }
}

/* ------------------------------------------------------------ judging */

/* returns 1 = judged (*want set), 0 = spec-silent pixel */
typedef int (*clsfn)(unsigned int x, unsigned int y, unsigned long *want);

static unsigned int f_x, f_y;
static unsigned long f_want, f_got;
static unsigned int g_sn, g_sc;         /* silent pixels seen / changed */

static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w_, unsigned int h, clsfn f)
{
    unsigned int x, y, n = 0;
    unsigned long want, got;
    g_sn = 0; g_sc = 0;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w_; x++) {
            got = px_rd(x, y) & g_cmpm;
            if (f(x, y, &want)) {
                want &= g_cmpm;
                if (got != want) {
                    if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                    n++;
                }
            } else {
                g_sn++;
                if (got != (pv(x, y) & g_cmpm)) g_sc++;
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
        say(" got="); hex(f_got, g_bpp * 2u); say(" want="); hex(f_want, g_bpp * 2u);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_tmo) { say(" TMO"); n_tmo++; }
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w_, unsigned int h, clsfn f)
{
    verdict(id, scan(x0, y0, w_, h, f));
    if (g_sn) { say(" edge_chg="); dec(g_sc); say("/"); dec(g_sn); }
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
static void silent_end(void)
{
    if (g_tmo) say(" TMO");
    emit('\n'); n_silent++;
}

/* id + "_16"/"_32" in the wide modes */
static char g_idb[32];
static const char *mkid(const char *base)
{
    unsigned int n = 0;
    while (*base && n < 24u) g_idb[n++] = *base++;
    if (g_bpp == 2u) { g_idb[n++] = '_'; g_idb[n++] = '1'; g_idb[n++] = '6'; }
    if (g_bpp == 4u) { g_idb[n++] = '_'; g_idb[n++] = '3'; g_idb[n++] = '2'; }
    g_idb[n] = 0;
    return g_idb;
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
    mf(0xE, g_e32);             /* MULT_MISC: no compare, inside clip */
    wc(P_WMASK, 0xFFFFFFFFUL);  /* all planes written (5519-5520) */
    wc(P_RMASK, 0xFFFFFFFFUL);
    w(P_FGMIX, 0x27);           /* FRGD_COLOR, NEW (5610) */
    w(P_BKMIX, 0x07);
    wc(P_FGCOL, 0);
    wc(P_BKCOL, 0);
    wc(P_CCMP, 0);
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
/* BitBLT: CUR = source, DESTX/DESTY = destination (5984-6013, 11531, 11600). */
static void blt_par(unsigned int sx, unsigned int sy, unsigned int dx, unsigned int dy,
                    unsigned int w_, unsigned int h)
{
    w(P_CUR_X, sx); w(P_CUR_Y, sy);
    w(P_DIASTP, dx); w(P_AXSTP, dy);
    w(P_MAJ, w_ - 1u); mf(0x0, h - 1u);
}

#define C_FILL   0x40B1u        /* 0100 0000 1011 0001 (5749): fill, +Y, +X, draw */
#define C_BLT    0xC0B1u        /* BitBLT (6013) */
#define C_DRAW   0x0010u        /* bit 4 DRAW YES (11859-11861) */
#define C_PXMD   0x0002u        /* bit 1 across the plane (11835-11837) */
#define C_LPO    0x0004u        /* bit 2 last pixel off (11839-11841) */
#define C_SWP    0x1000u        /* bit 12 low byte first (11901-11903) */
#define C_WAIT   0x0100u        /* bit 8 wait for CPU data (11880-11882) */
#define C_BUS16  0x0200u        /* bits 10-9 (11884-11887) */

/* Command words of the Trio64 commands.  The 4-bit type is bit 11 (CMD 3,
 * 11899, 11919) over bits 15-13; bit 4 draw, bit 0 = 1 — the examples
 * 6291 (polyline), 6352 (polygon), 6522 (4-point), 6636 (Bresenham). */
#define C_PLINE  0x2811u        /* 1001 Polyline / 2-point line (11946) */
#define C_POLY   0x6011u        /* 0011 Polygon fill solid (11928) */
#define C_POLYP  0x6811u        /* 1011 Polygon fill pattern (11957) */
#define C_TRAP4  0x8011u        /* 0100 4-point trapezoid solid (11932) */
#define C_TRAP4P 0x8811u        /* 1100 4-point trapezoid pattern (11954) */
#define C_TRAPB  0xA011u        /* 0101 Bresenham trapezoid solid (11934) */
#define C_TRAPBP 0xA811u        /* 1101 Bresenham trapezoid pattern (11950) */

/* per-case parameters shared with the want functions */
static unsigned int g_x0, g_y0, g_w, g_h;
static int g_ox, g_oy;
static unsigned long g_col, g_fg, g_bg, g_s, g_wm;
static unsigned int g_m;

static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }
static void set_geo(unsigned int x, unsigned int y, unsigned int w_, unsigned int h)
{ g_x0 = x; g_y0 = y; g_w = w_; g_h = h; }

static int want_copy(unsigned int x, unsigned int y, unsigned long *v)
{
    if (!in_rect(x, y)) *v = pv(x, y);
    else *v = pv((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy));
    return 1;
}
/* fill through the write mask: (MIX & WM) | (D & ~WM)  (12131-12133) */
static int want_fillmix(unsigned int x, unsigned int y, unsigned long *v)
{
    unsigned long d = pv(x, y);
    *v = in_rect(x, y) ? ((mixl(g_m, g_s, d) & g_wm) | (d & ~g_wm)) : d;
    return 1;
}

static unsigned int g_cl, g_cr, g_ct, g_cb;
static int in_clip(unsigned int x, unsigned int y)
{ return x >= g_cl && x <= g_cr && y >= g_ct && y <= g_cb; }
/* inclusive scissors (12302-12370), inside clipping (12488) */
static int want_clip(unsigned int x, unsigned int y, unsigned long *v)
{
    *v = (in_rect(x, y) && in_clip(x, y)) ? g_col : pv(x, y);
    return 1;
}

/* point lists: judged-drawn points (colour g_col) and spec-silent points */
static unsigned int g_np, g_ns;
static unsigned int g_px[64], g_py[64], g_sx[4], g_sy[4];
static int want_list(unsigned int x, unsigned int y, unsigned long *v)
{
    unsigned int i;
    for (i = 0; i < g_ns; i++)
        if (g_sx[i] == x && g_sy[i] == y) return 0;
    for (i = 0; i < g_np; i++)
        if (g_px[i] == x && g_py[i] == y) { *v = g_col; return 1; }
    *v = pv(x, y);
    return 1;
}
static void list_vec(unsigned int x, unsigned int y, int dx, int dy, unsigned int n)
{
    unsigned int k;
    for (k = 0; k < n && g_np < 64u; k++, g_np++) {
        g_px[g_np] = (unsigned int)((int)x + (int)k * dx);
        g_py[g_np] = (unsigned int)((int)y + (int)k * dy);
    }
}
static void list_silent(unsigned int x, unsigned int y)
{
    if (g_ns < 4u) { g_sx[g_ns] = x; g_sy[g_ns] = y; g_ns++; }
}

/* =================================================================== 1
 * Trio64 register readback.  82EA/86EA/8AEA/8EEA/92EA/96EA and EAE8/EAEA are
 * all Read/Write (11453, 11502, 11561, 11634, 11685, 11734, 12604, 12630).
 * Reading CUR_Y2/CUR_X2 gives the current coordinate of the second edge
 * (11457, 11506) — with no command run since the write, the written value.
 * Values fit the narrowest stated field (bits 11-0; ERR_TERM2 13-0).
 * The writes go through the FIFO, so the engine is let go idle first.
 */
static void case_rb(void)
{
    static const char *const ID[8] = { "rb_cur_y2", "rb_cur_x2", "rb_y2", "rb_x2",
                                       "rb_err2", "rb_maj2", "rb_pat_y", "rb_pat_x" };
    static const unsigned int P[8] = { P_CUR_Y2, P_CUR_X2, P_Y2, P_X2, P_ERR2, P_MAJ2, P_PATY, P_PATX };
    static const unsigned int V[8] = { 0x123, 0x245, 0x367, 0x489, 0x5AB, 0x6CD, 0x1E8, 0x0F0 };
    static const unsigned int M[8] = { 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0x3FFF, 0xFFF, 0xFFF, 0xFFF };
    unsigned int k, r[8];

    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    for (k = 0; k < 8u; k++) w(P[k], V[k]);
    wait_idle();
    for (k = 0; k < 8u; k++) r[k] = in_word(P[k]);
    for (k = 0; k < 8u; k++) judge_reg(ID[k], r[k] & M[k], V[k]);
}

/* =================================================================== 2
 * READ_SEL (12534-12558, 12255-12268).  Writes to the BEE8 registers are
 * pipelined: NOP, then the index, then read (12265-12268).
 *   rdsel_seq: index 0 then seven successive reads = BEE8 0,1,2,3,4,A,E
 *     (12546-12552) — each read increments the index (12558, 12261).  Only
 *     defined data bits are compared: 11-0 for 0-4, 7-6 for PIX_CNTL (12388,
 *     12407 reserved), 9-5 and 3-0 for MULT_MISC (bit 4 RSF toggles, 12483).
 *   rdsel7_hi / rdsel8_hi: «Bits 15-13 / 15-12 of the read data are forced
 *     to 0» (12553-12554) — whatever 9AE8 and 42E8 «read» means, those bits
 *     are 0.  Run after a BitBLT (type 110) without DRAW YES and with GE-RST
 *     01 written to 42E8, so a plain copy of either register would show.
 *   rdsel9 / rdselA SILENT: 46E8 holds firmware state; index A needs a 4-bit
 *     field where the book says bits 2-0.
 */
static void case_rdsel(void)
{
    static const unsigned int MK[7] = { 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0x0C0, 0x3EF };
    static const unsigned int VV[7] = { 0x0A5, 0x012, 0x034, 0x456, 0x578, 0x080, 0x1C9 };
    unsigned int r[7], k, bad = 0, first = 0, v;

    g_tmo = 0; setup();
    mf(0x0, VV[0]); mf(0x1, VV[1]); mf(0x2, VV[2]); mf(0x3, VV[3]); mf(0x4, VV[4]);
    mf(0xA, VV[5]); mf(0xE, VV[6]);
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x000);
    for (k = 0; k < 7u; k++) r[k] = in_word(P_MF);
    for (k = 0; k < 7u; k++)
        if ((r[k] & MK[k]) != VV[k]) { if (!bad) first = k; bad++; }
    say("rdsel_seq");
    if (!bad) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL read="); dec(first); say(" got="); hex(r[first], 4);
        say(" want="); hex(VV[first], 4); say(" mask="); hex(MK[first], 4);
        say(" nbad="); dec(bad); n_fail++;
    }
    if (g_tmo) { say(" TMO"); n_tmo++; }
    emit('\n');
    mf(0xE, 0x000);

    g_tmo = 0; setup();
    w(P_CUR_X, 0); w(P_CUR_Y, 0); w(P_DIASTP, 0); w(P_AXSTP, 0); w(P_MAJ, 0); mf(0x0, 0);
    w(P_CMD, C_BLT & ~C_DRAW); wait_idle();
    mf(0xF, 0x007);
    v = in_word(P_MF);
    judge_reg("rdsel7_hi", v & 0xE000u, 0x0000u);

    g_tmo = 0; setup();
    out_word(P_SUBSYS, 0x4000u);         /* GE-RST 01 (11373) */
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x008);
    v = in_word(P_MF);
    judge_reg("rdsel8_hi", v & 0xF000u, 0x0000u);

    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x009);
    v = in_word(P_MF);
    say("rdsel9 SILENT v="); hex(v, 4);
    silent_end();

    g_tmo = 0; setup();
    mf(0x2, 0x034); mf(0xD, 0x032);
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x00A);
    v = in_word(P_MF);
    mf(0xD, 0x000);
    say("rdselA SILENT v="); hex(v, 4);
    if ((v & 0x0077u) == 0x0032u) say(" =mult_misc2");
    if ((v & 0x0FFFu) == 0x0034u) say(" =scissors_l");
    silent_end();
}

/* =================================================================== 3
 * MULT_MISC remaining bits (12455-12530).
 *   rdsel6_multmisc: written bits read back through READ_SEL 6 (12552).
 *   slw_rmw: bit 6 only changes the read/modify/write timing (12491-12498) —
 *     a FRGD XOR fill gives the same pixels.
 */
static int want_xor_ff(unsigned int x, unsigned int y, unsigned long *v)
{
    *v = in_rect(x, y) ? (pv(x, y) ^ 0xFFUL) : pv(x, y);
    return 1;
}
static void case_multmisc(void)
{
    unsigned int v;

    g_tmo = 0; setup();
    mf(0xE, 0x1C9);
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x006);
    v = in_word(P_MF);
    mf(0xE, 0x000);
    judge_reg("rdsel6_multmisc", v & 0x03EFu, 0x01C9u);

    set_geo(24, 24, 16, 8);
    cbegin(21, 21, 22, 14);
    mf(0xE, 0x040);
    w(P_FGCOL, 0xFF); w(P_FGMIX, 0x25);
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL);
    cend();
    mf(0xE, 0x000);
    judge("slw_rmw", 21, 21, 22, 14, want_xor_ff);
}

/* =================================================================== 4
 * GP_STAT FIFO field (11750-11816).  Status bits 1..13 are register bits
 * 7..0 then 15..11 (11756-11758); a 0 at status bit k guarantees >= k free
 * slots (11765-11767), and every listed value is a «thermometer»: once a
 * status bit is 1, every higher-numbered one is 1 (11770-11778, 11803-11816).
 * gp_fifo_thermo judges that form on samples taken idle, right after eight
 * unpaced register writes (8 slots are free when idle, 11770), and right
 * after a large fill was issued.  How many slots show is timing: SILENT.
 */
static int thermo_ok(unsigned int st)
{
    unsigned int k, b, seen = 0;
    for (k = 1; k <= 13u; k++) {
        b = (k <= 8u) ? (8u - k) : (24u - k);
        if ((st >> b) & 1u) seen = 1;
        else if (seen) return 0;
    }
    return 1;
}
static void case_gpstat(void)
{
    unsigned int s[6], k, bad = 0, first = 0;

    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    s[0] = gp();
    out_word(P_FGCOL, 0x11); out_word(P_BKCOL, 0x22); out_word(P_FGCOL, 0x33);
    out_word(P_BKCOL, 0x44); out_word(P_CCMP, 0x55); out_word(P_FGCOL, 0x66);
    out_word(P_BKCOL, 0x77); out_word(P_CCMP, 0x00);
    s[1] = gp(); s[2] = gp();
    wait_idle();
    g_col = 0x5E;
    w(P_FGCOL, 0x5E);
    rect_par(20, 400, 600, 40); w(P_CMD, C_FILL);
    s[3] = gp(); s[4] = gp();
    wait_idle();
    s[5] = gp();
    for (k = 0; k < 6u; k++)
        if (!thermo_ok(s[k])) { if (!bad) first = k; bad++; }
    say("gp_fifo_thermo");
    if (!bad) { say(" PASS"); n_pass++; }
    else { say(" FAIL sample="); dec(first); say(" got="); hex(s[first], 4); n_fail++; }
    if (g_tmo) { say(" TMO"); n_tmo++; }
    emit('\n');
    say("gp_fifo_queued SILENT idle="); hex(s[0], 4);
    say(" w8="); hex(s[1], 4); say(","); hex(s[2], 4);
    say(" fill="); hex(s[3], 4); say(","); hex(s[4], 4);
    say(" end="); hex(s[5], 4);
    silent_end();
}

/* =================================================================== 5
 * Polyline / 2-point line (6269-6299, 11946-11949): CUR = P1 (the first
 * pixel, 11435-11436, 11484-11485), DESTX/DESTY = P2 (11533, 11602), FRGD
 * colour (6273-6275).  «Repeat the last two instructions to draw additional
 * polyline segments» — only the next end point (6271-6272, 6293).
 * Only lines no Bresenham rule can bend are used (horizontal, vertical, 45 deg).
 * Judged: P1 .. the pixel before P2 (LAST POF = 1: before that, 11839-11841),
 * every vertex of a chain (the first pixel of the next segment), nothing
 * else changes; P2 itself (and with LPO its neighbour) is SILENT.
 * Prefill 00, colour E1, rows 36-63.
 */
static void pl_list(unsigned int x1, unsigned int y1, unsigned int x2, unsigned int y2,
                    unsigned int lpo, unsigned int vertex)
{
    int dx = (int)x2 - (int)x1, dy = (int)y2 - (int)y1;
    int sx = dx > 0 ? 1 : dx < 0 ? -1 : 0, sy = dy > 0 ? 1 : dy < 0 ? -1 : 0;
    unsigned int n = (unsigned int)(dx < 0 ? -dx : dx);
    unsigned int m = (unsigned int)(dy < 0 ? -dy : dy);
    if (m > n) n = m;
    list_vec(x1, y1, sx, sy, n - lpo);
    if (vertex) list_vec(x2, y2, 0, 0, 1);
    else {
        list_silent(x2, y2);
        if (lpo) list_silent((unsigned int)((int)x2 - sx), (unsigned int)((int)y2 - sy));
    }
}
static void pl_case(const char *id, unsigned int x1, unsigned int y1, unsigned int x2,
                    unsigned int y2, unsigned int lpo, unsigned int draw)
{
    unsigned int cmd = C_PLINE | (lpo ? C_LPO : 0u);
    if (!draw) cmd &= ~C_DRAW;
    g_col = 0xE1; g_np = 0; g_ns = 0;
    cbegin(16, 36, 170, 28);
    w(P_FGCOL, (unsigned int)g_col);
    w(P_CUR_X, x1); w(P_CUR_Y, y1);
    w(P_DIASTP, x2); w(P_AXSTP, y2);
    w(P_CMD, cmd);
    cend();
    if (draw) pl_list(x1, y1, x2, y2, lpo, 0);
    judge(id, 16, 36, 170, 28, want_list);
}
static void case_polyline(void)
{
    unsigned int cx, cy;

    g_pref = pref_zero;
    pl_case("pl_horiz", 20, 50, 50, 50, 0, 1);
    judge_reg("gp_ae_pline", g_st & 0x0600u, 0x0400u);
    /* SILENT: where the current position is left (11439-11440, 11489) */
    cx = in_word(P_CUR_X) & 0x0FFFu; cy = in_word(P_CUR_Y) & 0x0FFFu;
    say("pl_cp SILENT cp="); dec(cx); say(","); dec(cy);
    say(px_rd(50, 50) == 0xE1UL ? " p2=drawn" : " p2=not");
    silent_end();
    pl_case("pl_vert_up", 60, 60, 60, 40, 0, 1);
    pl_case("pl_diag_nx", 120, 40, 100, 60, 0, 1);
    pl_case("pl_lpo", 20, 50, 50, 50, 1, 1);
    pl_case("pl_de0", 20, 50, 50, 50, 0, 0);

    /* chain (20,44) -> (40,44) -> (40,60) -> (56,44) */
    g_col = 0xE1; g_np = 0; g_ns = 0;
    cbegin(16, 36, 170, 28);
    w(P_FGCOL, (unsigned int)g_col);
    w(P_CUR_X, 20); w(P_CUR_Y, 44);
    w(P_DIASTP, 40); w(P_AXSTP, 44); w(P_CMD, C_PLINE);
    w(P_DIASTP, 40); w(P_AXSTP, 60); w(P_CMD, C_PLINE);
    w(P_DIASTP, 56); w(P_AXSTP, 44); w(P_CMD, C_PLINE);
    cend();
    pl_list(20, 44, 40, 44, 0, 1);
    pl_list(40, 45, 40, 60, 0, 1);              /* (40,44) already listed */
    pl_list(41, 59, 56, 44, 0, 0);
    judge("pl_chain", 16, 36, 170, 28, want_list);
    g_pref = dval;
}

/* =================================================================== 6
 * Polygons and trapezoids (6311-6699).  A shape is the ideal left/right
 * boundary per row (x*16) between the edge rows s_y0..s_y1.
 *   judged untouched: rows outside s_y0..s_y1, pixels >= M outside an ideal
 *     edge, everything outside the scissors (5511-5513), all of it with
 *     DRAW YES = 0 (11859-11861);
 *   judged drawn: rows s_iy0..s_iy1 (not s_junc), pixels >= M inside both edges;
 *   silent: the rest (span inclusion rules are not given anywhere).
 * Pattern: 8x8 at (PATX,PATY) below the screen («off-screen memory», 6433),
 * PATX/PATY and the shape's top on multiples of 8, so pattern column = x & 7
 * (6435) and row = y & 7 = (y - top) & 7.
 */
#define NROW 40
#define PATX 64u
#define PATY 488u
static unsigned int s_y0, s_y1, s_iy0, s_iy1, s_junc, s_m, s_kind, s_clip;
static long s_L[NROW], s_R[NROW];

static unsigned char patc(unsigned int c, unsigned int r)
{ return (unsigned char)(c * 29u + r * 67u + ((c ^ r) << 4) + 0x31u); }  /* bit0 = !(c^r) */
static void pat_place(void)
{
    unsigned int c, r;
    for (r = 0; r < 8u; r++)
        for (c = 0; c < 8u; c++) px_wr(PATX + c, PATY + r, patc(c, r));
}
static void shp_begin(unsigned int y0, unsigned int y1, unsigned int iy0, unsigned int iy1,
                      unsigned int m, unsigned int kind)
{
    s_y0 = y0; s_y1 = y1; s_iy0 = iy0; s_iy1 = iy1; s_m = m; s_kind = kind;
    s_junc = 0; s_clip = 0;
}
static void shp_seg(unsigned int right, int xa, int ya, int xb, int yb)
{
    int y;
    long *a = right ? s_R : s_L;
    for (y = ya; y <= yb; y++)
        a[y - (int)s_y0] = (long)xa * 16L + ((long)(xb - xa) * 16L * (long)(y - ya)) / (long)(yb - ya);
}
static unsigned long shp_val(unsigned int x, unsigned int y)
{
    unsigned long p;
    if (s_kind == 0u) return g_col;
    p = patc(x & 7u, y & 7u);
    if (s_kind == 1u) return p;
    return (p & 1u) ? g_fg : g_bg;
}
/* kind: 0 solid g_col, 1 colour pattern (NEW), 2 mono pattern, 3 DRAW YES = 0 */
static int want_shape(unsigned int x, unsigned int y, unsigned long *v)
{
    long X = (long)x * 16L, M = (long)s_m * 16L, L, R;
    *v = pv(x, y);
    if (s_kind == 3u || y < s_y0 || y > s_y1) return 1;
    L = s_L[y - s_y0]; R = s_R[y - s_y0];
    if (X <= L - M || X >= R + M) return 1;
    if (s_clip && !in_clip(x, y)) return 1;
    if (y < s_iy0 || y > s_iy1 || y == s_junc) return 0;
    if (X < L + M || X > R - M) return 0;
    *v = shp_val(x, y);
    return 1;
}

/* the colour / mix / pixel control set-up for a kind (6334-6336, 6444-6467) */
static void shp_colours(unsigned int kind)
{
    g_col = 0xC3; g_fg = 0x4C; g_bg = 0x93;
    if (kind == 0u || kind == 3u) { w(P_FGCOL, 0xC3); w(P_FGMIX, 0x27); }
    if (kind == 1u) w(P_FGMIX, 0x67);
    if (kind == 2u) {
        mf(0xA, 0x0C0); w(P_RMASK, 0x01);
        w(P_FGCOL, 0x4C); w(P_BKCOL, 0x93); w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    }
    if (kind == 1u || kind == 2u) { w(P_PATY, PATY); w(P_PATX, PATX); }
}
static unsigned int kind_bits(unsigned int kind) { return kind == 2u ? C_PXMD : 0u; }

/* Polygon: CURXY = start of edge 1, DEST = its end, CURXY2 = start of edge 2,
 * X2/Y2 = its end (Table 13-2 6387-6400; 11436-11437, 11456, 11533-11534,
 * 11564, 11602-11603, 11637). */
static void poly_pts(unsigned int x1, unsigned int y1, unsigned int x2, unsigned int y2,
                     unsigned int x3, unsigned int y3, unsigned int x4, unsigned int y4)
{
    w(P_CUR_X, x1); w(P_CUR_Y, y1);
    w(P_DIASTP, x2); w(P_AXSTP, y2);
    w(P_CUR_X2, x3); w(P_CUR_Y2, y3);
    w(P_X2, x4); w(P_Y2, y4);
}
/* the 50x24 box polygon (40,104)-(90,128), vertical edges */
static void shp_box(unsigned int kind)
{
    shp_begin(104, 128, 105, 127, 1, kind);
    shp_seg(0, 40, 104, 40, 128);
    shp_seg(1, 90, 104, 90, 128);
}
static unsigned int line_cnt(unsigned int x, unsigned int y, int dx, int dy, unsigned int n)
{
    unsigned int k, c = 0;
    for (k = 0; k < n; k++)
        if (px_rd((unsigned int)((int)x + (int)k * dx), (unsigned int)((int)y + (int)k * dy)) == 0xC3UL) c++;
    return c;
}
static void poly_box_case(const char *id, unsigned int kind, unsigned int draw, unsigned int clip)
{
    unsigned int cmd = (kind == 1u || kind == 2u) ? C_POLYP : C_POLY;
    cmd |= kind_bits(kind);
    if (!draw) cmd &= ~C_DRAW;
    shp_box(draw ? kind : 3u);
    cbegin(34, 98, 63, 37);
    if (kind == 1u || kind == 2u) pat_place();
    shp_colours(kind);
    if (clip) {
        g_cl = 50; g_cr = 70; g_ct = 110; g_cb = 120; s_clip = 1;
        mf(0x1, g_ct); mf(0x2, g_cl); mf(0x3, g_cb); mf(0x4, g_cr);
    }
    poly_pts(40, 104, 40, 128, 90, 104, 90, 128);
    w(P_CMD, cmd);
    cend();
    judge(id, 34, 98, 63, 37, want_shape);
}
static void case_poly(void)
{
    poly_box_case("poly_box", 0, 1, 0);
    judge_reg("gp_ae_poly", g_st & 0x0600u, 0x0400u);
    /* SILENT: which edge lines of the box got the colour */
    say("poly_edges SILENT top="); dec(line_cnt(41, 104, 1, 0, 49));
    say(" bot="); dec(line_cnt(41, 128, 1, 0, 49));
    say(" left="); dec(line_cnt(40, 105, 0, 1, 23));
    say(" right="); dec(line_cnt(90, 105, 0, 1, 23)); say(" of=49,49,23,23");
    silent_end();

    /* two steps: right edge (60,104)->(100,120), then only X2/Y2 = (70,136) and
     * CMD again — «the fill proceeds down until it reaches an end point for one
     * of the edges. The next line segment is then drawn as an extension of this
     * edge» (6406-6409); both edges close at y = 136 (6413-6416). */
    shp_begin(104, 136, 105, 135, 2, 0);
    shp_seg(0, 40, 104, 40, 136);
    shp_seg(1, 60, 104, 100, 120);
    shp_seg(1, 100, 120, 70, 136);
    s_junc = 120;
    cbegin(32, 98, 76, 44);
    shp_colours(0);
    poly_pts(40, 104, 40, 136, 60, 104, 100, 120);
    w(P_CMD, C_POLY);
    w(P_X2, 70); w(P_Y2, 136);
    w(P_CMD, C_POLY);
    cend();
    judge("poly_2step", 32, 98, 76, 44, want_shape);

    poly_box_case("poly_clip", 0, 1, 1);
    poly_box_case("poly_de0", 0, 0, 0);
    poly_box_case("poly_pat", 1, 1, 0);
    poly_box_case("poly_pat_mono", 2, 1, 0);
}

/* Trapezoid edges: (60,144)->(44,176) and (100,144)->(120,176).
 * 4-point: «P1 and P3 on the same horizontal line, P2 and P4 on a lower one»
 * (6491-6493); y3/y4 programmed equal to y1/y2 (6526-6527).
 * Bresenham: edge 1 MAX 32 MIN 16, -X: AXSTP 32, DIASTP -32, ERR -1 (6624),
 * MAJ 31, CMD bits 7-5 110 (+Y, Y maj, -X, 11876); edge 2 MAX 32 MIN 20, +X:
 * AXSTP2 40, DIASTP2 -24, ERR2 8, MAJ2 31, CMD2 bits 7-5 111 (12001);
 * CMD2 before CMD (6639-6641).  MAJ = MAX-1 = 32 pixels (11718, 6618) — the
 * rows 175 and 176 are silent for it (whether the end row is drawn). */
static void shp_trap(unsigned int kind, unsigned int bres)
{
    shp_begin(144, 176, 145, bres ? 174u : 175u, 2, kind);
    shp_seg(0, 60, 144, 44, 176);
    shp_seg(1, 100, 144, 120, 176);
}
static void trap4_regs(void) { poly_pts(60, 144, 44, 176, 100, 144, 120, 176); }
static void trapb_regs(void)
{
    w(P_CUR_X, 60); w(P_CUR_Y, 144);
    w(P_MAJ, 31);
    w(P_AXSTP, 32); w(P_DIASTP, (unsigned int)(-32) & 0x3FFFu);
    w(P_ERR, (unsigned int)(-1) & 0x3FFFu);
    w(P_CUR_X2, 100); w(P_CUR_Y2, 144);
    w(P_MAJ2, 31);
    w(P_Y2, 40); w(P_X2, (unsigned int)(-24) & 0x3FFFu);
    w(P_ERR2, 8);
    w(P_CMD2, 0x00E0u);
}
static void trap_case(const char *id, unsigned int kind, unsigned int bres)
{
    unsigned int cmd;
    shp_trap(kind, bres);
    cbegin(36, 138, 93, 45);
    if (kind) pat_place();
    shp_colours(kind);
    if (bres) { trapb_regs(); cmd = (kind ? C_TRAPBP : C_TRAPB) | 0x00C0u; }
    else      { trap4_regs(); cmd = kind ? C_TRAP4P : C_TRAP4; }
    w(P_CMD, cmd);
    cend();
    judge(id, 36, 138, 93, 45, want_shape);
}
static void case_trap(void)
{
    trap_case("trap4_solid", 0, 0);
    judge_reg("gp_ae_trap4", g_st & 0x0600u, 0x0400u);
    trap_case("trap4_pat", 1, 0);
    trap_case("trapb_solid", 0, 1);
    judge_reg("gp_ae_trapb", g_st & 0x0600u, 0x0400u);
    trap_case("trapb_pat", 1, 1);
}

/* =================================================================== 7
 * Packed MMIO beyond t64blt (Table 13-1 5391-5418, 5420-5425).  As in
 * t64blt: MULT_MISC bit 9 set (5386-5387; don't care by 12525-12526), dword
 * stores only.  The BEE8 registers are written in BEE8 form (index in 15-12):
 * correct whether the packed path keeps or ignores those bits.  Results are
 * judged by drawing with the ports afterwards (packed = write only, 5422).
 */
static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    /* bit 4 ENB MMIO; bits 3-1 and 5 are reserved (10617, 10625) -> written 0 */
    crtc_w(0x53, (unsigned char)((cr53_saved & 0x41u) | 0x10u));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }
static void mm(unsigned int off, unsigned long v) { fifo_wait(); g_v32 = v; mm_st(off); }
static void mm_begin(void) { mf(0xE, 0x200); mmio_on(); }
static void mm_end(void) { wait_idle(); mmio_off(); mf(0xE, 0x000); }

/* colour compare BitBLT (t64blt case_cmp, SRC NE = 0), mix NEW */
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
static int want_cmp(unsigned int x, unsigned int y, unsigned long *v)
{
    unsigned long s, d = pv(x, y);
    *v = d;
    if (!in_rect(x, y)) return 1;
    s = pv(x, y + 20u);
    *v = (s != KCMP) ? s : d;
    return 1;
}
/* display-memory mask (PIX_CNTL 11, 5346-5352): all read-enabled planes 1 -> FG */
static unsigned long g_rm;
static int want_mono_vram(unsigned int x, unsigned int y, unsigned long *v)
{
    unsigned long s;
    *v = pv(x, y);
    if (!in_rect(x, y)) return 1;
    s = pv(x, y + 20u);
    *v = ((s & g_rm) == g_rm) ? g_fg : g_bg;
    return 1;
}
#define VCX(d) (30u + 12u * (d))
#define VCY    44u

static void case_mmio(void)
{
    unsigned int v;

    /* mm_scissors — 8138/813A/813C/813E = BEE8 1,2,3,4 (5409-5410) */
    g_cl = 44; g_cr = 50; g_ct = 42; g_cb = 45;
    set_geo(40, 40, 16, 8); g_col = 0xC3;
    cbegin(37, 37, 22, 14);
    w(P_FGCOL, 0xC3);
    mm_begin();
    mm(0x8138u, ((0x2000UL | 44UL) << 16) | (0x1000UL | 42UL));
    mm(0x813Cu, ((0x4000UL | 50UL) << 16) | (0x3000UL | 45UL));
    mm_end();
    rect_par(40, 40, 16, 8); w(P_CMD, C_FILL);
    cend();
    judge("mm_scissors", 37, 37, 22, 14, want_clip);

    /* mm_colors — BKGD_COLOR 8120, WRT_MASK 8128, ALT_MIX 8134 (BKGD low,
     * FRGD high, 5408, 5656): FRGD_MIX 05 = BKGD_COLOR source, XOR. */
    set_geo(24, 24, 16, 8);
    cbegin(21, 21, 22, 14);
    mm_begin();
    mm(0x8120u, 0x000000A5UL);
    mm(0x8128u, 0x0000003CUL);
    mm(0x8134u, (0x05UL << 16) | 0x07UL);
    mm_end();
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL);
    cend();
    g_m = 5; g_s = 0xA5; g_wm = 0x3C;
    judge("mm_colors", 21, 21, 22, 14, want_fillmix);

    /* mm_ccmp — COLOR_CMP 8130 (5407) */
    g_pref = pref_cmp;
    set_geo(40, 40, 16, 4);
    cbegin(37, 37, 22, 30);
    w(P_FGMIX, 0x67);
    mf(0xE, 0x300);
    mmio_on();
    mm(0x8130u, (unsigned long)KCMP);
    wait_idle();
    mmio_off();
    mf(0xE, 0x100);
    blt_par(40, 60, 40, 40, 16, 4); w(P_CMD, C_BLT);
    cend();
    mf(0xE, 0x000);
    judge("mm_ccmp", 37, 37, 22, 30, want_cmp);
    g_pref = dval;

    /* mm_pixcntl — PIX_CNTL 8140 / MULT_MISC2 8142, RD_MASK 812C (5406,
     * 5411): across-the-plane BitBLT on plane 0 (6026-6110). */
    g_fg = 0x4C; g_bg = 0x93; g_rm = 0x01;
    set_geo(40, 40, 16, 8);
    cbegin(37, 37, 22, 34);
    w(P_FGCOL, 0x4C); w(P_BKCOL, 0x93); w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    mm_begin();
    mm(0x8140u, (0xD000UL << 16) | 0xA0C0UL);
    mm(0x812Cu, 0x00000001UL);
    mm_end();
    blt_par(40, 60, 40, 40, 16, 8); w(P_CMD, C_BLT | C_PXMD);
    cend();
    judge("mm_pixcntl", 37, 37, 22, 34, want_mono_vram);

    /* mm_ssv — SHORT_STROKE 811C (5402): NOP set-up as 6246, one vector
     * 0 deg, draw, 4 pixels, then a 1-pixel move (12032-12049). */
    g_col = 0xE1; g_np = 0; g_ns = 0;
    g_pref = pref_zero;
    cbegin(22, 38, 104, 13);
    w(P_FGCOL, 0xE1);
    w(P_CMD, 0x0001u | C_PXMD | 0x0008u | C_DRAW | C_BUS16 | C_SWP);
    w(P_CUR_X, VCX(0)); w(P_CUR_Y, VCY);
    mm_begin();
    mm(0x811Cu, 0x00000013UL);
    mm_end();
    cend();
    list_vec(VCX(0), VCY, 1, 0, 4);
    judge("mm_ssv", 22, 38, 104, 13, want_list);
    g_pref = dval;

    /* mm_poly — the polygon exactly as the example programs it (6338-6352):
     * ALT_CURXY 8100, ALT_STEP 8108, ALT_CURXY2 8104, ALT_STEP2 810C (y low,
     * x high, 5465-5467), ALT_CMD 8118 (CMD low, CMD2 high, 6639). */
    shp_box(0);
    cbegin(34, 98, 63, 37);
    shp_colours(0);
    mm_begin();
    mm(0x8100u, (40UL << 16) | 104UL);
    mm(0x8108u, (40UL << 16) | 128UL);
    mm(0x8104u, (90UL << 16) | 104UL);
    mm(0x810Cu, (90UL << 16) | 128UL);
    mm(0x8118u, (unsigned long)C_POLY);
    mm_end();
    cend();
    judge("mm_poly", 34, 98, 63, 37, want_shape);

    /* mm_pat — ALT_PAT 8168 (PAT_Y low, PAT_X high, 5416, 6467) */
    shp_box(1);
    cbegin(34, 98, 63, 37);
    pat_place();
    w(P_FGMIX, 0x67);
    mm_begin();
    mm(0x8168u, ((unsigned long)PATX << 16) | PATY);
    mm_end();
    poly_pts(40, 104, 40, 128, 90, 104, 90, 128);
    w(P_CMD, C_POLYP);
    cend();
    judge("mm_pat", 34, 98, 63, 37, want_shape);

    /* mm_misc — MULT_MISC at 8144 (5412), read through READ_SEL 6 by port.
     * The upper word (8146, READ_SEL by one reading of 5412) selects 6 too. */
    g_tmo = 0; setup();
    mf(0xE, 0x200);
    mmio_on();
    mm(0x8144u, (0xF006UL << 16) | 0xE1C9UL);
    wait_idle();
    mmio_off();
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x006);
    v = in_word(P_MF);
    mf(0xE, 0x000);
    judge_reg("mm_misc", v & 0x03EFu, 0x01C9u);

    /* SILENT: is 8146 READ_SEL?  READ_SEL 6 by port, then 8146 = 5 with
     * PIX_CNTL 080 / MULT_MISC 200, and a read without a port index write. */
    g_tmo = 0; setup();
    mf(0xA, 0x080);
    w(P_CMD, 0x0001u); wait_idle();
    mf(0xF, 0x006);
    mf(0xE, 0x200);
    mmio_on();
    mm(0x8144u, (0xF005UL << 16) | 0xE200UL);
    wait_idle();
    mmio_off();
    v = in_word(P_MF);
    mf(0xE, 0x000);
    say("mm_8146 SILENT v="); hex(v, 4);
    if ((v & 0x03EFu) == 0x0200u) say(" =mult_misc(idx6)");
    if ((v & 0x00C0u) == 0x0080u) say(" =pix_cntl(idx5)");
    silent_end();

    /* mm_trapb — the Bresenham trapezoid fully packed: ALT_CURXY/2, ALT_STEP/2
     * (AXSTP low, DIASTP high, 6620), ALT_ERR 8110/8112, ALT_PCNT 8148 (MAJ
     * high), MAJ_AXIS_PCNT2 814C, ALT_CMD with CMD2 in the high word (6639). */
    shp_trap(0, 1);
    cbegin(36, 138, 93, 45);
    shp_colours(0);
    mm_begin();
    mm(0x8100u, (60UL << 16) | 144UL);
    mm(0x8108u, (((unsigned long)(-32) & 0x3FFFUL) << 16) | 32UL);
    mm(0x8104u, (100UL << 16) | 144UL);
    mm(0x810Cu, (((unsigned long)(-24) & 0x3FFFUL) << 16) | 40UL);
    mm(0x8110u, (8UL << 16) | ((unsigned long)(-1) & 0x3FFFUL));
    mm(0x8148u, (31UL << 16) | 0UL);
    mm(0x814Cu, 31UL);
    mm(0x8118u, (0x00E0UL << 16) | (unsigned long)(C_TRAPB | 0x00C0u));
    mm_end();
    cend();
    judge("mm_trapb", 36, 138, 93, 45, want_shape);
}

/* =================================================================== 8
 * More base selections (12413-12481), 8 bpp, by VRAM size.  Pixel (0,0) of
 * the destination / source is the first byte of the named MByte.
 *   srcba_e_8:   MULT_MISC bits 3-2 = 01 (12474-12477), D = 0.
 *   supersede_8: MULT_MISC DEST-BA 01 and MULT_MISC2 DST-BASE 010 — «This
 *                field supersedes bits 1-0 of BEE8H, Index E if any of these 3
 *                bits are set» (12427, 12471) -> the 3rd MByte.  >= 3 MB.
 *   dstbase4_8:  DST-BASE 011 = 4th MByte, Trio64 only (12425, 12428).  4 MB.
 */
#define MB1 0x100000UL
static unsigned long g_lb[4];
static unsigned int g_nlb;
static unsigned long g_rx0;
static unsigned int g_rbw, g_ry0, g_rh;
static unsigned long g_rbase;
static unsigned int g_kind;
static unsigned long g_sbase;

static void lin_prefill(void)
{
    unsigned int i, y, x;
    for (i = 0; i < g_nlb; i++)
        for (y = 1; y < 11u; y++)
            for (x = 12u; x < 28u; x++)
                lwr(g_lb[i] + y * g_pitch + x, lval(g_lb[i] + y * g_pitch + x));
}
static void lin_judge(const char *id)
{
    unsigned int i, y, x, n = 0;
    unsigned long a;
    unsigned char got, want;
    for (i = 0; i < g_nlb; i++)
        for (y = 1; y < 11u; y++)
            for (x = 12u; x < 28u; x++) {
                a = g_lb[i] + y * g_pitch + x;
                want = lval(a);
                if (g_lb[i] == g_rbase && y >= g_ry0 && y < g_ry0 + g_rh &&
                    x >= g_rx0 && x < g_rx0 + g_rbw)
                    want = g_kind ? lval(g_sbase + (y - 6u) * g_pitch + x) : (unsigned char)g_col;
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
/* how: 0 SRC-BA in E, 1 D supersedes E (3rd MB), 2 DST-BASE 4th MB */
static void base_case(const char *id, unsigned int how)
{
    lin_prefill();
    g_tmo = 0;
    setup();
    g_col = 0x5A;
    w(P_FGCOL, 0x5A);
    if (how == 0u) {
        mf(0xE, 0x004);
        w(P_FGMIX, 0x67);
        blt_par(16, 2, 16, 8, 4, 2); w(P_CMD, C_BLT);
        g_kind = 1; g_rbase = 0; g_ry0 = 8; g_sbase = MB1;
    } else {
        if (how == 1u) { mf(0xE, 0x001); mf(0xD, 0x002); g_rbase = 2UL * MB1; }
        else           { mf(0xD, 0x003); g_rbase = 3UL * MB1; }
        rect_par(16, 2, 4, 2); w(P_CMD, C_FILL);
        g_kind = 0; g_ry0 = 2;
    }
    cend();
    mf(0xD, 0); mf(0xE, 0);
    g_rx0 = 16u; g_rbw = 4u; g_rh = 2;
    lin_judge(id);
}

/* =================================================================== 9
 * 16 bpp (VBE 0x111) and 32 bpp (VBE 0x112) — the same rules in wider
 * pixels.  Coordinates, widths and scissors are in pixels (11710, 12307);
 * the colour, mask and compare registers hold a whole pixel (12077-12083);
 * in 32 bpp they are made 32-bit registers with MULT_MISC bit 9 (12520-12523)
 * and written with OUT DX,EAX.  32 bpp compares the low 24 bits (5860-5861).
 */
static unsigned char PAL[12] = { 0x81, 0xE7, 0xA5, 0x3C, 0x5A, 0x99, 0x66, 0x18, 0xDB, 0x24, 0xC3, 0x7E };
static unsigned char g_img[16];
static unsigned int g_lstride;
static int want_mono_cpu(unsigned int x, unsigned int y, unsigned long *v)
{
    unsigned int i;
    *v = pv(x, y);
    if (!in_rect(x, y)) return 1;
    i = x - g_x0;
    *v = ((g_img[(y - g_y0) * g_lstride + (i >> 3)] >> (7u - (i & 7u))) & 1u) ? g_fg : g_bg;
    return 1;
}
static void wide_cases(void)
{
    static const unsigned char X1[2] = { 8, 5 }, Y1[2] = { 84, 82 };
    static const unsigned char X2[2] = { 5, 8 }, Y2[2] = { 82, 84 };
    unsigned int c, b, x1, y1, x2, y2, xp, yp, k;
    const unsigned int W = 12, H = 6;
    int wide4 = g_bpp == 4u;

    /* fill, FRGD XOR through the write mask */
    g_s = wide4 ? 0x3C5AA5C3UL : 0x5AC3UL;
    g_wm = wide4 ? 0xFF0FF0F0UL : 0xF0F0UL;
    g_m = 5;
    set_geo(24, 24, 16, 8);
    cbegin(21, 21, 22, 14);
    wc(P_WMASK, g_wm); wc(P_FGCOL, g_s); w(P_FGMIX, 0x25);
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL);
    cend();
    judge(mkid("fill_xorwm"), 21, 21, 22, 14, want_fillmix);

    /* scissors in pixels */
    g_cl = 44; g_cr = 50; g_ct = 42; g_cb = 45;
    g_col = wide4 ? 0x00C3A55AUL : 0xC3A5UL;
    set_geo(40, 40, 16, 8);
    cbegin(37, 37, 22, 14);
    mf(0x1, g_ct); mf(0x2, g_cl); mf(0x3, g_cb); mf(0x4, g_cr);
    wc(P_FGCOL, g_col);
    rect_par(40, 40, 16, 8); w(P_CMD, C_FILL);
    cend();
    judge(mkid("clip"), 37, 37, 22, 14, want_clip);

    /* overlapping BitBLT, two of the four cases of 5986-6000 */
    for (c = 0; c < 2u; c++) {
        b = c * 40u;
        x1 = b + X1[c]; y1 = Y1[c]; x2 = b + X2[c]; y2 = Y2[c];
        xp = x1 > x2; yp = y1 > y2;
        cbegin(b, 80, 32, 14);
        w(P_FGMIX, 0x67);
        blt_par(xp ? x1 : x1 + W - 1u, yp ? y1 : y1 + H - 1u,
                xp ? x2 : x2 + W - 1u, yp ? y2 : y2 + H - 1u, W, H);
        w(P_CMD, 0xC011u | (xp ? 0x20u : 0u) | (yp ? 0x80u : 0u));
        cend();
        set_geo(x2, y2, W, H);
        g_ox = (int)x1 - (int)x2; g_oy = (int)y1 - (int)y2;
        judge(mkid(c ? "blt_xnyn" : "blt_xpyp"), b, 80, 32, 14, want_copy);
    }

    /* CPU mono expansion (5873-5959): PIX_CNTL 10, 16-bit bus, swap ON,
     * W=20 -> 2 words per line (5943).  Bit-palindrome bytes (t64blt §7). */
    g_fg = wide4 ? 0x00123456UL : 0x1234UL;
    g_bg = wide4 ? 0x009ABCDEUL : 0x9ABCUL;
    g_lstride = 4;
    for (k = 0; k < 12u; k++) g_img[k] = PAL[k];
    set_geo(24, 24, 20, 3);
    cbegin(21, 21, 26, 9);
    mf(0xA, 0x080);
    wc(P_FGCOL, g_fg); wc(P_BKCOL, g_bg); w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    rect_par(24, 24, 20, 3);
    w(P_CMD, C_FILL | C_WAIT | C_PXMD | C_SWP | C_BUS16);
    for (k = 0; k < 12u; k += 2u) pt16(g_img[k] | ((unsigned int)g_img[k + 1u] << 8));
    cend();
    judge(mkid("mono_cpu"), 21, 21, 26, 9, want_mono_cpu);

    /* display-memory mono expansion (PIX_CNTL 11, 5346-5352) */
    g_rm = wide4 ? 0x00010001UL : 0x0101UL;
    set_geo(40, 40, 16, 8);
    cbegin(37, 37, 22, 34);
    mf(0xA, 0x0C0);
    wc(P_RMASK, g_rm);
    wc(P_FGCOL, g_fg); wc(P_BKCOL, g_bg); w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    blt_par(40, 60, 40, 40, 16, 8);
    w(P_CMD, C_BLT | C_PXMD);
    cend();
    judge(mkid("mono_vram"), 37, 37, 22, 34, want_mono_vram);
}

/* ================================================================== main */

static unsigned char vbuf[512];
static unsigned int g_vram_kb;
static unsigned int g_mibpp;            /* 4F01 BitsPerPixel of the last mode set */

static int mode_set(unsigned int mode)
{
    unsigned int gran;
    if (vbe_set_mode(mode) != 0x004Fu) return 0;
    gran = 64; g_mibpp = 0;
    if (vbe_mode_info(mode, vbuf) == 0x004Fu) {
        gran = vbuf[4] | ((unsigned int)vbuf[5] << 8);
        g_mibpp = vbuf[0x19];
    }
    g_wmul = (gran && gran <= 64u) ? 64u / gran : 1u;
    g_bank = 0xFFFFu;
    return 1;
}

/* Enhanced mode entry as the book requires; returns the CR50 width or 0. */
static unsigned int engage(unsigned int want_pl)
{
    unsigned char cr31, cr40, cr50, cr53;
    unsigned int adv, code, wid;
    static const unsigned int WID[8] = { 1024, 640, 800, 1280, 1152, 0, 1600, 0 };

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5);
    cr40 = crtc_r(0x40);
    if (!(cr40 & 0x01)) crtc_w(0x40, (unsigned char)(cr40 | 0x01));
    adv = in_word(P_ADVFN);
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

/* mode: VBE mode, bits: BitsPerPixel 4F01 must report, pl: CR50 bits 5-4 */
static void wide_mode(unsigned int mode, unsigned int bits, unsigned int pl, unsigned int bytes)
{
    unsigned int wid;
    if (!mode_set(mode)) {
        say("wide"); dec(bits); say(" SILENT mode "); hex(mode, 4); say(" not set");
        silent_end(); return;
    }
    if (g_mibpp != bits) {
        say("wide"); dec(bits); say(" SILENT mode "); hex(mode, 4); say(" is ");
        dec(g_mibpp); say(" bpp");
        silent_end(); return;
    }
    wid = engage(pl);
    if (!wid) return;
    g_bpp = bytes;
    g_pitch = (unsigned long)wid * bytes;
    g_cmpm = bytes == 2u ? 0xFFFFUL : 0x00FFFFFFUL;
    g_e32 = bytes == 4u ? 0x200u : 0u;
    say(TAG); say("mode="); hex(mode, 4); say(" pitch="); dec((unsigned int)g_pitch); emit('\n');
    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    wide_cases();
    g_e32 = 0;
}

int main(void)
{
    unsigned int wid;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    g_vram_kb = 0;
    vbuf[0] = 'V'; vbuf[1] = 'B'; vbuf[2] = 'E'; vbuf[3] = '2';
    if (vbe_ctl_info(vbuf) == 0x004Fu) g_vram_kb = (vbuf[0x12] | ((unsigned int)vbuf[0x13] << 8)) * 64u;

    if (!mode_set(0x101)) {
        say(TAG); say("FAIL mode set 0101\n"); n_fail++;
        finish(); return 1;
    }
    wid = engage(0);
    if (!wid) { finish(); return 1; }
    g_pitch = wid; g_bpp = 1; g_cmpm = 0xFFUL; g_e32 = 0;
    say(TAG); say("mode=0101 pitch="); dec(wid); say(" vram_kb="); dec(g_vram_kb);
    say(" gran_mul="); dec(g_wmul); emit('\n');

    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    if (g_tmo) { say(TAG); say("engine not idle at start (reset)\n"); }

    case_rb();
    case_rdsel();
    case_multmisc();
    case_gpstat();
    case_polyline();
    case_poly();
    case_trap();
    case_mmio();

    if (g_vram_kb >= 2048u) {
        g_nlb = 2; g_lb[0] = 0; g_lb[1] = MB1;
        base_case("srcba_e_8", 0);
    } else { say("srcba_e_8 SILENT vram<2MB"); silent_end(); }
    if (g_vram_kb >= 3072u) {
        g_nlb = 3; g_lb[0] = 0; g_lb[1] = MB1; g_lb[2] = 2UL * MB1;
        base_case("supersede_8", 1);
    } else { say("supersede_8 SILENT vram<3MB"); silent_end(); }
    if (g_vram_kb >= 4096u) {
        g_nlb = 4; g_lb[0] = 0; g_lb[1] = MB1; g_lb[2] = 2UL * MB1; g_lb[3] = 3UL * MB1;
        base_case("dstbase4_8", 2);
    } else { say("dstbase4_8 SILENT vram<4MB"); silent_end(); }

    wide_mode(0x111, 16, 1, 2);
    wide_mode(0x112, 32, 3, 4);

    finish();
    return 0;
}
