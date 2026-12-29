/*
 * tools/tests/device/cl46bx.c
 *
 * Cirrus Logic CL-GD5446 BitBLT «엑스트라» 정확 픽셀 적합성 스위트 — 스펙 적합성
 * 트랙 Cirrus 다리의 다섯째 스위트 (docs/device/CONFORMANCE-GD5446.md 부 B
 * «BitBLT 엔진» — §0 G1/G2/G4, §1 MMIO, §2 파라미터, §4 GR31, §6 GR33, §8 패턴,
 * §10 방향, §11 시스템 소스).  둘째 스위트 cl46blt.c 가 다루지 않는 것만 다룬다.
 *
 * ★판정자는 스펙이다.  모든 기대 픽셀·상태 비트는 CL-GD5446 Technical Reference
 * Manual (1996-11, docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt — 아래 «TRM NNNN»
 * 은 그 txt 의 줄 번호) 의 규칙으로 여기서 계산하고 VRAM 되읽기와 비교한다.
 * 에뮬레이터 출력은 어떤 행의 기준으로도 쓰지 않는다.  장끼리 갈리면 5 장 / 8 장 /
 * 9 장이 4 장을 이긴다.  스펙이 결과를 정하지 않는 곳은 SILENT 로 관측만 적는다.
 *
 * 행:  <id> PASS
 *      <id> FAIL x=<x> y=<y> got=<hh> want=<hh> nbad=<n>   (첫 불일치)
 *      <id> FAIL got=<hh> want=<hh> mask=<hh>               (상태 비트 행)
 *      <id> SILENT <관측>
 *      (꼬리 " TMO" = 엔진이 끝내 쉬지 않아 리셋했다)
 * x 는 바이트 열이다 (8 bpp 는 픽셀, 16/24/32 bpp 는 픽셀당 2/3/4 바이트).  판정
 * 영역은 그린 사각형 둘레의 여백을 포함한다 — 사각형 밖 쓰기도 잡힌다.
 *
 * 다루는 것
 *  ① Solid Fill (GR33[2], GR30[7:6]=11) 의 조합: ROP · GR2F 클리핑 · GR33[3]
 *     배경 전용 클리핑 (전경뿐이라 아무것도 안 잘림) · 16/24/32 bpp.  TRM 8395-8399
 *     «identical results as a color expanded, pattern-fill BitBLT with a pattern
 *     of all 1s», 14325-14331 «Any expansion width can be used … precisely as a
 *     color expanded pattern copy with the pattern of all ones».
 *  ② 패턴 수직 오프셋 GR2C[2:0] × GR2F 클리핑 × 투명 × ROP 조합 (14264-14271),
 *     16 bpp 128 B / 24 bpp 8×(24+8) B / 32 bpp 256 B 색 패턴 (표 9-14 14247-14261),
 *     packed-24 의 GR2F 는 «바이트 수» (8023-8028, 14270-14271).
 *  ③ 다각형 패턴 채우기 (9.4.11.2, 14333-14343): GR2C/GR30 을 다시 쓰지 않은 연속
 *     1 줄 블릿은 앞서 읽은 패턴을 다시 쓰고 (VRAM 패턴을 바꿔도 옛 패턴), Y 오프셋은
 *     연산마다 +1 mod 8 («each scanline starting one … scanline further into the
 *     pattern»).
 *  ④ MMIO 레지스터 창 (SR17[2]=1, SR17[6]=0 → B8000, TRM 11248-11253, 12953-12961,
 *     표 9-4 12975-13064): 블릿 전체를 MMIO 로만 프로그램 · GR31 = MMIO 0x40
 *     읽기/쓰기 (12958-12959 «write-only … except for GR31, which is read/write»).
 *  ⑤ AutoStart · 이중 버퍼 (GR31[7], TRM 1361-1365, 8173-8176, 8218-8220,
 *     13843-13845, 13850-13875 그림 9-16, 13909-13910 «Memory-mapped I/O must be
 *     enabled to use AutoStart»).  유휴 엔진 + GR2A 쓰기 → START 없이 시작.  데이터를
 *     기다리는 시스템 소스 블릿 n 이 걸린 동안 n+1 (화면→화면) 을 적재: n 은 자기
 *     레지스터로, n+1 은 n 이 끝난 뒤 자기 레지스터로 돌아야 하고, GR31[4] 는 적재
 *     전 0 / 적재 후 1 / 끝난 뒤 0, GR31[0] 은 전부 끝날 때까지 1.
 *     트리거 = GR2A(MMIO 0x12) 쓰기 (그림 9-16 «GR2A WRITTEN»; 13903-13904 «write
 *     the Destination Address (offset 10h) last» 와도 맞도록 0x10·0x11·0x12 를
 *     맨 끝에 순서대로 쓴다).  dword 로 0x10 을 쓰면 예약 0x13 (표 9-4) 까지 덮어
 *     817 «writing to that address is not permitted» 에 걸리므로 바이트로 쓴다.
 *  ⑥ GR2F[6:5] 시스템→화면 목적지 왼쪽 끝 (14028-14035): skip 1·3 (8 bpp),
 *     skip 2 (16 bpp), 여러 줄.  [dst, dst+n) 불변, 줄 데이터의 바이트 k (k>=n) →
 *     dst+k, 줄 끝은 dword 끝까지 버림 (14008-14011).
 *  ⑦ 16/24/32 bpp 화면→화면 복사 (증가·겹침 감소) · 패턴 · 화면 소스 색 확장.
 *     24/32 bpp 모드는 카드 자신의 VBIOS 모드 목록 (4F00) 에서 4F01 BitsPerPixel 로
 *     고른다 (없으면 그 깊이는 SILENT not-run).
 *
 * SILENT (스펙이 결과를 정하지 않는다)
 *  - 감소 방향 + 패턴 / 색 확장: «cannot be programmed for reverse direction»
 *    (8060, 8141-8142, 14303-14304) — 금지 조합.  증가 방향 해석과의 차이만 센다.
 *  - 비트 폭 위 비트: 폭·피치 13 비트 (7803, 7869, 7902), 높이 11 비트 (7836-7837),
 *    주소 22 비트 (7935-7936, 7968-7969) 는 «값» 의 폭을 정하지만, 그 위 비트
 *    (GR21[7:5] · GR23[7:3] · GR25/27[7:5] · GR2A/2E[7:6]) 는 비트 표에 아무 뜻이
 *    없고 TRM 817 «Reserved bits must be written as '0'» 가 그 값을 쓰는 것 자체를
 *    막는다 → 결과는 스펙 밖.  «잘린 값처럼 돌았나» 만 적는다 (카탈로그 G4).
 *    주소 22/23 비트는 VRAM ≤ 4 MB 이면 감김과 구별되지 않는다.
 *  - 불투명 색 확장의 GR33[1] (8401-8403 vs 14221-14222 모순) — cl46blt 에 이미
 *    SILENT 행이 있어 여기서는 다시 돌리지 않는다.
 *
 * 환경.  ini 는 video_bios = real — 카드 자신의 VBIOS 가 VBE 0x101 (8 bpp) · 0x111
 * (16 bpp) · 고른 24/32 bpp 모드를 설정한다.  피치는 4F01 에서.  SR6 = 12h 로 확장
 * 잠금 해제.  VRAM 은 VBE 창 뱅크 0 (4F05) 으로만 읽고 쓰므로 모든 경우가 첫 64 KB
 * 안에 있다.  엔진은 3CE/3CF (I/O) 로 몰고, ④⑤ 만 B8000 MMIO 로 몬다.  시스템 소스
 * 데이터는 A0000 창에 dword 로 (cl46blt 와 같은 길, 8213-8215) — JEMMEX V86 에선 선형
 * 애퍼처를 못 쓴다.  GRB[2] / SR2 / GR0-GR1 / GR10-GR15 처리는 cl46blt 와 같다
 * (블릿 동안 GRB[2]=1 · SR2=FFh, 끝나면 되돌리고 색 레지스터를 0 으로 — CPU 가 다시
 * VRAM 을 만지기 전에).
 *
 * 우리 축: 착수 때 FAIL 이던 poly_yinc · poly_cache (패턴 캐시 §8) · as_db_* (이중
 * 버퍼 G1 · A0000 공급 §11) · sys_gr2f*_a0k (목적지 오프셋 §2) 는 2026-10-07 에 고쳐
 * 전부 PASS.  86Box 계보는 이중 버퍼·목적지 오프셋이 없다 (UPSTREAM-DEFECTS).
 *
 * 화면은 그래픽이므로 행은 VGAREP.TXT · 포트 0xE9 로 바로 나가고, 끝에 모드 3 에서
 * 화면으로 다시 찍는다.
 *
 *   tools/verify-vga.sh cl46bx          (양축)
 *   tools/verify-vga.sh --ours cl46bx   (우리 축만)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46BX] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

extern unsigned int vbe_set_window(unsigned int win);
#pragma aux vbe_set_window = "mov ax, 4F05h" "xor bx, bx" "int 10h" \
    parm [dx] value [ax] modify [bx cx dx si di];

static unsigned char g_mib[256];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F01h" "int 10h" "pop es" parm [cx] [di] value [ax] \
    modify [bx cx dx si di];

static unsigned char g_vib[512];
extern unsigned int vbe_info(void __near *buf);
#pragma aux vbe_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F00h" "int 10h" "pop es" parm [di] value [ax] \
    modify [bx cx dx si di];

/* One 32-bit store of g_v32 to A000:off (66h + mov ax,[g_v32] = mov eax;
 * 66h + mov es:[bx],ax = mov es:[bx],eax). */
