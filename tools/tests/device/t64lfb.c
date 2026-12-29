/*
 * tools/tests/device/t64lfb.c
 *
 * S3 Trio64 (86C764) 선형 주소 창(Linear Address Window) 적합성 스위트 —
 * ViRGE 스위트의 virgemix case_law64 · virgectl lfb_* 행의 Trio64 쌍둥이.
 *
 * 판정자는 스펙이다 — DB014-B (docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-
 * 1995-03.txt, 아래 숫자는 그 파일의 줄 번호).  에뮬레이터 출력은 결코 기준이
 * 아니다.  스펙이 값을 정하지 않거나 스스로 모순되면 그 행은 SILENT — 관측만 적는다.
 *
 * 행:  <id> PASS
 *      <id> FAIL <key=value ...>
 *      <id> SILENT <관측>
 *
 * 구성 (전부 실모드 — 픽스처 메뉴 4 = HIMEMX 만).  평면 32 비트 접근은 virgectl ·
 * virgemix 와 같은 unreal 모드: FS 에 4 GB 한도, 접근마다 IF=0 으로 다시 들어간다.
 * V86 이면 평면 행은 SILENT, 첫 접근의 #GP 는 임시 INT 0Dh 로 한 번 잡는다.
 *
 * VBE 0x101 (640x480x8, 카드 자신의 VBIOS — ini 가 video_bios = real) 뒤:
 *   CR38=48h / CR39=A5h 잠금 해제, CR40 b0 = 1 (Enhanced 레지스터 접근),
 *   4AE8 b0 = 1 · CR31 b3 = 1 — 선형 주소 «전에» Enhanced 모드 (5193-5195),
 *   4AE8 b5(MIO) = 0 · CR53 b4 = 0 (A0000 이 프레임버퍼),
 *   CR31 b0 = 1 · CR35 b3-0 = 0 · CR51 b3-2 = 0 — CR6A 가 A000 64K 페이지를 고른다
 *   (9677-9684, 9885-9892, 11190-11197).  VRAM 의 «참값» 은 이 A000 창으로 본다.
 *   CR5A b6-0 (주소 22-16) 은 0 으로 둔다 — 그래야 1M/2M/4M/64K 창이 모두 BAR0 의
 *   같은 바닥(31-23)에 선다 (표 10835-10847).  31-23 (CR59 · CR5A b7) 은 BAR0 와
 *   공유이므로 건드리지 않는다 (10850-10854 «read-modify-writes that do not change
 *   bits 31-23»).  선형 주소를 켜기 전 9AE8 b9 = 0 을 기다린다 (5201-5202).
 *
 *   law_bar0_alias    — CR59 · CR5A b7 = BAR0 31-23 (10850-10852, 12803-12805).
 *   lfb_off_dead      — CR58 b4 = 0 · 4AE8 b4 = 0 → BAR0 쓰기가 VRAM 에 닿지 않는다
 *                       (10800-10802, 11405-11409).  lfb_off_rd 는 SILENT (아래).
 *   lfb_cr58_on_rd/wr — CR58 b4 = 1, 크기 11 (4 MB) → BAR0+off = VRAM off
 *                       (10785-10802, 5197-5205).
 *   law_a000_dark_4m  — 같은 상태에서 A000 쓰기가 VRAM 에 닿지 않는다 (10804-10806:
 *                       예외는 64K + CR31 b0 + 바닥 A000 셋 다).
 *   lfb_4ae8_on_rd/wr — CR58 b4 = 0, 4AE8 b4 = 1 → 같은 결과 (11409 «ORed with bit 4
 *                       of CR58 and is equivalent to it», 5201-5202 «bit 4 of CR58 or
 *                       bit 4 of 4AE8H»).
 *   law64_*           — CR58 크기 00 (64K) + b4 = 1 + CR31 b0 = 1 → CR6A b5-0 가 BAR0
 *                       자리의 64K 페이지를 고른다 (10856-10858, 11195-11197, 5206-5210),
 *                       그리고 바닥 ≠ A000 이니 A000 은 꺼진다 (10804-10806).
 *
 * 스펙 모순·공백 (SILENT 로만 다룬다):
 *   - 꺼진 창의 «읽기 값»: 어디에도 없다 → lfb_off_rd SILENT.
 *   - 64K 창 «위» (바닥+64K) 의 디코드: CR59-5A 표는 64K 창이 주소 31-16 을 다
 *     비교한다고만 하고, BAR0 는 22-4 를 «Reserved» 라 해 PCI 크기 탐침으로는 8 MB 를
 *     주장한다(12821-12823) — 그 사이 주소가 무엇을 내는지 침묵 → law64_beyond SILENT.
 *   - CR6A b5-0 의 비트 이름 «upper 6 bits (19-14) of the CPU base address» (11191) ↔
 *     같은 문단 «64K pages» · «4 MBytes» (11191-11192) 와 §13.1 «64K bank» (5208):
 *     6 비트 × 16K 로는 4 MB 가 안 된다.  CR35 도 «bits 17-14 … in 64 KByte units»
 *     (9886-9887) 로 같은 모순.  판정은 다수 서술(64K 페이지)로 한다.
 *   - 4AE8 b4 를 켰을 때 CR58 b4 가 1 로 «읽히는가»: «equivalent» 는 기능 등가일 뿐
 *     되읽기를 말하지 않는다 → 관측만 정보 줄에 적는다(행 아님).
 *   - 64K 창을 바닥 A000 에 두는 예외(10804-10806)는 CR59 = 00 이 BAR0 31-24 를 0 으로
 *     옮겨야 해서(10850-10854 가 금한다) 시험하지 않는다.
 *
 *   tools/verify-vga.sh t64lfb          (양축)
 *   tools/verify-vga.sh --ours t64lfb   (우리 축만)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[T64LFB] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

unsigned char g_sink;
unsigned long g_sinkl;

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[4096];          /* replayed on the text screen at the end */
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

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }

