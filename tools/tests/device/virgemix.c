/*
 * tools/tests/device/virgemix.c
 *
 * ViRGE/DX «잔여 항목» 적합성 스위트 ⑧ — 스펙 적합성 트랙의 여덟 번째 스위트
 * (docs/device/CONFORMANCE-VIRGE-DX.md 부 A 요약 «게스트 영향 순 상위 10 공백»
 * 3-6 의 【부분】 잔여분과 10 «표준 VGA 되읽기 잔오차», 그리고 ② virge2d 의
 * 16/24 bpp 확장).  앞 스위트(virgerb·virgectl·virge2d)가 닫지 못한 것만 본다.
 *
 * 판정자는 스펙이다 — DB019-B (docs/ref/datasheets/S3-DB019-B-ViRGE-1996-08.txt,
 * 아래 숫자는 그 파일의 줄 번호) 에 ViRGE/DX·GX 델타(S3-ViRGE-DX-GX-1997-04-
 * delta.txt, «델타 NNNN») 가 우선한다.  에뮬레이터 출력은 결코 기준이 아니다.
 * 스펙이 값을 정하지 않거나 스스로 모순되면 그 행은 SILENT — 관측만 적는다.
 *
 * 행:  <id> PASS
 *      <id> FAIL <key=value ...>
 *      <id> SILENT <관측>
 *      (2D 행 꼬리 " TMO" = 엔진이 idle 을 보고하지 않아 리셋했다)
 *
 * 구성 (전부 실모드 — 픽스처 메뉴 4 = HIMEMX 만.  평면 32 비트 접근은 virgectl
 * 과 같은 unreal 모드: FS 에 4 GB 한도, 접근마다 IF=0 으로 다시 들어간다.  V86
 * 이면 평면 행은 SILENT, 첫 접근의 #GP 는 임시 INT 0Dh 로 한 번 잡는다).
 *
 *  A. 텍스트 모드 3 (VBIOS 가 둔 그대로) — 표준 VGA 되읽기 잔여:
 *     3C0 읽기 = 인덱스(AFF 와 무관) · 3C0/3C1 읽기는 AFF 를 뒤집지 않는다
 *     (9096-9101) · 3DA b5-4 = AR12 b5-4 가 고른 색 출력 둘(9300-9310, 7646-7650,
 *     표시 구간 표본만 판정) · SR0 b1-0 무기능(7742-7748: SR1-SR4 불변) ·
 *     SRA b5/b6 되읽기(9618-9632) · SILENT: CR5D b1(HDE 8)의 3DA b0 효과,
 *     SR10/SR11 MCLK 값(전원값 45 MHz 9744-9749 은 POST 가 덮을 수 있다).
 *  B. VBE 0x101 (640x480x8, CR6A 페이지 A0000 64K 창) —
 *     CR66 b1 리셋 ≡ MM8504 b15-14=10 (11442, 15699 «same effect») — 두 경로의
 *     관측 묶음이 같아야 한다; 리셋이 «무엇을» 지우는지는 책이 말하지 않아 SILENT.
 *     CR66 b0 OR MM850C b0 (11428, 15721): MM850C b0 만으로 엔진이 돈다; 둘 다 0
 *     은 SILENT (그동안 메모리 사상 자체가 바뀔 수 있어 VRAM 을 읽을 길이 없다).
 *     옛 64K 선형 창을 A0000 이 아닌 곳(BAR0)에: CR6A 페이지(11262-11264, 5871-
 *     5875) · A000 접근 끔(11206-11208).
 *     빅엔디안: 선형(CR53 b2-1 · b6, 11036-11040 · 11066-11068 · 5880-5893) ·
 *     레지스터(CR54, 11083-11093) · 이미지 쓰기(CR61 b6-5, 11365-11369) —
 *     빅엔디안 공간 = 표 15-1 오프셋 + 0x2000000 (5837-5839).
 *  C. VBE 0x111 / 0x112 — S3d 2D 를 16 bpp / 24 bpp (DEST FORMAT 001/010,
 *     12296-12300) 로: 채우기 · 화면 BitBLT · 모노/컬러 패턴(11846-11862) ·
 *     CPU 모노 확장(투명 포함) · CPU 컬러 이미지 · (16 bpp) 투명 색 비교(12219).
 *     좌표·폭은 픽셀, 베이스·스트라이드는 바이트(12457-12529, 11879-12032).
 *     24 bpp 행은 VBIOS 0x112 가 24 bpp 가 아니면 SILENT.
 *
 * 스펙 모순·공백 (SILENT 로만 다룬다):
 *   - CR66 b1 범위: 본문 «S3D Engine and memory controller»(11440) ↔ 표
 *     «S3D Engine»(17969).  리셋의 관측 효과(상태·레지스터·대기 명령)는 어디에도 없다.
 *   - 64K 창 위치: §15.2.1 «CR59-5A = 000AH» 로 실모드 A0000(5871-5873) ↔ CR59-5A 는
 *     BAR0 31-16 과 공유(11252-11253) ↔ BAR0 본문 «25-4 return 0»(16931-16938, 64 MB
 *     정렬).  그래서 기준은 CR59-5A 가 «읽히는» 값(= BAR0)이다.
 *   - CR53 b2-1 이 작은엔디안 공간에도 걸리는가(11036 «linear addressing only» ↔
 *     5892 «When big endian addressing is used»); b6 니블 스왑은 빅엔디안 조건이 없다
 *     (11068).  판정은 두 읽기가 합의하는 빅엔디안 공간에서만, 작은엔디안은 SILENT.
 *   - 3DA b0 은 «retrace» 구간(7630) — 표시 끝(CR1, 8020)과의 관계는 침묵 → CR5D b1 SILENT.
 *   - 컬러 패턴 «last pixel (8,8)»(11850) — 8x8 이면 (7,7).
 *   - CR61 비트 이름 «BIT ENDIAN»(11365) — 오기.
 *
 * ★우리 축의 예상 FAIL (소스 읽기 기준, 실행 전): 64K 창 페이지 3/5 · 쓰기가 페이지 0 에 ·
 *   A000 끔 · 빅엔디안 전부(창이 없다) · 3DA b5-4(읽을 때마다 00/11 토글) · SRA b5/b6
 *   (b7 만 저장).  3C0 인덱스 읽기·SR0 은 이미 S3 분기로 고쳐져 PASS 예상 — 카탈로그 10 은
 *   그만큼 낡았다.  86Box 도 3DA b5-4 를 토글로 근사한다(우리 주석) — 양축 FAIL 예상.
 *
 *   tools/verify-vga.sh virgemix          (양축)
 *   tools/verify-vga.sh --ours virgemix   (우리 축만)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGEMIX] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

/* AX=4F01h CX=mode ES:DI=buffer */
extern unsigned int vbe_mode_info(unsigned int mode, unsigned int seg, unsigned int off);
#pragma aux vbe_mode_info = "push es" "mov es, dx" "mov ax, 4F01h" "int 10h" "pop es" \
    parm [cx] [dx] [di] value [ax] modify [bx cx dx si di];

/* ★Watcom 은 volatile 포인터를 거쳐도 버려지는 읽기를 지운다 — 부작용 읽기는 여기에 담는다. */
unsigned char g_sink;
unsigned long g_sinkl;

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[6144];          /* replayed on the text screen at the end */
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

