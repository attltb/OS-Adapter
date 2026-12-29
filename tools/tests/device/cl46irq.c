/*
 * tools/tests/device/cl46irq.c
 *
 * Cirrus Logic CL-GD5446 INTR# 핀 적합성 스위트 — 수직 인터럽트가 «핀» 에 닿는가.
 * 래치(FEAT[7] = 3C2 b7)의 세움·유지·지움은 cl46scn 의 irq_* 행이 이미 판정한다 —
 * 여기서는 되풀이하지 않고 핀(PCI INTA → 8259 → 우리 핸들러)만 본다.
 *
 * ★판정자는 스펙이다 — CL-GD5446 Technical Reference Manual (1996-11,
 *   docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt, 아래 «TRM NNNN» 은 그 파일의 줄
 *   번호).  에뮬레이터 출력은 기준으로 쓰지 않는다.
 *
 * 한 경우 한 줄 (VGAREP.TXT + 포트 0xE9, 끝에서 모드 3 화면에 다시 찍는다):
 *   <id> PASS
 *   <id> FAIL <key=value …>
 *   <id> SILENT <관측>      — 스펙이 결과를 정하지 않는다, 관측만 적는다
 * 그리고  [CL46IRQ] summary pass= fail= silent=  ·  [CL46IRQ] end
 *
 * 핀 관측 (virgeirq.c 와 같은 방법).  PCI3C[15:8] (= 설정 공간 3Dh) = 01 이면 칩이
 * INTR# 로 인터럽트를 «주장» 한다 (TRM 10452-10455, 21453-21458: 참조 보드는 MD62 풀다운
 * = 주장).  3Ch 라인은 칩에 효과 없고 POST 가 적는다 (10457).  3Ch 를 읽어 그 라인에
 * 8259 로 핸들러를 건다: IRQ 0-7 = 벡터 08h+n, 8-15 = 70h+n-8, EOI 는 둘 다.  3Dh ≠ 01
 * 또는 3Ch = 0 / FFh / >15 / 2 면 FAIL 행이고 IRQ 행은 건너뛴다.  핸들러는 원천을
 * 지우고(CR11 b4 0 → 원래 값, TRM 6359-6362 «This can be done immediately after
 * programming it to ‘0’») 센다.  상태는 BDA 0040:00F0 (DS 를 못 믿는다, sb16test.c).
 * 폭주 방지: 진입 64 번이면 핸들러가 라인을 스스로 가린다.
 *   IRQ 창 = 3DA b3 상승 에지 10 개.  판정은 «≥ 3 그리고 ≤ 2 × 본 프레임 수» 뿐.
 * 창을 열 때 PIC 가 가려진 동안 래치해 둔 요청(앞 창 뒤에 섰다가 지워진 것)은 열자마자
 * 들어오므로 따로 세고(pre=) 창은 그 뒤부터 센다.  모든 대기는 BIOS 틱으로 유한.
 *
 * 환경: 텍스트 모드 3 (카드 자신의 VBIOS 그대로), SR6 = 12h 로 확장 레지스터 잠금 해제.
 * 핀의 문 (TRM 9.13.1 16164-16173, 11970-11974, 핀 표 19063-19064): INTR# 는 «주장»
 * (CF14) 이고 GR17[2] = 1 이고 내부 요청이 «pending» 일 때 low.  GR17[2] = 0 (리셋
 * 기본값, 11939 · 16170-16171) 이면 막힌다.  원천 선택 CR3F[5] (9169-9171): 0 = VGA
 * VSYNC, 1 = V-Port VREF.
 *
 * 행.
 *   pci_pin_claim · irq_line
 *   pin_off_default — GR17[2] = 0, CR11 b5:b4 = 00 → IRQ 없음 (16170-16171, 6359-6360)
 *   latch_only      — GR17[2] = 0, CR11 b5 = 0 b4 = 1 → IRQ 없음 (11970-11972,
 *                     16170-16171; 래치가 서는 것 자체는 cl46scn irq_sets)
 *   pin_on          — GR17[2] = 1, CR3F[5] = 0, 무장 → 프레임마다 (16168-16173,
 *                     9169-9170, 6359-6362, 19063-19064)
 *   b5_disables     — CR11 b5 = 1 → «The INTR# pin never goes active» (6355-6356)
 *   b4_held         — CR11 b4 = 0 → «INTR# pin is forced inactive» (6359-6360)
 *   level           — 핸들러가 안 지움 → 핀이 계속 low: 에지 PIC 면 n = 1, 레벨 PIC 면
 *                     폭주(가드).  2 ‥ 63 이면 핀이 프레임 사이에 내려간 것 = FAIL.
 *                     근거: 19063-19064 «driven low when … an interrupt request is
 *                     pending», 16168-16169, 6359-6360 (b4 = 0 만이 핀을 내린다) —
 *                     PIC 감지 방식과 무관한 판정.
 *   vref_src_off    — CR3F[5] = 1 (VREF 가 요청, VSYNC 아님 9169-9171), CR3F[1] = 0
 *                     («interrupt is forced inactive» 9208-9210), CR11 무장 → IRQ 없음
 *   vref_src_on     — SILENT: CR3F[5] = 1, CR3F[1] = 1.  보드에 V-Port 원천이 없어 VREF
 *                     (EDCLK#, 9163-9164) 입력이 무엇인지 스펙 밖이다 — n 과 GR17[4] 만 적는다.
 *
 * 스펙 안의 모순·애매.
 *   (1) GR17[2] 본문 (11970-11974) 은 원천을 «See CR3F[2]» 라 한다 — CR3F[2] 는 Current
 *       Capture Buffer (9197-9204), 원천 선택은 CR3F[5] (9169-9171).  CR3F[5] 로 읽는다.
 *   (2) 같은 본문이 핀을 «IRQ#» 라 부른다 — 다른 곳은 전부 INTR# (핀 19 19063).
 *   (3) GR17[2] 의 이름은 «INTR# Disable» / «Disable INTR#» (11939, 11970) 인데 1 이
 *       허용이다 (11972-11973, 16170-16171) — 이름과 극성이 반대.  본문 극성으로 읽는다.
 *   (4) 표 9-44 (16182-16190) 는 CR11[4] 를 «Enable», CR11[5] 를 «Clear» 라 한다 —
 *       레지스터 본문 (6355-6362) 과 반대.  이 스위트는 본문으로 읽고, 두 읽기가 같은
 *       상태(b5 = 0 b4 = 1 무장, b4 = 0 지움)는 그대로 판정한다.  b5 = 1 의 «INTR# never
 *       goes active» (6356) 는 표의 «Clear» 읽기로도 핀이 서지 않는 쪽이라 판정한다.
 *   (5) PCI3C[8] 리셋값을 «CF14» (10436) 라 적지만, CF14 = 0 (풀다운) 일 때 PCI3C[8] = 1
 *       (표 3-3 3613-3614, 16167-16171, 23136-23138) — 실제로는 ~CF14.
 *
 * 빌드: PCI CF8/CFC 32 비트 IN/OUT 때문에 -3 규칙이 든다.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46IRQ] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

/* IVT install with CS directly (wlink `system com` drops the segment
 * relocation of a far function pointer — sb16test.c). */
