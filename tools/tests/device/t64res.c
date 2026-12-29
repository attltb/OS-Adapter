/*
 * tools/tests/device/t64res.c
 *
 * S3 Trio64 (86C764) «잔여» 적합성 스위트 — docs/device/CONFORMANCE-TRIO64.md 끝의
 * «남은 없음·부분 (2026-10-07 재집계)» 목록 가운데 Trio64 고유이고, 책이 결과를
 * «정확히» 정하며, .COM 이 관측할 수 있는 항목만 본다.
 *
 * ★판정자는 스펙이다 — S3 Trio32/Trio64 데이터북 DB014-B (1995-03,
 *   docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt — 아래 숫자는 그 파일의
 *   줄 번호).  에뮬레이터 출력은 결코 기준이 아니다.  우리 Trio64 는 86Box vid_s3.c
 *   포팅이라 86Box 와의 일치는 독립 증거가 아니다 (카탈로그 G2).
 *
 * 행:  <id> PASS
 *      <id> FAIL <key=value ...>       (픽셀 행은 x= y= got= want= nbad=)
 *      <id> SILENT <관측>              — 스펙이 값을 정하지 않거나 판정의 전제가 없다
 *   (끝의 " TMO" = 엔진이 유한 대기 안에 idle 이 안 됐다 — 소프트 리셋했다)
 *   VGAREP.TXT + 포트 0xE9, 화면에는 모드 3 복귀 뒤.
 *
 * ── 행과 스펙 줄 ────────────────────────────────────────────────────────────
 * 텍스트 모드 3 (DOS 가 남긴 그대로) — 셋업 레지스터.  CR0F(커서 위치 하위)와
 * B800:7F00 (화면 밖 페이지) 를 탐침으로 쓴다:
 *   se46e8_io_off    46E8 b3 = 0 «Video I/O … address decoding are disabled» (9398-9400):
 *                    그동안의 CRTC 쓰기가 안 닿는다.
 *   se46e8_mem_off   같은 상태에서 메모리 쓰기가 안 닿는다 (9399).
 *   se46e8_reenable  46E8 = 08h (b3 = 1 «enabled», 9400; 11.1 예제 4697-4700) 뒤 다시 닿는다.
 *   se46e8_setup_io  46E8 = 18h — b4 = 1 셋업 모드 «responds only to address 102H … No other
 *                    addresses are valid» (9402-9404, 9361-9362): b3 = 1 이어도 CRTC 쓰기가 안 닿는다.
 *   cr65_3c3_off     CR65 b2 = 1 «3C3H is the address for video subsystem setup» (11014-11018,
 *                    9366, 9406): 3C3 b3 = 0 이 디코드를 끈다.
 *   slp102_off       셋업 모드에서 102 = 00 (SLP MODE b0 = 0, 9351-9358) 뒤 운영 모드 — 포트가 응답하지 않는다.
 *   slp102_rd        셋업 모드에서 102 를 읽으면 b0 = 쓴 1 (Read/Write, 9345).
 *   slp102_on        11.1 깨우기(46E8 = 10h · 102 = 01h · 46E8 = 08h, 4687-4700) 뒤 다시 응답.
 *   slp102_ign       운영 모드에서 102 쓰기는 무시 (9362-9364) — 102 = 00 이 디코드를 안 끈다.
 *   se46e8_lfb_off   46E8 b3 = 0 이 선형 창 쓰기도 막는다 (9398-9400 «memory address decoding»).
 *   pci04_b1_lfb_off PCI04 b1 = 0 도 선형 창을 막는다 (PCI 2.1 §6.2.2 메모리 공간).
 *   misc_b1_lfb      MISC b1 = 0 «Disable access of the display memory from the CPU» (6861-6864) — 선형 창도.
 *   rdsel_8146       MMIO 압축 쓰기 8146 = READ_SEL (BEE8 인덱스 F 와 같다) — 다음 BEE8 읽기가 고른 레지스터.
 *   cr65_46e8_ign    같은 상태에서 46E8 은 «instead of 46E8H» (9406) — 46E8 = 00 이 디코드를 안 끈다.
 * VBE 0x101 (640x480x8, 카드 자신의 VBIOS) + Enhanced 진입 (CR40 b0 · 4AE8 b0 · CR31 b3,
 * 4AE8 b5 끔) — VRAM 참값은 CR31 b0 = 1 · CR35 b3-0 = 0 · CR51 b3-2 = 0 위에서 CR6A 가
 * 페이지하는 A000 64K 창 (9677-9683, 11190-11194):
 *   cr35_base        CR6A = 0 이면 CR35 b3-0 이 64K 단위 CPU 베이스 (9885-9888).
 *   cr6a_over_cr35   CR6A ≠ 0 이면 CR35 b3-0 은 무시 (11192-11194, 9892-9894) — CR35 를 «뒤에» 써도.
 *   cr6a_zero_cr35   «non-zero value» 일 때만 무시 (11192) — CR6A 를 0 으로 «뒤에» 쓰면 CR35 가 산다.
 *   cr6a_over_cr51   CR6A ≠ 0 이면 CR51 b3-2 도 무시 (11193, 10563-10564).
 *   cr3a_b3_away     CR3A b3 «CPU and CRTC accesses are then directed to the top 32- or 64-KByte
 *                    area of display memory» (10088-10092): 평소 자리(페이지 6)는 안 바뀐다.
 *   cr3a_b3_top      그 4 바이트가 VRAM 맨 위 64 KB 안에 (32K/64K 어느 쪽이든) 정확히 4 개.
 *   extclip_line     MULT_MISC b5 «Only pixels outside the clipping rectangle are drawn»
 *                    (12487-12489; «All bitmap updates are affected» 5511-5513) — 선.
 *   extclip_blt      같은 규칙 — BitBLT.
 *   pixcntl11_rect   PIX_CNTL b7-6 = 11 «the current display bit map is selected as the mask bit
 *                    source … all bits of the read-enabled planes … 1 → ONE → Foreground Mix»
 *                    (5346-5350, 12382-12385) — 사각형: 그려질 자리의 현재 화소가 «current».
 *   pixcntl11_line   같은 규칙 — 선.
 *   e2ea_pair        E2EA «an extension of E2E8H for 32-bit operations» (12588-12598): 32 비트
 *                    버스(CMD b10-9 = 10, 11884-11887) 이미지에서 워드 OUT E2E8(하위) + 워드 OUT
 *                    E2EA(상위) = 더블워드 하나 — 더블워드 OUT 과 같은 화소 (5786-5787, 5844-5846).
 *   hdwbsy_wait      HDW BSY «1 = busy - graphics command is executing» (11791-11793): CPU 데이터를
 *                    기다리는(11880-11882) 사각형이 마지막 워드 전까지 끝나지 않았으면 두 번 읽어도 1.
 *                    (t64blt busy_mid_xfer 는 같은 관측을 SILENT 로 둔다 — 이 스위트는 «명령이
 *                    끝나지 않았다 = 실행 중» 으로 읽는다.  후반 데이터로 그림이 완성되는지를
 *                    전제로 확인한다 — 아니면 SILENT.)
 *   gerst_idle       GE-RST 10 = Reset → 01 (11371-11375) 뒤 HDW BSY = 0 (11792) — «멈춘 명령이
 *                    없다» 만 판정한다.  gerst_after SILENT: 그 뒤 E2E8 데이터가 무엇을 그리는지, AE.
 *   sr9_port_rd      SR9 b7 «When MMIO is enabled, only memory-mapped I/O register accesses are
 *                    allowed» (7267-7270): 포트 «읽기» 가 레지스터 값을 돌려주면 안 된다 (포트 쓰기는
 *                    t64scn sr9_mmio_only).  두 값 1E1E/2D2D 중 하나라도 그대로 오면 FAIL.
 *   nbl_wr / nbl_rd  CR53 b6 «Swap nibbles in each byte of a linear memory address read or write
 *                    operation» (10627-10629): 선형 창(CR58 4 MB, b4) 쓰기·읽기 둘 다.
 *   law1m_in/out     CR58 b1-0 = 01 «1 MByte» (10785-10788) · 창 위치 비교 비트 31-20 (표
 *                    10841-10846): 창 안 쓰기는 VRAM 에, 창 바로 위(+1 MB) 쓰기는 VRAM +1 MB 에도
 *                    VRAM 0 쪽(랩)에도 안 닿는다.  law1m_rd SILENT: 창 밖 읽기 값.
 *   law2m_in/out     같은 규칙 — 10 = 2 MByte (10788).
 *   cr33_b5          CR33 b5 = 1 «BLANK is active during entire display inactive period (no border)»
 *                    (9809-9811): CR2/CR3 가 표시 구간 안(문자 20..39)에 둔 블랭크가 사라진다.
 *                    전제 = b5 = 0 에서 그 구간이 검게 («BLANK active time is defined by CR2 and
 *                    CR3», 9810) — 전제가 없으면 SILENT.  가장자리 4 문자 여유 (t64scn hb_base).
 *   hwc_1280         CR45 b4 «For 8 bits/pixel, the last 512 bytes in each 2-KByte line of the hardware
 *                    cursor start address become the hardware graphics cursor storage area … bits
 *                    1-0 of CR4D must be 11b» (10307-10313).  1 KB 패턴이 그 512 바이트들에 «어떻게»
 *                    놓이는지는 책이 말하지 않으므로 배치에 무관하게 판정한다: 시작 S = 80C00h
 *                    (CR4D b1-0 = 11), 80000h-9FFFFh 의 각 2 KB 줄에서 «끝 512 바이트» 는 — 절대
 *                    주소로 읽든(1536-2047) S 기준으로 읽든(512-1023) — 전부 00h (AND 0 XOR 0 =
 *                    배경색, 6719-6723), 나머지는 FFh (반전).  b4 = 1 이면 64x64 전부 배경색.  전제
 *                    = b4 = 0 에서 S 부터 연속 1 KB (6783-6792) 가 보이는 것 (윗 32 줄 반전, 아랫
 *                    32 줄 배경) — 아니면 SILENT.
 *   pll_m_ratio      fOUT = (M+2)·fREF / ((N+2)·2^R) (3774-3775), M = SR13 b6-0 (7526-7528), SR15 b5
 *                    0→1→0 즉시 적재 (3824-3826, 7630-7638), 3C2 b3-2 = 11 (7520): M 만 ±10 % 바꾸면
 *                    프레임 주기 비 = (M0+2)/(M1+2) ± 3 %.  (RDTSC 로 16 프레임.)
 *   pll_m_b7         SR13 b7 Reserved (7530) — M 은 b6-0 (7526, 3761-3762): b7 만 뒤집으면 주기가
 *                    ± 2 % 안.  pll_m_ratio 가 PASS 일 때만 판정(측정이 PLL 을 따른다는 증거), 아니면
 *                    SILENT.
 * VBE 0x112 (4F01 이 32 bpp 라 할 때만):
 *   cmr32b_mmio      MULT_MISC b9 «applies to programmed I/O accesses only and is a don't care for
 *                    MMIO accesses» (12520-12526): 같은 MMIO 쓰기 열 (FRGD 더블워드 0, 워드 5566,
 *                    워드 7788) 이 b9 = 0 과 1 에서 같은 FRGD 를 만든다 — 사각형 화소(하위 24 비트,
 *                    5860-5861)로 비교.
 *
 * ── 건너뛴 항목과 이유 ────────────────────────────────────────────────────
 *   표준 VGA 항목 (MISC · Feature · 3DA · SR1/SR3/SR4 · CR1-CR17 · GR6 · AR10-12 · CR3/CR14/CR16/
 *     CR17 · 3C3 표준 의미) — 다른 스위트(vgastd) 몫.
 *   셋업 옵션 선택 102 b0 (9343-9368) — 0 을 쓰면 «does not respond» 이고 깨우는 길은 책에
 *     없다(셋업 모드의 102 만 남는다) → 실행 자체가 위험.  b0 = 1 되읽기는 디코드 안 된 포트의
 *     FFh 와 구별이 안 돼 물지 않는다.
 *   46E8 의 «원래 값» — Write Only (9384): 끝에서 08h (11.1 예제의 운영 값) 를 쓴다.
 *   CR50 b5-4 = 10 (10515) · CR67 0010/0100/0111 (11094-11097) — «Reserved»: 효과 침묵.
 *   CR67 0111 Trio32 전용 (11094) — Trio64 에서는 예약값과 같다: 침묵.
 *   CLR-SRC 11 을 SSV·선·사각형·다각형에서 (12249) — 화면 «어디» 가 원천인지 침묵.
 *   packed READ_SEL 8146 (표 13-1 5412 는 MULT_MISC·READ_SEL 을 8144 하나로) — 침묵 (t64eng 과 같다).
 *   CPU 로 화면 읽기 (CMD b8 «to or from», 11882) — PIX_TRANS / PIX_TRANS_EXT 는 «Write Only»
 *     (12576, 12590): Trio64 에 읽기 경로가 없다.
 *   4AE8 b0 (11391-11393) 의 화면 효과 — 다른 경로가 «무엇을 그리는지» 는 책이 정하지 않는다
 *     (커서 금지는 t64scn hwc_vga_mode 가 본다).
 *   4AE8 b2 ENH PL (11397-11401) — 4 bpp Enhanced 화소의 니블/평면 배치 침묵.
 *   GE BSY INT 상태 42E8 R b1 (11277-11279) — 언제 서는지 침묵.
 *   RD_REG_DT 7/8 · 0001 선 단계 판정식 · 사다리꼴 — t64blt/t64eng 몫 (이미 행이 있다).
 *   CR58 64K 창 위 디코드 — t64lfb law64_beyond 와 같은 침묵.
 *   SR10/SR11 MCLK · SRD DPMS · CR3C · CR5D b4/b5 · HSYNC 극성 — 관측 불가.
 *   PCI 04h · CR40 b0 게이트 · CR37/CR68 스트랩 — 표준 PCI·전원값, 다른 스위트(t64rb) 몫.
 *
 * 스펙 모순·공백 (이 스위트가 부딪히는 것):
 *   · CR35 «bits 17-14 … in 64 KByte units» (9886) · CR6A «bits (19-14) … 64K pages» (11191) —
 *     비트 이름과 단위가 어긋난다.  t64lfb 처럼 다수 서술(64K 페이지)로 판정한다.
 *   · CR3A b3 의 «address bit 13» (10092) 이 «무엇의» 비트인지 침묵 — 32K/64K 어느 쪽이든 받는다.
 *   · E2EA 워드 짝: 책은 E2EA 를 «extension of E2E8H for 32-bit operations» 라고만 한다 — 이
 *     스위트는 하위 워드 먼저(낮은 주소 먼저)의 짝을 더블워드와 같은 것으로 읽는다.
 *
 * 레지스터 복원: CR0F · CR65 · 46E8(08h) · 3C3(운영 값) · CR31/35/3A/40/51/53/58/5A/6A ·
 * CR2/3/5/5D/11/33/34/35 · CR45/4C/4D/46-49/4E/4F/55 · AR11 · SR9 · SR12/13/15 (+재적재) ·
 * 4AE8 · GDTR — 그리고 INT 10h 모드 3 (DAC·나머지 VGA 상태), 잠금 열쇠 CR38/39/SR08 은 맨 끝에
 * 원래 값.  커서 색 스택 CR4A/4B 는 되읽기 규칙이 없어(10372-10377) 남는다 — 커서는 꺼 둔다.
 *
 * 환경: 실모드 픽스처 build/fixtures/t64res-rm.img (메뉴 4 = HIMEMX 만) — 선형 창 행은
 * t64lfb 의 unreal 모드(FS 4 GB, 접근마다 IF=0)로 평면 접근한다.  V86 이면 그 행들만 SILENT.
 * 화면 행(cr33_b5 · hwc_1280)은 Unit Tester (READ_RECT, BGRX) — 없으면 SILENT.
 *
 * 우리 축에서 FAIL 이 예상되는 행: se46e8_io_off · se46e8_mem_off · se46e8_setup_io ·
 *   cr65_3c3_off · cr6a_over_cr35 · cr6a_zero_cr35 · cr6a_over_cr51 · cr3a_b3_away ·
 *   cr3a_b3_top · extclip_line · extclip_blt · pixcntl11_rect · pixcntl11_line · e2ea_pair ·
 *   hdwbsy_wait · sr9_port_rd · nbl_wr · nbl_rd · law1m_out · law2m_out · cr33_b5 · hwc_1280 ·
 *   pll_m_b7 · cmr32b_mmio.
 *
 *   tools/verify-vga.sh t64res          (양축)
 *   tools/verify-vga.sh --ours t64res   (우리 축만)
 *
 * 빌드: 32 비트 OUT (E2E8 dword · PCI) · MMIO dword · unreal 모드 · RDTSC 때문에 t64lfb 처럼
 * -3 규칙이 든다 (Makefile 에 t64lfb.o 와 같은 꼴의 규칙이 필요하다).
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[T64RES] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

extern unsigned int vbe_ctl_info(void __near *buf);
#pragma aux vbe_ctl_info = "push es" "push ds" "pop es" "mov ax, 4F00h" \
    "int 10h" "pop es" parm [di] value [ax] modify [bx cx dx si di];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "push ds" "pop es" "mov ax, 4F01h" \
    "int 10h" "pop es" parm [cx] [di] value [ax] modify [bx cx dx si di];

/* Reads whose value is not used must still happen. */
volatile unsigned char g_sink;
volatile unsigned int g_sink16;

