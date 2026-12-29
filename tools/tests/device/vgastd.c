/*
 * tools/tests/device/vgastd.c
 *
 * 표준 VGA 잔여 항목 적합성 스위트 — 세 카드 공통 한 바이너리.
 *
 * 목적.  docs/device/CONFORMANCE-{GD5446,TRIO64,VIRGE-DX}.md 의 «남은 없음·부분
 * (2026-10-07 재집계)» 절에 남은 «표준 VGA» 항목(밑줄 CR14/AR10 b1 · CR17 b2/b7 ·
 * CR3 b6-5 스큐 · CR16 8 비트 · MISC b5 페이지 · SR4 b1 · 3C3 b0 · 3DA b5-4 그래픽 모드)
 * 을, 실행 중 PCI 벤더/장치로 찾은 카드 «자신의» 책으로 판정한다:
 *   1013:00B8 GD5446    → docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt          («TRM»)
 *   5333:8811 Trio64    → docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt («DB014»)
 *   5333:8A01 ViRGE/DX  → docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt («DB019»)
 *                         + S3-ViRGE-DX-GX-1997-04-delta.txt («DXΔ», 델타가 우선)
 * 각 행 끝의 [책 줄] 이 그 행을 판정한 근거다.  판정자는 스펙이지 에뮬레이터가 아니다
 * (우리 GD5446/S3 는 86Box 계보 — 86Box 일치는 독립 증거가 아니다).
 *
 * 행:  <id> PASS [책 줄]
 *      <id> FAIL [책 줄] <key=value ...>
 *      <id> SILENT [책 줄] <관측>   — 책이 결과를 정하지 않거나 서로 모순될 때
 *
 * 항목별 판정 근거 (줄 = 각 책의 txt 줄 번호):
 *
 *  1. 밑줄 (모드 3, CR14[4:0]=7, 빈칸 ' ' 의 셀 — 글꼴과 무관하게 «밑줄 줄만» 이 전경)
 *     TRM  AR10 b1 7421-7445: b1=1 → 속성 바이트 = MDA 속성, 01h «Underline» · 09h
 *          «Underline Intense»; b1=0 → «color attributes».  CR14 6492 · 6508-6509: 셀 안
 *          «밑줄이 생기는 스캔라인» (0 기준 — 부록 26681: 모드 7 CR14=13=CH-1, CR9=13).
 *          → ul_ar10b1_on / ul_attr09 / ul_ar10b1_off 판정.
 *     DB014 AR10 b1 9129-9131 · DB019 9202-9204: «monochrome display text attributes» 뿐 —
 *          어느 속성이 밑줄인지 책에 없다.  CR14 8406-8407 / 8504-8505: «(밑줄이 생기는
 *          스캔라인 수) - 1».  → 밑줄이 «보이면» 그 줄이 CR14 인지(또는 «수» 를 0 기준으로
 *          읽어 CR14+1)만 판정, 안 보이면 SILENT.  b1=0 은 SILENT(색 속성의 밑줄 규칙 없음).
 *  2. CR17 b2 — TRM 6640-6643 «scanline counter clocked with HSYNC divided by two»,
 *     DB014 8498-8514 · DB019 8602-8610 «vertical timing counter … divided by 2 → vertical
 *     resolution double».  세 책 모두 같은 VT 로 프레임 주기 2 배 → cr17b2_ratio (±10 %).
 *  3. CR17 b7 — DB014 8539-8543 · DB019 8642-8645 «0 = Vertical and horizontal retrace
 *     pulses always inactive» → 3DA b3(VSY, DB014 6976-6978 / DB019 7637-7639) 가 6 틱
 *     (≈330 ms) 동안 0 → cr17b7_stop 판정.  TRM 6621-6622 는 «CRTC timing logic is
 *     disabled» 뿐(3DA 귀선에 무엇이 오는지 안 말한다) → SILENT.  b0 은 세 책 모두 관측만
 *     (S3 «retrace period» ↔ «pulses» 의 낱말 차이).
 *  4. CR3 b6-5 스큐 — TRM 5662-5681: DE 를 HT 로부터 N 문자 지연, 주석은 «너무 낮으면 왼쪽
 *     문자가 반복 / 너무 높으면 사라진다» — 무엇이 «맞는» 스큐인지 안 정한다.  DB014
 *     7940-7951 · DB019 8055-8066: DE 타이밍만(«video output is synchronous with HSYNC»).
 *     그림 위치는 어느 책도 정하지 않는다 → cr3_skew1..3 SILENT(첫 열 x 관측).
 *  5. CR16 8 비트 — 시작을 표시 영역 안(SVB=99 → 줄 100 부터)으로 옮긴다.
 *     기준 CR16=74h(16 줄) 은 7/8 비트 해석이 같다 → cr16_base 판정(세 책).
 *     F4h: 8 비트면 줄 100..243, 7 비트면 100..115.  TRM 6581-6585 «least-significant eight
 *     bits … limits the duration to 255 scanlines» · DB019 8558-8562 «255» → cr16_b7 판정.
 *     DB014 8461-8465 는 «least significant 8 bits» 와 «maximum … 63 scan line units» 가
 *     함께 있다 — bit 7 이 의미를 가지려면 펄스가 128 줄 이상이어야 하므로 두 문장이 동시에
 *     성립하는 시험이 없다 → Trio cr16_b7 SILENT(8 비트 모델 일치 여부 관측).
 *     3DA b0: TRM 4869-4870 은 비트 이름이 «Display Enable» 인데 설명은 «1 = vertical or
 *     horizontal blanking is active» — 이름은 표시 끝, 설명은 CR15/CR16 창이다.  설명대로
 *     하면 SR CREDITS 가, 그에 맞춰 시작주소 래치를 옮기면 Keen 이 깨진다 → 모호 행, SILENT
 *     (가장 긴 b0=1 구간 관측).  DB014 6967-6969 · DB019 7628-7631 은 b0 를 «retrace period»
 *     로 정의 → S3 도 SILENT(관측).
 *  6. MISC b5 — TRM 4698-4703: «Even/Odd modes (SR4[2] = 1)» 에서 주소 LSB 의 뜻: 0 → 홀수
 *     위치만, 1 → 짝수 위치만; 「modes 6, D, E, 11, 12 에서 유효」; «Chain (GR6[1]) 또는
 *     Chain4 (SR4[3]) 이면 무시».  그런데 SR4 b2 (5353) 는 0 = 홀짝 모드 — 괄호와 반대이고,
 *     열거된 모드는 홀짝 모드가 아니다 → 효과 자체는 SILENT.  «Chain/Chain4 이면 무시» 만은
 *     모순 없이 정해진다 → misc_b5_chain(모드 3, GR6[1]=1) · misc_b5_chain4(모드 13h) 판정.
 *     DB014 6885-6887 · DB019 7546-7548: «high/low 64K page» — 어떤 모드에서 어떤 주소
 *     비트로 매기는지 없음 → S3 는 전부 SILENT(어디에 써졌는지 관측).
 *  7. SR4 b1 — TRM 5359-5361 «0 → effective memory size is 64K» (VGA 의 4 평면 합 =
 *     평면당 16K 로 읽는다 — EGA 64K 판), DB014 7208-7210 · DB019 7887-7889 «0 = Memory
 *     access restricted to 16/32 KBytes».  어느 읽기(평면당 16K/32K, 합 64K/32K/16K)든
 *     평면 오프셋 C100h 는 범위 밖, 0200h 는 범위 안 → sr4_b1_hi(안 닿음) · sr4_b1_lo(닿음)
 *     판정.  범위 밖 쓰기가 어디로 접히는지는 책이 안 말한다(관측).
 *  8. 3C3 b0 — TRM 4569-4570 «not accessible when … configured for the PCI bus» → 3C3=00
 *     을 써도 I/O(GR8 되읽기)와 VRAM 이 정상 → p3c3_b0 판정.  DB019 7659-7670 «0 = VGA
 *     display disabled» + DXΔ 2941-2956 (MM8510 b0 와 OR) — «display» 가 화면인지 칩
 *     기능인지 안 정하고, MM8510 은 V86 에서 못 읽는다 → SILENT(관측).  DB014 는 3C3 을
 *     비디오 서브시스템 레지스터로 정의하지 않는다(11014-11018: CR65 b2 셋업 별칭뿐) →
 *     읽기만, SILENT.
 *  9. 3DA b5-4 그래픽 모드 — TRM 4847-4859 (AR12[5:4] → P2/P0 · P5/P4 · P3/P1 · P7/P6),
 *     DB014 9233-9242 · DB019 9301-9310 (Video 2/0 · 5/4 · 3/1 · 7/6).  모드 12h 에서 팔레트
 *     16 개 = 1Eh, AR11 = 9Eh, AR14 = 09h → 모든 픽셀·테두리의 속성 출력 C = 9Eh
 *     (virgemix case_vdt_mux 의 그래픽 판).  3DA b0=0 표본의 ≥98 % 가 선택된 쌍 →
 *     misc_b1_a0000 — MISC b1 = 0 동안 A0000 쓰기가 안 닿는다 (TRM 4731-4733 · DB014-B 6861 · DB019-B 7523-7525).
 *     isr1_mux_gfx00..11 판정.  isr1_mux_256_00..11 — 모드 13h (AR10 b6: 팔레트 레지스터 우회, TRM 7388-7390):
 *     화면을 9Eh 로 채우면 속성 출력 = 9Eh 이므로 같은 쌍.
 *
 * 세 책의 차이 (이 항목들에 한해):
 *   - 밑줄 속성 규칙은 TRM 만 표로 준다(01h/09h).  CR14 부호화: TRM «셀 안 스캔라인»,
 *     S3 «수 - 1».
 *   - CR16: TRM·DB019 = 8 비트/255, DB014 = 8 비트/63(자기모순).
 *   - 3DA b0: TRM = 블랭크, S3 = 귀선(retrace).
 *   - CR17 b7: S3 = 귀선 펄스 비활성 명시, TRM = «타이밍 로직 비활성».
 *   - MISC b5: TRM = 홀짝 LSB(괄호·모드 주석과 모순), S3 = «64K 페이지».
 *   - SR4 b1: TRM = 64K, S3 = 16/32K.
 *   - 3C3: TRM = PCI 에선 접근 불가, DB019 = VGA ENB(+DX MM8510 OR), DB014 = 정의 없음.
 *
 * 환경: 카드 자신의 VBIOS(video_bios = real) 로 INT 10h 모드 3 · 12h · 13h.  JEMMEX(V86)
 * 아래 — PCI 는 INT 1Ah B102h(16 비트)로 찾는다.  S3 는 모드마다 CR38/39 열쇠를 열고 CR35
 * b4/b5(타이밍 잠금, DB014 9896-9924 · DB019 10438-10462 — CR3·CR16·CR17 b2 포함)와 CR33 b5
 * 를 잠시 끈다.  CR11 b7(CR0-7 보호)도 잠시 끈다.  만진 레지스터는 전부 되돌리고, 끝에서
 * INT 10h 모드 3 뒤 행 버퍼를 화면에 다시 찍는다.  보고는 VGAREP.TXT + 0xE9.
 *
 * Build: 32 비트 명령 없음 — 일반 -0 테스트 규칙으로 빌드된다(별도 Makefile 규칙 불필요).
 *
 *   tools/verify-vga.sh vgastd           (GD5446)
 *   tools/verify-vga.sh vgastd-trio64    (Trio64)
 *   tools/verify-vga.sh vgastd-virge     (ViRGE/DX)
 *   세 ini 모두 build/fixtures/installed-vgastd.img 를 부팅한다.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VGASTD] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

/* PCI BIOS FIND_PCI_DEVICE (16-bit): BX = bus/devfn, or FFFFh if absent. */
extern unsigned int pci_find(unsigned int vendor, unsigned int device);
#pragma aux pci_find = "xor si, si" "mov ax, 0B102h" "int 1Ah" \
                       "jc nf" "mov ax, bx" "jmp pd" "nf:" \
                       "mov ax, 0FFFFh" "pd:" \
                       parm [dx] [cx] value [ax] modify [bx cx dx si di];