unsigned long g_v32;
extern void a0_st32(unsigned int off);
#pragma aux a0_st32 = "push es" "mov ax, 0A000h" "mov es, ax" \
    "db 66h" "mov ax, word ptr g_v32" "db 66h" "mov es:[bx], ax" "pop es" \
    parm [bx] modify [ax];

/* ------------------------------------------------------------------ report */

static char line[128];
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

/* -------------------------------------------------------------- registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }

/* MMIO register block at B800:0000 (SR17[2] = 1, SR17[6] = 0 — TRM 11232-11253,
 * 12953-12954).  Table 9-4 Revision A offsets. */
static void mm_w(unsigned int off, unsigned char v)
{ *(volatile unsigned char far *)MK_FP(0xB800, off) = v; }
static unsigned char mm_r(unsigned int off)
{ return *(volatile unsigned char far *)MK_FP(0xB800, off); }

/* ------------------------------------------------------------ framebuffer */

static unsigned int g_pitch;       /* bytes per scanline of the current mode */
static unsigned int g_bpp;         /* bytes per pixel: 1/2/3/4 */
static unsigned int g_pstride;     /* colour pattern bytes per pattern scanline */
static unsigned char g_dm;         /* GR30[5:4] for this depth (00/10/20/30h) */

static unsigned char fb_rd(unsigned int x, unsigned int y)
{ return *(unsigned char far *)MK_FP(0xA000, y * g_pitch + x); }
static void fb_wr(unsigned int x, unsigned int y, unsigned char v)
{ *(unsigned char far *)MK_FP(0xA000, y * g_pitch + x) = v; }
static void fb_wr_lin(unsigned int off, unsigned char v)
{ *(unsigned char far *)MK_FP(0xA000, off) = v; }

/* Destination prefill D(x,y) — the cl46blt hash. */
static const unsigned char T4[4] = { 0xAA, 0x55, 0xCC, 0x33 };
static unsigned char dval(unsigned int x, unsigned int y)
{
    if (!(x & 7u)) return T4[y & 3u];
    return (unsigned char)(x * 37u + y * 101u + ((x ^ y) << 3) + 0x5Au);
}
static void prefill(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++)
            fb_wr(x, y, dval(x, y));
}

/* Store area = scanline 0, never inside a check region.  The colour pattern
 * sits at 0 (aligned for every depth: 64/128/256 B, TRM 14247-14261), the mono
 * pattern at 256 (8-byte boundary, 14251), the mono bitmap at 264. */
#define ST_CPAT  0u
#define ST_MPAT  256u
#define ST_BM    264u
#define SYS_PORT 0xFF00u  /* A0000 offset the system-source dwords are written to */

static unsigned char cpat(unsigned int k) { return (unsigned char)(k * 0x45u + 0x1Bu + (k >> 6) * 0x22u); }
static const unsigned char MP8[8] = { 0x80, 0x41, 0x23, 0x17, 0x0F, 0xF1, 0x3C, 0x06 };
static unsigned char bmb(unsigned int k)
{ return (unsigned char)((k * 0x5Bu + 0x2Du) ^ (k << 4) ^ (k >> 1)); }
static void store_mpat(int inv)
{
    unsigned int k;
    for (k = 0; k < 8u; k++) fb_wr_lin(ST_MPAT + k, (unsigned char)(inv ? ~MP8[k] : MP8[k]));
}
static void store_init(void)
{
    unsigned int k;
    for (k = 0; k < 256u; k++) fb_wr_lin(ST_CPAT + k, cpat(k));
    store_mpat(0);
    for (k = 0; k < 64u; k++) fb_wr_lin(ST_BM + k, bmb(k));
}