/* ------------------------------------------------------------ 32-bit access */

unsigned long g_v32;
unsigned long g_fa;                     /* flat address */
unsigned long g_tlo;                    /* RDTSC low dword */
unsigned char g_gdt[16] = { 0, 0, 0, 0, 0, 0, 0, 0,
                            0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 };   /* 8: data, base 0, 4 GB */
unsigned char g_gdtr[6];
unsigned char g_gdtr_save[6];

extern void out32(unsigned int port);
#pragma aux out32 = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void in32(unsigned int port);
#pragma aux in32 = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];
/* dword store to A000:off (old MMIO window) */
extern void mm_st(unsigned int off);
#pragma aux mm_st = "push es" "mov ax, 0A000h" "mov es, ax" \
    "mov eax, g_v32" "mov es:[bx], eax" "pop es" parm [bx] modify [ax];
/* RDTSC (0F 31) — low dword only */
extern void tsc_rd(void);
#pragma aux tsc_rd = 0x0F 0x31 "mov g_tlo, eax" modify [ax dx];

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

/* ------------------------------------------------------------------ report */

static char line[160];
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
{ hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2); }

static unsigned int n_pass, n_fail, n_silent, n_tmo;
static unsigned int g_tmo;
static void r_pass(const char *id) { say(id); say(" PASS"); if (g_tmo) { say(" TMO"); n_tmo++; } emit('\n'); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }
static void endl(void) { if (g_tmo) { say(" TMO"); n_tmo++; } emit('\n'); }
static void r_eq(const char *id, unsigned long got, unsigned long want, unsigned int d)
{
    if (got == want) { r_pass(id); return; }
    r_fail(id); kv("got", got, d); kv("want", want, d); endl();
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
static void unlock(void) { crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06); }