/* one call site for the inline asm: its local labels must not repeat */
static unsigned int pci_has(unsigned int vendor, unsigned int device)
{ return pci_find(vendor, device) != 0xFFFFu; }

/* Reads whose value is not used must still happen. */
volatile unsigned char g_sink;

/* ------------------------------------------------------------------ report */

static char line[256];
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
static void bgr(unsigned long c)
{
    hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2);
}

/* ---------------------------------------------------------------- the card */

#define K_CL  0
#define K_T64 1
#define K_VDX 2
static int g_card = -1;
static const char *const BOOK_SHORT[3] = { "TRM", "DB014", "DB019" };
static const char *const BOOK_PATH[3] = {
    "docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt",
    "docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt",
    "docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt + S3-ViRGE-DX-GX-1997-04-delta.txt" };
static const char *g_ref = "";
static void ref3(const char *cl, const char *t64, const char *vdx)
{ g_ref = g_card == K_CL ? cl : g_card == K_T64 ? t64 : vdx; }
static int is_s3(void) { return g_card == K_T64 || g_card == K_VDX; }

static unsigned int n_pass, n_fail, n_silent;
static void cite(void) { emit('['); say(BOOK_SHORT[g_card]); emit(' '); say(g_ref); emit(']'); }
static void r_pass(const char *id) { say(id); say(" PASS "); cite(); emit('\n'); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); cite(); emit(' '); n_fail++; }   /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); cite(); emit(' '); n_silent++; }

/* ------------------------------------------------------------ VGA registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }

/* AR: ar0_* with PAS = 0 (palette CPU-accessible, display off meanwhile),
 * ar1_* with PAS = 1 (display stays on; non-palette registers only). */
static unsigned char ar0_r(unsigned char i)
{ unsigned char v; g_sink = in_byte(0x3DA); out_byte(0x3C0, i); v = in_byte(0x3C1); g_sink = in_byte(0x3DA); return v; }
static void ar0_w(unsigned char i, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, i); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }
static unsigned char ar1_r(unsigned char i)
{ unsigned char v; g_sink = in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); v = in_byte(0x3C1); g_sink = in_byte(0x3DA); return v; }
static void ar1_w(unsigned char i, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }
static void pas_on(void) { g_sink = in_byte(0x3DA); out_byte(0x3C0, 0x20); g_sink = in_byte(0x3DA); }

static void s3_unlock(void) { if (is_s3()) { crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); } }

/* Timing-register locks: CR11 b7 (CR0-7), S3 CR35 b4/b5 (DB014 9896-9924,
 * DB019 10438-10462 — CR3, CR6/7, CR9 b5, CR15/16, CR17 b2) and S3 CR33 b5
 * (BLANK against the border, t64scn).  Saved on entry to a mode, restored on exit. */