extern unsigned long install_ivt_cs(unsigned char vec, unsigned int handler_off);
#pragma aux install_ivt_cs = "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" \
    "push ds" "xor cx, cx" "mov ds, cx" "mov si, [bx]" "mov di, [bx+2]" \
    "mov [bx], ax" "mov [bx+2], cs" "pop ds" "sti" \
    parm [bl] [ax] value [di si] modify [bx cx si di];
extern void restore_ivt(unsigned char vec, unsigned long saved);
#pragma aux restore_ivt = "xor bh, bh" "shl bx, 1" "shl bx, 1" "cli" \
    "push ds" "xor cx, cx" "mov ds, cx" "mov [bx], si" "mov [bx+2], di" \
    "pop ds" "sti" parm [bl] [di si] modify [bx cx];

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[3072];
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
static void kv(const char *k, unsigned long v, unsigned int d)
{ say(k); emit('='); hex(v, d); emit(' '); }

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }   /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }

/* ----------------------------------------------------------- VGA registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }

/* CR11 b5 (Disable) / b4 (Clear), the rest kept (6345-6362) */
static void cr11_54(unsigned char b54)
{ crtc_w(0x11, (unsigned char)((crtc_r(0x11) & ~0x30) | b54)); }
/* GR17[2] — 1 = the internal request may drive INTR# (11970-11974, 16170-16173) */
static void gr17_en(unsigned int on)
{ gr_w(0x17, (unsigned char)((gr_r(0x17) & ~0x04) | (on ? 0x04 : 0))); }
/* CR3F[5] source select (9169-9171) and [1] V-Port interrupt control (9208-9212);
 * bit 3 «must always be programmed to ‘0’» (9182) */