static void want32(const char *id, unsigned long got, unsigned long want)
{
    if (got == want) { r_pass(id); return; }
    r_fail(id); kv("got", got, 8); kv("want", want, 8); emit('\n');
}

/* ------------------------------------------------------------ VGA / CRTC */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }

/* ------------------------------------------------------------ 32-bit access
 * (virgectl / virgemix) PCI mechanism #1 and flat unreal-mode access. */

unsigned long g_v32;
unsigned long g_fa;                     /* flat address */
unsigned char g_gdt[16] = { 0, 0, 0, 0, 0, 0, 0, 0,
                            0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 };   /* 8: data, base 0, 4 GB */
unsigned char g_gdtr[6];
unsigned char g_gdtr_save[6];

extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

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
extern void gdtr_save(void);
#pragma aux gdtr_save = "sgdt fword ptr g_gdtr_save" modify exact [];
extern void gdtr_restore(void);
#pragma aux gdtr_restore = "lgdt fword ptr g_gdtr_save" modify exact [];
extern unsigned int get_msw(void);
#pragma aux get_msw = "smsw ax" value [ax] modify exact [ax];

/* INT 0Dh stub for the one probe access (virgectl): IP += 5, flag, IRET. */
static unsigned char gp_stub[15] = {
    0x55, 0x8B, 0xEC,
    0x83, 0x46, 0x02, 0x05,
    0x2E, 0xC6, 0x06, 0x00, 0x00, 0x01,
    0x5D, 0xCF
};
static volatile unsigned char g_gp;

static unsigned long fl_r(unsigned long a)
{ g_fa = a; irq_off(); flat_ld(); irq_on(); return g_v32; }
static void fl_w(unsigned long a, unsigned long v)
{ g_fa = a; g_v32 = v; irq_off(); flat_st(); irq_on(); }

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
    g_gp = 0;
    g_fa = probe;
    irq_off();
    old = *iv;
    *iv = ((unsigned long)read_ds() << 16) | (unsigned int)gp_stub;
    flat_ld();
    *iv = old;
    irq_on();
    return g_gp ? "gp" : 0;
}