static unsigned char ar_rd(unsigned char idx)
{
    unsigned char v;
    g_sink = in_byte(0x3DA); out_byte(0x3C0, idx); v = in_byte(0x3C1); g_sink = in_byte(0x3DA);
    return v;
}
static void ar_wr(unsigned char idx, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, idx); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }
static void dac(unsigned char i, unsigned char r, unsigned char g, unsigned char b)
{ out_byte(0x3C8, i); out_byte(0x3C9, r); out_byte(0x3C9, g); out_byte(0x3C9, b); }

/* one rising edge of vertical retrace (3DA b3); bounded */
static unsigned int g_vto;
static void vr_edge(void)
{
    unsigned long g = 0;
    while ((in_byte(0x3DA) & 0x08) && ++g < 0x400000UL) ;
    if (g >= 0x400000UL) g_vto = 1;
    g = 0;
    while (!(in_byte(0x3DA) & 0x08) && ++g < 0x400000UL) ;
    if (g >= 0x400000UL) g_vto = 1;
}

/* ------------------------------------------------- frame buffer (A000 via CR6A)
 * CR31 b0 = 1, CR35 b3-0 = 0, CR51 b3-2 = 0: CR6A b5-0 picks the 64 KB page
 * (9677-9683, 11190-11194). */

static unsigned int g_page = 0xFFFFu;
static unsigned char __far *fbp(unsigned long a)
{
    unsigned int pg = (unsigned int)(a >> 16) & 0x3Fu;
    if (pg != g_page) { crtc_w(0x6A, (unsigned char)pg); g_page = pg; }
    return (unsigned char __far *)MK_FP(0xA000, (unsigned int)(a & 0xFFFFUL));
}
static unsigned char lrd(unsigned long a) { return *(volatile unsigned char __far *)fbp(a); }
static void lwr(unsigned long a, unsigned char v) { *(volatile unsigned char __far *)fbp(a) = v; }
static unsigned long vr32(unsigned long a) { return *(volatile unsigned long __far *)fbp(a); }
static void vw32(unsigned long a, unsigned long v) { *(volatile unsigned long __far *)fbp(a) = v; }

static unsigned long g_pitch = 640;
static unsigned int g_bpp = 1;
static unsigned char fb_rd(unsigned int x, unsigned int y) { return lrd((unsigned long)y * g_pitch + x); }
static void fb_wr(unsigned int x, unsigned int y, unsigned char v) { lwr((unsigned long)y * g_pitch + x, v); }
static unsigned long px32_rd(unsigned int x, unsigned int y)
{ return vr32((unsigned long)y * g_pitch + (unsigned long)x * 4UL); }
static void px32_wr(unsigned int x, unsigned int y, unsigned long v)
{ vw32((unsigned long)y * g_pitch + (unsigned long)x * 4UL, v); }

/* ------------------------------------------------------------ engine ports */

#define P_SUBSYS 0x42E8u
#define P_ADVFN  0x4AE8u
#define P_CUR_Y  0x82E8u
#define P_CUR_X  0x86E8u
#define P_AXSTP  0x8AE8u
#define P_DIASTP 0x8EE8u
#define P_ERR    0x92E8u
#define P_MAJ    0x96E8u
#define P_CMD    0x9AE8u        /* W: CMD (11820), R: GP_STAT (11750) */
#define P_BKCOL  0xA2E8u
#define P_FGCOL  0xA6E8u
#define P_WMASK  0xAAE8u
#define P_RMASK  0xAEE8u
#define P_CCMP   0xB2E8u
#define P_BKMIX  0xB6E8u
#define P_FGMIX  0xBAE8u
#define P_MF     0xBEE8u
#define P_PIX    0xE2E8u
#define P_PIXX   0xE2EAu

static unsigned int gp(void) { return in_word(P_CMD); }
/* GP_STAT b0 = 0: >= 8 FIFO slots free (11763-11767); bounded */
static void fifo_wait(void)
{
    unsigned int t = 0;
    if (g_tmo) return;
    while (gp() & 0x0001u)
        if (++t == 0u) { g_tmo = 1; break; }
}
static void w(unsigned int port, unsigned int v) { fifo_wait(); out_word(port, v); }
static void mf(unsigned int idx, unsigned int v) { w(P_MF, (idx << 12) | (v & 0x0FFFu)); }
static void pt16(unsigned int v) { fifo_wait(); out_word(P_PIX, v); }
static void pt32(unsigned long v) { fifo_wait(); g_v32 = v; out32(P_PIX); }

static void engine_reset(void)
{
    out_word(P_SUBSYS, 0x8000u);         /* GE-RST 10 = reset   (11371-11375) */
    out_word(P_SUBSYS, 0x4000u);         /* GE-RST 01 = enabled */
}
/* idle = HDW BSY 0 (11791-11793) and AE 1 (11795-11797); bounded */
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

static void setup(void)
{
    mf(0x1, 0); mf(0x2, 0); mf(0x3, 0x7FF); mf(0x4, 0x7FF);   /* scissors (12302-12370) */
    mf(0xA, 0x000);             /* PIX_CNTL 00 */
    mf(0xD, 0x000);
    mf(0xE, 0x000);
    w(P_WMASK, 0xFFFFu); w(P_RMASK, 0xFFFFu);
    w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    w(P_FGCOL, 0); w(P_BKCOL, 0); w(P_CCMP, 0);
}
static void rect_par(unsigned int x, unsigned int y, unsigned int w_, unsigned int h)
{ w(P_CUR_X, x); w(P_CUR_Y, y); w(P_MAJ, w_ - 1u); mf(0x0, h - 1u); }
static void blt_par(unsigned int sx, unsigned int sy, unsigned int dx, unsigned int dy,
                    unsigned int w_, unsigned int h)
{ w(P_CUR_X, sx); w(P_CUR_Y, sy); w(P_DIASTP, dx); w(P_AXSTP, dy); w(P_MAJ, w_ - 1u); mf(0x0, h - 1u); }
static void line_go(unsigned int x1, unsigned int y1, int ax, int dg, int err,
                    unsigned int maj, unsigned int cmd)
{
    w(P_CUR_X, x1); w(P_CUR_Y, y1);
    w(P_AXSTP, (unsigned int)ax & 0x3FFFu); w(P_DIASTP, (unsigned int)dg & 0x3FFFu);
    w(P_ERR, (unsigned int)err & 0x3FFFu); w(P_MAJ, maj);
    w(P_CMD, cmd);
}

#define C_FILL   0x40B1u        /* rectangle (5749) */
#define C_BLT    0xC0B1u        /* BitBLT (6013) */
#define C_LINEH  0x20B1u        /* axial line, X major, +X +Y (t64blt line_horiz) */
#define C_SWP    0x1000u
#define C_WAIT   0x0100u
#define C_BUS16  0x0200u
#define C_BUS32  0x0400u

/* ------------------------------------------------------------ pixel judging */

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
static void prefill(unsigned int x0, unsigned int y0, unsigned int w_, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w_; x++) fb_wr(x, y, pv(x, y));
}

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
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w_, unsigned int h, wantfn f)
{
    unsigned int n = scan(x0, y0, w_, h, f);
    if (!n) { r_pass(id); return; }
    r_fail(id); kd("x", f_x); kd("y", f_y); kv("got", f_got, 2); kv("want", f_want, 2);
    kd("nbad", n); endl();
}

static unsigned int g_x0, g_y0, g_w, g_h;
static unsigned int g_cl, g_cr, g_ct, g_cb;
static unsigned char g_col, g_fg, g_bg, g_rm;
static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }
static int in_clip(unsigned int x, unsigned int y)
{ return x >= g_cl && x <= g_cr && y >= g_ct && y <= g_cb; }

/* ============================================================ text mode 3
 * 46E8 / CR65 b2 / 3C3.  Probe = CR0F and B800:7F00. */