static void cr3f_51(unsigned char b51)
{ crtc_w(0x3F, (unsigned char)((crtc_r(0x3F) & ~0x2A) | b51)); }

/* -------------------------------------------------------------------- PCI */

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

/* ------------------------------------------------- handler state (BDA) */
#define S_MODE  0       /* M_* bits */
#define S_NIRQ  2       /* handler entries */
#define S_NOWN  3       /* entries that found a pending bit (FEAT[7] or GR17[4]) */
#define S_IRQ   4
#define S_STORM 5
#define M_CR11  1u      /* clear by CR11 b4 0 -> as it was */
#define M_CR3F  2u      /* clear by CR3F[1] 0 -> as it was (9208-9212) */
#define CAP     64u
static volatile unsigned int __far *bda(void)
{ return (volatile unsigned int __far *)MK_FP(0x0040, 0x00F0); }

#pragma off (check_stack)
void __interrupt __far c_isr(void)
{
    volatile unsigned int __far *s = (volatile unsigned int __far *)MK_FP(0x0040, 0x00F0);
    unsigned char ci, gi, v;
    unsigned int m, irq;

    s[S_NIRQ]++;
    m = s[S_MODE];
    if (in_byte(0x3C2) & 0x80) s[S_NOWN]++;
    else {
        gi = in_byte(0x3CE);
        out_byte(0x3CE, 0x17);
        if (in_byte(0x3CF) & 0x10) s[S_NOWN]++;
        out_byte(0x3CE, gi);
    }
    if (m & (M_CR11 | M_CR3F)) {
        ci = in_byte(0x3D4);
        if (m & M_CR11) {
            out_byte(0x3D4, 0x11);
            v = in_byte(0x3D5);
            out_byte(0x3D5, (unsigned char)(v & ~0x10));
            out_byte(0x3D5, v);
        }
        if (m & M_CR3F) {
            out_byte(0x3D4, 0x3F);
            v = in_byte(0x3D5);
            out_byte(0x3D5, (unsigned char)(v & ~0x02));
            out_byte(0x3D5, v);
        }
        out_byte(0x3D4, ci);
    }
    irq = s[S_IRQ];
    if (s[S_NIRQ] >= CAP) {
        s[S_STORM] = 1;
        if (irq < 8u) out_byte(0x21, (unsigned char)(in_byte(0x21) | (1u << irq)));
        else out_byte(0xA1, (unsigned char)(in_byte(0xA1) | (1u << (irq - 8u))));
    }
    if (irq >= 8u) out_byte(0xA0, 0x20);
    out_byte(0x20, 0x20);
}
#pragma on (check_stack)

/* ------------------------------------------------------------- PIC / time */

static unsigned int g_irq;
static unsigned int g_irq_ok;
static unsigned char g_vec;

static void line_unmask(void)
{
    if (!g_irq_ok) return;
    if (g_irq < 8u) out_byte(0x21, (unsigned char)(in_byte(0x21) & ~(1u << g_irq)));
    else {
        out_byte(0xA1, (unsigned char)(in_byte(0xA1) & ~(1u << (g_irq - 8u))));
        out_byte(0x21, (unsigned char)(in_byte(0x21) & ~0x04u));
    }
}
static void line_mask(void)
{
    if (!g_irq_ok) return;
    if (g_irq < 8u) out_byte(0x21, (unsigned char)(in_byte(0x21) | (1u << g_irq)));
    else out_byte(0xA1, (unsigned char)(in_byte(0xA1) | (1u << (g_irq - 8u))));
}
static unsigned int line_irr(void)
{
    if (!g_irq_ok) return 0;
    if (g_irq < 8u) { out_byte(0x20, 0x0A); return (in_byte(0x20) >> g_irq) & 1u; }
    out_byte(0xA0, 0x0A); return (in_byte(0xA0) >> (g_irq - 8u)) & 1u;
}

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