static unsigned long pci_addr;
static unsigned long pci_r32(unsigned int off)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); return g_v32;
}
static int pci_find_vga(void)
{
    unsigned int dev;
    for (dev = 0; dev < 32u; dev++) {
        pci_addr = 0x80000000UL | ((unsigned long)dev << 11);
        if ((pci_r32(0) & 0xFFFFUL) == 0x5333UL) return 1;
    }
    pci_addr = 0;
    return 0;
}

/* ------------------------------------------------------- framebuffer (A000)
 * 64 KB window paged by CR6A (CR31 b0 = 1, 9677-9684, 11190-11194).  Valid
 * only while linear addressing does not darken A000 (10804-10806). */

static unsigned int g_page = 0xFFFFu;
static unsigned char __far *fbp(unsigned long a)
{
    unsigned int pg = (unsigned int)(a >> 16) & 0x3Fu;
    if (pg != g_page) { crtc_w(0x6A, (unsigned char)pg); g_page = pg; }
    return (unsigned char __far *)MK_FP(0xA000, (unsigned int)(a & 0xFFFFUL));
}
/* dword at a (a must not cross a 64 KB page) */
static unsigned long vr32(unsigned long a) { return *(unsigned long __far *)fbp(a); }
static void vw32(unsigned long a, unsigned long v) { *(unsigned long __far *)fbp(a) = v; }

/* ------------------------------------------------------------ registers */

#define P_ADVFN  0x4AE8u                /* ADVFUNC_CNTL (11380-11409) */
#define P_GPSTAT 0x9AE8u                /* GP_STAT read */

static unsigned char sv31, sv35, sv40, sv51, sv53, sv58, sv59, sv5a, sv6a;
static unsigned int sv_adv;
static unsigned int adv_base;           /* 4AE8 with b0 = 1, b4 = b5 = 0 */
static unsigned long law_base;          /* CR59-5A window position with b22-16 = 0 */

/* CR58: LAW-SIZE b1-0 (10785-10789) and ENB LA b4 (10800-10802); b3 / b7 kept */
static void la_set(unsigned char v) { crtc_w(0x58, (unsigned char)((sv58 & ~0x13) | v)); }
static void adv_la(int on) { out_word(P_ADVFN, adv_base | (on ? 0x10u : 0u)); }

/* GP_STAT b9 = 0 before linear addressing is enabled (5201-5202); bounded. */
static void ge_idle(void)
{
    unsigned int t = 0;
    while ((in_word(P_GPSTAT) & 0x0200u) && ++t != 0u) ;
}

static void lfb_enter(void)
{
    sv31 = crtc_r(0x31); sv35 = crtc_r(0x35); sv40 = crtc_r(0x40); sv51 = crtc_r(0x51);
    sv53 = crtc_r(0x53); sv58 = crtc_r(0x58); sv59 = crtc_r(0x59); sv5a = crtc_r(0x5A);
    sv6a = crtc_r(0x6A);
    crtc_w(0x40, (unsigned char)(sv40 | 0x01));        /* Enhanced registers (x2E8) */
    sv_adv = in_word(P_ADVFN);
    adv_base = ((sv_adv | 0x01u) & ~0x30u) & 0x00FFu;  /* ENS EHFC on, LA / MIO off */
    out_word(P_ADVFN, adv_base);
    crtc_w(0x31, (unsigned char)(sv31 | 0x09));        /* CPUA BASE + ENH MAP */
    crtc_w(0x35, (unsigned char)(sv35 & 0xF0));
    crtc_w(0x51, (unsigned char)(sv51 & 0xF3));
    crtc_w(0x53, (unsigned char)(sv53 & ~0x10));       /* no MMIO window at A0000 */
    la_set(0x00);
    crtc_w(0x5A, (unsigned char)(sv5a & 0x80));        /* b22-16 = 0, b23 kept */
    law_base = ((unsigned long)sv59 << 24) | ((unsigned long)(sv5a & 0x80) << 16);
    g_page = 0xFFFFu;
    ge_idle();
    say(TAG); kv("cr31", sv31, 2); kv("cr35", sv35, 2); kv("cr40", sv40, 2);
    kv("cr51", sv51, 2); kv("cr53", sv53, 2); kv("cr58", sv58, 2); kv("cr59", sv59, 2);
    kv("cr5a", sv5a, 2); kv("cr6a", sv6a, 2); kv("4ae8", sv_adv, 4); emit('\n');
}
static void lfb_leave(void)
{
    la_set(0x00);
    out_word(P_ADVFN, sv_adv & 0x00FFu);
    crtc_w(0x5A, sv5a); crtc_w(0x58, sv58); crtc_w(0x53, sv53);
    crtc_w(0x6A, sv6a); crtc_w(0x51, sv51); crtc_w(0x35, sv35); crtc_w(0x31, sv31);
    crtc_w(0x40, sv40);
    g_page = 0xFFFFu;
}