/* ------------------------------------------------------------ ROP (GR32)
 * Table 5.11 (TRM 8268-8354) = Table 9-10 (14045-14125) = truth table 9-11
 * (14132-14168).  RC[t] = GR32 code whose truth table is t; bit (s<<1 | d) of t
 * is the result for that operand pair (same encoding as cl46blt). */
static const unsigned char RC[16] = {
    0x00, 0x90, 0x50, 0xD0, 0x09, 0x0B, 0x59, 0xDA,
    0x05, 0x95, 0x06, 0xD6, 0x0D, 0xAD, 0x6D, 0x0E };
static unsigned char rop2(unsigned int t, unsigned char s, unsigned char d)
{
    unsigned char r = 0;
    if (t & 1u) r |= (unsigned char)(~s & ~d);
    if (t & 2u) r |= (unsigned char)(~s & d);
    if (t & 4u) r |= (unsigned char)(s & ~d);
    if (t & 8u) r |= (unsigned char)(s & d);
    return r;
}
#define T_SRCCOPY 12u
#define T_XOR     6u
#define T_OR      14u

/* ---------------------------------------------------------------- judging */

typedef unsigned int (*wantfn)(unsigned int x, unsigned int y);

static unsigned int n_pass, n_fail, n_silent, n_tmo;
static unsigned int f_x, f_y, f_want;
static unsigned char f_got;
static unsigned int g_tmo_case;

static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h, wantfn f)
{
    unsigned int x, y, want, n = 0;
    unsigned char got;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            want = f(x, y);
            got = fb_rd(x, y);
            if (got != (unsigned char)want) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                n++;
            }
        }
    return n;
}
static void tail(void)
{
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
    emit('\n');
}
static void first_bad(unsigned int n)
{
    say(" x="); dec(f_x); say(" y="); dec(f_y);
    say(" got="); hex(f_got, 2); say(" want="); hex(f_want, 2);
    say(" nbad="); dec(n);
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h, wantfn f)
{
    unsigned int n = scan(x0, y0, w, h, f);
    say(id);
    if (!n) { say(" PASS"); n_pass++; }
    else { say(" FAIL"); first_bad(n); n_fail++; }
    tail();
}
static void judge_st(const char *id, unsigned char got, unsigned char want, unsigned char mask)
{
    say(id);
    if ((got & mask) == (want & mask)) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL got="); hex(got, 2); say(" want="); hex(want, 2);
        say(" mask="); hex(mask, 2);
        n_fail++;
    }
    tail();
}
static void silent_head(const char *id) { say(id); say(" SILENT"); n_silent++; }
/* SILENT row that reports whether the region matches reading `f`. */
static void silent_scan(const char *id, const char *reading, unsigned int x0, unsigned int y0,
                        unsigned int w, unsigned int h, wantfn f)
{
    unsigned int n = scan(x0, y0, w, h, f);
    silent_head(id); say(" "); say(reading);
    if (!n) say("=yes");
    else { say("=no"); first_bad(n); }
    tail();
}

/* ------------------------------------------------------------ engine frame */

static unsigned char g_sr2, g_grb, g_gr33, g_gr2f, g_sr17;

static void eng_reset(void) { gr_w(0x31, 0x04); gr_w(0x31, 0x00); }
/* Bounded poll of GR31 (I/O); on a timeout RESET (GR31[2]) and back to 0. */
static unsigned char wait_idle_m(unsigned char mask)
{
    unsigned int t = 0;
    unsigned char s;
    for (;;) {
        s = gr_r(0x31);
        if (!(s & mask)) return s;
        if (++t == 0u) break;
    }
    g_tmo_case = 1;
    eng_reset();
    return s;
}
static void wait_idle(void) { wait_idle_m(0x03); }
/* Same through MMIO 0x40 — returns the last status read (pre-reset on TMO). */
static unsigned char wait_mm(unsigned char mask)
{
    unsigned int t = 0;
    unsigned char s;
    for (;;) {
        s = mm_r(0x40);
        if (!(s & mask)) return s;
        if (++t == 0u) break;
    }
    g_tmo_case = 1;
    eng_reset();
    return s;
}

/* GR33 write under every reading of its write protect (cl46blt gr33_w). */
static void gr33_w(unsigned char v)
{
    unsigned char gre = gr_r(0x0E), cr5e = crtc_r(0x5E);
    unsigned int t;
    gr_w(0x30, 0x00);
    gr_w(0x32, 0x06);                       /* D: an autostart would change nothing */
    gr_w(0x0E, (unsigned char)(gre | 0x20));
    crtc_w(0x5E, (unsigned char)(cr5e | 0x20));
    gr_w(0x31, 0x80);
    gr_w(0x33, v);
    gr_w(0x31, 0x00);
    crtc_w(0x5E, cr5e);
    gr_w(0x0E, gre);
    for (t = 1; t && (gr_r(0x31) & 0x03u); t++) ;
    g_gr33 = v;
}

static void eng_on(void)
{
    g_sr2 = sr_r(0x02);
    g_grb = gr_r(0x0B);
    sr_w(0x02, 0xFF);
    gr_w(0x0B, (unsigned char)(g_grb | 0x04));
}
static void eng_off(void)
{
    gr_w(0x00, 0); gr_w(0x01, 0); gr_w(0x10, 0); gr_w(0x11, 0);
    gr_w(0x12, 0); gr_w(0x13, 0); gr_w(0x14, 0); gr_w(0x15, 0);
    gr_w(0x0B, g_grb);
    sr_w(0x02, g_sr2);
}

/* fg = GR1/GR11/GR13/GR15, bg = GR0/GR10/GR12/GR14, byte 0 first (TRM
 * 7748-7773, Tables 9-12/9-13 14194-14219).  Written after GRB[2] = 1. */
static void colours(unsigned long fg, unsigned long bg)
{
    gr_w(0x01, (unsigned char)fg);         gr_w(0x11, (unsigned char)(fg >> 8));
    gr_w(0x13, (unsigned char)(fg >> 16)); gr_w(0x15, (unsigned char)(fg >> 24));
    gr_w(0x00, (unsigned char)bg);         gr_w(0x10, (unsigned char)(bg >> 8));
    gr_w(0x12, (unsigned char)(bg >> 16)); gr_w(0x14, (unsigned char)(bg >> 24));
}

static void mmio_on(void)
{
    g_sr17 = sr_r(0x17);
    sr_w(0x17, (unsigned char)((g_sr17 & ~0x40u) | 0x04u));
}
static void mmio_off(void) { sr_w(0x17, g_sr17); }

