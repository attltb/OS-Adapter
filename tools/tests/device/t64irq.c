/*
 * tools/tests/device/t64irq.c
 *
 * S3 Trio64 (86C764) 수직 귀선 인터럽트 경로 · PCI INTA 핀 적합성 스위트.
 *
 * ★판정자는 스펙이다 — S3 Trio32/Trio64 데이터북 DB014-B (1995-03,
 *   docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt, 아래 «spec NNNN» 은
 *   그 파일의 줄 번호).  에뮬레이터 출력은 기준으로 쓰지 않는다.
 *
 * 한 경우 한 줄 (VGAREP.TXT + 포트 0xE9, 끝에서 모드 3 화면에 다시 찍는다):
 *   <id> PASS
 *   <id> FAIL <key=value …>
 *   <id> SILENT <관측>      — 스펙이 결과를 정하지 않는다, 관측만 적는다
 * 그리고  [T64IRQ] summary pass= fail= silent=  ·  [T64IRQ] end
 *
 * 핀 관측 (virgeirq.c 와 같은 방법).  칩은 INTA 를 쓴다 (PCI 3Dh = 01, spec
 * 12882-12887), POST 가 라우팅을 3Ch 에 적는다 (12857-12866).  3Ch 를 읽어 그 라인에
 * 8259 를 통해 우리 핸들러를 건다: IRQ 0-7 = 벡터 08h+n, 8-15 = 70h+n-8, EOI 는 둘
 * 다.  3Ch = 0 / FFh / >15 / 2 면 irq_line FAIL 이고 IRQ 행은 건너뛴다(상태 비트 행만).
 * 상태 판정은 모두 라인을 PIC 에서 가린 채 — 핸들러가 지우기 전의 래치를 읽는다.
 * 핸들러는 원천을 지우고 센다(VGA: CR11 b4 0→1, Enhanced: 42E8 W1C).  핸들러 상태는
 * BDA 0040:00F0 (DS 를 못 믿는다 — `system com` 은 DGROUP 재배치를 0 으로 둔다,
 * sb16test.c).  폭주 방지: 핸들러 진입이 64 번이면 핸들러가 라인을 스스로 가린다
 * (레벨 PIC + 안 지워지는 원천이 시험을 멈추지 않게).
 *   IRQ 창 = 3DA b3 상승 에지 10 개(≈ 10 프레임).  판정은 «≥ 3 그리고 ≤ 2 × 본 프레임
 * 수» 뿐 — 정확한 빈도는 판정하지 않는다.  모든 대기는 BIOS 틱(0040:006C)으로 유한.
 *
 * 모드 (spec 4630-4658 §10.7).
 *   VGA 단계 = 4AE8 b0 = 0 (텍스트 모드 3, VBIOS 그대로): «only a vertical retrace can
 *   generate an interrupt», CR11 b5 = 0 · b4 = 1 로 켜고 b4 = 0 으로 지우고 다시 1
 *   (4634-4641, CR11 8300-8317), 상태는 3C2 b7 (6947-6951).
 *   Enhanced 단계 = VBE 0x101 (카드 자신의 VBIOS) 뒤 t64blt 와 같은 진입 확인
 *   (CR40 b0 10198-10200 · 4AE8 b0 11391-11393): 원천은 42E8 상태 b0-3 (11273-11288),
 *   허용 b8-11 (11343-11368), 1 쓰기로 지움 b0-3 (11325-11340), «The interrupt pin
 *   will remain asserted until all interrupt status bits are cleared» (4656-4659).
 *   두 모드 모두 CR32 b4 = 1 이어야 생성 (4630-4633, 9761-9763).
 *   x2E8 접근에 CR40 b0 = 1 이 필요해서 (10198-10200) 시험 내내 켜 두고 끝에 되돌린다.
 *
 * 레벨 판정 (v_level / e_level).  핸들러가 원천을 «안» 지우는 판 — 핀이 계속 서
 * 있으면 에지 PIC 는 첫 에지 한 번(n = 1), 레벨 PIC 는 폭주(가드가 막음)다.  n 이
 * 그 사이(2 ‥ 63)면 핀이 프레임 사이에 내려간 것 = FAIL.  PIC 의 감지 방식(ELCR)과
 * 무관하게 성립하는 판정이다.  근거: Enhanced 는 4656-4659 가 그대로 말한다.  VGA 는
 * 8304-8307 «a flip-flop is set … The output of this flip-flop goes to the system
 * interrupt controller.  The CPU has to reset this flip-flop» — 출력이 CPU 가 리셋할
 * 때까지 선다는 서술로 읽는다.
 *
 * SILENT 행과 이유.
 *   v_latch_only_st — CR32 b4 = 0 은 «All interrupt generation disabled» (9762) 뿐,
 *     CR11 플립플롭/3C2 b7 이 그래도 래치하는지 말하지 않는다.
 *   v_b5_st — CR11 b5 = 1 은 «Vertical interrupt disabled» (8313) 뿐, 3C2 b7 미언급.
 *   e_vsy_noenb_st — 42E8 상태 «1 = Interrupt generated if enabled» (11275 등):
 *     허용 0 일 때 상태 비트가 서는지 미언급.
 *   e_emp_clr — FIFO EMP 가 «비었다» 는 조건인지 «비게 됐다» 는 사건인지 미언급이라
 *     빈 FIFO 에서 1 쓰기 뒤 곧 다시 서는지 정할 수 없다.
 *   e_gebsy_st — «Graphics Engine Busy Interrupt» (11277, 11347) 가 언제 서는지
 *     (바쁠 때 / 바빠질 때 / 끝날 때) 본문이 없다.
 *   e_cr11_only — Enhanced 에서 CR11 경로가 사는지: §10.7 은 VGA 모드에서 «only a
 *     vertical retrace» 라고만, Enhanced 원천은 42E8 로만 서술 (4634-4655).
 *
 * 스펙 안의 모순·애매.
 *   (1) 4656-4659 «all interrupt status bits» — 허용 안 된 원천의 상태 비트도 핀을
 *       잡아 두는지 (상태가 허용 없이 서는지부터 미언급, 위 e_vsy_noenb_st) 갈린다.
 *       이 스위트는 허용된 원천만 쓰는 판정만 한다.
 *   (2) 42E8 쓰기 b9 이름이 «GE BSY» (11347) 인데 지움 비트는 «GEB CLR» (11329),
 *       상태는 «GE BSY» — 어느 쪽도 사건을 정의하지 않는다 (SILENT 로 둔다).
 *   (3) CR11 b5 본문(8311-8317)은 CR32 를 말하지 않는다 — §10.7 (4630-4633) 이
 *       «Whatever the mode» 라 둘 다 적용해 읽는다 (모순 아님, 읽은 방식).
 *
 * 빌드: PCI CF8/CFC 32 비트 IN/OUT 때문에 virgeirq 처럼 -3 규칙이 든다.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[T64IRQ] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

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

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }

/* CR11 b5 (DIS VINT) / b4 (CLR VINT), the rest kept («Do not change the other
 * bits», spec 8307). */