/* ------------------------------------------------------------ cases */

static unsigned long bar0;

/* CR59 + CR5A b7 = BAR0 31-23 (10850-10852; 12803-12805 «Bit 23 maps to bit 7 of
 * CR5A and bits [31:24] map to bits 7-0 of CR59»). */
static void case_alias(void)
{
    unsigned long cr = ((unsigned long)sv59 << 24) | ((unsigned long)(sv5a & 0x80) << 16);
    want32("law_bar0_alias", cr, bar0 & 0xFF800000UL);
}

#define X_OFF 0x0B1230UL                /* past the 640x480 screen, page 0x0B */
#define Y_OFF 0x003450UL

static void case_lfb(void)
{
    unsigned long r, adv_rb, c58_rb;

    /* disabled (10800-10802 «0 = Disable», 11406): BAR0 write must not land */
    vw32(X_OFF, 0x11223344UL);
    la_set(0x03);                       /* 4 MB, ENB LA = 0 */
    fl_w(law_base + X_OFF, 0xDEADBEEFUL);
    r = fl_r(law_base + X_OFF);
    la_set(0x00);
    want32("lfb_off_dead", vr32(X_OFF), 0x11223344UL);
    r_silent("lfb_off_rd"); kv("got", r, 8); kv("vram", 0x11223344UL, 8);
    say("(read value of a disabled window unspecified)\n");
    vw32(X_OFF, 0x11223344UL);

    /* CR58 b4 = 1, 4 MB (10785-10802, 5197-5205) */
    ge_idle(); la_set(0x13);
    r = fl_r(law_base + X_OFF);
    la_set(0x00);
    want32("lfb_cr58_on_rd", r, 0x11223344UL);
    ge_idle(); la_set(0x13);
    fl_w(law_base + X_OFF, 0x55667788UL);
    la_set(0x00);
    want32("lfb_cr58_on_wr", vr32(X_OFF), 0x55667788UL);

    /* same state: A000 dark — the exception needs a 64K window (10804-10806) */
    vw32(Y_OFF, 0x34503450UL);
    ge_idle(); la_set(0x13);
    vw32(Y_OFF, 0xCAFEF00DUL);
    la_set(0x00);
    want32("law_a000_dark_4m", vr32(Y_OFF), 0x34503450UL);
    vw32(Y_OFF, 0x34503450UL);

    /* 4AE8 b4 alone (11405-11409 «ORed with bit 4 of CR58 and is equivalent to it») */
    vw32(X_OFF, 0x99AABBCCUL);
    la_set(0x03);
    ge_idle(); adv_la(1);
    r = fl_r(law_base + X_OFF);
    c58_rb = crtc_r(0x58); adv_rb = in_word(P_ADVFN);
    adv_la(0);
    want32("lfb_4ae8_on_rd", r, 0x99AABBCCUL);
    ge_idle(); adv_la(1);
    fl_w(law_base + X_OFF, 0x13579BDFUL);
    adv_la(0);
    la_set(0x00);
    want32("lfb_4ae8_on_wr", vr32(X_OFF), 0x13579BDFUL);
    say(TAG); say("info 4ae8_la_on: "); kv("cr58_rb", c58_rb, 2); kv("4ae8_rb", adv_rb, 4);
    say("(CR58 b4 read-back under 4AE8 b4 not specified)\n");
}