static void cbegin(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    prefill(x0, y0, w, h);
    g_tmo_case = 0;
    g_gr2f = 0;
}
static void cend(void)
{
    wait_idle();
    if (g_gr33) gr33_w(0);
    gr_w(0x2F, 0);
    eng_off();
}

/* Bits OR-ed into the high register bytes, for the SILENT field-width rows. */
static unsigned char g_o21, g_o23, g_o25, g_o27, g_o2a, g_o2e;

/* Width = bytes - 1 (TRM 7803-7809), height = lines - 1 (7836-7842), pitches
 * (7869-7908), addresses (7935-7976).  GR31[1] = 1 starts it — written last. */
static void blt(unsigned int wb, unsigned int h, unsigned int dp, unsigned int sp,
                unsigned long dst, unsigned long src, unsigned char mode, unsigned char rop)
{
    wb--; h--;
    gr_w(0x20, (unsigned char)wb); gr_w(0x21, (unsigned char)((wb >> 8) | g_o21));
    gr_w(0x22, (unsigned char)h);  gr_w(0x23, (unsigned char)((h >> 8) | g_o23));
    gr_w(0x24, (unsigned char)dp); gr_w(0x25, (unsigned char)((dp >> 8) | g_o25));
    gr_w(0x26, (unsigned char)sp); gr_w(0x27, (unsigned char)((sp >> 8) | g_o27));
    gr_w(0x28, (unsigned char)dst); gr_w(0x29, (unsigned char)(dst >> 8));
    gr_w(0x2A, (unsigned char)((dst >> 16) | g_o2a));
    gr_w(0x2C, (unsigned char)src); gr_w(0x2D, (unsigned char)(src >> 8));
    gr_w(0x2E, (unsigned char)((src >> 16) | g_o2e));
    gr_w(0x2F, g_gr2f);
    gr_w(0x30, mode);
    gr_w(0x32, rop);
    gr_w(0x31, 0x02);
}
/* The same parameter set through MMIO (Table 9-4), destination address
 * 10h/11h/12h last — the AutoStart trigger (Figure 9-16, 13903-13904).  Does
 * not touch GR31. */
static void blt_mm(unsigned int wb, unsigned int h, unsigned int dp, unsigned int sp,
                   unsigned long dst, unsigned long src, unsigned char mode, unsigned char rop)
{
    wb--; h--;
    mm_w(0x08, (unsigned char)wb); mm_w(0x09, (unsigned char)(wb >> 8));
    mm_w(0x0A, (unsigned char)h);  mm_w(0x0B, (unsigned char)(h >> 8));
    mm_w(0x0C, (unsigned char)dp); mm_w(0x0D, (unsigned char)(dp >> 8));
    mm_w(0x0E, (unsigned char)sp); mm_w(0x0F, (unsigned char)(sp >> 8));
    mm_w(0x14, (unsigned char)src); mm_w(0x15, (unsigned char)(src >> 8));
    mm_w(0x16, (unsigned char)(src >> 16));
    mm_w(0x17, g_gr2f);
    mm_w(0x18, mode);
    mm_w(0x1A, rop);
    mm_w(0x10, (unsigned char)dst); mm_w(0x11, (unsigned char)(dst >> 8));
    mm_w(0x12, (unsigned char)(dst >> 16));
}
static unsigned long LIN(unsigned int x, unsigned int y) { return (unsigned long)y * g_pitch + x; }

/* per-case parameters shared with the want functions (x / w in BYTES) */
static unsigned int g_x0, g_y0, g_w, g_h, g_t, g_voff, g_clip, g_mode, g_wpx;
static unsigned int g_solid, g_bgclip;
static int g_ox, g_oy;
static unsigned long g_fg, g_bg;

static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }

/* ======================================================= pattern / solid
 * Pattern copy, any depth (TRM 8067-8083, 14228-14271):
 *  - colour: scanline r of the pattern at bytes r*S .. (S = 8/16/32/32 for
 *    8/16/24/32 bpp, Table 9-14; 24 bpp = 24 data bytes + 8 padding), pixel 0
 *    at the destination start; vertical offset GR2C[2:0].
 *  - mono (GR30[7]): byte r = scanline r, MSB = leftmost (8075, 14251); 1 -> fg,
 *    0 -> bg or (GR30[3]) not written (8113-8116).
 *  - solid fill GR33[2]: as if every pattern bit were 1 (8395-8399, 14325-14331).
 *  - GR2F[2:0] = n: first n pixels of each scanline not written; Packed-24:
 *    bytes (8023-8028, 14268-14271).  GR33[3]: background pixels only (8391-8393).
 *  - ROP on every byte with P as source (8264-8266, 14127-14130).
 */
static unsigned int want_pat(unsigned int x, unsigned int y)
{
    unsigned int bx, px, ln, py, bit = 1, clipped;
    unsigned char p;
    if (!in_rect(x, y)) return dval(x, y);
    bx = x - g_x0; px = bx / g_bpp; ln = bx % g_bpp; py = y - g_y0;
    if ((g_mode & 0x80u) && !g_solid)
        bit = (MP8[(g_voff + py) & 7u] >> (7u - (px & 7u))) & 1u;
    clipped = (g_bpp == 3u) ? (bx < g_clip) : (px < g_clip);
    if (clipped && !(g_bgclip && bit)) return dval(x, y);
    if (g_mode & 0x80u) {
        if (!bit && (g_mode & 0x08u)) return dval(x, y);
        p = (unsigned char)((bit ? g_fg : g_bg) >> (8u * ln));
    } else
        p = cpat(((g_voff + py) & 7u) * g_pstride + (px & 7u) * g_bpp + ln);
    return rop2(g_t, p, dval(x, y));
}
static void pcase(const char *id, unsigned int x0, unsigned int y0, unsigned int wpx,
                  unsigned int h, unsigned char mode, unsigned int voff, unsigned int clip,
                  unsigned char gr33, unsigned int t, unsigned long fg, unsigned long bg)
{
    g_x0 = x0; g_y0 = y0; g_w = wpx * g_bpp; g_h = h;
    g_mode = mode; g_voff = voff; g_clip = clip; g_t = t; g_fg = fg; g_bg = bg;
    g_solid = (gr33 & 0x04u) != 0; g_bgclip = (gr33 & 0x08u) != 0;
    cbegin(x0 - 4u, y0 - 1u, g_w + 8u, h + 2u);
    eng_on();
    if (gr33) gr33_w(gr33);
    colours(fg, bg);
    g_gr2f = (unsigned char)clip;
    blt(g_w, h, g_pitch, 0, LIN(x0, y0), ((mode & 0x80u) ? ST_MPAT : ST_CPAT) + voff, mode, RC[t]);
    cend();
    judge(id, x0 - 4u, y0 - 1u, g_w + 8u, h + 2u, want_pat);
    g_solid = g_bgclip = 0;
}

