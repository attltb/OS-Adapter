/*
 * tools/tests/device/virgerb.c
 *
 * ViRGE/DX READBACK conformance suite — first suite of the spec conformance
 * track (docs/device/CONFORMANCE-VIRGE-DX.md §테스트 계획).
 *
 * The judge is the SPEC, not an emulator.  Every register of the S3 ViRGE/DX
 * (86C375) is listed in virgerb_tab.h with the bits the data book defines as
 * read/write (`rw`) and the bits whose value it fixes (`ro_mask`/`ro_val`),
 * taken from DB019-B as amended by the ViRGE/DX & GX delta book.  For each
 * register this program:
 *   1. reads the current value (the state the real VBIOS left — defaults are
 *      not judged, POST has already changed them);
 *   2. checks the fixed bits;
 *   3. unless the write has side effects (F_NOWRITE), writes four patterns
 *      (0, all rw bits, 0x55…, 0xAA… masked to rw) with every non-rw bit kept
 *      at its current value, and checks that the rw bits read back;
 *   4. restores the original value.
 * One row per register goes to VGAREP.TXT (both axes — 86Box has no 0xE9
 * console) and to port 0xE9 (ours).
 *
 * Row:  <name> <space>:<idx> orig=<v> <VERDICT> [pat=<p> got=<r> want=<w>]
 *   PASS   — fixed bits right and every pattern read back
 *   FAIL   — first mismatch shown (fixed bits: pat=RO)
 *   RONLY  — F_NOWRITE: only the fixed bits were judged
 *   WO     — write-only, nothing to judge (coverage row)
 *   SILENT — the spec is silent/contradictory on this register; reported only
 *
 * Environment.  Text mode 3 is left as the VBIOS set it.  Extension registers
 * are unlocked first (CR38=48h, CR39=A5h, SR08=06h).  CR11 bit 7 (CR0-7 write
 * protect) and the CR33/CR35 lock bits are cleared for the duration and put
 * back at the end — a protected register is a lock test, not a readback one,
 * and the lock behaviour gets its own suite.  MMIO 0x8000-0xFFFF is reached
 * through the old-MMIO window (CR53 bit 4 maps it over A000:xxxx); the
 * framebuffer at A0000 is not used here.  CR40 bit 0 (enhanced registers) is
 * set for the run, as the spec requires before any S3d register access.
 *
 *   tools/verify-vga.sh virgerb          (both axes)
 *   tools/verify-vga.sh --ours virgerb   (ours only)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"
#include "virgerb_tab.h"

#define TAG "[VIRGERB] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

/* ---- streaming report (same shape as vgafuzz: one row at a time) ---- */
static char line[160];
static unsigned int line_n;
static unsigned int rep_h;

static void emit(char c)
{
    if (line_n < sizeof line - 1) line[line_n++] = c;
    log_char(c);
    if (c == '\n') {
        dos_putch('\r'); dos_putch(c);
        if (rep_h > 4u) dos_write(rep_h, line, line_n);
        line_n = 0;
    } else {
        dos_putch(c);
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

/* ---- indexed register helpers ---- */
static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }

/* Attribute controller: 3DA read resets the flip-flop.  Bit 5 (ENB PLT) is
 * kept set so the screen stays on while we poke — except for the palette
 * registers AR0-ARF, which DB019-B ATR_AD b5 says the CPU cannot access while
 * it is 1 (virgectl ar_pas_ar01 judges that); those go through b5 = 0 and the
 * display is re-enabled right after. */
static unsigned char ar_pas(unsigned char idx)
{ return (unsigned char)(idx < 0x10 ? idx : (idx | 0x20)); }
static unsigned char ar_r(unsigned char idx)
{
    unsigned char v;
    (void)in_byte(0x3DA);
    out_byte(0x3C0, ar_pas(idx));
    v = in_byte(0x3C1);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);
    return v;
}
static void ar_w(unsigned char idx, unsigned char v)
{
    (void)in_byte(0x3DA);
    out_byte(0x3C0, ar_pas(idx));
    out_byte(0x3C0, v);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);
}

