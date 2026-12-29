/*
 * tools/tests/device/virgeirq.c
 *
 * ViRGE/DX INTERRUPT and STATUS/TIMING conformance suite — suite 4 of the spec
 * conformance track (docs/device/CONFORMANCE-VIRGE-DX.md §테스트 계획 ④; catalog
 * part A §1 3C2 b7, §3 CR11 b4/b5, §6 CR32 b4, §11 MM8504/MM850C, §12 PCI
 * 3Ch/3Dh, §13 §12.7; part B §2).
 *
 * The judge is the SPEC: DB019-B (1996-08,
 * docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt — "spec NNNN" is a line
 * there) as amended by the ViRGE/DX & GX delta book (1997-04, "delta NNNN").
 * The delta book changes nothing here except MM8504 read bits 31-24 (= MM8508
 * scratch, delta 2283-2284), which this suite does not judge.  No emulator
 * output is ever a reference.
 *
 * Row:  <id> PASS
 *       <id> FAIL <detail>
 *       <id> SILENT <observation>   — the spec does not fix the value
 * then  [VIRGEIRQ] summary pass= fail= silent=
 *       [VIRGEIRQ] end
 *
 * The interrupt path (spec 5440-5487).  The chip drives INTA (PCI 3Dh = 01,
 * spec 16994) and POST writes the routing into 3Ch (spec 16971-16972).  The
 * test reads 3Ch and installs its handler on that line through the 8259s:
 * IRQ 0-7 = vector 08h+n, IRQ 8-15 = vector 70h+n-8 with EOI to both PICs.
 * 3Ch = 0 or FFh (or > 15) is a FAIL row ("no IRQ routed"); the IRQ-delivery
 * rows are then skipped and only the status-bit rows run.
 *   Every status judgement is made with the line MASKED at the PIC, so the
 * latched state is read before any handler can clear it; the handler clears the
 * source (CR11 b4 0->1 in VGA mode, MM8504 W1C in enhanced mode — a level PCI
 * line must be released before EOI) and counts.  IRQ-count windows are six
 * vertical retraces (3DA bit 3 rising edges, spec 7637-7639) ≈ 100 ms; the
 * judgement is only ">= 2 and <= frames + 1" (one per retrace, plus the one a
 * partial first frame may add), never exact timing.  Every wait is bounded by
 * the BIOS tick (0040:006C).
 *
 * Mode split (spec 5446-5465).  CR66_0 = 0 is VGA mode: only the vertical
 * retrace interrupts, through CR11 b4/b5 and 3C2 b7 (cases 1, 5a-5c; text mode
 * 3 as the VBIOS left it).  CR66_0 = 1 is Enhanced mode: sources enabled,
 * cleared and reported through MM8504 (cases 2-4, 5d-5e; VBE 0x101 set by the
 * card's own VBIOS, as virge2d).  In enhanced mode CR11 b5:b4 = 00, the state
 * the BIOS leaves after a mode set (spec 5452-5455): the VGA flip-flop is held
 * cleared, so it cannot account for anything MM8504 is judged on.  CR32 b4
 * gates generation in both modes (spec 5442-5444, 10299-10301).
 *
 * Soft reset (MM8504 W bits 15-14, spec 15693-15699): the spec states no
 * observable effect besides "reset" / "enabled" (no status value, no FIFO
 * count after reset), so it is not judged; it is only used as the recovery
 * step when an engine wait times out.
 *
 * Exit path: every case returns normally; at the end the line is masked, the
 * MM8504 enables are written 0 (status cleared), CR11/CR32/CR66/CR40/CR53 are
 * put back, the IVT entry and both PIC masks are restored, and mode 3 is set
 * before the buffered report is printed.
 *
 *   tools/verify-vga.sh virgeirq          (both axes)
 *   tools/verify-vga.sh --ours virgeirq   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGEIRQ] "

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
static char scr[3072];          /* replayed on the text screen at the end */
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

/* CR11 bits 5 (DIS VINT) and 4 (CLR VINT), the rest kept ("Do not change the
 * other bits", spec 8411-8412). */
static void cr11_54(unsigned char b54)
{ crtc_w(0x11, (unsigned char)((crtc_r(0x11) & ~0x30) | b54)); }
static void cr32_int(unsigned int on)
{ crtc_w(0x32, (unsigned char)((crtc_r(0x32) & ~0x10) | (on ? 0x10 : 0))); }