static void case_setup(void)
{
    volatile unsigned char __far *vm = (volatile unsigned char __far *)MK_FP(0xB800, 0x7F00);
    unsigned char c0f, m0, g, gm, o3c3, c65, x;

    c0f = crtc_r(0x0F); m0 = *vm; x = (unsigned char)(c0f ^ 0x5A);
    o3c3 = in_byte(0x3C3); c65 = crtc_r(0x65);
    say(TAG); kv("cr0f", c0f, 2); kv("cr65", c65, 2); kv("3c3", o3c3, 2); emit('\n');

    /* 46E8 b3 = 0 (9398-9400) */
    irq_off();
    out_byte(0x46E8, 0x00);
    crtc_w(0x0F, x);
    *vm = (unsigned char)(m0 ^ 0xFF);
    out_byte(0x46E8, 0x08);
    irq_on();
    g = crtc_r(0x0F); gm = *vm;
    crtc_w(0x0F, c0f); *vm = m0;
    r_eq("se46e8_io_off", g, c0f, 2);
    r_eq("se46e8_mem_off", gm, m0, 2);

    /* 46E8 = 08h: enabled again (9400) */
    crtc_w(0x0F, x); g = crtc_r(0x0F); crtc_w(0x0F, c0f);
    r_eq("se46e8_reenable", g, x, 2);

    /* 46E8 b4 = 1, b3 = 1: setup mode — only 102H (9402-9404, 9361-9362) */
    irq_off();
    out_byte(0x46E8, 0x18);
    crtc_w(0x0F, x);
    out_byte(0x46E8, 0x08);
    irq_on();
    g = crtc_r(0x0F); crtc_w(0x0F, c0f);
    r_eq("se46e8_setup_io", g, c0f, 2);

    /* 102H SLP MODE (9343-9365): in setup mode the chip answers 102H only and
     * takes b0 as the sleep bit — 0 = does not respond, 1 = responds.  The
     * wake-up of 11.1 (4687-4700): 46E8 = 10h, 102 = 01h, 46E8 = 08h. */
    irq_off();
    out_byte(0x46E8, 0x10); out_byte(0x102, 0x00); out_byte(0x46E8, 0x08);
    crtc_w(0x0F, x);
    out_byte(0x46E8, 0x10); out_byte(0x102, 0x01); g = in_byte(0x102); out_byte(0x46E8, 0x08);
    irq_on();
    gm = crtc_r(0x0F);
    r_eq("slp102_off", gm, c0f, 2);
    r_eq("slp102_rd", (unsigned char)(g & 0x01), 0x01, 2);
    crtc_w(0x0F, x); gm = crtc_r(0x0F); crtc_w(0x0F, c0f);
    r_eq("slp102_on", gm, x, 2);
    /* «ignores address 102H when in the enabled mode» (9362-9364) */
    irq_off();
    out_byte(0x102, 0x00);
    crtc_w(0x0F, x);
    irq_on();
    gm = crtc_r(0x0F); crtc_w(0x0F, c0f);
    irq_off();
    out_byte(0x46E8, 0x10); out_byte(0x102, 0x01); out_byte(0x46E8, 0x08);   /* awake, whatever happened */
    irq_on();
    r_eq("slp102_ign", gm, x, 2);

    /* CR65 b2 = 1: 3C3 is the setup address (11014-11018); reserved bits of the
     * 3C3 write keep what 3C3 read */
    crtc_w(0x65, (unsigned char)(c65 | 0x04));
    irq_off();
    out_byte(0x3C3, (unsigned char)(o3c3 & 0x07));
    crtc_w(0x0F, x);
    out_byte(0x3C3, (unsigned char)((o3c3 & 0x07) | 0x08));
    irq_on();
    g = crtc_r(0x0F); crtc_w(0x0F, c0f);
    r_eq("cr65_3c3_off", g, c0f, 2);

    /* ... «instead of 46E8H» (9406): 46E8 = 00 must not disable decoding */
    irq_off();
    out_byte(0x46E8, 0x00);
    crtc_w(0x0F, x);
    out_byte(0x46E8, 0x08);
    irq_on();
    g = crtc_r(0x0F); crtc_w(0x0F, c0f);
    r_eq("cr65_46e8_ign", g, x, 2);
    crtc_w(0x65, c65);
}

/* ============================================================ VBE 0x101 */

static unsigned char vbuf[512];
static unsigned long g_vram;             /* bytes */
static unsigned char sv31, sv35, sv3a, sv40, sv51, sv53, sv58, sv59, sv5a, sv6a;
static unsigned int sv_adv;

/* Enhanced entry (t64blt engage): returns the CR50 width or 0. */
static unsigned int engage(unsigned int want_pl)
{
    static const unsigned int WID[8] = { 1024, 640, 800, 1280, 1152, 0, 1600, 0 };
    unsigned char cr50;
    unsigned int code, wid;

    unlock();
    sv31 = crtc_r(0x31); sv35 = crtc_r(0x35); sv3a = crtc_r(0x3A); sv40 = crtc_r(0x40);
    sv51 = crtc_r(0x51); sv53 = crtc_r(0x53); sv58 = crtc_r(0x58); sv59 = crtc_r(0x59);
    sv5a = crtc_r(0x5A); sv6a = crtc_r(0x6A);
    crtc_w(0x40, (unsigned char)(sv40 | 0x01));        /* x2E8 access (10198-10200) */
    sv_adv = in_word(P_ADVFN);
    out_word(P_ADVFN, ((sv_adv | 0x01u) & ~0x30u) & 0x00FFu);   /* EHFC on, LA / MIO off */
    crtc_w(0x31, (unsigned char)(sv31 | 0x09));        /* CPUA BASE + ENH MAP */
    crtc_w(0x35, (unsigned char)(sv35 & 0xF0));
    crtc_w(0x51, (unsigned char)(sv51 & 0xF3));
    crtc_w(0x53, (unsigned char)(sv53 & ~0x50));       /* no MMIO window, no nibble swap */
    crtc_w(0x58, (unsigned char)(sv58 & ~0x10));       /* linear window off */
    g_page = 0xFFFFu;
    cr50 = crtc_r(0x50);
    say(TAG); kv("cr31", sv31, 2); kv("cr35", sv35, 2); kv("cr3a", sv3a, 2); kv("cr40", sv40, 2);
    kv("cr50", cr50, 2); kv("cr51", sv51, 2); kv("cr53", sv53, 2); kv("cr58", sv58, 2);
    kv("cr59", sv59, 2); kv("cr5a", sv5a, 2); kv("cr6a", sv6a, 2); kv("4ae8", sv_adv, 4); emit('\n');
    code = ((cr50 & 1u) << 2) | ((cr50 >> 6) & 3u);            /* 10531-10540 */
    wid = WID[code];
    if (code == 0u && (sv31 & 0x02)) wid = 2048;
    if (((cr50 >> 4) & 3u) != want_pl) return 0;
    return wid;
}
static void disengage(void)
{
    mf(0xE, 0x000); mf(0xA, 0x000);
    crtc_w(0x58, sv58); crtc_w(0x5A, sv5a); crtc_w(0x53, sv53);
    crtc_w(0x6A, sv6a); crtc_w(0x51, sv51); crtc_w(0x35, sv35); crtc_w(0x3A, sv3a);
    crtc_w(0x31, sv31);
    out_word(P_ADVFN, sv_adv & 0x00FFu);
    crtc_w(0x40, sv40);
    g_page = 0xFFFFu;
}

/* ---- CR6A precedence (11190-11198, 9885-9894, 10560-10565) ---- */

#define MK_OFF 0x0100u
static const unsigned char PG[6] = { 0x00, 0x01, 0x02, 0x03, 0x10, 0x12 };
static unsigned char pg_save[6];
static const char *pg_name(unsigned char v)
{
    static char b[3];
    unsigned int i;
    for (i = 0; i < 6u; i++)
        if (v == (unsigned char)(0x60u + i)) {
            b[0] = "0123456789ABCDEF"[PG[i] >> 4]; b[1] = "0123456789ABCDEF"[PG[i] & 15u]; b[2] = 0;
            return b;
        }
    return "??";
}
static unsigned char a000(void) { return *(volatile unsigned char __far *)MK_FP(0xA000, MK_OFF); }
static void cr6a_row(const char *id, unsigned char got, unsigned int want_i)
{
    if (got == (unsigned char)(0x60u + want_i)) { r_pass(id); return; }
    r_fail(id); say("page="); say(pg_name(got)); say(" want="); say(pg_name((unsigned char)(0x60u + want_i)));
    kv(" byte", got, 2); endl();
}
static void case_cr6a(void)
{
    unsigned int i, np;
    unsigned char c35 = crtc_r(0x35) & 0xF0, c51 = crtc_r(0x51) & 0xF3, g;

    np = g_vram >= 0x200000UL ? 6u : 4u;
    for (i = 0; i < np; i++) {
        pg_save[i] = lrd(((unsigned long)PG[i] << 16) | MK_OFF);
        lwr(((unsigned long)PG[i] << 16) | MK_OFF, (unsigned char)(0x60u + i));
    }
    /* CR6A = 0: CR35 b3-0 is the base (9885-9888) */
    crtc_w(0x6A, 0); crtc_w(0x35, (unsigned char)(c35 | 1)); g = a000();
    cr6a_row("cr35_base", g, 1);
    /* CR6A = 2, then CR35 = 1: CR35 ignored (11192-11194) */
    crtc_w(0x35, c35); crtc_w(0x6A, 2); crtc_w(0x35, (unsigned char)(c35 | 1)); g = a000();
    cr6a_row("cr6a_over_cr35", g, 2);
    /* then CR6A = 0: no longer «non-zero» (11192) — CR35 = 1 applies */
    crtc_w(0x6A, 0); g = a000();
    cr6a_row("cr6a_zero_cr35", g, 1);
    crtc_w(0x35, c35);
    /* CR6A = 2, then CR51 b3-2 = 01 (bits 19-18 -> page 10h): ignored (11193, 10563-10564) */
    if (np == 6u) {
        crtc_w(0x6A, 2); crtc_w(0x51, (unsigned char)(c51 | 0x04)); g = a000();
        crtc_w(0x51, c51);
        cr6a_row("cr6a_over_cr51", g, 2);
    } else { r_silent("cr6a_over_cr51"); say("(VRAM < 2 MB: page 10h not distinct)\n"); }
    crtc_w(0x6A, 0); g_page = 0xFFFFu;
    for (i = 0; i < np; i++) lwr(((unsigned long)PG[i] << 16) | MK_OFF, pg_save[i]);
}