/* Screen-source colour expansion (GR30[7] = 1, GR30[2] = 0): bitmap = linear
 * bytes at ST_BM, source pitch ignored (8063-8064, 13775-13777); 24 pixels =
 * 3 whole bytes per scanline.  fg/bg bytes per Tables 9-12/9-13. */
static unsigned int want_cx(unsigned int x, unsigned int y)
{
    unsigned int bx, px, ln, b, bit;
    if (!in_rect(x, y)) return dval(x, y);
    bx = x - g_x0; px = bx / g_bpp; ln = bx % g_bpp;
    b = (y - g_y0) * g_wpx + px;
    bit = (bmb(b >> 3) >> (7u - (b & 7u))) & 1u;
    if (!bit && (g_mode & 0x08u)) return dval(x, y);
    return rop2(g_t, (unsigned char)((bit ? g_fg : g_bg) >> (8u * ln)), dval(x, y));
}
static void cxcase(const char *id, unsigned int x0, unsigned int y0, unsigned int h,
                   unsigned char mode, unsigned long fg, unsigned long bg)
{
    g_x0 = x0; g_y0 = y0; g_wpx = 24; g_w = 24u * g_bpp; g_h = h;
    g_mode = mode; g_t = T_SRCCOPY; g_fg = fg; g_bg = bg;
    cbegin(x0 - 4u, y0 - 1u, g_w + 8u, h + 2u);
    eng_on();
    colours(fg, bg);
    blt(g_w, h, g_pitch, 0, LIN(x0, y0), ST_BM, mode, RC[T_SRCCOPY]);
    cend();
    judge(id, x0 - 4u, y0 - 1u, g_w + 8u, h + 2u, want_cx);
}

/* ======================================================= screen-to-screen
 * Width in bytes (13741), any depth.  GR30[0] = 1: right-to-left, bottom-to-
 * top from the highest byte of each area (8138-8141, 14300-14303) — the result
 * of an overlapping move is the original source. */
static unsigned int want_copy(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    return dval((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy));
}
static void copy_case(const char *id, unsigned int x1, unsigned int y1, unsigned int x2,
                      unsigned int y2, unsigned int W, unsigned int H, unsigned int dn,
                      unsigned int rx, unsigned int ry, unsigned int rw, unsigned int rh)
{
    unsigned long s = LIN(x1, y1), d = LIN(x2, y2);
    if (dn) {
        s += (unsigned long)(H - 1u) * g_pitch + (W - 1u);
        d += (unsigned long)(H - 1u) * g_pitch + (W - 1u);
    }
    cbegin(rx, ry, rw, rh);
    prefill(x1, y1, W, H);
    eng_on();
    blt(W, H, g_pitch, g_pitch, d, s, (unsigned char)(g_dm | (dn ? 1u : 0u)), RC[T_SRCCOPY]);
    cend();
    g_x0 = x2; g_y0 = y2; g_w = W; g_h = H;
    g_ox = (int)x1 - (int)x2; g_oy = (int)y1 - (int)y2;
    judge(id, rx, ry, rw, rh, want_copy);
}

/* ============================================================ system source
 * CPU -> screen through the A0000 window (as cl46blt: TRM 8126-8127,
 * 8213-8215), dwords in address order.  No colour expansion: scanline l starts
 * at byte 4*ceil(W/4)*l of the data (8128-8129, 14008-14011).  GR2F[6:5] = n:
 * the first n bytes of the first dword of each scanline are skipped and the
 * destination is clipped there — bytes [dst, dst+n) unchanged, byte k of the
 * scanline's data (k >= n) -> dst+k, W counts the skipped bytes (8013-8015,
 * 14028-14035). */
static unsigned char g_img[64];
static unsigned int g_stride, g_skip;
static unsigned char sysb(unsigned int k)
{ return (unsigned char)(k * 0x3Bu + 0x11u + (k >> 2) * 0x50u); }
static void img_fill(unsigned int n) { unsigned int k; for (k = 0; k < n; k++) g_img[k] = sysb(k); }
static void sys_send(unsigned int ndw)
{
    unsigned int i;
    for (i = 0; i < ndw; i++) {
        g_v32 = g_img[i * 4u] | ((unsigned long)g_img[i * 4u + 1u] << 8) |
                ((unsigned long)g_img[i * 4u + 2u] << 16) | ((unsigned long)g_img[i * 4u + 3u] << 24);
        a0_st32(SYS_PORT + ((i * 4u) & 0xFCu));
    }
}
static unsigned int want_sys(unsigned int x, unsigned int y)
{
    unsigned int px = x - g_x0, l = y - g_y0;
    if (!in_rect(x, y)) return dval(x, y);
    if (px < g_skip) return dval(x, y);
    return g_img[l * g_stride + px];
}
static void sys_case(const char *id, unsigned int x0, unsigned int y0, unsigned int W,
                     unsigned int H, unsigned int skip)
{
    g_x0 = x0; g_y0 = y0; g_w = W; g_h = H; g_skip = skip;
    g_stride = (W + 3u) & ~3u;
    img_fill(g_stride * H);
    cbegin(x0 - 4u, y0 - 1u, W + 8u, H + 2u);
    eng_on();
    g_gr2f = (unsigned char)(skip << 5);
    blt(W, H, g_pitch, 0, LIN(x0, y0), 0, (unsigned char)(g_dm | 0x04u), RC[T_SRCCOPY]);
    sys_send((g_stride >> 2) * H);
    cend();
    judge(id, x0 - 4u, y0 - 1u, W + 8u, H + 2u, want_sys);
    g_skip = 0;
}

/* =================================================================== 8 bpp
 * Band A, rows 4-13: solid fill combinations and pattern offset combinations.
 * Cells 24x8 at x = 8 + 48k, y = 5.
 */