static unsigned char lk11, lk33, lk35;
static void locks_off(void)
{
    lk11 = crtc_r(0x11);
    crtc_w(0x11, (unsigned char)(lk11 & 0x7F));
    if (is_s3()) {
        lk33 = crtc_r(0x33); lk35 = crtc_r(0x35);
        crtc_w(0x35, (unsigned char)(lk35 & ~0x30));
        crtc_w(0x33, (unsigned char)(lk33 & ~0x20));
    }
}
static void locks_on(void)
{
    if (is_s3()) { crtc_w(0x33, lk33); crtc_w(0x35, lk35); }
    crtc_w(0x11, lk11);
}

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

static void wait_vr(void)
{
    unsigned int g = 0;
    while ((in_byte(0x3DA) & 0x08) && ++g) ;
    g = 0;
    while (!(in_byte(0x3DA) & 0x08) && ++g) ;
}

/* ---------------------------------------------------------------- capture */

static unsigned char g_px[720u * 4u];
static unsigned int dims[6];

static unsigned long gotpx(unsigned int i)
{
    return ((unsigned long)g_px[i * 4u + 2u] << 16)
         | ((unsigned long)g_px[i * 4u + 1u] << 8) | g_px[i * 4u];
}
static int cap(void)
{
    ut_settle(4);
    return ut_capture(0x01, dims);
}
static int rd_row(unsigned int x, unsigned int y, unsigned int w)
{
    if (w > 720u) w = 720u;
    if (!ut_read_rect(w, 1, (int)x, (int)y)) return 0;
    ut_read_bytes(g_px, w * 4u);
    return 1;
}

/* ------------------------------------------------------ PIT 2 frame period */

static unsigned int pit2(void)
{
    unsigned int lo;
    out_byte(0x43, 0x80);
    lo = in_byte(0x42);
    return lo | ((unsigned int)in_byte(0x42) << 8);
}
static unsigned char p61_0;
static void pit2_on(void)
{
    p61_0 = in_byte(0x61);
    out_byte(0x61, (unsigned char)((p61_0 & ~0x02) | 0x01));
    out_byte(0x43, 0xB4); out_byte(0x42, 0); out_byte(0x42, 0);
}
static void pit2_off(void) { out_byte(0x61, p61_0); }

#define NFR 6u
/* PIT-2 counts over NFR frames (3DA b3 rising edges); 0 = timeout */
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

/* PIT-2 counts of the longest 3DA b0 = 1 run over two frames; ~0 = timeout */
static unsigned long b0_maxrun(void)
{
    unsigned int t0 = ticks(), e = 0, s, last, prev, cur;
    unsigned long run = 0, mx = 0;
    last = in_byte(0x3DA) & 8u;
    while (e < 1u) {
        s = in_byte(0x3DA) & 8u;
        if (s && !last) e++;
        last = s;
        if ((unsigned int)(ticks() - t0) > 40u) return 0xFFFFFFFFUL;
    }
    e = 0; prev = pit2();
    while (e < 2u) {
        s = in_byte(0x3DA);
        cur = pit2();
        if (s & 1u) run += (unsigned int)(prev - cur);
        else { if (run > mx) mx = run; run = 0; }
        prev = cur;
        if ((s & 8u) && !last) e++;
        last = s & 8u;
        if ((unsigned int)(ticks() - t0) > 80u) return 0xFFFFFFFFUL;
    }
    if (run > mx) mx = run;
    return mx;
}

/* ------------------------------------------------ planar VRAM read / write */

struct gsave { unsigned char sr2, sr4, gr1, gr3, gr4, gr5, gr6, gr8; };
static void g_save(struct gsave *s)
{
    s->sr2 = sr_r(0x02); s->sr4 = sr_r(0x04);
    s->gr1 = gr_r(0x01); s->gr3 = gr_r(0x03); s->gr4 = gr_r(0x04);
    s->gr5 = gr_r(0x05); s->gr6 = gr_r(0x06); s->gr8 = gr_r(0x08);
}
static void g_rest(const struct gsave *s)
{
    sr_w(0x02, s->sr2); sr_w(0x04, s->sr4);
    gr_w(0x01, s->gr1); gr_w(0x03, s->gr3); gr_w(0x04, s->gr4);
    gr_w(0x05, s->gr5); gr_w(0x06, s->gr6); gr_w(0x08, s->gr8);
}
static unsigned int seg_of(unsigned char gr6)
{
    unsigned int m = (gr6 >> 2) & 3u;
    return m == 2u ? 0xB000u : m == 3u ? 0xB800u : 0xA000u;
}
/* sequential, unchained, write mode 0, no set/reset / rotate, all bits —
 * the map field of GR6 and SR4 b1 are kept */
static unsigned int g_pseg;
static void planar_on(const struct gsave *s)
{
    sr_w(0x04, (unsigned char)((s->sr4 | 0x04) & ~0x08));
    gr_w(0x05, (unsigned char)(s->gr5 & ~0x13));
    gr_w(0x06, (unsigned char)(s->gr6 & ~0x02));
    gr_w(0x01, 0x00); gr_w(0x03, 0x00); gr_w(0x08, 0xFF);
    g_pseg = seg_of(s->gr6);
}
static unsigned char pl_rd(unsigned int p, unsigned int off)
{
    gr_w(0x04, (unsigned char)p);
    return *(volatile unsigned char far *)MK_FP(g_pseg, off);
}
static void pl_wr(unsigned int p, unsigned int off, unsigned char v)
{
    sr_w(0x02, (unsigned char)(1u << p));
    *(volatile unsigned char far *)MK_FP(g_pseg, off) = v;
}

/* Where does ONE CPU write land?  Candidates: the plane offsets every common
 * odd/even / chain-4 decode can give for CPU address a — a, a>>1, a>>2, each
 * with bit 0 cleared and set — in all four planes.  They are saved, zeroed,
 * the marker is written through the CURRENT configuration with MISC = misc_v,
 * then dumped and restored. */
#define NCAND 6u
static unsigned int pc_off[NCAND];
static unsigned char pc_sv[4][NCAND], pc_d[4][NCAND];
static void probe(unsigned int a, unsigned char misc_v)
{
    struct gsave s;
    unsigned int p, k;
    unsigned char m0 = in_byte(0x3CC);
    pc_off[0] = a & ~1u;        pc_off[1] = a | 1u;
    pc_off[2] = (a >> 1) & ~1u; pc_off[3] = (a >> 1) | 1u;
    pc_off[4] = (a >> 2) & ~1u; pc_off[5] = (a >> 2) | 1u;
    g_save(&s);
    planar_on(&s);
    for (p = 0; p < 4u; p++) for (k = 0; k < NCAND; k++) pc_sv[p][k] = pl_rd(p, pc_off[k]);
    for (p = 0; p < 4u; p++) for (k = 0; k < NCAND; k++) pl_wr(p, pc_off[k], 0x00);
    g_rest(&s);
    out_byte(0x3C2, misc_v);
    *(volatile unsigned char far *)MK_FP(seg_of(s.gr6), a) = 0xA5;
    out_byte(0x3C2, m0);
    planar_on(&s);
    for (p = 0; p < 4u; p++) for (k = 0; k < NCAND; k++) pc_d[p][k] = pl_rd(p, pc_off[k]);
    for (p = 0; p < 4u; p++) for (k = 0; k < NCAND; k++) pl_wr(p, pc_off[k], pc_sv[p][k]);
    g_rest(&s);
}
/* print the non-zero candidate cells: p<plane>@<offset>=<byte> */
static void pc_print(unsigned char d[4][NCAND])
{
    unsigned int p, k, j, n = 0;
    for (p = 0; p < 4u; p++)
        for (k = 0; k < NCAND; k++) {
            if (!d[p][k]) continue;
            for (j = 0; j < k; j++) if (pc_off[j] == pc_off[k]) break;
            if (j < k) continue;                /* same cell listed twice */
            emit('p'); dec(p); emit('@'); hex(pc_off[k], 4); emit('='); hex(d[p][k], 2); emit(' ');
            n++;
        }
    if (!n) say("none ");
}