/* n rising edges of 3DA b3 (vertical retrace), bounded at n + 6 BIOS ticks */
static unsigned int vs_wait(unsigned int n)
{
    unsigned int t0 = ticks(), cnt = 0, prev, cur;
    prev = in_byte(0x3DA) & 8u;
    while (cnt < n) {
        cur = in_byte(0x3DA) & 8u;
        if (cur && !prev) cnt++;
        prev = cur;
        if ((unsigned int)(ticks() - t0) > n + 6u) break;
    }
    return cnt;
}

#define NF 10u

static void cnt_reset(void)
{
    volatile unsigned int __far *s = bda();
    irq_off(); s[S_NIRQ] = 0; s[S_NOWN] = 0; s[S_STORM] = 0; irq_on();
}
static unsigned int g_pre;
static unsigned int irq_window(void)
{
    unsigned int f, i;
    cnt_reset();
    line_unmask();
    for (i = 0; i < 8u; i++) (void)in_byte(0x80);
    g_pre = bda()[S_NIRQ];
    cnt_reset();
    f = vs_wait(NF);
    line_mask();
    return f;
}
static void say_cnt(unsigned int f)
{
    say("n="); dec(bda()[S_NIRQ]); say(" own="); dec(bda()[S_NOWN]);
    say(" frames="); dec(f);
    if (bda()[S_STORM]) say(" storm");
    if (g_pre) { say(" pre="); dec(g_pre); }
}
static void judge_rate(const char *id, unsigned int f)
{
    unsigned int n = bda()[S_NIRQ];
    if (f >= NF && n >= 3u && n <= 2u * f && !bda()[S_STORM]) { r_pass(id); return; }
    r_fail(id);
    if (f < NF) say("no_retrace ");
    say_cnt(f); emit('\n');
}
static void judge_none(const char *id, unsigned int f)
{
    if (f >= NF && bda()[S_NIRQ] == 0u) { r_pass(id); return; }
    r_fail(id);
    if (f < NF) say("no_retrace ");
    say_cnt(f); emit('\n');
}
static void judge_level(const char *id, unsigned int f)
{
    unsigned int n = bda()[S_NIRQ];
    if (f >= NF && (n == 1u || bda()[S_STORM])) { r_pass(id); return; }
    r_fail(id);
    if (f < NF) say("no_retrace ");
    say_cnt(f);
    if (n == 0u) say(" (no IRQ)");
    else say(" (pin released between frames)");
    emit('\n');
}

/* ================================================================ cases */

static void cases(void)
{
    unsigned int f;
    volatile unsigned int __far *s = bda();

    s[S_MODE] = M_CR11;
    cr3f_51(0x00);                          /* VGA VSYNC source, V-Port int off */

    /* pin_off_default: GR17[2] = 0 (reset default), CR11 b5:b4 = 00 */
    gr17_en(0);
    cr11_54(0x00);
    f = irq_window();
    judge_none("pin_off_default", f);

    /* latch_only: GR17[2] = 0, CR11 armed */
    cr11_54(0x00); cr11_54(0x10);
    f = irq_window();
    say(TAG); say("latch_only "); kv("3c2", in_byte(0x3C2), 2); emit('\n');
    judge_none("latch_only", f);

    /* pin_on */
    cr11_54(0x00);
    gr17_en(1);
    cr11_54(0x10);
    f = irq_window();
    judge_rate("pin_on", f);

    /* b5_disables: b5 = 1, b4 = 1 */
    cr11_54(0x20); cr11_54(0x30);
    f = irq_window();
    judge_none("b5_disables", f);

    /* b4_held: b5 = 0, b4 = 0 */
    cr11_54(0x00);
    f = irq_window();
    judge_none("b4_held", f);

    /* level: handler does not clear */
    s[S_MODE] = 0;
    cr11_54(0x00); cr11_54(0x10);
    f = irq_window();
    say(TAG); say("level irr="); dec(line_irr()); emit(' ');
    kv("3c2", in_byte(0x3C2), 2); emit('\n');
    judge_level("level", f);
    cr11_54(0x00);
    s[S_MODE] = M_CR11;

    /* vref_src_off: CR3F[5] = 1, CR3F[1] = 0, CR11 armed */
    s[S_MODE] = M_CR11 | M_CR3F;
    cr3f_51(0x20);
    cr11_54(0x00); cr11_54(0x10);
    f = irq_window();
    judge_none("vref_src_off", f);

    /* vref_src_on: CR3F[1] = 1 — VREF input not defined on this board */
    cr3f_51(0x22);
    f = irq_window();
    r_silent("vref_src_on"); say_cnt(f); emit(' ');
    kv("gr17", gr_r(0x17), 2); kv("cr3f", crtc_r(0x3F), 2);
    say("(no V-Port source: VREF/EDCLK# input level not in the spec, 9163-9164)\n");

    cr3f_51(0x00);
    cr11_54(0x00);
    gr17_en(0);
    s[S_MODE] = M_CR11;
}