static void cr11_54(unsigned char b54)
{ crtc_w(0x11, (unsigned char)((crtc_r(0x11) & ~0x30) | b54)); }
static void cr32_int(unsigned int on)
{ crtc_w(0x32, (unsigned char)((crtc_r(0x32) & ~0x10) | (on ? 0x10 : 0))); }

static void unlock(void)
{
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5);     /* S3 register locks */
}

/* -------------------------------------------------------------------- PCI */

unsigned long g_v32;
extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

static unsigned long pci_addr;
static unsigned int pci_r8(unsigned int off)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC);
    return (unsigned int)(g_v32 >> ((off & 3u) * 8u)) & 0xFFu;
}
static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        g_v32 = pci_addr; pd_out(0xCF8); pd_in(0xCFC);
        if ((g_v32 & 0xFFFFUL) == 0x5333UL) return 1;
    }
    pci_addr = 0;
    return 0;
}

/* ------------------------------------------------- handler state (BDA) */
#define S_MODE  0       /* M_* bits */
#define S_ENB   1       /* 42E8 enable bits currently programmed */
#define S_NIRQ  2       /* handler entries */
#define S_NOWN  3       /* entries that found our source pending */
#define S_IRQ   4       /* IRQ line, for the EOI and the storm guard */
#define S_STORM 5       /* the guard masked the line */
#define M_CR11  1u      /* clear by CR11 b4 0 -> as it was */
#define M_SUB   2u      /* clear by 42E8 W1C */
#define M_ENH   4u      /* own = 42E8 status bits 0-3 (else 3C2 b7) */
#define CAP     64u
static volatile unsigned int __far *bda(void)
{ return (volatile unsigned int __far *)MK_FP(0x0040, 0x00F0); }