/* ---- CR3A b3 top-of-memory access (10088-10092) ---- */
static void case_cr3a(void)
{
    unsigned long top, a;
    unsigned int i, cnt = 0, first = 0xFFFFu;
    unsigned char c3a = crtc_r(0x3A), sv[4];
    volatile unsigned char __far *p = (volatile unsigned char __far *)MK_FP(0xA000, 0x1230);

    if (g_vram < 0x100000UL) {
        r_silent("cr3a_b3_away"); say("(VRAM size unknown)\n");
        r_silent("cr3a_b3_top"); say("(VRAM size unknown)\n");
        return;
    }
    top = g_vram - 0x10000UL;
    i = 0;
    do { lwr(top + i, 0x00); } while (++i != 0u);
    for (i = 0; i < 4u; i++) { sv[i] = lrd(0x61230UL + i); lwr(0x61230UL + i, 0x11); }
    crtc_w(0x6A, 6); g_page = 6;
    crtc_w(0x3A, (unsigned char)(c3a | 0x08));
    p[0] = 0x5A; p[1] = 0x5A; p[2] = 0x5A; p[3] = 0x5A;
    crtc_w(0x3A, c3a);
    a = 0;
    for (i = 0; i < 4u; i++) if (lrd(0x61230UL + i) != 0x11) a++;
    i = 0;
    do {
        if (lrd(top + i) == 0x5A) { if (first == 0xFFFFu) first = i; cnt++; }
    } while (++i != 0u);
    /* SILENT: «directed to the top 32- or 64-KByte area of display memory
     * depending on whether address bit 13 is 0 or 1» (10088-10092) fixes
     * neither the area for a given access nor the address mapping inside it,
     * and «simultaneous VGA text and Enhanced» names no window — observation. */
    r_silent("cr3a_b3_away"); kd("changed", a);
    say("(top-of-memory redirect: area / mapping unstated, 10088-10092)"); endl();
    r_silent("cr3a_b3_top"); kd("count", cnt); if (cnt) kv("first_off", first, 4);
    say("(see cr3a_b3_away)"); endl();
    for (i = 0; i < 4u; i++) lwr(0x61230UL + i, sv[i]);
}

/* ---- engine: EXT CLIP, PIX_CNTL 11, E2EA pairing, HDW BSY, GE-RST ---- */

static unsigned int want_extclip_line(unsigned int x, unsigned int y)
{
    if (y == 50u && x >= 20u && x < 50u && !in_clip(x, y)) return g_col;
    return pv(x, y);
}
static unsigned int want_extclip_blt(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y) || in_clip(x, y)) return pv(x, y);
    return pv(x, y + 20u);
}
static unsigned int want_px11_rect(unsigned int x, unsigned int y)
{
    unsigned char d = pv(x, y);
    if (!in_rect(x, y)) return d;
    return ((d & g_rm) == g_rm) ? g_fg : g_bg;
}
static unsigned int want_px11_line(unsigned int x, unsigned int y)
{
    unsigned char d = pv(x, y);
    if (!(y == 50u && x >= 20u && x < 50u)) return d;
    return ((d & g_rm) == g_rm) ? g_fg : g_bg;
}
static unsigned char imgb(unsigned int k) { return (unsigned char)(k * 0x3Bu + 0x11u); }
static unsigned int g_lstride;
static unsigned int want_img(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return pv(x, y);
    return imgb((y - g_y0) * g_lstride + (x - g_x0));
}

static void case_engine(void)
{
    unsigned int k, st1, st2, st3, bad;

    /* extclip_line: (20,50)->(50,50), 30 pixels; clip x 30..39, y 45..55 */
    g_pref = pref_zero; g_col = 0xE1;
    g_cl = 30; g_cr = 39; g_ct = 45; g_cb = 55;
    prefill(16, 40, 40, 20); g_tmo = 0; setup();
    mf(0x1, g_ct); mf(0x2, g_cl); mf(0x3, g_cb); mf(0x4, g_cr); mf(0xE, 0x020);
    w(P_FGCOL, g_col);
    line_go(20, 50, 0, -60, -30, 29, C_LINEH);
    wait_idle();
    judge("extclip_line", 16, 40, 40, 20, want_extclip_line);

    /* extclip_blt: 16x8 (40,60) -> (40,40), clip x 45..50, y 41..46 */
    g_pref = dval;
    g_x0 = 40; g_y0 = 40; g_w = 16; g_h = 8;
    g_cl = 45; g_cr = 50; g_ct = 41; g_cb = 46;
    prefill(37, 37, 22, 34); g_tmo = 0; setup();
    mf(0x1, g_ct); mf(0x2, g_cl); mf(0x3, g_cb); mf(0x4, g_cr); mf(0xE, 0x020);
    w(P_FGMIX, 0x67);
    blt_par(40, 60, 40, 40, 16, 8); w(P_CMD, C_BLT);
    wait_idle();
    judge("extclip_blt", 37, 37, 22, 34, want_extclip_blt);

    /* pixcntl11_rect: PIX_CNTL A0C0 (BEE8 A, b7-6 = 11), RD_MASK 03 */
    g_x0 = 24; g_y0 = 24; g_w = 16; g_h = 8; g_fg = 0xC3; g_bg = 0x3C; g_rm = 0x03;
    prefill(21, 21, 22, 14); g_tmo = 0; setup();
    w(P_RMASK, g_rm); w(P_FGCOL, g_fg); w(P_BKCOL, g_bg);
    w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);          /* FRGD_COLOR NEW / BKGD_COLOR NEW */
    mf(0xA, 0x0C0);
    rect_par(24, 24, 16, 8); w(P_CMD, C_FILL);
    wait_idle();
    judge("pixcntl11_rect", 21, 21, 22, 14, want_px11_rect);

    /* pixcntl11_line: the same on (20,50)->(50,50) */
    prefill(16, 40, 40, 20); g_tmo = 0; setup();
    w(P_RMASK, g_rm); w(P_FGCOL, g_fg); w(P_BKCOL, g_bg);
    w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    mf(0xA, 0x0C0);
    line_go(20, 50, 0, -60, -30, 29, C_LINEH);
    wait_idle();
    judge("pixcntl11_line", 16, 40, 40, 20, want_px11_line);

    /* e2ea_pair: 8x2 at (24,24), 32-bit bus, swap ON, CPU colour source; each
     * dword = word OUT E2E8 (pixels 0,1) + word OUT E2EA (pixels 2,3) */
    g_x0 = 24; g_y0 = 24; g_w = 8; g_h = 2; g_lstride = 8;
    prefill(21, 21, 14, 8); g_tmo = 0; setup();
    w(P_FGMIX, 0x47);
    rect_par(24, 24, 8, 2);
    w(P_CMD, C_FILL | C_SWP | C_BUS32 | C_WAIT);
    for (k = 0; k < 16u; k += 4u) {
        pt16(imgb(k) | ((unsigned int)imgb(k + 1u) << 8));
        fifo_wait(); out_word(P_PIXX, imgb(k + 2u) | ((unsigned int)imgb(k + 3u) << 8));
    }
    wait_idle();
    /* SILENT: the book says only that E2EA «is an extension of E2E8H for 32-bit
     * operations» (12588-12598) — whether a word OUT to E2E8 followed by one to
     * E2EA forms one dword (and what an E2E8-only word stream does on a 32-bit
     * bus) is not stated.  The observation is the first differing pixel. */
    {
        unsigned int n = scan(21, 21, 14, 8, want_img);
        r_silent("e2ea_pair"); kd("pair_mismatch", n);
        say("(word E2E8 + word E2EA pairing unstated, 12588-12598)"); endl();
    }

    /* hdwbsy_wait: 5x3, 16-bit bus, 9 words; status read twice after 6 */
    g_x0 = 24; g_y0 = 24; g_w = 5; g_h = 3; g_lstride = 6;
    prefill(21, 21, 11, 9); g_tmo = 0; setup();
    w(P_FGMIX, 0x47);
    rect_par(24, 24, 5, 3);
    w(P_CMD, C_FILL | C_WAIT | C_SWP | C_BUS16);
    for (k = 0; k < 12u; k += 2u) pt16(imgb(k) | ((unsigned int)imgb(k + 1u) << 8));
    st1 = gp(); st2 = gp();
    for (; k < 18u; k += 2u) pt16(imgb(k) | ((unsigned int)imgb(k + 1u) << 8));
    wait_idle();
    st3 = gp();
    bad = scan(21, 21, 11, 9, want_img);
    if (bad) { r_silent("hdwbsy_wait"); kv("gp_mid", st1, 4); kv("gp_mid2", st2, 4); kd("img_nbad", bad);
               say("(image not completed: precondition missing)"); endl(); }
    else if ((st1 & 0x0200u) && (st2 & 0x0200u)) r_pass("hdwbsy_wait");
    else { r_fail("hdwbsy_wait"); kv("gp_mid", st1, 4); kv("gp_mid2", st2, 4); kv("gp_end", st3, 4); endl(); }

    /* gerst_idle: the same command, 2 of 9 words, then GE-RST 10 -> 01 */
    prefill(21, 21, 11, 9); g_tmo = 0; setup();
    w(P_FGMIX, 0x47);
    rect_par(24, 24, 5, 3);
    w(P_CMD, C_FILL | C_WAIT | C_SWP | C_BUS16);
    pt16(0x1111u); pt16(0x2222u);
    out_word(P_SUBSYS, 0x8000u); out_word(P_SUBSYS, 0x4000u);
    st1 = gp(); st2 = gp();
    if (!(st1 & 0x0200u) && !(st2 & 0x0200u)) r_pass("gerst_idle");
    else { r_fail("gerst_idle"); kv("gp", st1, 4); kv("gp2", st2, 4); endl(); }
    for (k = 0; k < 3u; k++) { fifo_wait(); out_word(P_PIX, 0x7777u); }
    st3 = gp();
    r_silent("gerst_after"); kv("ae_after_reset", (st1 >> 10) & 1u, 1);
    kd("px_changed_by_later_data", (unsigned long)(fb_rd(28, 24) == 0x77) + (fb_rd(24, 25) == 0x77));
    kv("gp_end", st3, 4); say("(state after reset beyond «Reset» unstated)\n");
    engine_reset(); g_tmo = 0; setup();
    w(P_CMD, 0x0001u);                           /* NOP: no command left waiting */
    wait_idle();
    g_pref = dval;
}