int main(void)
{
    unsigned char m0, s0, cr11, cr3f, gr17, sr6, pin;
    unsigned long saved = 0, p3c;
    volatile unsigned int __far *s = bda();
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    m0 = in_byte(0x21); s0 = in_byte(0xA1);
    for (i = 0; i < 8u; i++) s[i] = 0;

    sr6 = sr_r(0x06);
    sr_w(0x06, 0x12);                       /* unlock the extensions */
    cr11 = crtc_r(0x11); cr3f = crtc_r(0x3F); gr17 = gr_r(0x17);
    say(TAG); kv("sr6", sr6, 2); kv("cr11", cr11, 2); kv("cr3f", cr3f, 2);
    kv("gr17", gr17, 2); emit('\n');

    g_irq_ok = 0;
    if (!pci_find_vga()) { r_fail("pci_find"); say("no 1013:00B8\n"); }
    else {
        p3c = pci_r32(0x3C);
        g_irq = (unsigned int)(p3c & 0xFFUL); pin = (unsigned char)(p3c >> 8);
        say(TAG); say("pci dev="); dec((unsigned int)(pci_addr >> 11) & 31u);
        say(" 3C="); hex(g_irq, 2); say(" 3D="); hex(pin, 2);
        say(" elcr="); hex(in_byte(0x4D0) | ((unsigned int)in_byte(0x4D1) << 8), 4); emit('\n');
        /* 10452-10455, 21455-21458: 01 = interrupt claimed on INTR# */
        if (pin == 0x01) r_pass("pci_pin_claim");
        else { r_fail("pci_pin_claim"); kv("3d", pin, 2); say("(interrupt not claimed: 16165-16167)\n"); }
        if (g_irq == 0u || g_irq > 15u || g_irq == 2u) {
            r_fail("irq_line"); say("no IRQ routed "); kv("3c", g_irq, 2); emit('\n');
        } else if (pin == 0x01) {
            r_pass("irq_line");
            g_irq_ok = 1;
        } else { r_silent("irq_line"); kv("3c", g_irq, 2); say("(pin not claimed: IRQ rows not run)\n"); }
    }
    if (g_irq_ok) {
        g_vec = (unsigned char)(g_irq < 8u ? 0x08u + g_irq : 0x70u + g_irq - 8u);
        s[S_IRQ] = g_irq;
        line_mask();
        saved = install_ivt_cs(g_vec, (unsigned int)c_isr);
        say(TAG); say("isr vec="); hex(g_vec, 2); emit('\n');
        if (vs_wait(2) < 2u) { r_fail("retrace"); say("no vertical retrace on 3DA[3]: IRQ rows not run\n"); }
        else cases();
    }

    /* restore: line masked, CR11 b4 = 0 first (pin inactive, 6359-6360), then
     * CR3F/GR17/CR11 as found, IVT, PIC masks, SR6 */
    line_mask();
    s[S_MODE] = 0;
    cr11_54(0x00);
    crtc_w(0x3F, cr3f);
    gr_w(0x17, gr17);
    crtc_w(0x11, cr11);
    if (g_irq_ok) restore_ivt(g_vec, saved);
    out_byte(0x21, m0); out_byte(0xA1, s0);
    sr_w(0x06, (unsigned char)(sr6 == 0x12 ? 0x12 : 0x00));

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