static unsigned int n_pass, n_fail, n_silent, n_tmo;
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
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }

/* SR1 b5 screen off, then let 3 HSYNCs pass (델타 2150-2153) — CR40 b0 / CR66 b0
 * are to be programmed only so (델타 2177-2179, 2191-2193). */
static unsigned char sr1_saved;
static void hsyncs(unsigned int n)
{
    unsigned int t = 0, e = 0, s, last = in_byte(0x3DA) & 1u;
    while (e < n * 2u && ++t != 0u) {
        s = in_byte(0x3DA) & 1u;
        if (s != last) e++;
        last = s;
    }
}
static void screen_off(void)
{
    sr1_saved = sr_r(0x01);
    sr_w(0x01, (unsigned char)(sr1_saved | 0x20));
    hsyncs(4);
}
static void screen_on(void) { sr_w(0x01, sr1_saved); }

/* AR access (virgectl): ar0_* with ENB PLT = 0 (palette CPU-accessible),
 * ar1_w with ENB PLT = 1 (display stays on; non-palette registers only). */
static unsigned char ar0_r(unsigned char i)
{ unsigned char v; g_sink = in_byte(0x3DA); out_byte(0x3C0, i); v = in_byte(0x3C1); g_sink = in_byte(0x3DA); return v; }
static void ar0_w(unsigned char i, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, i); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }
static unsigned char ar1_r(unsigned char i)
{ unsigned char v; g_sink = in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); v = in_byte(0x3C1); g_sink = in_byte(0x3DA); return v; }
static void ar1_w(unsigned char i, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }
static void pas_on(void) { g_sink = in_byte(0x3DA); out_byte(0x3C0, 0x20); g_sink = in_byte(0x3DA); }

/* ------------------------------------------------------------ 32-bit access
 * (virgectl) MMIO through the old window (one dword instruction), PCI
 * mechanism #1, flat unreal-mode access. */

unsigned long g_v32;
unsigned long g_fa;                     /* flat address */
unsigned char g_gdt[16] = { 0, 0, 0, 0, 0, 0, 0, 0,
                            0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 };   /* 8: data, base 0, 4 GB */
unsigned char g_gdtr[6];
unsigned char g_gdtr_save[6];

extern void mm_st(unsigned int seg, unsigned int off);
#pragma aux mm_st = "push es" "mov es, dx" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [dx] [bx] modify [ax];
extern void mm_ld(unsigned int seg, unsigned int off);
#pragma aux mm_ld = "push es" "mov es, dx" \
    "mov eax, es:[bx]" "mov g_v32, eax" "pop es" parm [dx] [bx] modify [ax];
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
 * 64 KB window paged by CR6A (CR31 b0 = 1, 11596-11612).  Valid only while
 * old MMIO is off and linear addressing does not darken A000. */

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

/* ------------------------------------------------------------ S3d MMIO
 * Old MMIO window, CR53 b4-3 = 10 (5768-5779), as virge2d. */

static unsigned char c53o;              /* CR53 of the current mode, MMIO off */
static void cr53x(unsigned char v) { crtc_w(0x53, (unsigned char)((c53o & ~0x7E) | v)); }
static void mmio_on(void) { cr53x(0x10); }
static void mmio_off(void) { cr53x(0x00); }
static unsigned long mm_r(unsigned int off) { mm_ld(0xA000, off); return g_v32; }
static void mm_w(unsigned int off, unsigned long v) { g_v32 = v; mm_st(0xA000, off); }

#define MM_SUBSYS 0x8504u
#define MM_ADVF   0x850Cu

static unsigned int g_tmo_case;
static unsigned long st_rd(void) { return mm_r(MM_SUBSYS); }
static unsigned int fifo_free(unsigned long st) { return (unsigned int)(st >> 8) & 0x1Fu; }
static void engine_reset(void)
{
    mm_w(MM_SUBSYS, 0x8000UL);          /* 15-14 = 10 reset   (15693-15699) */
    mm_w(MM_SUBSYS, 0x4000UL);          /* 15-14 = 01 enable */
}
static void w32(unsigned int off, unsigned long v)
{
    unsigned int t = 0;
    while (fifo_free(st_rd()) == 0u)
        if (++t == 0u) { g_tmo_case = 1; break; }
    mm_w(off, v);
}
static void wait_idle(void)
{
    unsigned int t = 0;
    unsigned long st;
    for (;;) {
        st = st_rd();
        if ((st & 0x2000UL) && fifo_free(st) == 16u) return;   /* 15589-15598 */
        if (++t == 0u) break;
    }
    g_tmo_case = 1;
    engine_reset();
}

/* Table 19-1 (11775-11822) and CMD_SET (12262-12431), as virge2d */
#define R_PAT       0xA100u
#define R_SRC_BASE  0xA4D4u
#define R_DST_BASE  0xA4D8u
#define R_CLIP_LR   0xA4DCu
#define R_CLIP_TB   0xA4E0u
#define R_STRIDE    0xA4E4u
#define R_MPAT0     0xA4E8u
#define R_MPAT1     0xA4ECu
#define R_PAT_BG    0xA4F0u
#define R_PAT_FG    0xA4F4u
#define R_SRC_BG    0xA4F8u
#define R_SRC_FG    0xA4FCu
#define R_CMD       0xA500u
#define R_RWH       0xA504u
#define R_RSRC      0xA508u
#define R_RDEST     0xA50Cu
#define R_MASK      0x003FFFF8UL        /* SRC_BASE b21-3 (11879-11893) */

#define C_DE    0x00000020UL
#define C_MS    0x00000040UL
#define C_IDS   0x00000080UL
#define C_MP    0x00000100UL
#define C_TP    0x00000200UL
#define ITA(n)  ((unsigned long)(n) << 10)
#define ROP(r)  (((unsigned long)(r) & 0xFFUL) << 17)
#define C_XP    0x02000000UL
#define C_YP    0x04000000UL
#define CMD(n)  ((unsigned long)(n) << 27)
#define K_BLT   CMD(0)
#define K_FILL  CMD(2)
#define K_NOP   CMD(15)
#define XY(x, y) (((unsigned long)(x) << 16) | (unsigned long)(y))

/* current destination geometry */
static unsigned int g_bpp = 1;          /* bytes per pixel */
static unsigned int g_str = 640;        /* byte stride */
static unsigned long g_fmt;             /* DEST FORMAT << 2 (12296-12300) */
static unsigned long g_pxm = 0xFFUL;    /* pixel value mask */
#define FD (C_DE | C_XP | C_YP | g_fmt)

static void setup(void)
{
    w32(R_CMD, K_NOP);                  /* disarm autoexecute (12286-12287) */
    w32(R_SRC_BASE, 0);
    w32(R_DST_BASE, 0);
    w32(R_CLIP_LR, XY(0, 639));
    w32(R_CLIP_TB, XY(0, 479));
    w32(R_STRIDE, XY(g_str, g_str));
    w32(R_MPAT0, 0xFFFFFFFFUL);
    w32(R_MPAT1, 0xFFFFFFFFUL);
}
static void rect(unsigned long cmd, unsigned int dx, unsigned int dy,
                 unsigned int w, unsigned int h, unsigned int sx, unsigned int sy)
{
    w32(R_RWH, XY(w - 1u, h));          /* 12457-12465 */
    w32(R_RSRC, XY(sx, sy));
    w32(R_RDEST, XY(dx, dy));
    w32(R_CMD, cmd);
}