static void phase8_patterns(void)
{
    /* solid fill + P xor D: the ROP still applies with P = fg (14329-14331) */
    pcase("solid_xor",        8, 5, 24, 8, 0xC0, 0, 0, 0x04, T_XOR,     0x2B, 0xD4);
    /* solid fill + GR2F = 3: a pattern copy, so the first 3 pixels stay (8023-8024) */
    pcase("solid_clip3",     56, 5, 24, 8, 0xC0, 0, 3, 0x04, T_SRCCOPY, 0x2B, 0xD4);
    /* solid fill + GR2F = 3 + GR33[3]: only background is clipped and a pattern of
     * all ones has none -> the whole rectangle is written (8391-8393) */
    pcase("solid_bgclip3",  104, 5, 24, 8, 0xC0, 0, 3, 0x0C, T_SRCCOPY, 0x2B, 0xD4);
    /* mono pattern: vertical offset 7 x clip 7 x transparency */
    pcase("pat_mono_v7c7tp", 152, 5, 24, 8, 0xC8, 7, 7, 0x00, T_SRCCOPY, 0x2B, 0xD4);
    /* colour pattern: vertical offset 6 x clip 2 x ROP 59h */
    pcase("pat_col_v6c2xor", 200, 5, 24, 8, 0x40, 6, 2, 0x00, T_XOR,     0x2B, 0xD4);
}

/* Band B, rows 17-21: patterned polygon fill (9.4.11.2, TRM 14333-14343).
 * Op 1: mono pattern (GR30 = C0h), 24x1 at (8,18), GR2C = ST_MPAT + 2.  Ops 2
 * and 3 rewrite only the destination start and the width, then GR31[1]: they
 * must reuse the pattern already read and start one pattern scanline further
 * each (rows 3, 4).  Before op 3 the pattern bytes in VRAM are inverted —
 * "subsequent BitBLT operations use the previously loaded source data" — so op 3
 * must still draw the OLD row 4. */
#define PY0 18u
static unsigned int want_poly(unsigned int x, unsigned int y)
{
    unsigned int bit;
    if (x < 8u || x >= 32u || y < PY0 || y > PY0 + 2u) return dval(x, y);
    bit = (MP8[(2u + y - PY0) & 7u] >> (7u - ((x - 8u) & 7u))) & 1u;
    return bit ? 0x2Bu : 0xD4u;
}
static void poly_next(unsigned int y)
{
    unsigned long d = LIN(8, y);
    gr_w(0x20, 23); gr_w(0x21, 0);
    gr_w(0x28, (unsigned char)d); gr_w(0x29, (unsigned char)(d >> 8));
    gr_w(0x2A, (unsigned char)(d >> 16));
    gr_w(0x31, 0x02);
    wait_idle();
}
static void phase8_poly(void)
{
    cbegin(4, PY0 - 1u, 32, 5);
    eng_on();
    colours(0x2B, 0xD4);
    blt(24, 1, g_pitch, 0, LIN(8, PY0), ST_MPAT + 2u, 0xC0, RC[T_SRCCOPY]);
    wait_idle();
    poly_next(PY0 + 1u);
    eng_off();
    store_mpat(1);
    eng_on();
    colours(0x2B, 0xD4);
    poly_next(PY0 + 2u);
    cend();
    store_mpat(0);
    judge("poly_yinc",  4, PY0 - 1u, 32, 3, want_poly);
    judge("poly_cache", 4, PY0 + 2u, 32, 2, want_poly);
}

/* Band C, rows 27-38: the MMIO register window (SR17[2] = 1, SR17[6] = 0 ->
 * B8000, TRM 11248-11253, 12953-12961, Table 9-4).
 *  mmio_s2s: a 20x4 copy programmed and started (MMIO 0x40 = 02h) through MMIO
 *    only, completion polled at MMIO 0x40.
 *  mmio_cx_pat: mono pattern, fg/bg through MMIO 04/00, GR2F through 17h, mode
 *    18h, ROP 1Ah.
 *  mmio_gr31_*: GR31 is read/write at 0x40 (12958-12959, 13062): bit 7 written
 *    by I/O reads back at 0x40 and vice versa; idle status bits 0.
 *  as_idle_s2s: AutoStart enabled (MMIO 0x40 = 80h), engine idle — writing a
 *    parameter set ending with GR2A starts it with no GR31[1] (8173-8176). */
static void phase8_mmio(void)
{
    unsigned char a, b, c;

    /* mmio_s2s */
    cbegin(4, 33, 28, 6);
    prefill(8, 28, 20, 4);
    eng_on();
    mmio_on();
    mm_w(0x40, 0x00);
    g_gr2f = 0;
    blt_mm(20, 4, g_pitch, g_pitch, LIN(8, 34), LIN(8, 28), 0x00, RC[T_SRCCOPY]);
    mm_w(0x40, 0x02);
    wait_mm(0x03);
    mmio_off();
    cend();
    g_x0 = 8; g_y0 = 34; g_w = 20; g_h = 4; g_ox = 0; g_oy = -6;
    judge("mmio_s2s", 4, 33, 28, 6, want_copy);

    /* mmio_cx_pat: 24x6 at (48,28), voff 4, clip 2 */
    g_x0 = 48; g_y0 = 28; g_w = 24; g_h = 6; g_mode = 0xC0; g_voff = 4; g_clip = 2;
    g_t = T_SRCCOPY; g_fg = 0x3E; g_bg = 0x77;
    cbegin(44, 27, 32, 8);
    eng_on();
    mmio_on();
    mm_w(0x40, 0x00);
    mm_w(0x04, 0x3E); mm_w(0x05, 0x00); mm_w(0x00, 0x77); mm_w(0x01, 0x00);
    g_gr2f = 2;
    blt_mm(24, 6, g_pitch, 0, LIN(48, 28), ST_MPAT + 4u, 0xC0, RC[T_SRCCOPY]);
    mm_w(0x40, 0x02);
    wait_mm(0x03);
    mmio_off();
    cend();
    judge("mmio_cx_pat", 44, 27, 32, 8, want_pat);

    /* mmio_gr31_*: GR30 = 0 / ROP = D first, so anything an autostart might run
     * changes nothing (as in gr33_w) */
    g_tmo_case = 0;
    eng_on();
    gr_w(0x30, 0x00); gr_w(0x32, 0x06);
    mmio_on();
    gr_w(0x31, 0x80);
    a = mm_r(0x40);
    mm_w(0x40, 0x00);
    b = gr_r(0x31);
    mm_w(0x40, 0x80);
    c = gr_r(0x31);
    mm_w(0x40, 0x00);
    mmio_off();
    wait_idle();
    eng_off();
    judge_st("mmio_gr31_rd",  a, 0x80, 0x93);
    judge_st("mmio_gr31_clr", b, 0x00, 0x93);
    judge_st("mmio_gr31_wr",  c, 0x80, 0x93);

    /* as_idle_s2s: 16x3 copy (88,28) -> (88,33) */
    cbegin(84, 32, 24, 5);
    prefill(88, 28, 16, 3);
    eng_on();
    mmio_on();
    mm_w(0x40, 0x80);
    g_gr2f = 0;
    blt_mm(16, 3, g_pitch, g_pitch, LIN(88, 33), LIN(88, 28), 0x00, RC[T_SRCCOPY]);
    wait_mm(0x03);
    mm_w(0x40, 0x00);
    mmio_off();
    cend();
    g_x0 = 88; g_y0 = 33; g_w = 16; g_h = 3; g_ox = 0; g_oy = -5;
    judge("as_idle_s2s", 84, 32, 24, 5, want_copy);
}