/* 64 KB window at CR59-5A ≠ A0000 (CR58 b1-0 = 00, b4 = 1) with CR31 b0 = 1:
 * CR6A b5-0 selects the 64 KB page seen there (10856-10858, 11195-11197,
 * 5206-5210), and A000-AFFF is not accessed (10804-10806: base ≠ A000). */
static void case_law64(void)
{
    unsigned long r, rb;
    vw32(0x31230UL, 0x3A3B3C3DUL);
    vw32(0x01230UL, 0x0A0B0C0DUL);
    vw32(0x52340UL, 0x50515253UL);
    vw32(0x02340UL, 0x00010203UL);
    vw32(0x03450UL, 0x34503450UL);

    ge_idle(); la_set(0x10);
    crtc_w(0x6A, 3); g_page = 3;
    r = fl_r(law_base + 0x1230UL);
    crtc_w(0x6A, 0); g_page = 0;
    rb = fl_r(law_base + 0x1230UL);
    crtc_w(0x6A, 5); g_page = 5;
    fl_w(law_base + 0x2340UL, 0x5A5AA5A5UL);
    vw32(0x03450UL, 0xDEADBEEFUL);       /* page 0 through A000 — must not land */
    g_sinkl = fl_r(law_base + 0x10000UL + 0x1230UL);
    la_set(0x00);

    want32("law64_page3_rd", r, 0x3A3B3C3DUL);
    want32("law64_page0_rd", rb, 0x0A0B0C0DUL);
    want32("law64_page5_wr", vr32(0x52340UL), 0x5A5AA5A5UL);
    want32("law64_wr_not_page0", vr32(0x02340UL), 0x00010203UL);
    want32("law64_a000_dark", vr32(0x03450UL), 0x34503450UL);
    r_silent("law64_beyond"); kv("base_10000_rd", g_sinkl, 8);
    say("(decode above a 64 KB window unspecified; BAR0 22-4 reserved = 8 MB claim)\n");
}

static void silent_all(const char *why)
{
    static const char *const ids[] = {
        "law_bar0_alias", "lfb_off_dead", "lfb_off_rd", "lfb_cr58_on_rd", "lfb_cr58_on_wr",
        "law_a000_dark_4m", "lfb_4ae8_on_rd", "lfb_4ae8_on_wr", "law64_page3_rd",
        "law64_page0_rd", "law64_page5_wr", "law64_wr_not_page0", "law64_a000_dark",
        "law64_beyond"
    };
    unsigned int i;
    for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        r_silent(ids[i]); say("(not run: "); say(why); say(")\n");
    }
}

/* ------------------------------------------------------------------ main */

int main(void)
{
    unsigned char k38, k39;
    unsigned int rc, i;
    const char *flat = 0;
    int gdt_saved = 0;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    k38 = crtc_r(0x38); k39 = crtc_r(0x39);
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5);
    say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); emit('\n');

    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) {
        say(TAG); kv("vbe_0101_rc", rc, 4); emit('\n');
        silent_all("VBE 0x101 failed");
    } else {
        crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5);
        if (!pci_find_vga()) flat = "no-pci";
        else {
            bar0 = pci_r32(0x10) & 0xFFFFFFF0UL;
            if (!(pci_r32(0x04) & 0x02UL)) flat = "pci-mem-off";
            else if (get_msw() & 1u) flat = "v86";
            else { gdtr_save(); gdt_saved = 1; flat = flat_init(bar0); }
        }
        lfb_enter();
        say(TAG); kv("bar0", bar0, 8); kv("law_base", law_base, 8);
        say("flat="); say(flat ? flat : "ok"); emit('\n');
        if (flat) silent_all(flat);
        else if (law_base < 0x100000UL) silent_all("CR59-5A not a high base");
        else {
            case_alias();
            case_lfb();
            case_law64();
        }
        lfb_leave();
    }

    if (gdt_saved) gdtr_restore();

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);

    int10_set_mode(0x03);
    crtc_w(0x39, k39); crtc_w(0x38, k38);
    for (i = 0; i < scr_n; i++) {
        if (scr[i] == '\n') dos_putch('\r');
        dos_putch(scr[i]);
    }
    halt_guest();
    return 0;
}