/* ------------------------------------------------------------ pixels */

static unsigned long px_addr(unsigned int x, unsigned int y)
{ return (unsigned long)y * g_str + (unsigned long)x * g_bpp; }
static unsigned long px_rd(unsigned int x, unsigned int y)
{
    unsigned long a = px_addr(x, y), v = 0;
    unsigned int i;
    for (i = 0; i < g_bpp; i++) v |= (unsigned long)*fbp(a + i) << (8u * i);
    return v;
}
static void px_wr(unsigned int x, unsigned int y, unsigned long v)
{
    unsigned long a = px_addr(x, y);
    unsigned int i;
    for (i = 0; i < g_bpp; i++) *fbp(a + i) = (unsigned char)(v >> (8u * i));
}
/* destination prefill D(x,y): non-linear in x, y and every byte */
static unsigned long dv(unsigned int x, unsigned int y)
{
    unsigned long v = (unsigned long)x * 0x9E37UL + (unsigned long)y * 0x7F4A1UL +
                      ((unsigned long)(x ^ y) << 11) + 0x5A3C1UL;
    v ^= v >> 7;
    return v & g_pxm;
}
static void prefill(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) px_wr(x, y, dv(x, y));
}

/* Appendix A (17030-17236): bit i of the code = result for i = P<<2|S<<1|D */
static unsigned long rop3(unsigned char rop, unsigned long p, unsigned long s, unsigned long d)
{
    unsigned long r = 0;
    unsigned int i;
    for (i = 0; i < 8u; i++)
        if (rop & (1u << i))
            r |= ((i & 4u) ? p : ~p) & ((i & 2u) ? s : ~s) & ((i & 1u) ? d : ~d);
    return r & g_pxm;
}

typedef unsigned long (*wantfn)(unsigned int x, unsigned int y);
#define DC 0xFFFFFFFFUL

static unsigned int f_x, f_y;
static unsigned long f_got, f_want;
static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h, wantfn f)
{
    unsigned int x, y, n = 0;
    unsigned long want, got;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            want = f(x, y);
            if (want == DC) continue;
            got = px_rd(x, y);
            if (got != want) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                n++;
            }
        }
    return n;
}
static const char *g_pfx = "";
static void verdict(const char *id, unsigned int n)
{
    say(g_pfx); say(id);
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(f_x); say(" y="); dec(f_y);
        say(" got="); hex(f_got, g_bpp * 2u); say(" want="); hex(f_want, g_bpp * 2u);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
    emit('\n');
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h, wantfn f)
{ verdict(id, scan(x0, y0, w, h, f)); }

static void cbegin(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    prefill(x0, y0, w, h);
    g_tmo_case = 0;
    mmio_on();
    setup();
}
static void cend(void) { wait_idle(); mmio_off(); }

/* per-case parameters */
static unsigned int g_x0, g_y0, g_w, g_h;
static int g_ox, g_oy;
static unsigned long g_col, g_fg, g_bg, g_key;
static unsigned char g_rop;
static unsigned int g_tp, g_mono;

static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }
static unsigned long want_same(unsigned int x, unsigned int y) { return dv(x, y); }
static unsigned long want_fill(unsigned int x, unsigned int y)
{ return in_rect(x, y) ? rop3(g_rop, g_col, 0, dv(x, y)) : dv(x, y); }
static unsigned long want_copy(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dv(x, y);
    return rop3(g_rop, 0, dv((unsigned int)((int)x + g_ox), (unsigned int)((int)y + g_oy)), dv(x, y));
}

/* mono pattern (12036-12080, virge2d): byte i = line i, bit 7 leftmost */
static const unsigned char MP8[8] = { 0x80, 0x41, 0x23, 0x17, 0x0F, 0xF1, 0x3C, 0x06 };
static unsigned long mp_dw(unsigned int k)
{
    return MP8[k] | ((unsigned long)MP8[k + 1u] << 8) |
           ((unsigned long)MP8[k + 2u] << 16) | ((unsigned long)MP8[k + 3u] << 24);
}
static unsigned int mpbit(unsigned int px, unsigned int py)
{ return (MP8[py & 7u] >> (7u - (px & 7u))) & 1u; }
/* colour pattern pixel k = y*8+x (11846-11862) */
static unsigned long cpat(unsigned int k)
{
    unsigned long v = (unsigned long)k * 0x2F1B3UL + 0x51A7UL;
    v ^= v << 9;
    return v & g_pxm;
}
static unsigned long want_pat_mono(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dv(x, y);
    return mpbit(x - g_x0, y - g_y0) ? g_fg : g_bg;            /* ROP F0 = P */
}
static unsigned long want_pat_color(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dv(x, y);
    return cpat(((y - g_y0) & 7u) * 8u + ((x - g_x0) & 7u));
}
/* 64 pixels × g_bpp bytes, fully packed, pixel 0,0 in the low bytes of A100;
 * dword j = packed bytes 4j..4j+3 (11853-11862) */
static unsigned char cpat_byte(unsigned int b)
{ return (unsigned char)(cpat(b / g_bpp) >> (8u * (b % g_bpp))); }
static void pat_load(void)
{
    unsigned int j, n = 16u * g_bpp;
    for (j = 0; j < n; j++)
        w32(R_PAT + j * 4u, cpat_byte(j * 4u) | ((unsigned long)cpat_byte(j * 4u + 1u) << 8) |
                            ((unsigned long)cpat_byte(j * 4u + 2u) << 16) |
                            ((unsigned long)cpat_byte(j * 4u + 3u) << 24));
}

/* CPU image (virge2d): bytes in address order as little-endian dwords; ITA 10
 * = every line starts at the next dword (12357-12370). */