/* Band D, rows 45-57: AutoStart with buffered registers (1361-1365,
 * 13855-13875, Figure 9-16) and GR2F[6:5].
 *  A = system-source 13x3 at (200,46) (GR30 = 04h), started by its GR2A write;
 *      it cannot finish before its data arrives.
 *  B = screen-to-screen 20x4 copy (240,46) -> (240,52), loaded through MMIO
 *      while A waits.
 *  Status: after A starts, GR31[0] = 1 and GR31[4] = 0 ("As soon as the engine
 *  starts BitBLT n, GR31[4] clears"); after B is loaded GR31[4] = 1 ("loaded and
 *  waiting for their BitBLT to start", 8218-8219) and GR31[0] = 1; after all,
 *  GR31[4] = GR31[0] = 0 (13843-13845, 8219-8220).
 *  Pixels: A drawn with A's 13-byte width / its own data rule, B drawn with B's
 *  registers. */
static void phase8_autostart(void)
{
    unsigned char s1, s2, s3;

    g_x0 = 200; g_y0 = 46; g_w = 13; g_h = 3; g_skip = 0; g_stride = 16;
    img_fill(48);
    cbegin(196, 45, 21, 5);
    prefill(236, 45, 28, 13);
    eng_on();
    mmio_on();
    mm_w(0x40, 0x80);
    g_gr2f = 0;
    blt_mm(13, 3, g_pitch, 0, LIN(200, 46), 0, 0x04, RC[T_SRCCOPY]);
    s1 = mm_r(0x40);
    blt_mm(20, 4, g_pitch, g_pitch, LIN(240, 52), LIN(240, 46), 0x00, RC[T_SRCCOPY]);
    s2 = mm_r(0x40);
    sys_send(12);
    s3 = wait_mm(0x13);
    mm_w(0x40, 0x00);
    mmio_off();
    cend();
    judge_st("as_db_st_run", s1, 0x01, 0x11);
    judge_st("as_db_st_buf", s2, 0x11, 0x11);
    judge("as_db_first", 196, 45, 21, 5, want_sys);
    g_x0 = 240; g_y0 = 52; g_w = 20; g_h = 4; g_ox = 0; g_oy = -6;
    judge("as_db_second", 236, 51, 28, 6, want_copy);
    judge_st("as_db_st_done", s3, 0x00, 0x13);

    /* GR2F[6:5] = 1 (W 9 = 1 skipped + 8, 3 dwords/line) and = 3 (W 14, 4) */
    sys_case("sys_gr2f1_a0k", 300, 46, 9, 3, 1);
    sys_case("sys_gr2f3_a0k", 340, 46, 14, 3, 3);
}

/* Band E, rows 63-70: reverse direction with pattern / colour expansion — not
 * permitted (8060, 8141-8142, 14303-14304), so SILENT; the observation is
 * whether the region equals the increment-direction result anchored at the
 * rectangle's top-left.  Destination = highest byte, as for a reverse copy. */
static void phase8_reverse(void)
{
    g_x0 = 8; g_y0 = 64; g_w = 16; g_h = 4; g_mode = 0x40; g_voff = 0; g_clip = 0;
    g_t = T_SRCCOPY; g_solid = g_bgclip = 0;
    cbegin(4, 63, 24, 6);
    eng_on();
    blt(16, 4, g_pitch, 0, LIN(8 + 15, 64 + 3), ST_CPAT, 0x41, RC[T_SRCCOPY]);
    cend();
    silent_scan("rev_pat", "as_increment", 4, 63, 24, 6, want_pat);

    g_x0 = 48; g_y0 = 64; g_wpx = 24; g_w = 24; g_h = 4; g_mode = 0x81;
    g_fg = 0x3E; g_bg = 0x77;
    cbegin(44, 63, 32, 6);
    eng_on();
    colours(0x3E, 0x77);
    blt(24, 4, g_pitch, 0, LIN(48 + 23, 64 + 3), ST_BM, 0x81, RC[T_SRCCOPY]);
    cend();
    silent_scan("rev_cx", "as_increment", 44, 63, 32, 6, want_cx);
}

/* Band F, rows 78-101: bits above the field widths (see header — SILENT).  An
 * 8x2 copy (8,80) -> (8,84) with one high bit set in one register.  The
 * observation is whether the result is the copy of the in-field value.  Height
 * last: unmasked, it writes 2049 more lines through the rest of VRAM. */
static void mask_case(const char *id)
{
    prefill(0, 78, 640, 24);
    g_tmo_case = 0; g_gr2f = 0;
    eng_on();
    blt(8, 2, g_pitch, g_pitch, LIN(8, 84), LIN(8, 80), 0x00, RC[T_SRCCOPY]);
    cend();
    g_o21 = g_o23 = g_o25 = g_o27 = g_o2a = g_o2e = 0;
    g_x0 = 8; g_y0 = 84; g_w = 8; g_h = 2; g_ox = 0; g_oy = -4;
    silent_scan(id, "as_masked", 4, 83, 16, 4, want_copy);
}
static void phase8_masks(void)
{
    g_o21 = 0x20; mask_case("mask_width_b13");
    g_o25 = 0x20; mask_case("mask_dpitch_b13");
    g_o27 = 0x20; mask_case("mask_spitch_b13");
    g_o2a = 0xC0; g_o2e = 0xC0; mask_case("mask_addr_b22_23");
    g_o23 = 0x08; mask_case("mask_height_b11");
}

/* ================================================== 16 / 24 / 32 bpp phases
 * GR30[5:4] = the mode's depth in every case, so the pixel format of the
 * pattern copies is the same under any reading of what selects it (8098-8109).
 */