/* ---------------------------------------------------------------- MMIO / PCI
 * Single 32-bit accesses through a global (s3blit.c / virge2d.c). */

unsigned long g_v32;

extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];
extern void mm_ld(unsigned int off);
#pragma aux mm_ld = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, es:[bx]" "mov g_v32, eax" "pop es" parm [bx] modify [ax];
extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

/* CR53 bits 4-3 = 10: old MMIO only at A0000 (spec 5768-5779).  On for the
 * whole enhanced phase — the handler reaches MM8504 through it. */
static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    crtc_w(0x53, (unsigned char)((cr53_saved & ~0x38) | 0x10));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }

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

/* ------------------------------------------------- handler state (BDA)
 * Kept at 0040:00F0 (inter-application area), not in C globals: Watcom's
 * __interrupt prologue loads DS from a DGROUP relocation that `system com`
 * leaves 0 (sb16test.c).  Everything the handler touches goes through ES. */
#define S_MODE  0       /* 0 = VGA (CR11 path), 1 = enhanced (MM8504 path) */
#define S_ENB   1       /* MM8504 W enable bits currently programmed */
#define S_NIRQ  2       /* handler entries */
#define S_NOWN  3       /* entries that found our source pending */
#define S_IRQ   4       /* IRQ line, for the EOI */
static volatile unsigned int __far *bda(void)
{ return (volatile unsigned int __far *)MK_FP(0x0040, 0x00F0); }

/* The handler's MM8504 accesses keep EAX/BX/ES intact: the interrupted code may
 * be between "mov eax, g_v32" and the store of mm_st. */
extern unsigned int isr_st_rd(void);
#pragma aux isr_st_rd = "push eax" "push bx" "push es" "mov ax, 0A000h" \
    "mov es, ax" "mov bx, 8504h" "mov eax, es:[bx]" "mov dx, ax" \
    "pop es" "pop bx" "pop eax" value [dx] modify exact [dx];
extern void isr_st_wr(unsigned int v);
#pragma aux isr_st_wr = "push eax" "push bx" "push es" "mov ax, 0A000h" \
    "mov es, ax" "mov bx, 8504h" "movzx eax, dx" "mov es:[bx], eax" \
    "pop es" "pop bx" "pop eax" parm [dx] modify exact [];

#pragma off (check_stack)
void __interrupt __far virq_isr(void)
{
    volatile unsigned int __far *s = (volatile unsigned int __far *)MK_FP(0x0040, 0x00F0);
    unsigned char idx, v;
    unsigned int st;

    s[S_NIRQ]++;
    if (s[S_MODE] == 0) {
        /* VGA: reset the flip-flop with CR11 b4 = 0, then put CR11 back as it
         * was (b4 = 1 re-arms, spec 5450-5452 · 8408-8411); 3D4 index kept. */
        if (in_byte(0x3C2) & 0x80) s[S_NOWN]++;
        idx = in_byte(0x3D4);
        out_byte(0x3D4, 0x11);
        v = in_byte(0x3D5);
        out_byte(0x3D5, (unsigned char)(v & ~0x10));
        out_byte(0x3D5, v);
        out_byte(0x3D4, idx);
    } else {
        /* Enhanced: W1C what is pending (bits 6-0, spec 15620-15654), the
         * enables rewritten as they are (same write word, 15656-15683).  The
         * pin stays asserted until every status bit is clear (5475-5478). */
        st = isr_st_rd();
        if (st & 0x7Fu) s[S_NOWN]++;
        isr_st_wr((st & 0x7Fu) | s[S_ENB]);
    }
    if (s[S_IRQ] >= 8u) out_byte(0xA0, 0x20);
    out_byte(0x20, 0x20);
}
#pragma on (check_stack)

/* ------------------------------------------------------------- PIC / time */

static unsigned int g_irq;          /* 3Ch */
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
/* PIC IRR bit of the line (OCW3 = 0Ah, the post-init read selection): with the
 * line masked it shows whether INTA is being driven.  Reported, not judged. */