/* ---- 32-bit accesses: MMIO through A000:off, PCI config mechanism #1 ----
 * Single 32-bit instructions on purpose (a C `unsigned long` store is two
 * 16-bit stores and the device sees halves — s3blit.c learned that).  Values
 * go through a global because Watcom will not pass a 32-bit register here. */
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

static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }

/* CR53 bits 4-3 = 10: old MMIO window over A000:8000-FFFF (bit 3 would pick the
 * new-MMIO-only mapping).  The VBIOS value is put back after each row. */
static unsigned char cr53_saved;
static void mmio_on(void)
{
    cr53_saved = crtc_r(0x53);
    crtc_w(0x53, (unsigned char)((cr53_saved & ~0x18) | 0x10));
}
static void mmio_off(void) { crtc_w(0x53, cr53_saved); }

static unsigned long mm_r(unsigned int off) { mm_ld(off); return g_v32; }
static void mm_w(unsigned int off, unsigned long v) { g_v32 = v; mm_st(off); }

static unsigned long pci_addr;     /* 0x80000000 | bus/dev/fn of the VGA function */

static unsigned long pci_r(unsigned int off, unsigned char width)
{
    unsigned long v;
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); v = g_v32 >> ((off & 3u) * 8u);
    if (width == 8)  v &= 0xFFUL;
    if (width == 16) v &= 0xFFFFUL;
    return v;
}
static void pci_w(unsigned int off, unsigned char width, unsigned long v)
{
    unsigned long cur, mask, sh = (off & 3u) * 8u;
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); cur = g_v32;
    mask = (width == 32) ? 0xFFFFFFFFUL : (width == 16) ? 0xFFFFUL : 0xFFUL;
    cur = (cur & ~(mask << sh)) | ((v & mask) << sh);
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    g_v32 = cur; pd_out(0xCFC);
}

static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        if ((pci_r(0, 16) == 0x5333u))
            return 1;
    }
    pci_addr = 0;
    return 0;
}

/* ---- one register: read / write through its space ---- */
static unsigned long rd(const rbent_t *e)
{
    switch (e->sp) {
    case SP_PORT: return in_byte((e->flags & F_RPORT) ? e->rport : e->idx);
    case SP_SR:   return ir_r(0x3C4, (unsigned char)e->idx);
    case SP_CR:   return ir_r(0x3D4, (unsigned char)e->idx);
    case SP_GR:   return ir_r(0x3CE, (unsigned char)e->idx);
    case SP_AR:   return ar_r((unsigned char)e->idx);
    case SP_MMIO: return mm_r(e->idx);
    case SP_PCI:  return pci_r(e->idx, e->width);
    }
    return 0;
}
static void wr(const rbent_t *e, unsigned long v)
{
    switch (e->sp) {
    case SP_PORT: out_byte(e->idx, (unsigned char)v); break;
    case SP_SR:   ir_w(0x3C4, (unsigned char)e->idx, (unsigned char)v); break;
    case SP_CR:   ir_w(0x3D4, (unsigned char)e->idx, (unsigned char)v); break;
    case SP_GR:   ir_w(0x3CE, (unsigned char)e->idx, (unsigned char)v); break;
    case SP_AR:   ar_w((unsigned char)e->idx, (unsigned char)v); break;
    case SP_MMIO: mm_w(e->idx, v); break;
    case SP_PCI:  pci_w(e->idx, e->width, v); break;
    }
}

static const char *const SPN[] = { "IO", "SR", "CR", "GR", "AR", "MM", "PCI" };

static unsigned int n_pass, n_fail, n_ronly, n_wo, n_silent;

static void row_head(const rbent_t *e, unsigned long orig)
{
    unsigned int d = (e->width == 32) ? 8u : (e->width == 16) ? 4u : 2u;
    say(e->name); emit(' ');
    say(SPN[e->sp]); emit(':'); hex(e->idx, (e->sp == SP_MMIO || e->sp == SP_PORT) ? 4u : 2u);
    say(" orig="); hex(orig, d);
}
static void row_fail(const rbent_t *e, const char *pat, unsigned long p,
                     unsigned long got, unsigned long want)
{
    unsigned int d = (e->width == 32) ? 8u : (e->width == 16) ? 4u : 2u;
    say(" FAIL pat="); if (pat) say(pat); else hex(p, d);
    say(" got="); hex(got, d); say(" want="); hex(want, d);
    emit('\n');
    n_fail++;
}