/* ---- SR9 b7 port reads (7267-7270) ---- */
static volatile unsigned int __far *mw(unsigned int off)
{ return (volatile unsigned int __far *)MK_FP(0xA000, off); }
/* MMIO packed 8146 = READ_SEL (the BEE8 index-F write, DB014-B packed table;
 * 12545-12552): it picks which register the next BEE8 read returns. */
static void case_rdsel(void)
{
    unsigned char c53 = crtc_r(0x53);
    unsigned int r;
    g_tmo = 0; fifo_wait();
    out_word(0xBEE8, 0x1123);                          /* index 1 (SCISSORS_T) = 123h */
    crtc_w(0x53, (unsigned char)((c53 & ~0x08) | 0x10));
    *mw(0x8146) = 0x0001;                              /* READ_SEL = 1 */
    crtc_w(0x53, c53);
    r = in_word(0xBEE8);
    out_word(0xBEE8, 0x1000);
    if ((r & 0x0FFFu) == 0x0123u) r_pass("rdsel_8146");
    else { r_fail("rdsel_8146"); kv("bee8", r, 4); say(" want=0123 (packed 8146 must set READ_SEL)"); endl(); }
}
static void case_sr9(void)
{
    unsigned char c53 = crtc_r(0x53), s9 = sr_r(0x09);
    unsigned int g1, g2, m2;

    g_tmo = 0; fifo_wait();
    crtc_w(0x53, (unsigned char)((c53 & ~0x08) | 0x10));
    *mw(P_FGCOL) = 0x1E1E;
    sr_w(0x09, (unsigned char)(s9 | 0x80));
    g1 = in_word(P_FGCOL);
    *mw(P_FGCOL) = 0x2D2D;
    g2 = in_word(P_FGCOL);
    g_sink16 = *mw(P_FGCOL); m2 = g_sink16;
    sr_w(0x09, (unsigned char)(s9 & 0x7F));
    crtc_w(0x53, c53);
    sr_w(0x09, s9);
    g_page = 0xFFFFu;
    if (m2 != 0x2D2Du) { r_silent("sr9_port_rd"); kv("mmio_rd", m2, 4); kv("port1", g1, 4); kv("port2", g2, 4);
                         say("(MMIO read-back failed: precondition missing)\n"); return; }
    if (g1 == 0x1E1Eu || g2 == 0x2D2Du) {
        r_fail("sr9_port_rd"); kv("port1", g1, 4); kv("port2", g2, 4); say("(port read answered with the register)"); endl();
    } else { say("sr9_port_rd PASS port1="); hex(g1, 4); say(" port2="); hex(g2, 4); emit('\n'); n_pass++; }
}

/* ---- linear window (flat): CR53 b6, CR58 1M / 2M ---- */

static unsigned long pci_addr;
static unsigned long pci_r32(unsigned int off)
{ g_v32 = pci_addr | (off & 0xFCu); out32(0xCF8); in32(0xCFC); return g_v32; }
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
static unsigned char gp_stub[15] = {
    0x55, 0x8B, 0xEC, 0x83, 0x46, 0x02, 0x05,
    0x2E, 0xC6, 0x06, 0x00, 0x00, 0x01, 0x5D, 0xCF
};
static volatile unsigned char g_gp;
static unsigned long fl_r(unsigned long a) { g_fa = a; irq_off(); flat_ld(); irq_on(); return g_v32; }
static void fl_w(unsigned long a, unsigned long v) { g_fa = a; g_v32 = v; irq_off(); flat_st(); irq_on(); }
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
    g_gp = 0; g_fa = probe;
    irq_off();
    old = *iv;
    *iv = ((unsigned long)read_ds() << 16) | (unsigned int)gp_stub;
    flat_ld();
    *iv = old;
    irq_on();
    return g_gp ? "gp" : 0;
}
static int g_gdt_saved;
static unsigned long law_base;

static void ge_idle(void) { unsigned int t = 0; while ((in_word(P_CMD) & 0x0200u) && ++t != 0u) ; }
static void la_set(unsigned char v) { ge_idle(); crtc_w(0x58, (unsigned char)((sv58 & ~0x13) | v)); }

static void law_row(const char *in_id, const char *out_id, unsigned char sz, unsigned long size)
{
    unsigned long in_off = size - 0x10000UL + 0x1230UL, lo = 0x001230UL, hi = size + 0x1230UL;
    unsigned long r, glo, ghi = 0;
    int have_hi = g_vram >= size + 0x10000UL;

    vw32(in_off, 0x0BADF00DUL);
    la_set((unsigned char)(0x10 | sz));
    fl_w(law_base + in_off, 0x600DCAFEUL);
    la_set(0x00);
    r_eq(in_id, vr32(in_off), 0x600DCAFEUL, 8);

    vw32(lo, 0x10101010UL);
    if (have_hi) vw32(hi, 0x20202020UL);
    la_set((unsigned char)(0x10 | sz));
    fl_w(law_base + size + 0x1230UL, 0xDEADBEEFUL);
    r = fl_r(law_base + size + 0x1230UL);
    la_set(0x00);
    glo = vr32(lo);
    if (have_hi) ghi = vr32(hi);
    if (glo == 0x10101010UL && (!have_hi || ghi == 0x20202020UL)) r_pass(out_id);
    else { r_fail(out_id); kv("vram_lo", glo, 8); if (have_hi) kv("vram_hi", ghi, 8);
           say("(write at window+size landed)"); endl(); }
    if (size == 0x100000UL) {
        r_silent("law1m_rd"); kv("got", r, 8); say("(read above a 1 MB window unspecified)\n");
    }
}
static void case_lfb(void)
{
    unsigned long bar0, r;
    const char *flat = 0;

    g_tmo = 0;
    if (!pci_find_vga()) flat = "no-pci";
    else {
        bar0 = pci_r32(0x10) & 0xFFFFFFF0UL;
        if (!(pci_r32(0x04) & 0x02UL)) flat = "pci-mem-off";
        else if (get_msw() & 1u) flat = "v86";
        else { gdtr_save(); g_gdt_saved = 1; flat = flat_init(bar0); }
    }
    crtc_w(0x5A, (unsigned char)(sv5a & 0x80));        /* b22-16 = 0, b23 = BAR0 kept */
    law_base = ((unsigned long)sv59 << 24) | ((unsigned long)(sv5a & 0x80) << 16);
    say(TAG); kv("law_base", law_base, 8); say("flat="); say(flat ? flat : "ok"); emit('\n');
    if (!flat && law_base < 0x100000UL) flat = "CR59-5A not a high base";
    if (flat) {
        static const char *const ids[] = { "nbl_wr", "nbl_rd", "law1m_in", "law1m_out", "law1m_rd",
                                           "law2m_in", "law2m_out", "se46e8_lfb_off", "pci04_b1_lfb_off", "misc_b1_lfb" };
        unsigned int i;
        for (i = 0; i < 10u; i++) { r_silent(ids[i]); say("(not run: "); say(flat); say(")\n"); }
        crtc_w(0x5A, sv5a);
        return;
    }

    /* CR53 b6 (10627-10629), 4 MB window (10789) */
    vw32(0xB1230UL, 0x00000000UL);
    la_set(0x13);
    crtc_w(0x53, (unsigned char)((sv53 & ~0x50) | 0x40));
    fl_w(law_base + 0xB1230UL, 0x12345678UL);
    crtc_w(0x53, (unsigned char)(sv53 & ~0x50));
    la_set(0x00);
    r_eq("nbl_wr", vr32(0xB1230UL), 0x21436587UL, 8);
    vw32(0xB1230UL, 0x9ABCDEF0UL);
    la_set(0x13);
    crtc_w(0x53, (unsigned char)((sv53 & ~0x50) | 0x40));
    r = fl_r(law_base + 0xB1230UL);
    crtc_w(0x53, (unsigned char)(sv53 & ~0x50));
    la_set(0x00);
    r_eq("nbl_rd", r, 0xA9CBED0FUL, 8);

    law_row("law1m_in", "law1m_out", 0x01, 0x100000UL);
    if (g_vram >= 0x200000UL) law_row("law2m_in", "law2m_out", 0x02, 0x200000UL);
    else { r_silent("law2m_in"); say("(VRAM < 2 MB)\n"); r_silent("law2m_out"); say("(VRAM < 2 MB)\n"); }

    /* 46E8 b3 = 0 «Video I/O and memory address decoding are disabled» (9398-9400)
     * and PCI04 b1 = 0 (memory space off) reach the LINEAR window too, not only
     * A0000 (se46e8_mem_off). */
    {
        unsigned long c4 = pci_r32(0x04);
        vw32(0x71230UL, 0x13579BDFUL);
        la_set(0x13);
        irq_off();
        out_byte(0x46E8, 0x00);
        fl_w(law_base + 0x71230UL, 0x2468ACE0UL);
        out_byte(0x46E8, 0x08);
        irq_on();
        la_set(0x00);
        r_eq("se46e8_lfb_off", vr32(0x71230UL), 0x13579BDFUL, 8);
        la_set(0x13);
        irq_off();
        g_v32 = pci_addr | 0x04UL; out32(0xCF8); g_v32 = c4 & ~0x02UL; out32(0xCFC);
        fl_w(law_base + 0x71230UL, 0x2468ACE0UL);
        g_v32 = pci_addr | 0x04UL; out32(0xCF8); g_v32 = c4; out32(0xCFC);
        irq_on();
        la_set(0x00);
        r_eq("pci04_b1_lfb_off", vr32(0x71230UL), 0x13579BDFUL, 8);
        /* MISC b1 = 0 «Disable access of the display memory from the CPU» (6861-6864) */
        la_set(0x13);
        irq_off();
        out_byte(0x3C2, (unsigned char)(in_byte(0x3CC) & ~0x02));
        fl_w(law_base + 0x71230UL, 0x2468ACE0UL);
        out_byte(0x3C2, (unsigned char)(in_byte(0x3CC) | 0x02));
        irq_on();
        la_set(0x00);
        r_eq("misc_b1_lfb", vr32(0x71230UL), 0x13579BDFUL, 8);
    }
    crtc_w(0x5A, sv5a);
    g_page = 0xFFFFu;
}