static unsigned int line_irr(void)
{
    if (!g_irq_ok) return 0;
    if (g_irq < 8u) { out_byte(0x20, 0x0A); return (in_byte(0x20) >> g_irq) & 1u; }
    out_byte(0xA0, 0x0A); return (in_byte(0xA0) >> (g_irq - 8u)) & 1u;
}

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

/* Count n rising edges of 3DA bit 3 (VSY, spec 7637-7639); bounded at
 * n + 6 BIOS ticks.  Returns the edges seen. */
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
/* After a rising edge: wait for VSYNC to go inactive again (bounded). */
static void vs_end(void)
{
    unsigned int t0 = ticks();
    while ((in_byte(0x3DA) & 8u) && (unsigned int)(ticks() - t0) < 3u) ;
}

#define NF 6u   /* frames per IRQ window ≈ 100 ms */

static void cnt_reset(void)
{
    volatile unsigned int __far *s = bda();
    irq_off(); s[S_NIRQ] = 0; s[S_NOWN] = 0; irq_on();
}
/* Unmask, let NF retraces pass, mask.  Returns the retraces seen. */
static unsigned int irq_window(void)
{
    unsigned int f;
    cnt_reset();
    line_unmask();
    f = vs_wait(NF);
    line_mask();
    return f;
}
static void say_cnt(unsigned int f)
{
    say("n="); dec(bda()[S_NIRQ]); say(" own="); dec(bda()[S_NOWN]);
    say(" frames="); dec(f);
}
/* ">= 2 IRQs in the window and no more than one per retrace (+1)" */
static void judge_rate(const char *id, unsigned int f)
{
    unsigned int n = bda()[S_NIRQ];
    if (f >= NF && n >= 2u && n <= f + 1u) { r_pass(id); return; }
    r_fail(id);
    if (f < NF) say("no retrace ");
    say_cnt(f); emit('\n');
}
/* "no IRQ across the window although the retraces happened" */
static void judge_none(const char *id, unsigned int f)
{
    if (f >= NF && bda()[S_NIRQ] == 0u) { r_pass(id); return; }
    r_fail(id);
    if (f < NF) say("no retrace ");
    say_cnt(f); emit('\n');
}

/* ===================================================================
 * Case 1 + 5a-5c: VGA mode (CR66_0 = 0), text mode 3.
 *
 * spec 5446-5455: "only a vertical retrace can generate an interrupt.  This is
 *   enabled when bit 5 of CR11 is cleared to 0 and a 1 has been programmed into
 *   bit 4 of CR11.  When an interrupt occurs, it is cleared by writing a 0 to
 *   bit 4 of CR11.  The interrupt must then be re-enabled by writing a 1."
 * spec 8404-8418: b4 0 = cleared, 1 = "the flip-flop is able to catch the next
 *   interrupt request"; set "at the end of active vertical display time";
 *   b5 0 = "enabled if CR32_4 = 1", 1 = disabled.
 * spec 7608-7612: 3C2 b7 1 = "Vertical retrace interrupt pending".
 * spec 10299-10301 · 5442-5444: CR32 b4 0 = "All interrupt generation disabled".
 */