static unsigned char g_img[64];
static unsigned int g_ls[4];
static unsigned char imgb(unsigned int k) { return (unsigned char)(k * 0x3Bu + 0x11u); }
static unsigned int layout(unsigned int w, unsigned int h, unsigned int mono)
{
    unsigned int y, pos = 0, lb = mono ? (w + 7u) / 8u : w * g_bpp;
    for (y = 0; y < h; y++) {
        g_ls[y] = pos;
        pos += (lb + 3u) & ~3u;
    }
    return pos / 4u;
}
static void img_send(unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++)
        w32((i * 4u) & 0x7FFCu,
            g_img[i * 4u] | ((unsigned long)g_img[i * 4u + 1u] << 8) |
            ((unsigned long)g_img[i * 4u + 2u] << 16) | ((unsigned long)g_img[i * 4u + 3u] << 24));
}
static unsigned long img_px(unsigned int x, unsigned int y)
{
    unsigned int p = g_ls[y] + x * g_bpp, i;
    unsigned long v = 0;
    for (i = 0; i < g_bpp; i++) v |= (unsigned long)g_img[p + i] << (8u * i);
    return v;
}
static unsigned long want_img(unsigned int x, unsigned int y)
{
    unsigned int p;
    unsigned long c;
    if (!in_rect(x, y)) return dv(x, y);
    if (g_mono) {
        p = g_ls[y - g_y0] * 8u + (x - g_x0);
        if ((g_img[p >> 3] >> (7u - (p & 7u))) & 1u) return g_fg;
        return g_tp ? dv(x, y) : g_bg;            /* 12177-12179, 12340-12346 */
    }
    c = img_px(x - g_x0, y - g_y0);
    if (g_tp && c == g_key) return dv(x, y);      /* 12219-12222, 12346-12350 */
    return c;
}
static void img_case(const char *id)
{
    unsigned int n = layout(g_w, g_h, g_mono);
    cbegin(g_x0 - 2u, g_y0 - 1u, g_w + 4u, g_h + 2u);
    w32(R_SRC_FG, g_mono ? g_fg : (g_tp ? g_key : 0));
    w32(R_SRC_BG, g_bg);
    rect(K_BLT | FD | C_IDS | (g_mono ? C_MS : 0) | (g_tp ? C_TP : 0) | ITA(2) | ROP(0xCC),
         g_x0, g_y0, g_w, g_h, 0, 0);
    img_send(n);
    cend();
    judge(id, g_x0 - 2u, g_y0 - 1u, g_w + 4u, g_h + 2u, want_img);
}
static void geo(unsigned int x, unsigned int y, unsigned int w, unsigned int h)
{ g_x0 = x; g_y0 = y; g_w = w; g_h = h; }

/* ================================================================ A
 * Text mode 3 — standard VGA readback residuals (catalog 상위 10 공백 10). */

#define NSAMP 16000u

/* 3C0/3C1 reads with AFF = 1 (9096-9101): the index is read at 3C0, the data
 * at 3C1, and neither read toggles AFF — so the next 3C0 write is DATA. */
static void case_ar_aff(void)
{
    unsigned char o11 = ar1_r(0x11), nb = (unsigned char)(o11 ^ 0x2A), v1, v2, r;
    g_sink = in_byte(0x3DA);            /* AFF = index */
    out_byte(0x3C0, 0x31);              /* index 11h, ENB PLT = 1 → AFF = data */
    v1 = in_byte(0x3C0);
    v2 = in_byte(0x3C1);
    out_byte(0x3C0, nb);                /* still data: AR11 = nb */
    r = ar1_r(0x11);
    ar1_w(0x11, o11);
    if ((v1 & 0x3F) == 0x31) r_pass("ar_idx_rd_aff1");          /* b7-6 reserved */
    else { r_fail("ar_idx_rd_aff1"); kv("got", v1, 2); kv("want", 0x31, 2); say("(mask 3F)\n"); }
    if (v2 == o11) r_pass("ar_data_rd_aff1");
    else { r_fail("ar_data_rd_aff1"); kv("got", v2, 2); kv("want", o11, 2); emit('\n'); }
    if (r == nb) r_pass("ar_rd_no_toggle");
    else { r_fail("ar_rd_no_toggle"); kv("ar11", r, 2); kv("want", nb, 2); kv("orig", o11, 2); emit('\n'); }
}

/* 3DA b5-4 (7646-7650) = two of the eight attribute colour outputs chosen by
 * AR12 b5-4 (9300-9310).  Every attribute entry, AR11 and AR14 are set so the
 * output is C = 9Eh on every displayed pixel (text: P3-0 = entry b3-0, P5-4 =
 * entry b5-4 or AR14 b1-0 per AR10 b7, P7-6 = AR14 b3-2 — entry 1Eh and AR14
 * 09h give 9Eh either way).  Only samples with 3DA b0 = 0 («in the display
 * mode», 7627-7630) are judged: ≥ 98 % must carry the selected pair.
 *   C = 1001 1110: mux 00 → V2,V0 = 1,0;  01 → V5,V4 = 0,1;
 *                  10 → V3,V1 = 1,1;      11 → V7,V6 = 1,0. */