/* one MISC b5 comparison: write a with b5 = 1, then b5 = 0, dump both */
static unsigned char pc_d1[4][NCAND];
static int misc_b5_pair(unsigned int a)
{
    unsigned char m = in_byte(0x3CC);
    unsigned int p, k, eq = 1;
    probe(a, (unsigned char)(m | 0x20));
    for (p = 0; p < 4u; p++) for (k = 0; k < NCAND; k++) pc_d1[p][k] = pc_d[p][k];
    probe(a, (unsigned char)(m & ~0x20));
    for (p = 0; p < 4u; p++) for (k = 0; k < NCAND; k++) if (pc_d1[p][k] != pc_d[p][k]) eq = 0;
    return eq;
}
static void misc_b5_obs(void)
{
    say("b5=1: "); pc_print(pc_d1); say("| b5=0: "); pc_print(pc_d);
}

/* ======================================================= part T: mode 3 */

#define UL 7u           /* CR14 underline scan line used by the case */

static unsigned int t_cw, t_ch;        /* captured cell size in pixels */
static unsigned long t_bg;

/* row map of cells c0..c0+9 on text row 2: per scan line '#' every dot 0-7 of
 * every cell is not background, '.' none, '+' some.  Returns 0 on capture error. */
static char ulmap[33];
static int ul_scan(unsigned int c0)
{
    unsigned int k, c, d, n;
    if (!cap()) return 0;
    for (k = 0; k < t_ch && k < 32u; k++) {
        if (!rd_row(c0 * t_cw, 2u * t_ch + k, 10u * t_cw)) return 0;
        n = 0;
        for (c = 0; c < 10u; c++)
            for (d = 0; d < 8u; d++)
                if (gotpx(c * t_cw + d) != t_bg) n++;
        ulmap[k] = (char)(n == 0 ? '.' : n == 80u ? '#' : '+');
    }
    ulmap[k] = 0;
    return 1;
}
/* exactly scan line `at` full, every other empty */
static int ul_only(unsigned int at)
{
    unsigned int k;
    for (k = 0; ulmap[k]; k++)
        if (ulmap[k] != (k == at ? '#' : '.')) return 0;
    return 1;
}
static int ul_none(void)
{
    unsigned int k;
    for (k = 0; ulmap[k]; k++) if (ulmap[k] != '.') return 0;
    return 1;
}

static void ul_row_on(const char *id, unsigned int c0)
{
    if (!ul_scan(c0)) { r_fail(id); say("capture\n"); return; }
    if (g_card == K_CL) {
        if (ul_only(UL)) r_pass(id);
        else { r_fail(id); kd("cr14", UL); say("map="); say(ulmap); say(" want=only line 7\n"); }
        return;
    }
    if (ul_none()) { r_silent(id); say("map="); say(ulmap); say(" (no underline drawn; the book names no attribute that underlines)\n"); return; }
    if (ul_only(UL) || ul_only(UL + 1u)) r_pass(id);
    else { r_fail(id); kd("cr14", UL); say("map="); say(ulmap); say(" want=only line 7 (or 8: «count - 1» read 1-based)\n"); }
}

static void case_underline(void)
{
    volatile unsigned int far *txt = (volatile unsigned int far *)MK_FP(0xB800, 0);
    unsigned char c14 = crtc_r(0x14), c0a = crtc_r(0x0A), c9 = crtc_r(0x09), a10 = ar1_r(0x10);
    unsigned int i;

    for (i = 0; i < 2000u; i++) txt[i] = 0x0720;
    for (i = 0; i < 10u; i++) { txt[160u + i] = 0x0120; txt[170u + i] = 0x0920; }
    crtc_w(0x0A, (unsigned char)(c0a | 0x20));                 /* cursor off */
    crtc_w(0x14, (unsigned char)((c14 & 0xE0) | UL));

    ref3("7421-7445,6508-6509,26681", "9129-9131,8406-8407", "9202-9204,8504-8505");
    if (!cap() || !dims[0] || (dims[0] % 80u) || (dims[1] % 25u)
        || (c9 & 0x80) || dims[1] / 25u != (c9 & 0x1Fu) + 1u) {
        r_silent("ul_ar10b1_on"); kd("w", dims[0]); kd("h", dims[1]); kv("cr9", c9, 2);
        say("(text geometry not one capture line per scan line: underline rows not run)\n");
        crtc_w(0x14, c14); crtc_w(0x0A, c0a);
        return;
    }
    t_cw = dims[0] / 80u; t_ch = dims[1] / 25u;
    if (!rd_row(40u * t_cw, 10u * t_ch + 3u, 4)) { r_fail("ul_ar10b1_on"); say("read\n"); crtc_w(0x14, c14); crtc_w(0x0A, c0a); return; }
    t_bg = gotpx(1);
    say(TAG); kd("text cw", t_cw); kd("ch", t_ch); kv("cr14", c14, 2); kv("ar10", a10, 2);
    say("bg="); bgr(t_bg); emit('\n');

    ar1_w(0x10, (unsigned char)(a10 | 0x02));
    ul_row_on("ul_ar10b1_on", 0);
    ref3("7421-7445 (09h),6508-6509", "9129-9131,8406-8407", "9202-9204,8504-8505");
    ul_row_on("ul_attr09", 10);

    ar1_w(0x10, (unsigned char)(a10 & ~0x02));
    ref3("7445,6508-6509", "9129-9131", "9202-9204");
    if (!ul_scan(0)) { r_fail("ul_ar10b1_off"); say("capture\n"); }
    else if (g_card == K_CL) {
        if (ul_none()) r_pass("ul_ar10b1_off");
        else { r_fail("ul_ar10b1_off"); say("map="); say(ulmap); say(" want=no underline («color attributes»)\n"); }
    } else { r_silent("ul_ar10b1_off"); say("map="); say(ulmap); say(" (colour-attribute underline rule not in the book)\n"); }

    ar1_w(0x10, a10);
    crtc_w(0x14, c14); crtc_w(0x0A, c0a);
}

/* SR3 font select with SR4 b1 = 0: S3 «Memory Mode (SR4) register bit 1 = 1
 * (extended memory) enables all bits of this function; otherwise character
 * fonts 0 and 4 are available» (DB014-B / DB019-B SR3).  Map 1 (plane 2 +
 * 16K) gets a full-block glyph for code 01h, map 0 keeps the BIOS glyph;
 * SR3 = 05h selects map 1 for both attribute halves.  The GD5446 TRM states
 * no SR4 condition for SR3 — its SR4 b1 = 0 row is an observation. */