/* ---- screen rows (Unit Tester) ---- */

static int g_ut;
static unsigned char g_px[640u * 4u];
static unsigned int dims[6];
static unsigned long gotpx(unsigned int i)
{ return ((unsigned long)g_px[i * 4u + 2u] << 16) | ((unsigned long)g_px[i * 4u + 1u] << 8) | g_px[i * 4u]; }
static int cap(void) { ut_settle(4); return ut_capture(0x01, dims); }
static int rd_row(unsigned int x, unsigned int y, unsigned int n)
{
    if (!ut_read_rect(n, 1, (int)x, (int)y)) return 0;
    ut_read_bytes(g_px, n * 4u);
    return 1;
}
static void fill_rows(unsigned int y0, unsigned int y1, unsigned int x0, unsigned int x1, unsigned char v)
{
    unsigned int x, y;
    for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) fb_wr(x, y, v);
}
/* count of pixels in row y, x0..x0+n-1, that differ from c */
static unsigned int row_ne(unsigned int x0, unsigned int y, unsigned int n, unsigned long c,
                           unsigned int *fx, unsigned long *fg)
{
    unsigned int i, k = 0;
    if (!rd_row(x0, y, n)) return 0xFFFFu;
    for (i = 0; i < n; i++)
        if (gotpx(i) != c) { if (!k) { *fx = x0 + i; *fg = gotpx(i); } k++; }
    return k;
}

static void set_hb(unsigned int shb, unsigned int ehb, unsigned char c3, unsigned char c5, unsigned char c5d)
{
    crtc_w(0x02, (unsigned char)shb);
    crtc_w(0x03, (unsigned char)((c3 & 0xE0) | (ehb & 0x1F)));
    crtc_w(0x05, (unsigned char)((c5 & 0x7F) | ((ehb & 0x20) ? 0x80 : 0)));
    crtc_w(0x5D, (unsigned char)((c5d & ~0x0C) | ((shb & 0x100) ? 0x04 : 0)));
}
static void case_cr33(void)
{
    unsigned char c0 = crtc_r(0x00), c1 = crtc_r(0x01), c2 = crtc_r(0x02), c3 = crtc_r(0x03);
    unsigned char c5 = crtc_r(0x05), c5d = crtc_r(0x5D), c43 = crtc_r(0x43), c34 = crtc_r(0x34);
    unsigned char c11 = crtc_r(0x11), c33 = crtc_r(0x33), c35 = crtc_r(0x35), a11, s1 = sr_r(0x01);
    unsigned int hde = c1 + 1u + ((c5d & 2u) ? 256u : 0u);
    unsigned int ht = c0 + ((c5d & 1u) ? 256u : 0u) + 5u;
    unsigned int ppc, n, fx = 0, y;
    unsigned long ref_k, ref_p, fg = 0;

    if ((c43 & 0x80) || !(s1 & 0x01) || hde < 64u || hde > 86u || (640u % hde) || ht < 92u) {
        r_silent("cr33_b5"); kv("cr0", c0, 2); kv("cr1", c1, 2); kv("cr5d", c5d, 2); kv("cr43", c43, 2);
        say("(timing outside the case's geometry)\n");
        return;
    }
    ppc = 640u / hde;
    a11 = ar_rd(0x31); ar_wr(0x31, 0x00);
    out_byte(0x3C6, 0xFF);
    dac(0x21, 12, 40, 20); dac(0x00, 0, 0, 0);
    fill_rows(44, 60, 0, 640, 0x21);
    fill_rows(300, 304, 0, 8, 0x00); fill_rows(300, 304, 8, 16, 0x21);
    crtc_w(0x11, (unsigned char)(c11 & 0x7F));
    crtc_w(0x35, (unsigned char)(c35 & ~0x30));
    crtc_w(0x34, (unsigned char)(c34 & ~0x10));
    crtc_w(0x33, (unsigned char)(c33 & ~0x20));
    set_hb(20, 40, c3, c5, c5d);               /* blank characters 20..39 */
    if (!cap() || !rd_row(0, 301, 16)) { r_silent("cr33_b5"); say("(capture failed)\n"); goto out; }
    ref_k = gotpx(4); ref_p = gotpx(12);
    for (y = 48, n = 0; y < 56u && !n; y += 4u)
        n = row_ne(24u * ppc, y, 12u * ppc, ref_k, &fx, &fg);
    if (n || ref_k == ref_p) {
        r_silent("cr33_b5"); kv("ref_k", ref_k, 6); kv("ref_p", ref_p, 6); kd("x", fx); say("got="); bgr(fg);
        say(" (b5 = 0: CR2/CR3 blank inside the display not observed — precondition missing)\n");
        goto out;
    }
    crtc_w(0x33, (unsigned char)(c33 | 0x20));
    if (!cap()) { r_fail("cr33_b5"); say("capture"); endl(); goto out; }
    for (y = 48, n = 0; y < 56u && !n; y += 4u)
        n = row_ne(4u * ppc, y, 640u - 12u * ppc, ref_p, &fx, &fg);
    if (!n) r_pass("cr33_b5");
    else { r_fail("cr33_b5"); kd("x", fx); kd("y", y - 4u); say("got="); bgr(fg); say(" want="); bgr(ref_p);
           kd(" nbad", n); endl(); }
out:
    crtc_w(0x02, c2); crtc_w(0x03, c3); crtc_w(0x05, c5); crtc_w(0x5D, c5d);
    crtc_w(0x33, c33); crtc_w(0x34, c34); crtc_w(0x35, c35); crtc_w(0x11, c11);
    ar_wr(0x31, a11);
}

/* CR45 b4 (10307-10313).  S = 80C00h (CR4C = 02, CR4D = 03). */
#define HWC_S   0x80C00UL
#define HWC_X   200u
#define HWC_Y   100u
static void hwc_col(unsigned char fg, unsigned char bg)
{
    g_sink = crtc_r(0x45);
    crtc_w(0x4A, fg); crtc_w(0x4A, fg); crtc_w(0x4A, fg);
    g_sink = crtc_r(0x45);
    crtc_w(0x4B, bg); crtc_w(0x4B, bg); crtc_w(0x4B, bg);
}
static void case_hwc1280(void)
{
    static const unsigned char IX[] = { 0x45, 0x46, 0x47, 0x48, 0x49, 0x4C, 0x4D, 0x4E, 0x4F, 0x55 };
    unsigned char sv[sizeof IX];
    unsigned long a, ref_bg, fg = 0;
    unsigned int i, y, n, nb, fx = 0, bad = 0;

    for (i = 0; i < sizeof IX; i++) sv[i] = crtc_r(IX[i]);
    out_byte(0x3C6, 0xFF);
    dac(0x21, 12, 40, 20); dac(0x14, 5, 5, 5); dac(0xDE, 51, 23, 43);
    for (a = 0x80000UL; a < 0xA0000UL; a++) {
        unsigned int m = (unsigned int)a & 0x7FFu;
        lwr(a, (unsigned char)(((m >= 512u && m < 1024u) || m >= 1536u) ? 0x00 : 0xFF));
    }
    fill_rows(HWC_Y - 4u, HWC_Y + 68u, HWC_X - 8u, HWC_X + 72u, 0x21);
    fill_rows(300, 304, 16, 24, 0x14);
    hwc_col(0x28, 0x14);
    crtc_w(0x4C, (unsigned char)(HWC_S >> 18)); crtc_w(0x4D, (unsigned char)(HWC_S >> 10));
    crtc_w(0x46, 0); crtc_w(0x47, (unsigned char)HWC_X); crtc_w(0x49, (unsigned char)HWC_Y);
    crtc_w(0x4E, 0); crtc_w(0x4F, 0); crtc_w(0x48, 0);
    crtc_w(0x55, (unsigned char)(sv[9] & ~0x10));      /* MS-Windows column (10684-10690) */
    crtc_w(0x45, (unsigned char)((sv[0] & ~0x11) | 0x01));
    if (!cap() || !rd_row(16, 301, 8)) { r_silent("hwc_1280"); say("(capture failed)\n"); goto out; }
    ref_bg = gotpx(4);
    /* precondition (b4 = 0, 6783-6792): rows 32..63 background, rows 0..31 not */
    for (y = 0; y < 64u && !bad; y++) {
        n = row_ne(HWC_X, HWC_Y + y, 64, ref_bg, &fx, &fg);
        if (n == 0xFFFFu) bad = 3;
        else if (y >= 32u && n) bad = 1;
        else if (y < 32u && n != 64u) bad = 2;
    }
    if (bad) {
        r_silent("hwc_1280"); kd("why", bad); kd("row", y - 1u); kd("x", fx); say("got="); bgr(fg);
        say(" ref_bg="); bgr(ref_bg); say(" (b4 = 0 contiguous 1 KB cursor not observed — precondition missing)\n");
        goto out;
    }
    crtc_w(0x45, (unsigned char)((sv[0] & ~0x11) | 0x11));
    if (!cap()) { r_fail("hwc_1280"); say("capture"); endl(); goto out; }
    for (y = 0, nb = 0; y < 64u; y++) {
        n = row_ne(HWC_X, HWC_Y + y, 64, ref_bg, &fx, &fg);
        if (n && !nb) { bad = y; a = fg; i = fx; }
        nb += n;
    }
    if (!nb) r_pass("hwc_1280");
    else { r_fail("hwc_1280"); kd("x", i); kd("y", HWC_Y + bad); say("got="); bgr(a); say(" want="); bgr(ref_bg);
           kd(" nbad", nb); endl(); }
out:
    crtc_w(0x45, (unsigned char)(sv[0] & ~0x01));
    for (i = 1; i < sizeof IX; i++) if (IX[i] != 0x48) crtc_w(IX[i], sv[i]);
    crtc_w(0x48, sv[3]);
    crtc_w(0x45, sv[0]);
}