static void judge(const rbent_t *e)
{
    static const unsigned long PATS[4] = { 0UL, 0xFFFFFFFFUL, 0x55555555UL, 0xAAAAAAAAUL };
    unsigned long wmask = (e->width == 32) ? 0xFFFFFFFFUL : (e->width == 16) ? 0xFFFFUL : 0xFFUL;
    unsigned long orig, r, p, v;
    unsigned int i;

    if (e->sp == SP_PCI && !pci_addr) { say(e->name); say(" PCI SKIP (no VGA function)\n"); return; }
    if (e->sp == SP_MMIO) mmio_on();

    if (e->flags & F_WO) {
        say(e->name); say(" WO\n"); n_wo++;
        if (e->sp == SP_MMIO) mmio_off();
        return;
    }
    orig = rd(e) & wmask;
    row_head(e, orig);

    if (e->flags & F_SILENT) {
        say(" SILENT\n"); n_silent++;
        if (e->sp == SP_MMIO) mmio_off();
        return;
    }
    if ((orig & e->ro_mask) != (e->ro_val & e->ro_mask)) {
        row_fail(e, "RO", 0, orig & e->ro_mask, e->ro_val & e->ro_mask);
        if (e->sp == SP_MMIO) mmio_off();
        return;
    }
    if ((e->flags & F_NOWRITE) || !(e->rw & wmask)) {
        say(" RONLY\n"); n_ronly++;
        if (e->sp == SP_MMIO) mmio_off();
        return;
    }
    for (i = 0; i < 4u; i++) {
        p = PATS[i] & e->rw & wmask;
        v = (orig & ~e->rw & wmask) | p;
        wr(e, v);
        r = rd(e) & wmask;
        if ((r & e->rw) != p || (r & e->ro_mask) != (e->ro_val & e->ro_mask)) {
            wr(e, orig);
            row_fail(e, 0, v, r, (r & ~e->rw & ~e->ro_mask) | p | (e->ro_val & e->ro_mask));
            if (e->sp == SP_MMIO) mmio_off();
            return;
        }
    }
    wr(e, orig);
    say(" PASS\n"); n_pass++;
    if (e->sp == SP_MMIO) mmio_off();
}

int main(void)
{
    unsigned char cr11, cr33, cr35, cr40;
    unsigned int i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin n="); dec((unsigned int)VIRGERB_N); emit('\n');

    /* unlock S3 extensions */
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); ir_w(0x3C4, 0x08, 0x06);
    /* lift the write protections for the duration (restored below) */
    cr11 = crtc_r(0x11); crtc_w(0x11, (unsigned char)(cr11 & 0x7F));
    cr33 = crtc_r(0x33); crtc_w(0x33, (unsigned char)(cr33 & ~0x52));  /* b1 VDE, b4 DAC, b6 palette */
    cr35 = crtc_r(0x35); crtc_w(0x35, (unsigned char)(cr35 & ~0x30));  /* b4/b5 timing locks */
    cr40 = crtc_r(0x40); crtc_w(0x40, (unsigned char)(cr40 | 0x01));   /* b0: enhanced (S3d) registers on */

    if (!pci_find_vga()) say("[VIRGERB] no PCI function with vendor 5333 — PCI rows skipped\n");

    for (i = 0; i < VIRGERB_N; i++)
        judge(&virgerb_tab[i]);

    crtc_w(0x40, cr40); crtc_w(0x35, cr35); crtc_w(0x33, cr33); crtc_w(0x11, cr11);

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" ronly="); dec(n_ronly); say(" wo="); dec(n_wo); say(" silent="); dec(n_silent);
    emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);
    halt_guest();
    return 0;
}