static unsigned int cell_ink(unsigned int row, unsigned int col)
{
    unsigned int k, d, n = 0;
    if (!cap()) return 0xFFFFu;
    for (k = 0; k < t_ch; k++) {
        if (!rd_row(col * t_cw, row * t_ch + k, 8)) return 0xFFFFu;
        for (d = 0; d < 8u; d++) if (gotpx(d) != t_bg) n++;
    }
    return n;
}
static void case_font(void)
{
    volatile unsigned int far *txt = (volatile unsigned int far *)MK_FP(0xB800, 0);
    struct gsave g;
    unsigned char sv[32], sr3 = sr_r(0x03), sr4 = sr_r(0x04);
    unsigned int i, full, n_ext, n_noext;
    if (!t_ch || !t_cw) { r_silent("font_map1"); say("(no text geometry)\n"); r_silent("font_sr4b1"); say("(no text geometry)\n"); return; }
    for (i = 0; i < 2000u; i++) txt[i] = 0x0720;
    txt[5u * 80u] = 0x0701;
    g_save(&g); planar_on(&g);
    for (i = 0; i < 32u; i++) { sv[i] = pl_rd(2, 0x4000u + 0x20u + i); pl_wr(2, 0x4000u + 0x20u + i, 0xFF); }
    g_rest(&g);
    full = 8u * t_ch;
    sr_w(0x03, 0x05);
    n_ext = cell_ink(5, 0);
    sr_w(0x04, (unsigned char)(sr4 & ~0x02));
    n_noext = cell_ink(5, 0);
    sr_w(0x04, sr4); sr_w(0x03, sr3);
    g_save(&g); planar_on(&g);
    for (i = 0; i < 32u; i++) pl_wr(2, 0x4000u + 0x20u + i, sv[i]);
    g_rest(&g);
    ref3("5224-5260", "7154-7158", "7837-7841");
    if (n_ext == full) r_pass("font_map1");
    else { r_fail("font_map1"); kd("ink", n_ext); kd("want", full); say("(SR3=05h, SR4 b1=1: map 1 full block)\n"); }
    if (!is_s3()) { r_silent("font_sr4b1"); kd("ink", n_noext); kd("full", full); say("(TRM states no SR4 b1 rule for SR3)\n"); }
    else if (n_noext != 0xFFFFu && n_noext < full) r_pass("font_sr4b1");
    else { r_fail("font_sr4b1"); kd("ink", n_noext); kd("full", full); say("(SR4 b1=0: only fonts 0 and 4 — map 0 glyph, not map 1)\n"); }
}

/* CR3 b6-5: observation only — first non-background x on the first text row */
static void case_skew(void)
{
    static const char *const ID[4] = { "", "cr3_skew1", "cr3_skew2", "cr3_skew3" };
    volatile unsigned int far *txt = (volatile unsigned int far *)MK_FP(0xB800, 0);
    unsigned char c3 = crtc_r(0x03);
    unsigned int s, i, x0[4], nn[4];

    for (i = 0; i < 2000u; i++) txt[i] = 0x0720;
    txt[0] = 0x0FDB;                                 /* full block, column 0 only */
    for (s = 0; s < 4u; s++) {
        wait_vr();
        crtc_w(0x03, (unsigned char)((c3 & 0x9F) | (s << 5)));
        x0[s] = 0xFFFFu; nn[s] = 0;
        if (t_ch && cap() && rd_row(0, t_ch / 2u, 64)) {
            for (i = 0; i < 64u; i++)
                if (gotpx(i) != t_bg) { if (x0[s] == 0xFFFFu) x0[s] = i; nn[s]++; }
        }
    }
    wait_vr();
    crtc_w(0x03, c3);
    ref3("5662-5681", "7940-7951", "8055-8066");
    for (s = 1; s < 4u; s++) {
        r_silent(ID[s]); kv("cr3", (c3 & 0x9F) | (s << 5), 2);
        say("first_px="); if (x0[s] == 0xFFFFu) say("none"); else dec(x0[s]);
        say(" n="); dec(nn[s]);
        say(" | skew0 first_px="); if (x0[0] == 0xFFFFu) say("none"); else dec(x0[0]);
        say(" n="); dec(nn[0]);
        say(" (DE timing only; picture position not fixed by the book)\n");
    }
}

static void run_text(void)
{
    int eq;
    int10_set_mode(0x03);
    s3_unlock();
    locks_off();
    say(TAG); say("mode=03 "); kv("misc", in_byte(0x3CC), 2); kv("sr4", sr_r(0x04), 2);
    kv("gr5", gr_r(0x05), 2); kv("gr6", gr_r(0x06), 2); emit('\n');

    case_underline();
    case_skew();
    case_font();

    /* MISC b5 with GR6[1] = 1 (mode 3 chain odd/even) */
    eq = misc_b5_pair(0x1F00);
    if (g_card == K_CL) {
        ref3("4698-4703", "", "");
        if (eq) { r_pass("misc_b5_chain"); }
        else { r_fail("misc_b5_chain"); misc_b5_obs(); say("(GR6[1]=1: b5 must be ignored)\n"); }
    } else {
        ref3("", "6885-6887", "7546-7548");
        r_silent("misc_b5_chain"); misc_b5_obs(); say("(mode/address mapping of the «64K page» unstated)\n");
    }
    locks_on();
}

/* ===================================================== part G: mode 12h */

#define VRAM_W 80u      /* bytes per scan line, mode 12h */

static unsigned long g_rc, g_rk;        /* picture colour, black (index 0) */

static void fill12(unsigned char col, unsigned int y0, unsigned int y1)
{
    struct gsave s;
    unsigned char g0 = gr_r(0x00);
    unsigned int o;
    volatile unsigned char far *v = (volatile unsigned char far *)MK_FP(0xA000, 0);
    g_save(&s);
    sr_w(0x02, 0x0F); gr_w(0x05, 0x00); gr_w(0x03, 0x00); gr_w(0x08, 0xFF);
    gr_w(0x01, 0x0F); gr_w(0x00, col);
    for (o = y0 * VRAM_W; o < y1 * VRAM_W; o++) { g_sink = v[o]; v[o] = 0xFF; }
    gr_w(0x00, g0);
    g_rest(&s);
}

/* rows y0..y1 must all be blank (black) or all picture; first bad reported */
struct rspec { unsigned int y0, y1, blank; };
static unsigned int rs_fx, rs_fy;
static unsigned long rs_fg;
static int rows_bad(const struct rspec *r, unsigned int n)
{
    unsigned int i, y, x, bad = 0;
    unsigned long g, w;
    if (!cap()) return -1;
    for (i = 0; i < n; i++)
        for (y = r[i].y0; y <= r[i].y1; y++) {
            if (!rd_row(0, y, 320)) return -1;
            w = r[i].blank ? g_rk : g_rc;
            for (x = 0; x < 320u; x++) {
                g = gotpx(x);
                if (g != w) { if (!bad) { rs_fx = x; rs_fy = y; rs_fg = g; } bad++; }
            }
        }
    return (int)bad;
}
static int rows_judge(const char *id, const struct rspec *r, unsigned int n)
{
    int b = rows_bad(r, n);
    if (b == 0) { r_pass(id); return 1; }
    r_fail(id);
    if (b < 0) say("capture\n");
    else { kd("x", rs_fx); kd("y", rs_fy); say("got="); bgr(rs_fg); say(" nbad="); dec((unsigned int)b); emit('\n'); }
    return 0;
}

static void svb_set(unsigned int v, unsigned char c7, unsigned char c9)
{
    crtc_w(0x15, (unsigned char)v);
    crtc_w(0x07, (unsigned char)((c7 & ~0x08) | ((v & 0x100) ? 0x08 : 0)));
    crtc_w(0x09, (unsigned char)((c9 & ~0x20) | ((v & 0x200) ? 0x20 : 0)));
}