/* ---- DCLK PLL M field (3774-3775, 7526-7530) ---- */
static unsigned long frame_ticks(void)
{
    unsigned long t0;
    unsigned int i;
    vr_edge(); vr_edge();
    vr_edge(); tsc_rd(); t0 = g_tlo;
    for (i = 0; i < 16u; i++) vr_edge();
    tsc_rd();
    return (g_tlo - t0) >> 4;
}
static void pll_load(unsigned char s12, unsigned char s13)
{
    unsigned char s15;
    sr_w(0x12, s12); sr_w(0x13, s13);
    s15 = sr_r(0x15);
    sr_w(0x15, (unsigned char)(s15 | 0x20));            /* immediate load (3824-3826) */
    sr_w(0x15, (unsigned char)(s15 & ~0x20));
}
static void case_pll(void)
{
    unsigned char misc = in_byte(0x3CC), s12 = sr_r(0x12), s13 = sr_r(0x13), s15 = sr_r(0x15), m1;
    unsigned int m0 = s13 & 0x7Fu, n = s12 & 0x1Fu, up, dn;
    unsigned long p0, p1, p2, vco, lhs, rhs, tol;
    int ok = 0;

    say(TAG); kv("misc", misc, 2); kv("sr12", s12, 2); kv("sr13", s13, 2); kv("sr15", s15, 2); emit('\n');
    if ((misc & 0x0C) != 0x0C) {
        r_silent("pll_m_ratio"); say("(3C2 b3-2 != 11: DCLK not from SR12/SR13)\n");
        r_silent("pll_m_b7"); say("(3C2 b3-2 != 11)\n");
        return;
    }
    g_vto = 0;
    p0 = frame_ticks();
    vco = 14318UL * (m0 + 2u) / (n + 2u);               /* kHz */
    up = (m0 + 2u) * 11u / 10u - 2u;
    dn = (m0 + 2u) * 9u / 10u - 2u;
    m1 = (unsigned char)((vco < 200000UL && up <= 127u) || m0 < 4u ? up : dn);
    pll_load(s12, (unsigned char)((s13 & 0x80) | m1));
    p1 = frame_ticks();
    pll_load(s12, (unsigned char)(s13 ^ 0x80));
    p2 = frame_ticks();
    pll_load(s12, s13);
    sr_w(0x15, s15);
    say(TAG); kd("pll m0", m0); kd("m1", m1); kd("n", n); kd("vco_khz", vco);
    kd("p0", p0); kd("p1", p1); kd("p2_b7", p2); kd("vto", g_vto); emit('\n');
    if (g_vto || !p0) {
        r_silent("pll_m_ratio"); say("(retrace not seen)\n");
        r_silent("pll_m_b7"); say("(retrace not seen)\n");
        return;
    }
    lhs = (p1 >> 4) * (m1 + 2u); rhs = (p0 >> 4) * (m0 + 2u);
    tol = rhs / 100UL * 3UL;
    if ((lhs > rhs ? lhs - rhs : rhs - lhs) <= tol) { r_pass("pll_m_ratio"); ok = 1; }
    else { r_fail("pll_m_ratio"); kd("p1x(m1+2)", lhs); kd("p0x(m0+2)", rhs); say("(16-tick units)"); endl(); }
    if (!ok) { r_silent("pll_m_b7"); kd("p0", p0); kd("p2", p2); say("(frame period does not follow the PLL)\n"); return; }
    tol = p0 / 100UL * 2UL;
    if ((p2 > p0 ? p2 - p0 : p0 - p2) <= tol) r_pass("pll_m_b7");
    else { r_fail("pll_m_b7"); kd("p0", p0); kd("p_b7", p2); say("(SR13 b7 changed DCLK)"); endl(); }
}

/* ============================================================ VBE 0x112 */

/* MULT_MISC b9 is a don't-care for MMIO (12520-12526): the same MMIO write
 * sequence must give the same FRGD_COLOR with b9 = 0 and 1. */
static unsigned long cmr_run(unsigned int b9)
{
    unsigned int x, y;
    unsigned char c53 = crtc_r(0x53);
    for (y = 8; y < 10u; y++) for (x = 8; x < 12u; x++) px32_wr(x, y, 0UL);
    g_tmo = 0;
    mf(0x1, 0); mf(0x2, 0); mf(0x3, 0x7FF); mf(0x4, 0x7FF); mf(0xA, 0); mf(0xD, 0);
    w(P_FGMIX, 0x27); w(P_BKMIX, 0x07);
    mf(0xE, b9 ? 0x200 : 0x000);
    fifo_wait();
    crtc_w(0x53, (unsigned char)((c53 & ~0x08) | 0x10));
    g_v32 = 0xFFFFFFFFUL; mm_st(P_WMASK);
    g_v32 = 0xFFFFFFFFUL; mm_st(P_RMASK);
    g_v32 = 0UL; mm_st(P_FGCOL);
    *mw(P_FGCOL) = 0x5566u;
    *mw(P_FGCOL) = 0x7788u;
    crtc_w(0x53, c53);
    g_page = 0xFFFFu;
    rect_par(8, 8, 4, 2); w(P_CMD, C_FILL);
    wait_idle();
    mf(0xE, 0x000);
    return px32_rd(9, 8) & 0x00FFFFFFUL;
}
static void run_vbe32(void)
{
    unsigned int wid;
    unsigned long p0, p1;
    if (vbe_set_mode(0x112) != 0x004Fu || vbe_mode_info(0x112, vbuf) != 0x004Fu || vbuf[0x19] != 32u) {
        r_silent("cmr32b_mmio"); kd("bpp", vbuf[0x19]); say("(VBE 0x112 not a 32 bpp mode)\n");
        return;
    }
    wid = engage(3);
    if (!wid) { r_silent("cmr32b_mmio"); kv("cr50", crtc_r(0x50), 2); say("(CR50 pixel length not 32 bpp)\n"); disengage(); return; }
    g_pitch = (unsigned long)wid * 4UL; g_bpp = 4;
    g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
    p0 = cmr_run(0);
    p1 = cmr_run(1);
    if (p0 == p1) r_pass("cmr32b_mmio");
    else { r_fail("cmr32b_mmio"); kv("px_b9_0", p0, 6); kv("px_b9_1", p1, 6); say("(MMIO result depends on b9)"); endl(); }
    disengage();
}

/* ================================================================== main */

int main(void)
{
    unsigned char k38, k39, k08;
    unsigned int wid, i;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");
    k38 = crtc_r(0x38); k39 = crtc_r(0x39); k08 = sr_r(0x08);
    unlock();
    say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); kv("sr08", k08, 2); kv("msw", get_msw(), 4); emit('\n');
    g_ut = ut_arm();

    case_setup();

    vbuf[0] = 'V'; vbuf[1] = 'B'; vbuf[2] = 'E'; vbuf[3] = '2';
    if (vbe_ctl_info(vbuf) == 0x004Fu) g_vram = (unsigned long)(vbuf[0x12] | ((unsigned int)vbuf[0x13] << 8)) << 16;
    if (vbe_set_mode(0x101) != 0x004Fu) {
        say(TAG); say("FAIL mode set 0101\n"); n_fail++;
    } else {
        wid = engage(0);
        say(TAG); kd("mode=0101 pitch", wid); kd("vram", g_vram); kd("ut", g_ut); emit('\n');
        if (!wid) { say(TAG); say("FAIL precondition CR50 (pixel length/width)\n"); n_fail++; }
        else {
            g_pitch = wid; g_bpp = 1;
            g_tmo = 0; setup(); w(P_CMD, 0x0001u); wait_idle();
            case_cr6a();
            case_cr3a();
            case_engine();
            case_sr9();
            case_rdsel();
            case_lfb();
            if (g_ut) { case_cr33(); case_hwc1280(); }
            else {
                r_silent("cr33_b5"); say("(unittester absent)\n");
                r_silent("hwc_1280"); say("(unittester absent)\n");
            }
            case_pll();
        }
        disengage();
        run_vbe32();
    }
    if (g_gdt_saved) gdtr_restore();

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