static void case_vga(void)
{
    unsigned int f;
    unsigned char p;

    bda()[S_MODE] = 0;
    cr32_int(1);
    cr11_54(0x00);                      /* b5 = 0 enabled, b4 = 0 cleared */
    cr11_54(0x10);                      /* b4 = 1: armed */
    f = vs_wait(2);
    p = in_byte(0x3C2);
    /* 1a: armed + one end-of-display passed -> pending */
    if (f >= 2u && (p & 0x80)) r_pass("1a_vga_pend");
    else { r_fail("1a_vga_pend"); say("3C2="); hex(p, 2); say(" frames="); dec(f); emit('\n'); }
    say(TAG); say("1a irr="); dec(line_irr()); emit('\n');

    /* 1b: b4 = 0 clears it (still inside the blanking just passed) */
    cr11_54(0x00);
    p = in_byte(0x3C2);
    if (!(p & 0x80)) r_pass("1b_vga_clr");
    else { r_fail("1b_vga_clr"); say("3C2="); hex(p, 2); emit('\n'); }

    /* 1c: b4 = 1 re-arms; the next end-of-display sets it again */
    cr11_54(0x10);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    if (f >= 2u && (p & 0x80)) r_pass("1c_vga_rearm");
    else { r_fail("1c_vga_rearm"); say("3C2="); hex(p, 2); say(" frames="); dec(f); emit('\n'); }

    /* 5c status part: b5 = 0, b4 = 0 held -> the flip-flop cannot catch
     * (b4 "1 = able to catch", 8406-8407; "generation is disabled until bit 4
     * is set to 1", 5454-5455) -> 3C2 b7 stays 0 across retraces. */
    cr11_54(0x00);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    if (f >= 2u && !(p & 0x80)) r_pass("5c_vga_held_st");
    else { r_fail("5c_vga_held_st"); say("3C2="); hex(p, 2); say(" frames="); dec(f); emit('\n'); }

    /* b5 = 1 with b4 armed: the spec says only "disabled" (8416-8417), not
     * whether 3C2 b7 still latches. */
    cr11_54(0x30);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    r_silent("5b_vga_dis_st"); say("3C2="); hex(p, 2); say(" frames="); dec(f); emit('\n');

    /* CR32_4 = 0 with CR11 armed: generation disabled (10299-10301); whether
     * the CR11 flip-flop still latches is not stated. */
    cr32_int(0);
    cr11_54(0x00); cr11_54(0x10);
    f = vs_wait(2);
    p = in_byte(0x3C2);
    r_silent("5a_vga_cr32_st"); say("3C2="); hex(p, 2); say(" frames="); dec(f); emit('\n');

    if (g_irq_ok) {
        /* 1d: delivered on the PCI line, one per retrace (5440-5444,
         * 8408-8410 "goes to the system interrupt controller", 16994 INTA) */
        cr32_int(1);
        cr11_54(0x00); cr11_54(0x10);   /* nothing pending at unmask */
        f = irq_window();
        judge_rate("1d_vga_irq", f);

        /* 5a: CR32_4 = 0 -> no IRQ (5442-5444, 10299-10301, 8416 "if CR32_4 = 1") */
        cr32_int(0);
        cr11_54(0x00); cr11_54(0x10);
        f = irq_window();
        judge_none("5a_vga_cr32_mask", f);

        /* 5b: CR11 b5 = 1 -> no IRQ (8416-8417) */
        cr32_int(1);
        cr11_54(0x20); cr11_54(0x30);
        f = irq_window();
        judge_none("5b_vga_dis_mask", f);

        /* 5c: b4 = 0 held -> no IRQ (5452-5455) */
        cr11_54(0x00);
        f = irq_window();
        judge_none("5c_vga_held_mask", f);
    }
    cr11_54(0x00);                      /* the BIOS state (5452-5454) */
}

/* ===================================================================
 * Enhanced mode (CR66_0 = 1): MM8504 (spec 5458-5478, 15533-15699).
 */
#define MM_SUBSYS 0x8504u
#define MM_ADVF   0x850Cu

#define E_VSY   0x0100u     /* VSY ENB  15660-15662 */
#define E_3DD   0x0200u     /* 3DD ENB  15664-15667 */
#define E_3DF   0x2000u     /* 3DF ENB  15681-15683 */
#define CLR_ALL 0x007Fu     /* bits 6-0 clear (15620-15654) */

static unsigned int g_tmo;

static unsigned long st_rd(void) { mm_ld(MM_SUBSYS); return g_v32; }
/* MM8504 write: enables + clear bits in one word; bits 15-14 = 00 "no change" */
static void sub_w(unsigned int enb, unsigned int clr)
{
    bda()[S_ENB] = enb;
    g_v32 = (unsigned long)(enb | clr); mm_st(MM_SUBSYS);
}
static unsigned int fifo_free(unsigned long st) { return (unsigned int)(st >> 8) & 0x1Fu; }
static void engine_reset(void)
{
    unsigned int e = bda()[S_ENB];
    g_v32 = 0x8000UL | e; mm_st(MM_SUBSYS);     /* 10 = reset  (15693-15699) */
    g_v32 = 0x4000UL | e; mm_st(MM_SUBSYS);     /* 01 = enabled */
}
static void w32(unsigned int off, unsigned long v)
{
    unsigned int t0 = ticks();
    while (fifo_free(st_rd()) == 0u)
        if ((unsigned int)(ticks() - t0) > 3u) { g_tmo = 1; break; }
    g_v32 = v; mm_st(off);
}
static void wait_idle(void)
{
    unsigned int t0 = ticks();
    unsigned long st;
    for (;;) {
        st = st_rd();
        if ((st & 0x2000UL) && fifo_free(st) == 16u) return;   /* 15589-15598 */
        if ((unsigned int)(ticks() - t0) > 3u) break;
    }
    g_tmo = 1;
    engine_reset();
}