static unsigned int g_vt;               /* vertical total, lines (from the registers) */
static unsigned long g_per;             /* PIT counts over NFR frames, CR17 b2 = 0 */

/* longest 3DA b0 = 1 run in scan lines (×10), ~0 on timeout */
static unsigned long run_lines10(void)
{
    unsigned long r = b0_maxrun();
    if (r == 0xFFFFFFFFUL || !g_per) return 0xFFFFFFFFUL;
    return r * g_vt * NFR * 10UL / g_per;
}

static void case_vblank(void)
{
    static const struct rspec base[] = { { 104, 111, 1 }, { 84, 87, 0 }, { 124, 127, 0 } };
    static const struct rspec edge[] = { { 98, 99, 0 }, { 100, 101, 1 } };   /* CR15 = first blank line - 1 */
    static const struct rspec b7[] = { { 130, 137, 1 }, { 228, 231, 1 }, { 84, 87, 0 }, { 256, 259, 0 } };
    unsigned char c7 = crtc_r(0x07), c9 = crtc_r(0x09), c15 = crtc_r(0x15), c16 = crtc_r(0x16);
    unsigned char c17 = crtc_r(0x17), c12 = crtc_r(0x12), c5e = is_s3() ? crtc_r(0x5E) : 0;
    unsigned int vde = c12 + ((c7 & 0x02) ? 256u : 0u) + ((c7 & 0x40) ? 512u : 0u) + 1u;
    unsigned long rl_base, rl_b7;
    int ok, b;

    ref3("6581-6585", "8461-8465", "8558-8562");
    /* S3 CR5E b2-0 = VT/VDE/SVB bit 10 (DB014 10941): not decoded here */
    if ((c9 & 0x9F) || (c17 & 0x04) || (c5e & 0x07) || vde < 400u || g_vt > 611u) {
        r_silent("cr16_base"); kv("cr9", c9, 2); kv("cr17", c17, 2); kv("cr5e", c5e, 2);
        kd("vde", vde); kd("vt", g_vt);
        say("(scan line != picture row: vblank rows not run)\n");
        return;
    }

    /* base: start 99 -> lines 100..115 (end 74h = 116): 7- and 8-bit agree */
    svb_set(99, c7, c9); crtc_w(0x16, 0x74);
    ok = rows_judge("cr16_base", base, 3);
    if (ok) rows_judge("cr15_edge", edge, 2);
    rl_base = run_lines10();

    /* F4h: 8 bits -> 100..243; 7 bits (74h) -> 100..115 */
    crtc_w(0x16, 0xF4);
    if (!ok) { r_silent("cr16_b7"); say("(cr16_base failed: blank not observable)\n"); }
    else if (g_card == K_T64) {
        b = rows_bad(b7, 4);
        ref3("", "8461-8465 (8 bits) vs 8465 (max 63)", "");
        r_silent("cr16_b7"); say("8bit_model=");
        say(b == 0 ? "match" : b < 0 ? "capture-failed" : "no");
        if (b > 0) { say(" first_bad_y="); dec(rs_fy); }
        say(" (book: «8 bits» and «maximum 63 lines» — bit 7 only matters for a pulse >= 128)\n");
        ref3("6581-6585", "8461-8465", "8558-8562");
    } else rows_judge("cr16_b7", b7, 4);
    rl_b7 = run_lines10();

    /* 3DA b0 timing */
    ref3("4869-4870,6581-6585", "6967-6969", "7628-7631");
    if (rl_b7 == 0xFFFFFFFFUL || rl_base == 0xFFFFFFFFUL) {
        r_silent("cr16_b7_3da"); say("timeout\n");
    } else if (g_card == K_CL) {
        r_silent("cr16_b7_3da"); say("run_lines F4h="); dec(rl_b7 / 10UL); emit('.'); dec(rl_b7 % 10UL);
        say(" (blank-window=144, display-end="); dec(g_vt > vde ? g_vt - vde : 0);
        say(") 74h="); dec(rl_base / 10UL); emit('.'); dec(rl_base % 10UL);
        say(" (book: name «Display Enable» vs text «blanking»)\n");
    } else {
        r_silent("cr16_b7_3da"); say("run_lines F4h="); dec(rl_b7 / 10UL); emit('.'); dec(rl_b7 % 10UL);
        say(" 74h="); dec(rl_base / 10UL); emit('.'); dec(rl_base % 10UL);
        say(" (b0 = «retrace period», not blank, in this book)\n");
    }

    crtc_w(0x16, c16); crtc_w(0x15, c15); crtc_w(0x09, c9); crtc_w(0x07, c7);
}

static void case_cr17(void)
{
    unsigned char c17 = crtc_r(0x17);
    unsigned long p1, r;
    unsigned int t0, n, n3, n0, m3, m0;

    /* b2: frame period doubles */
    ref3("6640-6643", "8498-8514", "8602-8610");
    wait_vr();
    crtc_w(0x17, (unsigned char)(c17 | 0x04));
    p1 = vper();
    wait_vr();
    crtc_w(0x17, c17);
    if (!g_per || !p1) { r_fail("cr17b2_ratio"); say("tmo "); kd("before", g_per); kd("after", p1); emit('\n'); }
    else {
        r = p1 * 1000UL / g_per;
        if (r >= 1800UL && r <= 2200UL) r_pass("cr17b2_ratio");
        else { r_fail("cr17b2_ratio"); kd("ratio", r); say("want=2000(+-10%) "); kd("before", g_per); kd("after", p1); emit('\n'); }
    }

    /* b7: retrace pulses — 6 BDA ticks with b7 = 1 (precondition) and b7 = 0 */
    t0 = ticks(); n = m3 = m0 = 0;
    while ((unsigned int)(ticks() - t0) < 6u) { unsigned char s = in_byte(0x3DA); n++; if (s & 8) m3++; if (s & 1) m0++; }
    crtc_w(0x17, (unsigned char)(c17 & 0x7F));
    t0 = ticks(); n = n3 = n0 = 0;
    while ((unsigned int)(ticks() - t0) < 6u) { unsigned char s = in_byte(0x3DA); n++; if (s & 8) n3++; if (s & 1) n0++; }
    crtc_w(0x17, c17);
    wait_vr();

    ref3("6621-6622", "8539-8543,6976-6978", "8642-8645,7637-7639");
    if (g_card == K_CL) {
        r_silent("cr17b7_stop"); kd("reads", n); kd("b3_set", n3); kd("b3_set_b7on", m3);
        say("(«CRTC timing logic disabled»: 3DA retrace not stated)\n");
    } else if (!m3) {
        r_silent("cr17b7_stop"); kd("b3_set_b7on", m3); say("(no retrace seen with b7 = 1)\n");
    } else if (!n3) r_pass("cr17b7_stop");
    else { r_fail("cr17b7_stop"); kd("reads", n); kd("b3_set", n3); say("want=0 (retrace pulses always inactive)\n"); }

    ref3("6621-6622,4869-4870", "8539-8543,6967-6969", "8642-8645,7628-7631");
    r_silent("cr17b7_b0"); kd("reads", n); kd("b0_set", n0); kd("b0_set_b7on", m0);
    say("(b0 «retrace period» vs «pulses» / timing logic — observed only)\n");
}