#define P_SUBSYS 0x42E8u
#define P_ADVFN  0x4AE8u

#pragma off (check_stack)
void __interrupt __far t_isr(void)
{
    volatile unsigned int __far *s = (volatile unsigned int __far *)MK_FP(0x0040, 0x00F0);
    unsigned char idx, v;
    unsigned int st, m, irq;

    s[S_NIRQ]++;
    m = s[S_MODE];
    if (m & M_ENH) {
        st = in_word(P_SUBSYS);
        if (st & 0x0Fu) s[S_NOWN]++;
        /* W1C what is pending (11325-11340), enables rewritten unchanged */
        if (m & M_SUB) out_word(P_SUBSYS, (st & 0x0Fu) | s[S_ENB]);
    } else if (in_byte(0x3C2) & 0x80) s[S_NOWN]++;
    if (m & M_CR11) {
        /* b4 = 0 resets the flip-flop, then CR11 as it was (b4 = 1 re-arms,
         * 4639-4641, 8304-8306); 3D4 index kept. */
        idx = in_byte(0x3D4);
        out_byte(0x3D4, 0x11);
        v = in_byte(0x3D5);
        out_byte(0x3D5, (unsigned char)(v & ~0x10));
        out_byte(0x3D5, v);
        out_byte(0x3D4, idx);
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
/* IRR bit of the line (OCW3 0Ah) — reported only. */
static unsigned int line_irr(void)
{
    if (!g_irq_ok) return 0;
    if (g_irq < 8u) { out_byte(0x20, 0x0A); return (in_byte(0x20) >> g_irq) & 1u; }
    out_byte(0xA0, 0x0A); return (in_byte(0xA0) >> (g_irq - 8u)) & 1u;
}

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

/* n rising edges of 3DA b3 (vertical retrace, 3DA Input Status 1), bounded
 * at n + 6 BIOS ticks.  Returns the edges seen. */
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
static void vs_end(void)
{
    unsigned int t0 = ticks();
    while ((in_byte(0x3DA) & 8u) && (unsigned int)(ticks() - t0) < 3u) ;
}

#define NF 10u

static void cnt_reset(void)
{
    volatile unsigned int __far *s = bda();
    irq_off(); s[S_NIRQ] = 0; s[S_NOWN] = 0; s[S_STORM] = 0; irq_on();
}
/* A request the PIC latched while the line was masked (a source that fired
 * after the previous window and was cleared since) is delivered at the unmask;
 * it is let through and counted apart (pre=) before the window starts — a
 * retrace-driven IRQ cannot arrive within these few port reads. */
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
/* «≥ 3 IRQs and no more than two per retrace» */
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
/* held pin: one edge (edge PIC) or the storm guard (level PIC) */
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
static void silent_cnt(const char *id, unsigned int f, const char *why)
{ r_silent(id); say_cnt(f); emit(' '); say(why); emit('\n'); }

/* ------------------------------------------------------------ 42E8 / engine */

#define E_VSY   0x0100u     /* 11343-11345 */
#define E_GEB   0x0200u     /* 11347-11349 */
#define E_EMP   0x0800u     /* 11365-11367 */
#define CLR_ALL 0x000Fu     /* 11325-11340 */

static unsigned int g_tmo;

static unsigned int st_rd(void) { return in_word(P_SUBSYS); }
static void sub_w(unsigned int enb, unsigned int clr)
{
    bda()[S_ENB] = enb;
    out_word(P_SUBSYS, enb | clr);
}

#define P_CUR_Y  0x82E8u
#define P_CUR_X  0x86E8u
#define P_MAJ    0x96E8u
#define P_CMD    0x9AE8u        /* W: CMD, R: GP_STAT (11750) */
#define P_FGCOL  0xA6E8u
#define P_WMASK  0xAAE8u
#define P_FGMIX  0xBAE8u
#define P_MF     0xBEE8u

static unsigned int gp(void) { return in_word(P_CMD); }
static void engine_reset(void)
{
    unsigned int e = bda()[S_ENB];
    out_word(P_SUBSYS, 0x8000u | e);     /* GE-RST 10 = reset   (11371-11375) */
    out_word(P_SUBSYS, 0x4000u | e);     /* GE-RST 01 = enabled */
}
/* GP_STAT bit0 = 0: >= 8 slots free (11763-11778) — bounded */
static void w(unsigned int port, unsigned int v)
{
    unsigned int t0 = ticks();
    while (gp() & 0x0001u)
        if ((unsigned int)(ticks() - t0) > 3u) { g_tmo = 1; break; }
    out_word(port, v);
}
static void mf(unsigned int idx, unsigned int v) { w(P_MF, (idx << 12) | (v & 0x0FFFu)); }
/* bit9 = 0 not busy (11791-11793), bit10 = 1 all FIFO slots empty (11795-11797) */
static void wait_idle(void)
{
    unsigned int t0 = ticks(), st;
    for (;;) {
        st = gp();
        if (!(st & 0x0200u) && (st & 0x0400u)) return;
        if ((unsigned int)(ticks() - t0) > 3u) break;
    }
    g_tmo = 1;
    engine_reset();
}
static void eng_setup(void)
{
    mf(0x1, 0); mf(0x2, 0); mf(0x3, 0x7FF); mf(0x4, 0x7FF);   /* scissors */
    mf(0xA, 0x000);             /* PIX_CNTL: FRGD_MIX always */
    mf(0xE, 0x000);
    w(P_WMASK, 0xFFFFu);
    w(P_FGMIX, 0x27);           /* FRGD_COLOR, NEW */
    w(P_FGCOL, 0x0F);
    wait_idle();
}
/* one 1x1 rectangle fill at (0,0) — command 40B1h (example 5749, as t64blt) */
static void eng_fill(void)
{
    w(P_CUR_X, 0); w(P_CUR_Y, 0);
    w(P_MAJ, 0); mf(0x0, 0);
    w(P_CMD, 0x40B1u);
}

/* ===================================================================
 * VGA phase: 4AE8 b0 = 0, text mode 3.
 */
static void case_vga(void)
{
    unsigned int f;
    unsigned char p;
    volatile unsigned int __far *s = bda();

    s[S_MODE] = M_CR11;
    sub_w(0, CLR_ALL);

    /* pin_off_default: the BIOS state — CR32 b4 = 0 (9739 default 00,
     * 9762 «All interrupt generation disabled»), CR11 b5:b4 = 00
     * (4641-4644 «disabled until bit 4 is set to 1»). */
    cr32_int(0);
    cr11_54(0x00);
    if (g_irq_ok) { f = irq_window(); judge_none("v_pin_off_default", f); }

    /* v_pend: CR32 b4 = 1, armed, line masked -> 3C2 b7 = 1 after a frame
     * (4637-4639, 8304-8305 «at the end of active vertical display time»,
     * 6947-6951 «1 = Vertical retrace interrupt pending») */
    cr32_int(1);
    cr11_54(0x00); cr11_54(0x10);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    if (f >= 2u && (p & 0x80)) r_pass("v_pend");
    else { r_fail("v_pend"); kv("3c2", p, 2); say("frames="); dec(f); emit('\n'); }
    say(TAG); say("v_pend irr="); dec(line_irr()); emit('\n');

    /* v_clr: b4 = 0 clears it (4639-4640, 8300-8302 «0 = cleared») */
    cr11_54(0x00);
    p = in_byte(0x3C2);
    if (!(p & 0x80)) r_pass("v_clr");
    else { r_fail("v_clr"); kv("3c2", p, 2); emit('\n'); }

    /* latch_only: CR32 b4 = 0, CR11 armed */
    cr32_int(0);
    cr11_54(0x00); cr11_54(0x10);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    r_silent("v_latch_only_st"); kv("3c2", p, 2); say("frames="); dec(f);
    say(" (9762 says only «generation disabled»)\n");
    if (g_irq_ok) {
        cr11_54(0x00); cr11_54(0x10);
        f = irq_window();
        judge_none("v_latch_only_irq", f);      /* 4630-4633, 9761-9763 */
    }

    /* b5 = 1 with b4 armed */
    cr32_int(1);
    cr11_54(0x20); cr11_54(0x30);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    r_silent("v_b5_st"); kv("3c2", p, 2); say("frames="); dec(f);
    say(" (8311-8313 says only «Vertical interrupt disabled»)\n");

    if (g_irq_ok) {
        /* v_pin_on: one IRQ per frame (4630-4641, 8304-8307, PCI INTA 12887) */
        cr32_int(1);
        cr11_54(0x00); cr11_54(0x10);
        f = irq_window();
        judge_rate("v_pin_on", f);

        /* v_b5_disables (8311-8313 «1 = Vertical interrupt disabled») */
        cr11_54(0x20); cr11_54(0x30);
        f = irq_window();
        judge_none("v_b5_disables", f);

        /* v_b4_held: b5 = 0, b4 = 0 held (4641-4644) */
        cr11_54(0x00);
        f = irq_window();
        judge_none("v_b4_held", f);

        /* v_42e8_none: in VGA mode only the CR11 path enables (4634-4646):
         * 42E8 VSY + FIFO EMP enables with CR11 b4 held 0 -> no IRQ */
        s[S_MODE] = M_CR11;
        sub_w(E_VSY | E_EMP, CLR_ALL);
        cr11_54(0x00);
        f = irq_window();
        judge_none("v_42e8_none", f);
        sub_w(0, CLR_ALL);

        /* v_level: handler does NOT clear (8304-8307) */
        s[S_MODE] = 0;
        cr11_54(0x00); cr11_54(0x10);
        f = irq_window();
        say(TAG); say("v_level irr="); dec(line_irr()); kv(" 3c2", in_byte(0x3C2), 2); emit('\n');
        judge_level("v_level", f);
        cr11_54(0x00);
        s[S_MODE] = M_CR11;
    }
    cr11_54(0x00);
}

/* ===================================================================
 * Enhanced phase: VBE 0x101, 4AE8 b0 = 1.
 */
static void case_enh(void)
{
    unsigned int rc, adv, st, st0, f, t0;
    volatile unsigned int __far *s = bda();

    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) { r_fail("e_vbe_0101"); kv("rc", rc, 4); emit('\n'); return; }
    unlock();
    crtc_w(0x40, (unsigned char)(crtc_r(0x40) | 0x01));        /* 10198-10200 */
    adv = in_word(P_ADVFN);
    if (!(adv & 0x01u) || (adv & 0x20u)) out_word(P_ADVFN, ((adv | 0x01u) & ~0x20u) & 0x00FFu);
    crtc_w(0x31, (unsigned char)(crtc_r(0x31) | 0x08));
    say(TAG); say("enh "); kv("4AE8", adv, 4); kv("->", in_word(P_ADVFN), 4);
    kv("CR11", crtc_r(0x11), 2); kv("CR32", crtc_r(0x32), 2); emit('\n');

    cr11_54(0x00);                      /* the BIOS state after a mode set (4641-4644) */
    cr32_int(1);
    s[S_MODE] = M_ENH | M_SUB;
    sub_w(0, CLR_ALL);

    /* VSY ENB = 0: status latch not stated */
    f = vs_wait(2);
    st = st_rd();
    r_silent("e_vsy_noenb_st"); kv("42e8", st, 4); say("frames="); dec(f);
    say(" (11273-11275 «1 = Interrupt generated if enabled»)\n");

    /* e_vsy_st: VSY ENB, line masked -> status b0 = 1 (4647-4655, 11273-11275, 11343-11345) */
    sub_w(E_VSY, CLR_ALL);
    f = vs_wait(2);
    st = st_rd();
    if (f >= 2u && (st & 1u)) r_pass("e_vsy_st");
    else { r_fail("e_vsy_st"); kv("42e8", st, 4); say("frames="); dec(f); emit('\n'); }
    say(TAG); say("e_vsy_st irr="); dec(line_irr()); emit('\n');

    /* e_vsy_clr: 1 to bit 0 clears (4653-4655, 11325-11327), after VSYNC ends */
    vs_end();
    sub_w(E_VSY, 0x0001u);
    st = st_rd();
    if (!(st & 1u)) r_pass("e_vsy_clr");
    else { r_fail("e_vsy_clr"); kv("42e8", st, 4); emit('\n'); }

    if (g_irq_ok) {
        /* e_vsy_irq: one per frame */
        sub_w(E_VSY, CLR_ALL);
        f = irq_window();
        judge_rate("e_vsy_irq", f);

        /* e_none: every enable 0 (11343-11368 «0 = Disable»), CR11 held 00 */
        sub_w(0, CLR_ALL);
        f = irq_window();
        judge_none("e_none", f);

        /* e_cr32_off: VSY ENB but CR32 b4 = 0 (4630-4633 «Whatever the mode») */
        cr32_int(0);
        sub_w(E_VSY, CLR_ALL);
        f = irq_window();
        judge_none("e_cr32_off", f);
        cr32_int(1);

        /* e_level: VSY ENB, handler does not clear (4656-4659) */
        s[S_MODE] = M_ENH;
        sub_w(E_VSY, CLR_ALL);
        f = irq_window();
        say(TAG); say("e_level irr="); dec(line_irr()); kv(" 42e8", st_rd(), 4); emit('\n');
        judge_level("e_level", f);
        s[S_MODE] = M_ENH | M_SUB;
        sub_w(0, CLR_ALL);

        /* e_cr11_only: 42E8 enables 0, CR11 armed */
        s[S_MODE] = M_ENH | M_SUB | M_CR11;
        cr11_54(0x00); cr11_54(0x10);
        f = irq_window();
        silent_cnt("e_cr11_only", f, "(4634-4655: CR11 path stated for VGA mode only)");
        cr11_54(0x00);
        s[S_MODE] = M_ENH | M_SUB;
    }

    /* FIFO EMP: one 1x1 fill */
    g_tmo = 0;
    eng_setup();
    sub_w(E_EMP, CLR_ALL);
    st0 = st_rd();
    eng_fill();
    wait_idle();
    st = st_rd();
    /* e_emp_st: after the command the FIFO is empty -> b3 = 1 (4647-4655,
     * 11285-11287, 11365-11367) */
    if (!g_tmo && (st & 0x08u)) r_pass("e_emp_st");
    else { r_fail("e_emp_st"); kv("before", st0, 4); kv("after", st, 4); if (g_tmo) say("TMO"); emit('\n'); }

    /* e_emp_clr: 1 to bit 3 with the FIFO still empty */
    sub_w(E_EMP, 0x0008u);
    st = st_rd();
    r_silent("e_emp_clr"); kv("42e8", st, 4);
    say("(event vs. condition not stated, 11285-11287 · 11337-11339)\n");

    if (g_irq_ok) {
        /* e_emp_irq: >= 1 IRQ within 2 ticks of the command */
        g_tmo = 0;
        sub_w(E_EMP, CLR_ALL);
        g_pre = 0;
        cnt_reset();
        line_unmask();
        eng_fill();
        wait_idle();
        t0 = ticks();
        while (s[S_NIRQ] == 0u && (unsigned int)(ticks() - t0) < 2u) ;
        line_mask();
        if (!g_tmo && s[S_NIRQ] >= 1u) r_pass("e_emp_irq");
        else { r_fail("e_emp_irq"); say_cnt(0); if (g_tmo) say(" TMO"); emit('\n'); }
        say(TAG); say("e_emp_irq "); say_cnt(0); emit('\n');
    }

    /* GE BSY: event not defined */
    g_tmo = 0;
    sub_w(E_GEB, CLR_ALL);
    st0 = st_rd();
    eng_fill();
    wait_idle();
    st = st_rd();
    r_silent("e_gebsy_st"); kv("before", st0, 4); kv("after", st, 4);
    say("(11277-11279 · 11347-11349: when GE BSY sets is not stated)\n");

    sub_w(0, CLR_ALL);
}

int main(void)
{
    unsigned char m0, s0, cr11, cr32, cr40, cr31, pin;
    unsigned int adv0 = 0;
    unsigned long saved = 0;
    volatile unsigned int __far *s = bda();
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    unlock();
    m0 = in_byte(0x21); s0 = in_byte(0xA1);
    for (i = 0; i < 8u; i++) s[i] = 0;

    g_irq_ok = 0;
    if (!pci_find_vga()) { r_fail("pci_find"); say("no vendor 5333\n"); }
    else {
        g_irq = pci_r8(0x3C); pin = (unsigned char)pci_r8(0x3D);
        say(TAG); say("pci dev="); dec((unsigned int)(pci_addr >> 11) & 31u);
        say(" 3C="); hex(g_irq, 2); say(" 3D="); hex(pin, 2);
        say(" elcr="); hex(in_byte(0x4D0) | ((unsigned int)in_byte(0x4D1) << 8), 4); emit('\n');
        /* 12882-12887: hardwired 01 = INTA */
        if (pin == 0x01) r_pass("pci_pin_inta");
        else { r_fail("pci_pin_inta"); kv("3d", pin, 2); emit('\n'); }
        /* 12857-12866: POST writes the routing */
        if (g_irq == 0u || g_irq > 15u || g_irq == 2u) {
            r_fail("irq_line"); say("no IRQ routed "); kv("3c", g_irq, 2); emit('\n');
        } else {
            r_pass("irq_line");
            g_irq_ok = 1;
        }
    }
    if (g_irq_ok) {
        g_vec = (unsigned char)(g_irq < 8u ? 0x08u + g_irq : 0x70u + g_irq - 8u);
        s[S_IRQ] = g_irq;
        line_mask();
        saved = install_ivt_cs(g_vec, (unsigned int)t_isr);
        say(TAG); say("isr vec="); hex(g_vec, 2); emit('\n');
    }

    /* VGA phase: x2E8 access on (10198-10200), 4AE8 b0 = 0 (4634-4635) */
    cr11 = crtc_r(0x11); cr32 = crtc_r(0x32); cr40 = crtc_r(0x40); cr31 = crtc_r(0x31);
    crtc_w(0x40, (unsigned char)(cr40 | 0x01));
    adv0 = in_word(P_ADVFN);
    if (adv0 & 0x01u) out_word(P_ADVFN, adv0 & 0x00FEu);
    say(TAG); say("vga "); kv("CR11", cr11, 2); kv("CR32", cr32, 2); kv("CR40", cr40, 2);
    kv("4AE8", adv0, 4); kv("->", in_word(P_ADVFN), 4); emit('\n');
    case_vga();
    line_mask();
    sub_w(0, CLR_ALL);
    crtc_w(0x32, cr32); crtc_w(0x11, cr11);

    case_enh();

    /* restore: line masked, enables 0 + status cleared, CR11 b5:b4 = 00,
     * CR32/CR40/CR31/4AE8 as found, IVT, PIC masks */
    line_mask();
    s[S_MODE] = 0;
    unlock();
    crtc_w(0x40, (unsigned char)(crtc_r(0x40) | 0x01));
    sub_w(0, CLR_ALL);
    cr11_54(0x00);
    crtc_w(0x32, cr32);
    out_word(P_ADVFN, adv0 & 0x00FFu);
    crtc_w(0x31, cr31);
    crtc_w(0x40, cr40);
    if (g_irq_ok) restore_ivt(g_vec, saved);
    out_byte(0x21, m0); out_byte(0xA1, s0);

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