/* S3d 2D registers (Table 19-1, spec 11775-11822), as virge2d.c */
#define R_DST_BASE  0xA4D8u
#define R_CLIP_LR   0xA4DCu
#define R_CLIP_TB   0xA4E0u
#define R_STRIDE    0xA4E4u
#define R_MPAT0     0xA4E8u
#define R_MPAT1     0xA4ECu
#define R_PAT_FG    0xA4F4u
#define R_CMD       0xA500u
#define R_RWH       0xA504u
#define R_RDEST     0xA50Cu
/* RectFill, 8 bpp, DE, XP, YP, mono pattern all 1 -> PAT_FG, ROP F0 = P
 * (CMD_SET 12262-12431) */
#define K_NOP   (15UL << 27)
#define K_FILLP ((2UL << 27) | 0x06000000UL | 0x20UL | 0x100UL | (0xF0UL << 17))

static void s3d_setup(void)
{
    w32(R_CMD, K_NOP);
    w32(R_DST_BASE, 0);
    w32(R_CLIP_LR, 639UL);
    w32(R_CLIP_TB, 479UL);
    w32(R_STRIDE, (640UL << 16) | 640UL);
    w32(R_MPAT0, 0xFFFFFFFFUL);
    w32(R_MPAT1, 0xFFFFFFFFUL);
    w32(R_PAT_FG, 0x0FUL);
    wait_idle();
}
/* one 16x4 fill at the top-left corner, then wait for idle */
static void s3d_fill(void)
{
    w32(R_RWH, (15UL << 16) | 4UL);
    w32(R_RDEST, 0UL);
    w32(R_CMD, K_FILLP);
    wait_idle();
}

/* Case 4a-4c: read once, after a retrace with no engine work (no wait loop
 * that could itself select the value). */
static void case_status(void)
{
    unsigned long st, af;
    vs_wait(1);
    st = st_rd();
    mm_ld(MM_ADVF); af = g_v32;
    say(TAG); say("idle MM8504="); hex(st, 8); say(" MM850C="); hex(af, 8); emit('\n');

    /* 4a: S3d FIFO slots free = 10000b = 16 with nothing queued (15589-15594) */
    if (fifo_free(st) == 16u) r_pass("4a_s3d_fifo16");
    else { r_fail("4a_s3d_fifo16"); say("slots="); dec(fifo_free(st)); emit('\n'); }

    /* 4b: idle bit 13 — 15596-15598 "0 = busy, 1 = idle" vs 5866 "bit 13 …
     * should be verified to be 0 (not busy)".  Contradiction: reported only. */
    r_silent("4b_s3d_idle_b13"); say("b13="); dec((unsigned int)(st >> 13) & 1u); emit('\n');

    /* 4c: command FIFO status 1000b = 8 slots free when idle (15748-15757) */
    if (((unsigned int)(af >> 6) & 0xFu) == 8u) r_pass("4c_cmd_fifo8");
    else { r_fail("4c_cmd_fifo8"); say("slots="); dec((unsigned int)(af >> 6) & 0xFu); emit('\n'); }
}