static void case_misc12(void)
{
    struct gsave s;
    unsigned char m = in_byte(0x3CC);
    int eq;

    /* mode 12h itself (SR4[2]=1, no chain): TRM's parenthesis + note modes */
    eq = misc_b5_pair(0x9610);
    ref3("4698-4703 vs 5353", "6885-6887", "7546-7548");
    r_silent("misc_b5_m12"); kv("misc", m, 2); say(eq ? "same " : "differs "); misc_b5_obs();
    say("(TRM: «Even/Odd (SR4[2]=1)» + «modes 6,D,E,11,12» contradict SR4 b2; S3: page mapping unstated)\n");

    /* unchained odd/even: SR4 b2 = 0, GR5 b4 = 1, GR6 b1 = 0, planes 0-1 */
    g_save(&s);
    sr_w(0x04, (unsigned char)((s.sr4 & ~0x0C) | 0x02));
    gr_w(0x05, (unsigned char)((s.gr5 & ~0x03) | 0x10));
    gr_w(0x06, (unsigned char)(s.gr6 & ~0x02));
    sr_w(0x02, 0x03);
    eq = misc_b5_pair(0x9610);
    g_rest(&s);
    r_silent("misc_b5_page"); say(eq ? "same " : "differs "); misc_b5_obs();
    say("(odd/even unchained, CPU A=9610)\n");
}

static void case_sr4(void)
{
    struct gsave s;
    unsigned char hs, ls, w0s, w1s, gh, gl, w0, w1;
    g_save(&s);
    planar_on(&s);
    hs = pl_rd(0, 0xC100); ls = pl_rd(0, 0x0200); w0s = pl_rd(0, 0x0100); w1s = pl_rd(0, 0x4100);
    pl_wr(0, 0xC100, 0x5A); pl_wr(0, 0x0200, 0x11);
    sr_w(0x02, 0x01);
    sr_w(0x04, (unsigned char)(sr_r(0x04) & ~0x02));
    *(volatile unsigned char far *)MK_FP(0xA000, 0xC100) = 0xA5;
    *(volatile unsigned char far *)MK_FP(0xA000, 0x0200) = 0x77;
    sr_w(0x04, (unsigned char)(sr_r(0x04) | 0x02));
    gh = pl_rd(0, 0xC100); gl = pl_rd(0, 0x0200); w0 = pl_rd(0, 0x0100); w1 = pl_rd(0, 0x4100);
    pl_wr(0, 0xC100, hs); pl_wr(0, 0x0200, ls); pl_wr(0, 0x0100, w0s); pl_wr(0, 0x4100, w1s);
    g_rest(&s);

    ref3("5359-5361", "7208-7210", "7887-7889");
    if (gh == 0x5A) r_pass("sr4_b1_hi");
    else { r_fail("sr4_b1_hi"); kv("plane0@C100", gh, 2); say("want=5A (offset C100 beyond 16/32/64K: write must not land)\n"); }
    if (gl == 0x77) r_pass("sr4_b1_lo");
    else { r_fail("sr4_b1_lo"); kv("plane0@0200", gl, 2); say("want=77 (in range)\n"); }
    say(TAG); say("sr4_b1 obs: "); kv("plane0@0100", w0, 2); kv("was", w0s, 2);
    kv("plane0@4100", w1, 2); kv("was", w1s, 2); say("(A5 = the C100 write folded there)\n");
}

static void case_3c3(void)
{
    struct gsave s;
    unsigned char o = in_byte(0x3C3), r0, g8 = gr_r(0x08), r8, vm, vs0;
    unsigned long c0 = 0, c1 = 1;
    int k0, k1;

    if (g_card == K_T64) {
        ref3("", "11014-11018", "");
        r_silent("p3c3_b0"); kv("3c3", o, 2); kv("cr65", crtc_r(0x65), 2);
        say("(3C3 is no video-subsystem register in this book: read only)\n");
        return;
    }
    g_save(&s);
    planar_on(&s);
    vs0 = pl_rd(0, 0xFFF0);
    g_rest(&s);
    k0 = cap() && ut_crc(dims[0], dims[1], 0, 0, &c0);

    out_byte(0x3C3, 0x00);
    r0 = in_byte(0x3C3);
    gr_w(0x08, 0x5A); r8 = gr_r(0x08);
    planar_on(&s);
    pl_wr(0, 0xFFF0, 0x3C); vm = pl_rd(0, 0xFFF0);
    g_rest(&s);
    gr_w(0x08, g8);
    k1 = cap() && ut_crc(dims[0], dims[1], 0, 0, &c1);
    out_byte(0x3C3, (unsigned char)(g_card == K_CL ? 0x01 : o));
    planar_on(&s); pl_wr(0, 0xFFF0, vs0); g_rest(&s);
    gr_w(0x08, g8);

    if (g_card == K_CL) {
        ref3("4569-4570", "", "");
        if (r8 == 0x5A && vm == 0x3C) r_pass("p3c3_b0");
        else { r_fail("p3c3_b0"); kv("gr8", r8, 2); kv("vram", vm, 2); say("want gr8=5A vram=3C (3C3 not accessible on PCI)\n"); }
    } else {
        ref3("", "", "7659-7670,DXd 2941-2956");
        r_silent("p3c3_b0"); kv("3c3_was", o, 2); kv("3c3_rd0", r0, 2); kv("gr8", r8, 2); kv("vram", vm, 2);
        say(k0 && k1 ? (c0 == c1 ? "screen=same " : "screen=changed ") : "screen=capture-failed ");
        say("(«VGA display disabled» + MM8510 OR: effect unstated)\n");
    }
}

static void case_mux(void)
{
    static const char *const ID[4] = { "isr1_mux_gfx00", "isr1_mux_gfx01", "isr1_mux_gfx10", "isr1_mux_gfx11" };
    static const unsigned char EXP[4] = { 2, 1, 3, 2 };     /* C = 9Eh: (P2,P0) (P5,P4) (P3,P1) (P7,P6) */
    unsigned char pal[16], o11, o12, o14;
    unsigned int i, m, s, cnt[4], nd;

    for (i = 0; i < 16u; i++) pal[i] = ar0_r((unsigned char)i);
    o11 = ar0_r(0x11); o12 = ar0_r(0x12); o14 = ar0_r(0x14);
    for (i = 0; i < 16u; i++) ar0_w((unsigned char)i, 0x1E);
    ar0_w(0x11, 0x9E); ar0_w(0x14, 0x09);
    pas_on();
    ref3("4847-4859", "9233-9242,6988-6992", "9301-9310,7647-7651");
    for (m = 0; m < 4u; m++) {
        ar1_w(0x12, (unsigned char)((o12 & 0x0F) | (m << 4)));
        cnt[0] = cnt[1] = cnt[2] = cnt[3] = 0; nd = 0;
        for (i = 0; i < 16000u; i++) {
            s = in_byte(0x3DA);
            if (!(s & 1u)) { cnt[(s >> 4) & 3u]++; nd++; }
        }
        if (nd < 64u) { r_silent(ID[m]); kd("display_samples", nd); say("(too few display-mode samples)\n"); }
        else if ((unsigned long)cnt[EXP[m]] * 100UL >= (unsigned long)nd * 98UL) r_pass(ID[m]);
        else {
            r_fail(ID[m]); kd("n", nd); kd("p00", cnt[0]); kd("p01", cnt[1]);
            kd("p10", cnt[2]); kd("p11", cnt[3]); say("want=p"); emit((char)('0' + (EXP[m] >> 1)));
            emit((char)('0' + (EXP[m] & 1u))); emit('\n');
        }
    }
    g_sink = in_byte(0x3DA);
    for (i = 0; i < 16u; i++) ar0_w((unsigned char)i, pal[i]);
    ar0_w(0x11, o11); ar0_w(0x12, o12); ar0_w(0x14, o14);
    pas_on();
}