static void case_vdt_mux(void)
{
    static const char *const ID[4] = { "isr1_vdt_mux00", "isr1_vdt_mux01", "isr1_vdt_mux10", "isr1_vdt_mux11" };
    static const unsigned char EXP[4] = { 2, 1, 3, 2 };
    unsigned char pal[16], o11, o12, o14;
    unsigned int i, m, s, cnt[4], nd;
    for (i = 0; i < 16u; i++) pal[i] = ar0_r((unsigned char)i);
    o11 = ar0_r(0x11); o12 = ar0_r(0x12); o14 = ar0_r(0x14);
    for (i = 0; i < 16u; i++) ar0_w((unsigned char)i, 0x1E);
    ar0_w(0x11, 0x9E); ar0_w(0x14, 0x09);
    pas_on();
    for (m = 0; m < 4u; m++) {
        ar1_w(0x12, (unsigned char)((o12 & 0x0F) | (m << 4)));
        cnt[0] = cnt[1] = cnt[2] = cnt[3] = 0; nd = 0;
        for (i = 0; i < NSAMP; i++) {
            s = in_byte(0x3DA);
            if (!(s & 1u)) { cnt[(s >> 4) & 3u]++; nd++; }
        }
        if (nd < 64u) {
            r_silent(ID[m]); kd("display_samples", nd); say("(too few display-mode samples)\n");
        } else if ((unsigned long)cnt[EXP[m]] * 100UL >= (unsigned long)nd * 98UL) r_pass(ID[m]);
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

/* SR0 b0/b1 «no function for ViRGE» (7742-7748): asserting either VGA reset
 * must leave the sequencer registers alone. */
static void case_sr0(void)
{
    unsigned char o0 = sr_r(0x00), o[5], r[5];
    unsigned int i, bad = 0;
    for (i = 1; i < 5u; i++) o[i] = sr_r((unsigned char)i);
    sr_w(0x03, (unsigned char)(o[3] ^ 0x01));
    o[3] ^= 0x01;
    sr_w(0x00, 0x02);                   /* b0 = 0 */
    sr_w(0x00, 0x01);                   /* b1 = 0 */
    sr_w(0x00, (unsigned char)(o0 | 0x03));
    for (i = 1; i < 5u; i++) { r[i] = sr_r((unsigned char)i); if (r[i] != o[i]) bad = i; }
    sr_w(0x03, (unsigned char)(o[3] ^ 0x01));
    for (i = 1; i < 5u; i++) if (i != 3u && r[i] != o[i]) sr_w((unsigned char)i, o[i]);
    sr_w(0x00, o0);
    if (!bad) { r_pass("sr0_nofunc"); return; }
    r_fail("sr0_nofunc"); say("sr"); hex(bad, 1); emit(' ');
    kv("got", r[bad], 2); kv("want", o[bad], 2); emit('\n');
}

/* SRA b5 PD-NTRI / b6 P50 SEL are R/W (9618-9632).  b6 is only ever SET
 * (RAS1, the 4 MB setting); b7 (2 MCLK writes, memory timing) is not touched. */
static void case_sra(void)
{
    unsigned char o = sr_r(0x0A), r;
    sr_w(0x0A, (unsigned char)(o ^ 0x20)); r = sr_r(0x0A); sr_w(0x0A, o);
    if (((r ^ o) & 0x20) == 0x20) r_pass("sra_b5");
    else { r_fail("sra_b5"); kv("orig", o, 2); kv("wr", (unsigned char)(o ^ 0x20), 2); kv("got", r, 2); emit('\n'); }
    sr_w(0x0A, (unsigned char)(o | 0x40)); r = sr_r(0x0A); sr_w(0x0A, o);
    if (r & 0x40) r_pass("sra_b6");
    else { r_fail("sra_b6"); kv("orig", o, 2); kv("wr", (unsigned char)(o | 0x40), 2); kv("got", r, 2); emit('\n'); }
}

/* per-mille of 3DA reads with b0 = 1 */
static unsigned int dtm_pm(void)
{
    unsigned int i, n = 0;
    for (i = 0; i < NSAMP; i++) if (in_byte(0x3DA) & 1u) n++;
    return (unsigned int)((unsigned long)n * 1000UL / NSAMP);
}

/* SILENT: CR5D b1 = HDE bit 8 (11303, CR1 8020-8031).  3DA b0 is «horizontal
 * or vertical retrace» (7630), not display end, so its effect is not fixed.
 * SILENT: SR10/SR11 — power-on 45 MHz (9744-9749, 9769-9774), but the VBIOS
 * may have programmed MCLK; f = (M+2)/((N+2)·2^R) · fREF (§9 3613), fREF
 * taken as 14.318 MHz for the report only. */
static void case_silent_text(void)
{
    unsigned char o5d = crtc_r(0x5D), s10 = sr_r(0x10), s11 = sr_r(0x11);
    unsigned int a, b, n, r, m;
    crtc_w(0x5D, (unsigned char)(o5d & ~0x02)); a = dtm_pm();
    crtc_w(0x5D, (unsigned char)(o5d | 0x02));  b = dtm_pm();
    crtc_w(0x5D, o5d);
    r_silent("cr5d_hde8"); kv("cr1", crtc_r(0x01), 2); kv("cr0", crtc_r(0x00), 2);
    kd("dtm_pm_b1_0", a); kd("dtm_pm_b1_1", b);
    say("(3DA b0 = retrace 7630, display-end relation unspecified)\n");

    n = s10 & 0x1Fu; r = (s10 >> 5) & 3u; m = s11 & 0x7Fu;
    r_silent("sr10_11_mclk"); kv("sr10", s10, 2); kv("sr11", s11, 2);
    kd("khz_at_14318", (unsigned long)(m + 2u) * 14318UL / ((unsigned long)(n + 2u) << r));
    say("(power-on 45 MHz 9744; POST may reprogram)\n");
}

/* ================================================================ B
 * VBE 0x101 — engine reset / enhanced enable / 64K window / big endian. */

static unsigned long bar0;
static unsigned char cr58o, cr66o;
static unsigned long o850;

/* One reset experiment.  A CPU-source 8x2 colour BLT (4 dwords at ITA 10) is
 * started and given ONE dword, so it is pending; then the reset path is taken
 * (0 = MM8504 15-14 = 10, 1 = CR66 b1 = 1), both followed by the same release
 * (CR66 b1 = 0, MM8504 15-14 = 01).  Then the other 3 dwords are sent. */
static unsigned long rs_st0[2], rs_st1[2], rs_reg[2];
static unsigned int rs_in[2], rs_out[2], rs_tmo[2];
static unsigned char rs_c66[2];
static void reset_run(unsigned int path)
{
    unsigned int x0 = 400u + path * 24u, y0 = 100u, x, y;
    unsigned long d;
    cbegin(x0 - 2u, y0 - 1u, 12, 4);
    w32(R_SRC_BASE, 0x00012340UL);
    /* every image byte differs from the prefill under it: «drawn» is exact */
    for (x = 0; x < 16u; x++) g_img[x] = (unsigned char)(dv(x0 + (x & 7u), y0 + (x >> 3)) ^ 0x80u);
    rect(K_BLT | FD | C_IDS | ITA(2) | ROP(0xCC), x0, y0, 8, 2, 0, 0);
    img_send(1);
    rs_st0[path] = st_rd();
    if (path == 0) mm_w(MM_SUBSYS, 0x8000UL);
    else crtc_w(0x66, (unsigned char)(cr66o | 0x02));
    rs_c66[path] = crtc_r(0x66);
    crtc_w(0x66, cr66o);
    mm_w(MM_SUBSYS, 0x4000UL);
    rs_st1[path] = st_rd();
    for (x = 1; x < 4u; x++) {
        d = g_img[x * 4u] | ((unsigned long)g_img[x * 4u + 1u] << 8) |
            ((unsigned long)g_img[x * 4u + 2u] << 16) | ((unsigned long)g_img[x * 4u + 3u] << 24);
        w32((x * 4u) & 0x7FFCu, d);
    }
    wait_idle();
    rs_reg[path] = mm_r(R_SRC_BASE) & R_MASK;
    w32(R_CMD, K_NOP);
    mmio_off();
    rs_tmo[path] = g_tmo_case;
    rs_in[path] = rs_out[path] = 0;
    for (y = y0 - 1u; y < y0 + 3u; y++)
        for (x = x0 - 2u; x < x0 + 10u; x++) {
            if (x >= x0 && x < x0 + 8u && y >= y0 && y < y0 + 2u) {
                if (px_rd(x, y) == g_img[(y - y0) * 8u + (x - x0)]) rs_in[path]++;
            } else if (px_rd(x, y) != dv(x, y)) rs_out[path]++;
        }
}
static void reset_say(const char *id, unsigned int p)
{
    r_silent(id); kv("st_pending", (rs_st0[p] >> 8) & 0x3FUL, 2);
    kv("st_after", (rs_st1[p] >> 8) & 0x3FUL, 2); kv("src_base", rs_reg[p], 8);
    kd("drawn", rs_in[p]); kd("outside", rs_out[p]); kd("tmo", rs_tmo[p]);
    if (p) kv("cr66_while_set", rs_c66[p], 2);
    say("(effect of a reset unspecified 11440, 15693-15699)\n");
}
static void case_reset(void)
{
    reset_run(0);
    reset_run(1);
    reset_say("reset_mm8504", 0);
    reset_say("reset_cr66", 1);
    /* «Setting this bit has the same effect as setting MM8504_15-14 to 10b»
     * (11442, 15699): the two observation tuples must agree. */
    if (((rs_st1[0] ^ rs_st1[1]) & 0x3F00UL) == 0 && rs_reg[0] == rs_reg[1] &&
        rs_in[0] == rs_in[1] && rs_out[0] == rs_out[1] && rs_tmo[0] == rs_tmo[1])
        r_pass("reset_cr66_eq_mm8504");
    else { r_fail("reset_cr66_eq_mm8504"); say("(tuples above differ)\n"); }
}

/* CR66 b0 «same function as MM850C_0 … enables operation of the S3D Engine»
 * (11424-11428); MM850C b0 «ORed with bit 0 of CR66 and is equivalent to it»
 * (15715-15721).  Both are written with the screen off (델타 2191-2193). */
static void case_enh(void)
{
    unsigned int n, x, y;
    unsigned long st;

    /* MM850C b0 = 1, CR66 b0 = 0: the engine operates. */
    g_x0 = 440; g_y0 = 100; g_w = 8; g_h = 2; g_col = 0x99; g_rop = 0xF0;
    cbegin(438, 99, 12, 4);
    screen_off();
    mm_w(MM_ADVF, (o850 & 0x02UL) | 0x01UL);
    crtc_w(0x66, (unsigned char)(cr66o & ~0x01));
    w32(R_PAT_FG, g_col);
    rect(K_FILL | FD | C_MP | ROP(0xF0), 440, 100, 8, 2, 0, 0);
    wait_idle();
    crtc_w(0x66, cr66o);
    mm_w(MM_ADVF, o850 & 0x03UL);
    screen_on();
    mmio_off();
    judge("enh_mm850c_only", 438, 99, 12, 4, want_fill);

    /* both 0 — SILENT: what is drawn after re-enabling */
    cbegin(458, 99, 12, 4);
    screen_off();
    w32(R_PAT_FG, g_col);
    mm_w(MM_ADVF, o850 & 0x02UL);
    crtc_w(0x66, (unsigned char)(cr66o & ~0x01));
    w32(R_RWH, XY(7, 2));
    w32(R_RSRC, 0);
    w32(R_RDEST, XY(460, 100));
    mm_w(R_CMD, K_FILL | FD | C_MP | ROP(0xF0));
    st = st_rd();
    crtc_w(0x66, cr66o);
    mm_w(MM_ADVF, o850 & 0x03UL);
    screen_on();
    wait_idle();
    w32(R_CMD, K_NOP);
    mmio_off();
    n = 0;
    for (y = 99; y < 103u; y++)
        for (x = 458; x < 470u; x++) if (px_rd(x, y) != dv(x, y)) n++;
    r_silent("enh_both_off"); kv("st_disabled", st, 8); kd("changed_after_reenable", n);
    kd("tmo", g_tmo_case); say("(memory map with CR66 b0 = MM850C b0 = 0 not readable)\n");
}

/* Old-style 64 KB linear window at CR59-5A ≠ A0000 (CR58 b1-0 = 00, b4 = 1):
 * CR6A b5-0 selects the 64 KB page seen there (11262-11264, 5871-5875), and
 * A000-AFFF is not accessed (11206-11208: the exception needs base A000). */
static void la_set(unsigned char v) { crtc_w(0x58, (unsigned char)((cr58o & ~0x13) | v)); }
static void case_law64(const char *flat)
{
    unsigned long base = ((unsigned long)crtc_r(0x59) << 24) | ((unsigned long)crtc_r(0x5A) << 16), r, rb;
    if (flat) { r_silent("law64"); say("(no flat access: "); say(flat); say(")\n"); return; }
    say(TAG); kv("law64_base", base, 8); kv("cr31", crtc_r(0x31), 2); emit('\n');
    if (base == 0xA0000UL || base < 0x100000UL) {
        r_silent("law64"); kv("base", base, 8); say("(CR59-5A not a high base — case not run)\n");
        return;
    }
    la_set(0x00);
    vw32(0x31230UL, 0x3A3B3C3DUL);
    vw32(0x01230UL, 0x0A0B0C0DUL);
    vw32(0x52340UL, 0x50515253UL);
    vw32(0x02340UL, 0x00010203UL);
    vw32(0x03450UL, 0x34503450UL);

    la_set(0x10);
    crtc_w(0x6A, 3); g_page = 3;
    r = fl_r(base + 0x1230UL);
    crtc_w(0x6A, 0); g_page = 0;
    rb = fl_r(base + 0x1230UL);
    crtc_w(0x6A, 5); g_page = 5;
    fl_w(base + 0x2340UL, 0x5A5AA5A5UL);
    vw32(0x03450UL, 0xDEADBEEFUL);       /* page 0 through A000 — must not land */
    g_sinkl = fl_r(base + 0x10000UL + 0x1230UL);
    la_set(0x00);

    want32("law64_page3_rd", r, 0x3A3B3C3DUL);
    want32("law64_page0_rd", rb, 0x0A0B0C0DUL);
    want32("law64_page5_wr", vr32(0x52340UL), 0x5A5AA5A5UL);
    want32("law64_wr_not_page0", vr32(0x02340UL), 0x00010203UL);
    want32("law64_a000_dark", vr32(0x03450UL), 0x34503450UL);
    r_silent("law64_beyond"); kv("base_10000_rd", g_sinkl, 8);
    say("(decode above a 64 KB window unspecified; PCI BAR0 claims 64 MB)\n");
}

/* Big-endian linear addressing: space = linear + 0x2000000 (5837-5839), with
 * new MMIO on and the window enabled (5880-5891); CR53 b2-1 swap (11036-11040,
 * 5892-5893), b6 nibble swap (11066-11068).  Written/read through the BE
 * space, checked/prepared through the plain A000 window with every swap off. */
#define XB 0x20020UL
#define BEV 0x12345678UL
static void be_wr(const char *id, unsigned char sw, unsigned long want)
{
    vw32(XB, 0);
    cr53x((unsigned char)(0x08 | sw)); la_set(0x13);
    fl_w(bar0 + 0x02000000UL + XB, BEV);
    la_set(0x00); cr53x(0x00);
    want32(id, vr32(XB), want);
}
static void case_be(const char *flat)
{
    unsigned long r;
    if (flat) { r_silent("be_lin"); say("(no flat access: "); say(flat); say(")\n"); return; }
    be_wr("be_lin_wr_none", 0x00, BEV);
    be_wr("be_lin_wr_word", 0x02, 0x34127856UL);
    be_wr("be_lin_wr_dword", 0x04, 0x78563412UL);
    be_wr("be_lin_wr_nibble", 0x40, 0x21436587UL);

    vw32(XB, BEV);
    cr53x(0x0C); la_set(0x13);
    r = fl_r(bar0 + 0x02000000UL + XB);
    la_set(0x00); cr53x(0x00);
    want32("be_lin_rd_dword", r, 0x78563412UL);           /* 5892-5893 «both reads and writes» */

    vw32(XB, 0);
    cr53x(0x0C); la_set(0x13);
    fl_w(bar0 + XB, BEV);
    la_set(0x00); cr53x(0x00);
    r_silent("le_lin_cr53_swap"); kv("vram", vr32(XB), 8); kv("wr", BEV, 8);
    say("(CR53 b2-1 in the little-endian space: 11036 vs 5892)\n");

    /* PCI04 b1 = 0: «memory accesses are disabled» (16796-16798) — the BE
     * linear space too. */
    {
        unsigned long c4 = pci_r32(0x04);
        vw32(XB, 0x0F1E2D3CUL);
        cr53x(0x08); la_set(0x13);
        irq_off();
        g_v32 = pci_addr | 0x04UL; pd_out(0xCF8); g_v32 = c4 & ~0x02UL; pd_out(0xCFC);
        fl_w(bar0 + 0x02000000UL + XB, BEV);
        g_v32 = pci_addr | 0x04UL; pd_out(0xCF8); g_v32 = c4; pd_out(0xCFC);
        irq_on();
        la_set(0x00); cr53x(0x00);
        want32("be_lin_pci04_off", vr32(XB), 0x0F1E2D3CUL);
    }
}

/* CR54 b1-0 (11083-11093): register accesses through the BE register space
 * (+0x3000000, 5837-5839).  Written there with the swap, read back through the
 * old MMIO window with CR54 = 0.  SRC_BASE R = 00123450h (b21-3). */
static void cr54_row(const char *id, unsigned char sw, unsigned long w)
{
    unsigned char c54 = crtc_r(0x54);
    crtc_w(0x54, (unsigned char)((c54 & ~0x03) | sw));
    fl_w(bar0 + 0x03000000UL + R_SRC_BASE, w);
    crtc_w(0x54, c54);
    want32(id, mm_r(R_SRC_BASE) & R_MASK, 0x00123450UL);
}
static void case_cr54(const char *flat)
{
    unsigned long reg0, r;
    if (flat) { r_silent("cr54"); say("(no flat access: "); say(flat); say(")\n"); return; }
    cr53x(0x18);
    reg0 = mm_r(R_SRC_BASE);
    mm_w(R_SRC_BASE, 0x00045670UL);
    r = mm_r(R_SRC_BASE) & R_MASK;
    if (r != 0x00045670UL) {
        cr53x(0x00);
        r_silent("cr54"); kv("a4d4", r, 8); say("(old MMIO register does not read back)\n");
        return;
    }
    cr54_row("cr54_be_none", 0x00, 0x00123450UL);
    cr54_row("cr54_be_word", 0x01, 0x12005034UL);
    cr54_row("cr54_be_dword", 0x02, 0x50341200UL);
    mm_w(R_SRC_BASE, reg0);
    cr53x(0x00);
}

/* CR61 b6-5 (11365-11369): image writes through the BE image port
 * (+0x3000000 + 0000-7FFF).  An 8 bpp CPU BLT of 4x1 receives one dword
 * 44332211h; pixel x takes byte x of what the engine sees (address order). */
static unsigned long g_cr61want;
static unsigned long want_cr61(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dv(x, y);
    return (g_cr61want >> (8u * (x - g_x0))) & 0xFFUL;
}
static void cr61_row(const char *id, unsigned char sw, unsigned long want)
{
    unsigned char c61 = crtc_r(0x61);
    unsigned int t = 0;
    geo(500, 110, 4, 1);
    g_cr61want = want;
    prefill(498, 109, 8, 3);
    g_tmo_case = 0;
    cr53x(0x18);
    setup();
    rect(K_BLT | FD | C_IDS | ITA(2) | ROP(0xCC), 500, 110, 4, 1, 0, 0);
    crtc_w(0x61, (unsigned char)((c61 & ~0x60) | sw));
    while (fifo_free(st_rd()) == 0u) if (++t == 0u) { g_tmo_case = 1; break; }
    fl_w(bar0 + 0x03000000UL, 0x44332211UL);
    wait_idle();
    crtc_w(0x61, c61);
    w32(R_CMD, K_NOP);
    cr53x(0x00);
    judge(id, 498, 109, 8, 3, want_cr61);
}
static void case_cr61(const char *flat)
{
    if (flat) { r_silent("cr61"); say("(no flat access: "); say(flat); say(")\n"); return; }
    cr61_row("cr61_be_none", 0x00, 0x44332211UL);
    cr61_row("cr61_be_word", 0x20, 0x33441122UL);
    cr61_row("cr61_be_dword", 0x40, 0x11223344UL);
}

/* ================================================================ C
 * S3d 2D at 16 / 24 bpp. */

static void fill_imgb(void)
{ unsigned int k; for (k = 0; k < sizeof g_img; k++) g_img[k] = imgb(k); }
static void fill_mono(unsigned long d0, unsigned long d1)
{
    unsigned int k;
    for (k = 0; k < 4u; k++) {
        g_img[k] = (unsigned char)(d0 >> (k * 8u));
        g_img[4u + k] = (unsigned char)(d1 >> (k * 8u));
    }
}

static void case_2d(void)
{
    unsigned int k;

    /* rectangle fill: PAT_FG is the colour, «regardless of any pattern» (12128-
     * 12138), all bits of the pixel through the ROP (Appendix A). */
    g_col = 0xA53C1EUL & g_pxm;
    geo(5, 2, 13, 3); g_rop = 0xF0;
    cbegin(3, 1, 17, 5);
    w32(R_PAT_FG, g_col);
    rect(K_FILL | FD | C_MP | ROP(0xF0), 5, 2, 13, 3, 0, 0);
    cend(); judge("fill", 3, 1, 17, 5, want_fill);

    geo(25, 2, 13, 3); g_rop = 0x5A;                    /* PDx */
    cbegin(23, 1, 17, 5);
    w32(R_PAT_FG, g_col);
    rect(K_FILL | FD | C_MP | ROP(0x5A), 25, 2, 13, 3, 0, 0);
    cend(); judge("fill_pdx", 23, 1, 17, 5, want_fill);

    /* screen BitBLT, SRCCOPY and DSx: source (45,2) 11x3 → (61,3) */
    geo(61, 3, 11, 3); g_ox = -16; g_oy = -1; g_rop = 0xCC;
    cbegin(43, 1, 31, 7);
    rect(K_BLT | FD | ROP(0xCC), 61, 3, 11, 3, 45, 2);
    cend(); judge("blt_copy", 43, 1, 31, 7, want_copy);

    geo(96, 4, 11, 3); g_ox = -16; g_oy = -2; g_rop = 0x66;
    cbegin(78, 1, 31, 7);
    rect(K_BLT | FD | ROP(0x66), 96, 4, 11, 3, 80, 2);
    cend(); judge("blt_dsx", 78, 1, 31, 7, want_copy);

    /* mono / colour pattern PATCOPY at multiples of 8 (origin-neutral, virge2d) */
    g_fg = 0x2B6C91UL & g_pxm; g_bg = 0xD41E07UL & g_pxm;
    geo(8, 16, 16, 8);
    cbegin(6, 15, 20, 10);
    w32(R_MPAT0, mp_dw(0)); w32(R_MPAT1, mp_dw(4));
    w32(R_PAT_FG, g_fg); w32(R_PAT_BG, g_bg);
    rect(K_BLT | FD | C_MP | ROP(0xF0), 8, 16, 16, 8, 8, 16);
    cend(); judge("pat_mono", 6, 15, 20, 10, want_pat_mono);

    geo(32, 16, 16, 8);
    cbegin(30, 15, 20, 10);
    pat_load();
    rect(K_BLT | FD | ROP(0xF0), 32, 16, 16, 8, 32, 16);
    cend(); judge("pat_color", 30, 15, 20, 10, want_pat_color);

    /* CPU mono colour expansion, W=32: one palindrome-byte dword per line */
    g_mono = 1; g_fg = 0x3E7F12UL & g_pxm; g_bg = 0x7781E4UL & g_pxm;
    fill_mono(0xA5A5A5A5UL, 0x81818181UL);
    g_tp = 0; geo(60, 16, 32, 2); img_case("mono_cpu_opaque");
    g_tp = 1; geo(100, 16, 32, 2); img_case("mono_cpu_tp");

    /* CPU colour image, W=5: lines at the next dword */
    g_mono = 0; g_tp = 0; g_key = 0xFFFFFFFFUL;
    fill_imgb();
    geo(140, 16, 5, 2); img_case("img_color");

    /* transparent colour compare — 8 / 15-16 bpp only (12219-12222, 12236) */
    if (g_bpp == 2u) {
        fill_imgb();
        layout(4, 2, 0);
        g_key = img_px(1, 0);                       /* line 0 pixel 1 … */
        for (k = 0; k < 2u; k++)                    /* … and line 1 pixel 2 */
            g_img[g_ls[1] + 2u * g_bpp + k] = (unsigned char)(g_key >> (8u * k));
        g_tp = 1; geo(156, 16, 4, 2); img_case("tp_color_cpu");
        g_tp = 0;
    }
}

static unsigned char g_mi[256];

/* returns 0 when the mode is set and usable at the wanted depth */
static int set_hicolor(unsigned int mode, unsigned int bpp)
{
    unsigned int rc, bits, bpl;
    rc = vbe_mode_info(mode, read_ds(), (unsigned int)g_mi);
    bits = g_mi[0x19]; bpl = g_mi[0x10] | ((unsigned int)g_mi[0x11] << 8);
    say(TAG); kv("mode", mode, 4); kv("info_rc", rc, 4); kd("bpp", bits); kd("bpl", bpl); emit('\n');
    if (rc != 0x004Fu || (bpp == 2u && bits != 15u && bits != 16u) || (bpp == 3u && bits != 24u) ||
        bpl < 640u * bpp || bpl > 4088u || (bpl & 7u)) return 1;
    rc = vbe_set_mode(mode);
    if (rc != 0x004Fu) return 2;
    g_bpp = bpp; g_str = bpl;
    g_fmt = (bpp == 2u) ? (1UL << 2) : (2UL << 2);
    g_pxm = (bpp == 2u) ? 0xFFFFUL : 0xFFFFFFUL;
    return 0;
}

/* registers this suite changes in a VBE mode, saved per mode */
static unsigned char sv31, sv35, sv51, sv6a, sv40;
static void vbe_enter(void)
{
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    sv31 = crtc_r(0x31); sv35 = crtc_r(0x35); sv51 = crtc_r(0x51); sv6a = crtc_r(0x6A);
    c53o = crtc_r(0x53); cr58o = crtc_r(0x58); sv40 = crtc_r(0x40); cr66o = crtc_r(0x66);
    crtc_w(0x31, (unsigned char)(sv31 | 0x01));        /* banking on (10234-10240) */
    crtc_w(0x35, (unsigned char)(sv35 & 0xF0));
    crtc_w(0x51, (unsigned char)(sv51 & 0xF3));
    if (!(sv40 & 0x01) || !(cr66o & 0x01)) {
        screen_off();
        crtc_w(0x40, (unsigned char)(sv40 | 0x01));     /* S3d registers (18031-18033) */
        crtc_w(0x66, (unsigned char)(cr66o | 0x01));    /* S3d engine (11424-11428) */
        screen_on();
    }
    cr66o = crtc_r(0x66);
    cr53x(0x00);
    la_set(0x00);
    g_page = 0xFFFFu;
    /* MM850C b4 is ORed with CR58 b4 (15732-15736): hold it 0 here */
    mmio_on();
    o850 = mm_r(MM_ADVF);
    mm_w(MM_ADVF, o850 & 0x03UL);
    wait_idle();
    mmio_off();
    say(TAG); kv("cr31", sv31, 2); kv("cr53", c53o, 2); kv("cr58", cr58o, 2);
    kv("cr40", sv40, 2); kv("cr66", cr66o, 2); kv("mm850c", o850, 8); emit('\n');
}
static void vbe_leave(void)
{
    mmio_on(); mm_w(MM_ADVF, o850 & 0x13UL); mmio_off();
    crtc_w(0x58, cr58o); crtc_w(0x53, c53o);
    screen_off(); crtc_w(0x66, cr66o); crtc_w(0x40, sv40); screen_on();
    crtc_w(0x6A, sv6a); crtc_w(0x51, sv51); crtc_w(0x35, sv35); crtc_w(0x31, sv31);
    g_page = 0xFFFFu;
}

/* ------------------------------------------------------------------ main */

int main(void)
{
    unsigned char k38, k39, k08, c11, c33, c35;
    unsigned int rc, i;
    const char *flat = 0;
    int gdt_saved = 0;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    k38 = crtc_r(0x38); k39 = crtc_r(0x39); k08 = sr_r(0x08);
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    c11 = crtc_r(0x11); c33 = crtc_r(0x33); c35 = crtc_r(0x35);
    say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); kv("sr08", k08, 2);
    kv("cr11", c11, 2); kv("cr33", c33, 2); kv("cr35", c35, 2); emit('\n');
    crtc_w(0x11, (unsigned char)(c11 & 0x7F));
    crtc_w(0x33, (unsigned char)(c33 & ~0x52));
    crtc_w(0x35, (unsigned char)(c35 & ~0x30));

    /* A: text mode 3 */
    case_ar_aff();
    case_vdt_mux();
    case_sr0();
    case_sra();
    case_silent_text();
    crtc_w(0x35, c35); crtc_w(0x33, c33); crtc_w(0x11, c11);

    /* B: VBE 0x101 */
    g_bpp = 1; g_str = 640; g_fmt = 0; g_pxm = 0xFFUL;
    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) {
        r_silent("vbe_0101"); kv("rc", rc, 4); say("(part B not run)\n");
    } else {
        vbe_enter();
        if (!pci_find_vga()) flat = "no-pci";
        else {
            bar0 = pci_r32(0x10) & 0xFFFFFFF0UL;
            if (!(pci_r32(0x04) & 0x02UL)) flat = "pci-mem-off";
            else if (get_msw() & 1u) flat = "v86";
            else { gdtr_save(); gdt_saved = 1; flat = flat_init(bar0); }
        }
        say(TAG); kv("bar0", bar0, 8); say("flat="); say(flat ? flat : "ok"); emit('\n');

        case_reset();
        case_enh();
        case_law64(flat);
        case_be(flat);
        case_cr54(flat);
        case_cr61(flat);
        vbe_leave();
    }

    /* C: 16 / 24 bpp 2D */
    g_pfx = "d16_";
    rc = set_hicolor(0x111, 2);
    if (rc) { r_silent("d16"); kd("why", rc); say("(VBE 0x111 not a usable 16 bpp mode)\n"); }
    else { vbe_enter(); case_2d(); vbe_leave(); }
    g_pfx = "d24_";
    rc = set_hicolor(0x112, 3);
    if (rc) { r_silent("d24"); kd("why", rc); say("(VBE 0x112 not a usable 24 bpp packed mode)\n"); }
    else { vbe_enter(); case_2d(); vbe_leave(); }
    g_pfx = "";

    if (gdt_saved) gdtr_restore();

    say(TAG); say("summary pass="); dec(n_pass); say(" fail="); dec(n_fail);
    say(" silent="); dec(n_silent); say(" tmo="); dec(n_tmo); emit('\n');
    say(TAG); say("end\n");
    if (rep_h > 4u) dos_close(rep_h);

    int10_set_mode(0x03);
    crtc_w(0x39, k39); crtc_w(0x38, k38); sr_w(0x08, k08);
    for (i = 0; i < scr_n; i++) {
        if (scr[i] == '\n') dos_putch('\r');
        dos_putch(scr[i]);
    }
    halt_guest();
    return 0;
}