/* Case 2 + 5d-5e: vertical sync through MM8504 */
static void case_vsy(void)
{
    unsigned long st;
    unsigned int f;

    /* 2s: VSY ENB = 0 — whether the status bit latches without its enable is
     * not stated (15549-15551 "1 = Interrupt generated"). */
    sub_w(0, CLR_ALL);
    f = vs_wait(2);
    st = st_rd();
    r_silent("2s_vsy_noenb_st"); say("b0="); dec((unsigned int)st & 1u);
    say(" frames="); dec(f); emit('\n');

    /* 2a: VSY ENB = 1, CR32_4 = 1, line masked -> bit 0 set at VSYNC
     * (15549-15551, 15660-15662 "when VSYNC goes active and CR32_4 = 1") */
    sub_w(E_VSY, CLR_ALL);
    f = vs_wait(2);
    st = st_rd();
    if (f >= 2u && (st & 1UL)) r_pass("2a_vsy_st");
    else { r_fail("2a_vsy_st"); say("MM8504="); hex(st, 8); say(" frames="); dec(f); emit('\n'); }
    say(TAG); say("2a irr="); dec(line_irr()); emit('\n');

    /* 2b: bit 0 written 1 clears it (15620-15622); done right after VSYNC
     * ends so the next activation is a frame away. */
    vs_end();
    sub_w(E_VSY, 0x01u);
    st = st_rd();
    if (!(st & 1UL)) r_pass("2b_vsy_clr");
    else { r_fail("2b_vsy_clr"); say("MM8504="); hex(st, 8); emit('\n'); }

    if (g_irq_ok) {
        /* 2c: delivered, one per VSYNC (5458-5465, 15660-15662, 16994) */
        sub_w(E_VSY, CLR_ALL);
        f = irq_window();
        judge_rate("2c_vsy_irq", f);

        /* 5d: every enable 0 -> no IRQ (15656-15683 "0 = Disable") */
        sub_w(0, CLR_ALL);
        f = irq_window();
        judge_none("5d_enh_none_mask", f);

        /* 5e: VSY ENB = 1 but CR32_4 = 0 -> no IRQ (15660-15662, 10299-10301) */
        cr32_int(0);
        sub_w(E_VSY, CLR_ALL);
        f = irq_window();
        judge_none("5e_enh_cr32_mask", f);
        cr32_int(1);
    }
    sub_w(0, CLR_ALL);
}

/* Case 3 + 4d: S3d engine done / S3d FIFO empty */
static void case_s3d(void)
{
    unsigned long st0, st;
    unsigned int t0;

    g_tmo = 0;
    s3d_setup();

    /* 3a: 3DD ENB = 1, line masked; status cleared after the setup writes,
     * then one RectFill -> bit 1 set (15553-15555, 15664-15667 "completes its
     * current task and becomes idle") */
    sub_w(E_3DD, CLR_ALL);
    st0 = st_rd();
    s3d_fill();
    st = st_rd();
    if (!g_tmo && (st & 2UL)) r_pass("3a_3dd_st");
    else {
        r_fail("3a_3dd_st"); say("before="); hex(st0, 8); say(" after="); hex(st, 8);
        if (g_tmo) say(" TMO");
        emit('\n');
    }

    /* 3b: bit 1 written 1 clears it (15632-15634) */
    sub_w(E_3DD, 0x02u);
    st = st_rd();
    if (!(st & 2UL)) r_pass("3b_3dd_clr");
    else { r_fail("3b_3dd_clr"); say("MM8504="); hex(st, 8); emit('\n'); }

    /* 3c: delivered on the line (>= 1 within 2 ticks of idle) */
    if (g_irq_ok) {
        g_tmo = 0;
        sub_w(E_3DD, CLR_ALL);
        cnt_reset();
        line_unmask();
        s3d_fill();
        t0 = ticks();
        while (bda()[S_NIRQ] == 0u && (unsigned int)(ticks() - t0) < 2u) ;
        line_mask();
        if (!g_tmo && bda()[S_NIRQ] >= 1u) r_pass("3c_3dd_irq");
        else { r_fail("3c_3dd_irq"); say_cnt(0); if (g_tmo) say(" TMO"); emit('\n'); }
    }

    /* 3d: 3DF ENB = 1 -> bit 6 set when the S3d FIFO becomes empty after a
     * fill (15581-15583, 15681-15683); bit 6 written 1 clears it (15652-15654) */
    g_tmo = 0;
    sub_w(E_3DF, CLR_ALL);
    s3d_fill();
    st0 = st_rd();
    sub_w(E_3DF, 0x40u);
    st = st_rd();
    if (!g_tmo && (st0 & 0x40UL) && !(st & 0x40UL)) r_pass("3d_3df_st_clr");
    else {
        r_fail("3d_3df_st_clr"); say("set="); hex(st0, 8); say(" clr="); hex(st, 8);
        if (g_tmo) say(" TMO");
        emit('\n');
    }

    /* 4d: after this phase's fills nothing overflowed and no DMA ran -> FIFO
     * OVF (b2), HD DON (b4), CD DON (b5) all "0 = No interrupt"
     * (15557-15559, 15573-15579).  st0 is the last read before any clear of
     * those bits since the CLR_ALL above. */
    if (!(st0 & 0x34UL)) r_pass("4d_no_ovf_dma");
    else { r_fail("4d_no_ovf_dma"); say("MM8504="); hex(st0, 8); emit('\n'); }

    sub_w(0, CLR_ALL);
}