static void run_gfx(void)
{
    unsigned char c6, c7;
    int10_set_mode(0x12);
    s3_unlock();
    locks_off();
    c6 = crtc_r(0x06); c7 = crtc_r(0x07);
    g_vt = c6 + ((c7 & 0x01) ? 256u : 0u) + ((c7 & 0x20) ? 512u : 0u) + 2u;
    say(TAG); say("mode=12 "); kv("misc", in_byte(0x3CC), 2); kv("sr4", sr_r(0x04), 2);
    kv("cr9", crtc_r(0x09), 2); kv("cr17", crtc_r(0x17), 2); kd("vt", g_vt); emit('\n');

    fill12(7, 0, 470); fill12(0, 470, 480);
    if (!cap() || !rd_row(0, 20, 8)) { r_fail("refs12"); say("capture\n"); }
    else {
        g_rc = gotpx(4);
        (void)rd_row(0, 474, 8); g_rk = gotpx(4);
        say(TAG); say("ref12 pic="); bgr(g_rc); say(" k="); bgr(g_rk);
        kd(" dims", dims[0]); kd("x", dims[1]); emit('\n');
    }

    pit2_on();
    g_per = vper();
    say(TAG); kd("frame_pit6", g_per); emit('\n');
    case_cr17();
    if (g_rc != g_rk) case_vblank();
    else { ref3("6581-6585", "8461-8465", "8558-8562"); r_silent("cr16_base"); say("(picture colour = black: not observable)\n"); }
    pit2_off();

    case_misc12();
    case_sr4();
    case_3c3();
    case_mux();
    locks_on();
}

/* ===================================================== part C: mode 13h */

/* Mode 13h: AR10 b6 bypasses the palette registers (GD5446 TRM 7388-7390), so
 * the attribute output P7..P0 is the pixel byte — fill the screen with 9Eh and
 * 3DA b5-4 must give the same pairs as the planar rows. */
static void case_mux256(void)
{
    static const char *const ID[4] = { "isr1_mux_256_00", "isr1_mux_256_01", "isr1_mux_256_10", "isr1_mux_256_11" };
    static const unsigned char EXP[4] = { 2, 1, 3, 2 };
    volatile unsigned char far *v = (volatile unsigned char far *)MK_FP(0xA000, 0);
    unsigned char o12 = ar0_r(0x12), o11 = ar0_r(0x11);
    unsigned int i, m, s, cnt[4], nd;
    for (i = 0; i < 64000u; i++) v[i] = 0x9E;
    ar0_w(0x11, 0x9E);                                 /* the border shows AR11 */
    pas_on();
    ref3("4847-4859,7388-7390", "9233-9242,6988-6992", "9301-9310,7647-7651");
    for (m = 0; m < 4u; m++) {
        ar1_w(0x12, (unsigned char)((o12 & 0x0F) | (m << 4)));
        cnt[0] = cnt[1] = cnt[2] = cnt[3] = 0; nd = 0;
        for (i = 0; i < 16000u; i++) {
            s = in_byte(0x3DA);
            if (!(s & 1u)) { cnt[(s >> 4) & 3u]++; nd++; }
        }
        if (nd < 64u) { r_silent(ID[m]); kd("display_samples", nd); say("(too few display-mode samples)\n"); }
        else if ((unsigned long)cnt[EXP[m]] * 100UL >= (unsigned long)nd * 98UL) r_pass(ID[m]);
        else {
            r_fail(ID[m]); kd("n", nd); kd("p00", cnt[0]); kd("p01", cnt[1]);
            kd("p10", cnt[2]); kd("p11", cnt[3]); say("want=p"); emit((char)('0' + (EXP[m] >> 1)));
            emit((char)('0' + (EXP[m] & 1u))); emit('\n');
        }
    }
    g_sink = in_byte(0x3DA);
    ar0_w(0x12, o12); ar0_w(0x11, o11);
    pas_on();
}

/* MISC b1 = 0: the card does not respond to CPU accesses to display memory
 * (GD5446 TRM 4731-4733; DB014-B 6861 · DB019-B 7523-7525) — a write then
 * must not land.  The value a read returns meanwhile is not stated. */
static void case_misc_b1(void)
{
    volatile unsigned char far *v = (volatile unsigned char far *)MK_FP(0xA000, 0x0100);
    unsigned char m = in_byte(0x3CC), r;
    *v = 0x5A;
    out_byte(0x3C2, (unsigned char)(m & ~0x02));
    *v = 0xA5;
    g_sink = *v;
    out_byte(0x3C2, m);
    r = *v;
    ref3("4731-4733", "6861-6864", "7523-7525");
    if (r == 0x5A) r_pass("misc_b1_a0000");
    else { r_fail("misc_b1_a0000"); kv("got", r, 2); say(" want=5A (write with MISC b1=0 landed)\n"); }
}

static void run_chain4(void)
{
    int eq;
    int10_set_mode(0x13);
    s3_unlock();
    say(TAG); say("mode=13 "); kv("misc", in_byte(0x3CC), 2); kv("sr4", sr_r(0x04), 2);
    kv("gr6", gr_r(0x06), 2); emit('\n');
    eq = misc_b5_pair(0x0102);
    if (g_card == K_CL) {
        ref3("4698-4703", "", "");
        if (eq) r_pass("misc_b5_chain4");
        else { r_fail("misc_b5_chain4"); misc_b5_obs(); say("(SR4[3]=1: b5 must be ignored)\n"); }
    } else {
        ref3("", "6885-6887", "7546-7548");
        r_silent("misc_b5_chain4"); say(eq ? "same " : "differs "); misc_b5_obs(); say("(page mapping unstated)\n");
    }
    case_mux256();
    case_misc_b1();
}

/* ================================================================== main */

int main(void)
{
    unsigned char k38 = 0, k39 = 0;
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    if (pci_has(0x1013, 0x00B8)) g_card = K_CL;
    else if (pci_has(0x5333, 0x8811)) g_card = K_T64;
    else if (pci_has(0x5333, 0x8A01)) g_card = K_VDX;

    if (g_card < 0) {
        say(TAG); say("FAIL card_detect (no 1013:00B8 / 5333:8811 / 5333:8A01 via INT 1Ah B102h)\n");
    } else if (!ut_arm()) {
        say(TAG); say("FAIL unittester absent\n");
    } else {
        say(TAG); say("card=");
        say(g_card == K_CL ? "GD5446 1013:00B8" : g_card == K_T64 ? "Trio64 5333:8811" : "ViRGE/DX 5333:8A01");
        say(" book="); say(BOOK_PATH[g_card]); emit('\n');
        if (is_s3()) { k38 = crtc_r(0x38); k39 = crtc_r(0x39); }

        run_text();
        run_gfx();
        run_chain4();

        say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
        say(" silent="); dec(n_silent); emit('\n');
        say(TAG); say("end\n");
        if (rep_h > 4u) dos_close(rep_h);
        int10_set_mode(0x03);
        if (is_s3()) { crtc_w(0x39, k39); crtc_w(0x38, k38); }
        for (i = 0; i < scr_n; i++) {
            if (scr[i] == '\n') dos_putch('\r');
            dos_putch(scr[i]);
        }
        halt_guest();
        return 0;
    }
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    halt_guest();
    return 1;
}