static void phase16(void)
{
    pcase("pat16_col_v5",    16, 4, 12, 6, 0x50, 5, 0, 0x00, T_SRCCOPY, 0x9A3C, 0x5EC7);
    pcase("pat16_mono_v1c3", 64, 4, 12, 6, 0xD0, 1, 3, 0x00, T_SRCCOPY, 0x9A3C, 0x5EC7);
    pcase("solid16_xor",    112, 4, 12, 6, 0xD0, 0, 0, 0x04, T_XOR,     0x9A3C, 0x5EC7);
    copy_case("s2s16_dec_ovl", 168, 14, 174, 16, 24, 6, 1, 160, 13, 48, 12);
    sys_case("sys16_gr2f2_a0k", 240, 30, 14, 3, 2);
}
static void phase24(void)
{
    /* 24 bpp colour expansion must be transparent (7766-7772, 14191-14192) */
    pcase("pat24_col_v2",     24, 4, 8, 6, 0x60, 2, 0, 0x00, T_SRCCOPY, 0xC3A55AL, 0);
    pcase("pat24_col_clip5",  72, 4, 8, 6, 0x60, 0, 5, 0x00, T_SRCCOPY, 0xC3A55AL, 0);
    pcase("pat24_mono_v3tp", 120, 4, 8, 6, 0xE8, 3, 0, 0x00, T_SRCCOPY, 0xC3A55AL, 0);
    pcase("solid24",         168, 4, 8, 6, 0xE0, 0, 0, 0x04, T_SRCCOPY, 0xC3A55AL, 0);
    cxcase("cx24_s2s_tp",    216, 4, 6, 0xA8, 0xC3A55AL, 0);
    copy_case("s2s24_inc_ovl",  40, 16,  34, 14, 30, 6, 0,  26, 13, 52, 12);
    copy_case("s2s24_dec_ovl", 160, 14, 166, 16, 30, 6, 1, 152, 13, 52, 12);
}
static void phase32(void)
{
    pcase("pat32_col_v4",     32, 4, 6, 6, 0x70, 4, 0, 0x00, T_SRCCOPY, 0x11C3A55AL, 0x80574EE2L);
    pcase("pat32_mono_v6c2",  80, 4, 6, 6, 0xF0, 6, 2, 0x00, T_SRCCOPY, 0x11C3A55AL, 0x80574EE2L);
    pcase("solid32_or",      128, 4, 6, 6, 0xF0, 0, 0, 0x04, T_OR,      0x11C3A55AL, 0x80574EE2L);
    cxcase("cx32_s2s_opaque", 176, 4, 6, 0xB0, 0x11C3A55AL, 0x80574EE2L);
    copy_case("s2s32_dec_ovl", 40, 12, 48, 14, 32, 6, 1, 32, 11, 56, 12);
}

/* ================================================================== main */

static unsigned int g_modes[64], g_nmodes;

static void list_modes(void)
{
    unsigned int rc = vbe_info(g_vib), seg, off, m, i;
    g_nmodes = 0;
    say(TAG); say("vbe rc="); hex(rc, 4);
    if (rc == 0x004Fu) {
        off = g_vib[14] | ((unsigned int)g_vib[15] << 8);
        seg = g_vib[16] | ((unsigned int)g_vib[17] << 8);
        for (i = 0; i < 64u; i++) {
            m = *(unsigned int far *)MK_FP(seg, off + i * 2u);
            if (m == 0xFFFFu) break;
            g_modes[g_nmodes++] = m;
        }
        say(" vram_kb="); dec((g_vib[18] | ((unsigned int)g_vib[19] << 8)) * 64u);
    }
    say(" modes="); dec(g_nmodes); emit('\n');
}
/* Supported graphics mode of `bpp` bits with the smallest pitch that still
 * holds `rows` scanlines below SYS_PORT in bank 0; 0 = none. */
static unsigned int find_mode(unsigned int bpp, unsigned int rows)
{
    unsigned int i, m, p, best = 0, bestp = 0xFFFFu;
    for (i = 0; i < g_nmodes; i++) {
        m = g_modes[i];
        if (vbe_mode_info(m, g_mib) != 0x004Fu) continue;
        if ((g_mib[0] & 0x11u) != 0x11u) continue;
        if (g_mib[25] != bpp) continue;
        p = g_mib[16] | ((unsigned int)g_mib[17] << 8);
        if (p < 320u || (unsigned long)p * rows > SYS_PORT) continue;
        if (p < bestp) { best = m; bestp = p; }
    }
    return best;
}

static int set_mode(unsigned int mode, unsigned int bpp, unsigned int rows)
{
    unsigned int rc = vbe_set_mode(mode), mi;
    say(TAG); say("mode="); hex(mode, 4); say(" rc="); hex(rc, 4);
    if (rc != 0x004Fu) { say(" FAIL mode set\n"); n_fail++; return 0; }
    mi = vbe_mode_info(mode, g_mib);
    g_pitch = (unsigned int)g_mib[16] | ((unsigned int)g_mib[17] << 8);
    vbe_set_window(0);
    sr_w(0x06, 0x12);                                   /* unlock extensions */
    say(" pitch="); dec(g_pitch); say(" bpp="); dec(g_mib[25]); say(" mi="); hex(mi, 4);
    say(" SR07="); hex(sr_r(0x07), 2); say(" SR17="); hex(sr_r(0x17), 2);
    say(" GR0B="); hex(gr_r(0x0B), 2); say(" GR31="); hex(gr_r(0x31), 2);
    emit('\n');
    if (g_mib[25] != bpp || g_pitch < 320u || (unsigned long)g_pitch * rows > SYS_PORT) {
        say(TAG); say("FAIL mode info, phase skipped\n"); n_fail++; return 0;
    }
    g_bpp = bpp >> 3;
    g_pstride = g_bpp == 1u ? 8u : g_bpp == 2u ? 16u : 32u;
    g_dm = (unsigned char)((g_bpp - 1u) << 4);
    gr_w(0x31, 0x00);
    gr_w(0x2F, 0x00);
    gr33_w(0x00);
    prefill(0, 0, g_pitch, rows);
    store_init();
    return 1;
}

static void not_run(const char *id, unsigned int bpp)
{
    silent_head(id); say(" not-run: no supported "); dec(bpp);
    say(" bpp mode in the VBE list fitting bank 0"); tail();
}

int main(void)
{
    unsigned int rc, m24, m32;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");
    g_tmo_case = 0;
    list_modes();
    m24 = find_mode(24, 26);
    m32 = find_mode(32, 24);

    if (set_mode(0x101, 8, 102)) {
        phase8_patterns();
        phase8_poly();
        phase8_mmio();
        phase8_autostart();
        phase8_reverse();
        phase8_masks();
    }
    if (set_mode(0x111, 16, 51))
        phase16();
    if (!m24) not_run("phase24", 24);
    else if (set_mode(m24, 24, 26)) phase24();
    if (!m32) not_run("phase32", 32);
    else if (set_mode(m32, 32, 24)) phase32();

    gr_w(0x31, 0x00); gr_w(0x2F, 0x00); gr33_w(0x00);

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