static void case_enh(void)
{
    unsigned int rc;
    unsigned char cr40, cr66, cr11, cr32;

    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) { r_fail("vbe_0101"); say("rc="); hex(rc, 4); emit('\n'); return; }
    vbe_set_window(0);

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); ir_w(0x3C4, 0x08, 0x06);
    cr40 = crtc_r(0x40); crtc_w(0x40, (unsigned char)(cr40 | 0x01));  /* 18030-18031 */
    cr66 = crtc_r(0x66); crtc_w(0x66, (unsigned char)(cr66 | 0x01));  /* 5458-5459, 11424-11428 */
    cr11 = crtc_r(0x11); cr32 = crtc_r(0x32);
    say(TAG); say("enh CR11="); hex(cr11, 2); say(" CR32="); hex(cr32, 2);
    say(" CR66="); hex(cr66, 2); emit('\n');

    cr11_54(0x00);
    cr32_int(1);
    mmio_on();
    bda()[S_MODE] = 1;
    sub_w(0, CLR_ALL);

    case_status();
    case_vsy();
    case_s3d();

    line_mask();
    sub_w(0, CLR_ALL);
    bda()[S_MODE] = 0;
    mmio_off();
    crtc_w(0x32, cr32); crtc_w(0x11, cr11);
    crtc_w(0x66, cr66); crtc_w(0x40, cr40);
}

int main(void)
{
    unsigned char m0, s0, cr11, cr32, cr66, pin;
    unsigned long saved = 0;
    volatile unsigned int __far *s = bda();
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); ir_w(0x3C4, 0x08, 0x06);
    m0 = in_byte(0x21); s0 = in_byte(0xA1);
    s[S_MODE] = 0; s[S_ENB] = 0; s[S_NIRQ] = 0; s[S_NOWN] = 0; s[S_IRQ] = 0;

    /* PCI: INTA (3Dh = 01, 16994) and the POST routing in 3Ch (16971-16972) */
    g_irq_ok = 0;
    if (!pci_find_vga()) { r_fail("pci_find"); say("no vendor 5333\n"); }
    else {
        g_irq = pci_r8(0x3C); pin = (unsigned char)pci_r8(0x3D);
        say(TAG); say("pci dev="); dec((unsigned int)(pci_addr >> 11) & 31u);
        say(" 3C="); hex(g_irq, 2); say(" 3D="); hex(pin, 2); emit('\n');
        if (pin == 0x01) r_pass("pci_pin_inta");
        else { r_fail("pci_pin_inta"); say("3D="); hex(pin, 2); emit('\n'); }
        if (g_irq == 0u || g_irq > 15u || g_irq == 2u) {
            r_fail("irq_line"); say("no IRQ routed 3C="); hex(g_irq, 2); emit('\n');
        } else {
            r_pass("irq_line");
            g_irq_ok = 1;
        }
    }
    if (g_irq_ok) {
        g_vec = (unsigned char)(g_irq < 8u ? 0x08u + g_irq : 0x70u + g_irq - 8u);
        s[S_IRQ] = g_irq;
        line_mask();
        saved = install_ivt_cs(g_vec, (unsigned int)virq_isr);
        say(TAG); say("isr vec="); hex(g_vec, 2); emit('\n');
    }

    /* VGA mode phase: CR66_0 = 0 (5446-5447) */
    cr11 = crtc_r(0x11); cr32 = crtc_r(0x32); cr66 = crtc_r(0x66);
    say(TAG); say("vga CR11="); hex(cr11, 2); say(" CR32="); hex(cr32, 2);
    say(" CR66="); hex(cr66, 2); emit('\n');
    crtc_w(0x66, (unsigned char)(cr66 & ~0x01));
    case_vga();
    line_mask();
    crtc_w(0x32, cr32); crtc_w(0x11, cr11); crtc_w(0x66, cr66);

    case_enh();

    /* restore: line masked above; IVT, then both PIC masks as found */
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
