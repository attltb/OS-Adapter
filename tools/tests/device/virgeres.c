/*
 * tools/tests/device/virgeres.c
 *
 * ViRGE/DX «잔여 항목» 적합성 스위트 ⑨ — docs/device/CONFORMANCE-VIRGE-DX.md 끝
 * 절 «## 남은 없음·부분 (2026-10-07 재집계)» 의 ViRGE 고유 항목 가운데, 책이
 * 값을 «정확히» 정하고 .COM 이 관측할 수 있는 것만 본다.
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
 * 끝:  [VIRGERES] summary pass= fail= silent= tmo=
 *      [VIRGERES] end
 * 보고는 VGAREP.TXT · 0xE9 로 바로, 끝에 INT 10h 모드 3 뒤 화면에 다시 찍는다.
 * 건드린 레지스터는 전부 되돌린다(잠금 열쇠 CR38/CR39/SR08 은 맨 끝에).  예외: 커서 색 스택
 * CR4A/4B 는 되읽기 규칙이 없어(10870-10908) 남는다 — 커서는 꺼 둔다.
 *
 * 구성 (전부 실모드 — 픽스처 메뉴 4 = HIMEMX 만.  평면 32 비트 접근은 virgemix
 * 와 같은 unreal 모드, V86 이면 그 행만 SILENT.  화면 행 hwc_1280 은 Unit Tester
 * (READ_RECT, BGRX) — 없으면 SILENT).
 *
 *  A. 텍스트 모드 3 (VBIOS 가 둔 그대로)
 *   d13_cr3f_ro          CR3F 공정 ID 는 Read Only — 쓰기가 읽기값을 못 바꾼다 (델타 2546-2554)
 *   d27_cr23_rw          CR23 Read/Write — CR39=A5 에서 쓴 값이 읽힌다 (델타 2506-2513)
 *   d27_cr23_a5_gate     CR39≠A5 면 CR23 쓰기가 효과 없다 «A5H must first be programmed» (델타 2511-2512)
 *   d28_cr26             SILENT — Read Only 인데 «BIOS must write 00H» (델타 2522-2535 자체 모순)
 *   cr69_rw              CR69 b3-0 R/W (11570-11583)
 *   cr69_vs_cr31         CR31 b5-4 쓰기가 CR69 를 바꾸지 않는다 (11570-11583 · 17733 별개 레지스터)
 *   cr31_b54_rw          CR69≠0 에서도 CR31 b5-4 는 쓴 값이 읽힌다 («ignored» 는 기능, R/W 17733)
 *   cr51_b10_rw          CR51 b1-0 도 같다 (10975-10986)
 *   clk_clr              SR14 b4 토글 → SR16:SR17 = 0000 (9881-9889 · 3707-3720)
 *   clk_hold             SR14 b2=0 동안 계수기 0000 유지 (9876-9879)
 *   clk_count            SR14 b2=1 Δt>0 뒤 계수 > 0 (3716-3721 «count of clock cycles executed»)
 *   clk_frozen           b2=0 뒤 두 번 읽은 값이 같다 (3716-3721: b2=1 은 Δt 동안만)
 *   clk_mclk             SILENT — 계수 vs SR10/11 MCLK (Δt 를 정확히 못 잰다, 3722-3725 «2 or 3 counts»)
 *   pci04_io_gate        PCI 04 b0=0 동안 I/O 쓰기(3CE)가 안 닿는다 (16792-16794, 델타 2428-2429)
 *   d10_mirror           PCI 2Ch = CR84:CR83:CR82:CR81 (델타 2047-2056, 2597-2662) — CR37 b2=0 일 때
 *   d10_mirror_wr        CR81-84 를 쓰면 PCI 2Ch 가 따라온다 (같은 곳)
 *   d10_cr81_rw          CR81 Read/Write (델타 2601-2611)
 *   d9_pci2c_rom         CR37 b2=1 이면 PCI 2Ch 읽기 = ROM C0040-C0043 (델타 2063-2083)
 *   d9_cr8x_copy         그 ROM 값이 CR81-84 로 복사된다 (델타 2080-2082)
 *  B. VBE 0x101 (640x480x8, A0000 64K 창은 CR6A 페이지)
 *   bank_cr6a_over_cr35  CR6A≠0 이면 CR35 b3-0 무시 — 나중에 쓴 CR35 가 이기면 안 된다 (11603-11606, 10233-10240)
 *   bank_cr35_if_cr6a0   CR6A=0 이면 CR35 b3-0 가 64K 페이지 (10233-10240)
 *   bank_cr31b0_off      CR31 b0=0 이면 CR35/CR6A 오프셋 비활성 → 페이지 0 (10233-10236, 11606)
 *   cr40_gate            CR40 b0=0 동안 S3d 레지스터 쓰기가 안 닿는다 (18031-18032, 10708-10710; 화면 끔 델타 2175-2177)
 *   cr53b5_10_reg/_a000  CR53 b4-3=10 + b5: MMIO 창 = B8000-BFFFF (오프셋 8000-FFFF), A0000 은 VGA 메모리 (5768-5774)
 *   cr53b5_11_reg/_a000  같은 것을 b4-3=11 (구+신 MMIO, 5768-5770) 로
 *   cr65_b2_gate         CR65 b2 의 두 값 중 정확히 하나만 MMIO RAMDAC 쓰기를 허용 (11394-11398 ↔ 3484-3487:
 *                        극성이 모순이라 극성은 판정하지 않고 «게이트가 있다» 만)
 *   sig_reset_ff         SR18 b1 토글(리셋) 뒤 클럭 없이 R/G/B 읽기 = NOT 0 = FF (3532-3533, 3562-3575, 10055-10075)
 *   sig_frame_black      검은 화면(색 0 = 000, AR11 = 0, CR33 b5=1) 한 프레임 클럭 → 책의 식으로 계산한 값
 *                        (3501-3575 · 11669-11682 · 10353-10356; IN = 0, 활성 화소 수 = CRTC 표시 폭×높이)
 *   fill_xy00/_xy10/_xy01 채우기는 XP/YP 와 무관하게 RDEST = 왼쪽 위 (12508-12529 «upper left hand corner of
 *                        the filled rectangle»; 책의 채우기 예 6538-6553 은 XP=YP=0, «must be specified» 에 없음)
 *   img_xy00 / mono_xy00 CPU 소스 BitBLT 도 XP=YP=0 에서 왼쪽 위부터 (책의 CPU 소스 예 6219-6240 · 6312-6330 이
 *                        XP=YP=0 이고 방향을 «must be specified» 에서 뺀다 — 화면 BitBLT 6190-6194 는 넣는다)
 *   altport_ctl          대조: 신 MMIO 이미지 포트 100 0000 (5812-5815) 로 CPU 컬러 BLT
 *   altport_d000         대체 이미지 포트 100 D000-100 EFFF 로 같은 BLT (12325-12329)
 *   mm8510_rw            MM8510 b0 R/W (델타 2941-2956)
 *   mm8510_or            3C3 b0=0 인데 칩이 동작하면 MM8510 b0=1 이어야 (델타 2953-2956 «ORed with 3C3H_0»)
 *   mm8204_rw            MM8204 b9 (LPR) R/W, 다른 b10-0 필드 불변 (15300-15349)
 *   mm8204_b30           DX: b30 «Reserved = 1» (델타 2273-2275)
 *   mm81cc_b7_clr        CR66 b5=1 에서 MM81CC b7=1 은 «automatically cleared to 0» (델타 2194-2199, 2209-2213)
 *   vdma_en_rd0          MM8588 R/W: 0 을 쓰면 b0=0 (15862-15881)
 *   cdma_en_rd0          MM859C R/W: 0 을 쓰면 b0=0 (15988-16005)
 *   ser_e8_wr/_rd        CR6F b2-1=00: 직렬 포트 = I/O E8h (11711-11723, 16473-16520)
 *   ser_e2_wr            CR6F b2-1=01: I/O E2h (11711-11715)
 *   ser_e2_not_e8        그때 E8h 는 직렬 포트가 아니다
 *   ser_mmio_only        CR6F b2=1: MMIO FF20 만 — E2/E8 쓰기 안 닿음 (11717-11722)
 *   cdma_en_rd           MM859C b0=1 이 읽힌다 (15988-16005)
 *   cdma_reg             명령 DMA: 헤더(개수 1, 레지스터 A4D4) + 값 → SRC_BASE 가 그 값 (7424-7477, 15895-16005)
 *   cdma_rp              RP 가 WP 까지 자동 진행 (7437-7442, 15955-15980)
 *   cdma_cddon           SILENT — MM8504 b5 (활성 비트 없이도 서는지 책이 안 말함 15569-15571, 15648)
 *   cdma_bm_off          PCI 04 b2=0 이면 DMA 가 안 돈다 (16800-16802)
 *   pat_narrow           SILENT — 패턴 RAM 바이트/워드 쓰기 (책은 dword 레지스터만 말함 11833-11862, 18036-18046)
 *   str_narrow           SILENT — 스트림 레지스터(8194) 바이트/워드 쓰기 (접근 폭 문장 없음)
 *   fifo_ovf             SILENT — MM8504 b2 (넘침의 정의·발생 조건이 책에 없다 15557-15560, 15648-15651)
 *   rst_8504_abort       CPU 소스 8x4 BLT 에 앞 절반(4 dword)만 주고 MM8504 b15-14 = 10 → 01 뒤 나머지를
 *                        보내면 뒤 절반은 prefill 그대로, 앞 절반은 그려져 있다 (15693-15699 «Reset»;
 *                        앞 절반이 안 그려졌으면 SILENT — 선행조건)
 *   rst_cr66_abort       같은 것을 CR66 b1 = 1 → 0 (11438-11442 «same effect as … 10b») 으로 — CR66 복원
 *   rst_engine_runs      그 뒤 작은 채우기가 그려진다 (엔진이 다시 돈다).  10b 뒤 01 을 쓸 때까지
 *                        엔진이 묶여 있는지는 책이 말하지 않아, 두 경로 다 다음 명령 전에 MM8504 = 01
 *                        을 쓴다 (CR66 경로는 b1 을 지운 뒤에도)
 *   hwc_1280             CR45 b4: 8 bpp 면 커서 저장 = 시작 주소의 2 KB 줄마다 끝 512 바이트, CR4D
 *                        b1-0 = 11 (10816-10822; MS-Windows 디코드 CR55 b4=0 11130-11132, 표 7308-7312).
 *                        Unit Tester 로 화면을 읽는다 — b4=0 의 연속 1 KB 커서가 안 보이면 SILENT
 *   pci04_mem_a000       PCI 04 b1=0 동안 A0000 쓰기가 안 닿는다 (16796-16798)
 *   pci04_mem_mmio       같은 동안 구 MMIO 레지스터 쓰기가 안 닿는다 (16796-16798)
 *   d8_cr37_io_gate      CR37 b0=0 이면 I/O 가 꺼진다 — 3CE 쓰기 안 닿음, MMIO 83D4/83D5 로 되살린다
 *                        (델타 2168-2170, 2428-2429)  ★맨 마지막 행
 *
 * 건너뛴 항목과 이유 (카탈로그 «남은 없음·부분» 중 ViRGE 고유):
 *   표준 VGA (다른 스위트): CR14 b4 · CR17 b2/b3/b7 · AR10 b1 · 3C2 b1/b5-7 · 3?A b5-4 · 3C3 b0 ·
 *     SR1 b2/b4 · SR3 · SR4 b1 · CR3/CR4/CR5 · CR14 b5 · CR16 · GR6 b1 · §13 VGA 표.
 *   화면에만 나타남(.COM 관측 불가): CR33 b5 테두리(시그니처 절차에 쓰기만 한다) ·
 *     CR1/CR2/CR5D 확장 · CR3C · CR43 b7 · CR13/CR31 b3 dword 강제 · CRE/CRF+CR69 커서 위치 ·
 *     CRC/CRD+CR69 시작 주소의 «화면» 효과(되읽기만 판정) · CR67 모드 8 · 스트림 모드 01 · SR18 b7 ·
 *     SRD DPMS · 스트림 부 C 의 표시 효과 전부 · D36/D39/D40/D41.
 *   책이 정확히 안 정함: CR3A b3(주소 b13 → 32/64K «영역» 안 위치·평면 배치 침묵) · CR32 b6(문단이
 *     시작 주소 얘기, CPU 랩 침묵) · CR58 b1-0 1/2 MB 창(BAR0 64 MB 디코드 16931-16938 · 표 15-1 16 MB
 *     와 충돌) · SR9 b7(ViRGE 에 «확장 레지스터용 PIO» 가 무엇인지 침묵 9595-9600) · MM850C b0
 *     (엔진 허용의 관측 효과 침묵, virgemix enh_both_off) · 3D 8 bpp 목적지(고러드 RGB → 인덱스
 *     변환 침묵 13252-13253) · D57 B504/B508 b19-0(소프트웨어 제약, 관측 차이 없음 델타 2291-2321) ·
 *     CPU 소스 BitBLT 의 XP/YP 가 «1» 이 아닌 다른 조합의 데이터 순서 · 패턴/스트림 접근 폭(SILENT 로만).
 *   리셋: 진행 중 명령의 중단만 판정(rst_*) — 그 밖에 리셋이 «무엇을» 지우는지(레지스터·FIFO·
 *     메모리 제어기)는 책이 침묵 (virgemix reset_* SILENT/비교).
 *   전원값·스트랩(POST 가 덮거나 핀 의존): SR10/11 45 MHz · CR37 b3 · PCI 04 기본값 · CR6F 전원값 ·
 *     D17 340 MHz(DCLK 계수를 Δt 로 정확히 못 잰다).
 *   외부 장치·자체 모순 DMA: 비디오 DMA(8580-8588 · HD DON — 방향 비트가 7409-7410 «1 = 시스템→LPB» ↔
 *     15813-15814 «1 = 비디오→시스템» 으로 모순) · MPC 8220/8224 · LPB FF00-FF5C 전부 · 81CC b4-6 ·
 *     D46/D47/D50/D51 · LPB INT.
 *   이미 다른 스위트: 64K 선형 창 + CR6A (virgemix law64) · CR66 b0/MM850C b0 OR (virgemix).
 *   의도적·델타 일치: PCI 02h 8A01 (델타 2427) · CR2E=01 (델타 2158).
 *
 * ★우리 축의 예상 FAIL (소스 읽기 기준, 실행 전 — 보고서에 file:line):
 *   d13_cr3f_ro · d27_cr23_a5_gate · cr69_vs_cr31 · cr31_b54_rw · cr51_b10_rw · clk_count ·
 *   d10_mirror · d10_mirror_wr · d9_* · pci04_io_gate · bank_cr6a_over_cr35 · bank_cr31b0_off ·
 *   cr40_gate · cr53b5_11_reg · cr65_b2_gate · sig_* · fill_xy00/_xy10/_xy01 · img_xy00 ·
 *   mono_xy00 · altport_d000 · mm8204_rw · mm81cc_b7_clr · vdma_en_rd0 · cdma_en_rd0 ·
 *   ser_e8_wr/_rd · ser_e2_wr · cdma_reg · cdma_rp · rst_8504_abort · rst_cr66_abort · hwc_1280 ·
 *   pci04_mem_* · d8_cr37_io_gate.
 *   우연 PASS 주의: cdma_en_rd · mm8204_b30 (미디코드 레지스터가 all-ones) · clk_clr/_hold/_frozen
 *   (계수기가 없어 늘 0) · cdma_bm_off (DMA 가 아예 없다) · ser_e2_not_e8 / ser_mmio_only (포트 없음).
 *
 *   tools/verify-vga.sh virgeres          (양축)
 *   tools/verify-vga.sh --ours virgeres   (우리 축만)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[VIRGERES] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] \
    modify [ax bx cx dx si di];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax] \
    modify [bx cx dx si di];

/* ★Watcom 은 volatile 포인터를 거쳐도 버려지는 읽기를 지운다 — 부작용 읽기는 여기에 담는다. */
unsigned char g_sink;
unsigned long g_sinkl;

/* ------------------------------------------------------------------ report */

static char line[128];
static unsigned int line_n;
static unsigned int rep_h;
static char scr[7168];          /* replayed on the text screen at the end */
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
static void want8(const char *id, unsigned int got, unsigned int want)
{
    if (got == want) { r_pass(id); return; }
    r_fail(id); kv("got", got, 2); kv("want", want, 2); emit('\n');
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
 * are to be programmed only so (델타 2175-2177, 2191-2193). */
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

/* AR access with ENB PLT = 1 (display stays on; non-palette registers only) */
static unsigned char ar1_r(unsigned char i)
{ unsigned char v; g_sink = in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); v = in_byte(0x3C1); g_sink = in_byte(0x3DA); return v; }
static void ar1_w(unsigned char i, unsigned char v)
{ g_sink = in_byte(0x3DA); out_byte(0x3C0, (unsigned char)(i | 0x20)); out_byte(0x3C0, v); g_sink = in_byte(0x3DA); }

/* 3DA b3 = VSYNC active (7637-7639).  Bounded; returns 0 on timeout. */
static int wait_vs(unsigned int level)
{
    unsigned long t;
    for (t = 0; t < 0x400000UL; t++)
        if (((in_byte(0x3DA) >> 3) & 1u) == level) return 1;
    return 0;
}
static int vs_rise(void) { return wait_vs(0) && wait_vs(1); }

/* DAC entry read/write through the standard ports (9440-9500) */
static void dac_rd(unsigned char i, unsigned char *c)
{ out_byte(0x3C7, i); c[0] = in_byte(0x3C9); c[1] = in_byte(0x3C9); c[2] = in_byte(0x3C9); }
static void dac_wr(unsigned char i, const unsigned char *c)
{ out_byte(0x3C8, i); out_byte(0x3C9, c[0]); out_byte(0x3C9, c[1]); out_byte(0x3C9, c[2]); }

/* ------------------------------------------------------------ 32-bit access
 * (virgemix) MMIO through the old window (one dword instruction), PCI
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
static void pci_w32(unsigned int off, unsigned long v)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    g_v32 = v; pd_out(0xCFC);
}
/* Command register only: the status half (b31-16) is write-1-to-clear, so 0 there. */
static void pci_cmd_w(unsigned int cmd) { pci_w32(0x04, (unsigned long)cmd); }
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
static unsigned long vr32(unsigned long a) { return *(unsigned long __far *)fbp(a); }
static void vw32(unsigned long a, unsigned long v) { *(unsigned long __far *)fbp(a) = v; }
static unsigned long a000_r32(unsigned int off) { return *(volatile unsigned long __far *)MK_FP(0xA000, off); }

/* ------------------------------------------------------------ S3d MMIO
 * Old MMIO window, CR53 b4-3 = 10 (5768-5779), as virge2d. */

static unsigned char c53o;              /* CR53 of the current mode, MMIO off */
static void cr53x(unsigned char v) { crtc_w(0x53, (unsigned char)((c53o & ~0x7E) | v)); }
static void mmio_on(void) { cr53x(0x10); }
static void mmio_off(void) { cr53x(0x00); }
static unsigned long mm_r(unsigned int off) { mm_ld(0xA000, off); return g_v32; }
static void mm_w(unsigned int off, unsigned long v) { g_v32 = v; mm_st(0xA000, off); }
static void mm8_w(unsigned int off, unsigned char v) { *(volatile unsigned char __far *)MK_FP(0xA000, off) = v; }
static void mm16_w(unsigned int off, unsigned int v) { *(volatile unsigned int __far *)MK_FP(0xA000, off) = v; }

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

/* destination geometry: 8 bpp, 640 bytes stride */
static unsigned long g_dir = C_XP | C_YP;   /* XP/YP of the next command */
#define FD (C_DE | g_dir)

static void setup(void)
{
    w32(R_CMD, K_NOP);                  /* disarm autoexecute (12286-12287) */
    w32(R_SRC_BASE, 0);
    w32(R_DST_BASE, 0);
    w32(R_CLIP_LR, XY(0, 639));
    w32(R_CLIP_TB, XY(0, 479));
    w32(R_STRIDE, XY(640, 640));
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

/* ------------------------------------------------------------ pixels (8 bpp) */

static unsigned long px_rd(unsigned int x, unsigned int y)
{ return *fbp((unsigned long)y * 640UL + x); }
static void px_wr(unsigned int x, unsigned int y, unsigned long v)
{ *fbp((unsigned long)y * 640UL + x) = (unsigned char)v; }
static unsigned long dv(unsigned int x, unsigned int y)
{
    unsigned long v = (unsigned long)x * 0x9E37UL + (unsigned long)y * 0x7F4A1UL +
                      ((unsigned long)(x ^ y) << 11) + 0x5A3C1UL;
    v ^= v >> 7;
    return v & 0xFFUL;
}
static void prefill(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    unsigned int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) px_wr(x, y, dv(x, y));
}

typedef unsigned long (*wantfn)(unsigned int x, unsigned int y);

static unsigned int f_x, f_y;
static unsigned long f_got, f_want;
static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h, wantfn f)
{
    unsigned int x, y, n = 0;
    unsigned long want, got;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            want = f(x, y);
            got = px_rd(x, y);
            if (got != want) {
                if (!n) { f_x = x; f_y = y; f_got = got; f_want = want; }
                n++;
            }
        }
    return n;
}
static void judge(const char *id, unsigned int x0, unsigned int y0,
                  unsigned int w, unsigned int h, wantfn f)
{
    unsigned int n = scan(x0, y0, w, h, f);
    say(id);
    if (!n) { say(" PASS"); n_pass++; }
    else {
        say(" FAIL x="); dec(f_x); say(" y="); dec(f_y);
        say(" got="); hex(f_got, 2); say(" want="); hex(f_want, 2);
        say(" nbad="); dec(n);
        n_fail++;
    }
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
    emit('\n');
}

static void cbegin(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h)
{
    prefill(x0, y0, w, h);
    g_tmo_case = 0;
    mmio_on();
    setup();
}
static void cend(void) { wait_idle(); w32(R_CMD, K_NOP); mmio_off(); }

static unsigned int g_x0, g_y0, g_w, g_h;
static unsigned long g_col, g_fg, g_bg;
static unsigned int g_mono;
static void geo(unsigned int x, unsigned int y, unsigned int w, unsigned int h)
{ g_x0 = x; g_y0 = y; g_w = w; g_h = h; }
static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }
/* ROP F0 = P; a fill forces P = PAT_FG (12128-12138, 6539-6542) */
static unsigned long want_fill(unsigned int x, unsigned int y)
{ return in_rect(x, y) ? g_col : dv(x, y); }

/* CPU image (virge2d): bytes in address order as little-endian dwords; ITA 10
 * = every line starts at the next dword (12357-12370). */
static unsigned char g_img[64];
static unsigned int g_ls[4];
static unsigned char imgb(unsigned int k) { return (unsigned char)(k * 0x3Bu + 0x11u); }
static unsigned int layout(unsigned int w, unsigned int h, unsigned int mono)
{
    unsigned int y, pos = 0, lb = mono ? (w + 7u) / 8u : w;
    for (y = 0; y < h; y++) {
        g_ls[y] = pos;
        pos += (lb + 3u) & ~3u;
    }
    return pos / 4u;
}
static unsigned long img_dw(unsigned int i)
{
    return g_img[i * 4u] | ((unsigned long)g_img[i * 4u + 1u] << 8) |
           ((unsigned long)g_img[i * 4u + 2u] << 16) | ((unsigned long)g_img[i * 4u + 3u] << 24);
}
static void img_send(unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++) w32((i * 4u) & 0x7FFCu, img_dw(i));
}
static unsigned long want_img(unsigned int x, unsigned int y)
{
    unsigned int p;
    if (!in_rect(x, y)) return dv(x, y);
    if (g_mono) {
        p = g_ls[y - g_y0] * 8u + (x - g_x0);
        return ((g_img[p >> 3] >> (7u - (p & 7u))) & 1u) ? g_fg : g_bg;   /* 12177-12179 */
    }
    return g_img[g_ls[y - g_y0] + (x - g_x0)];
}
static void fill_imgb(void)
{ unsigned int k; for (k = 0; k < sizeof g_img; k++) g_img[k] = imgb(k); }

/* ================================================================ A
 * Text mode 3. */

/* CR3F «Read Only» (델타 2546-2554). */
static void case_cr3f(void)
{
    unsigned char r0 = crtc_r(0x3F), r1;
    crtc_w(0x3F, (unsigned char)~r0);
    r1 = crtc_r(0x3F);
    crtc_w(0x3F, r0);
    if (r1 == r0) r_pass("d13_cr3f_ro");
    else { r_fail("d13_cr3f_ro"); kv("before", r0, 2); kv("after_write", r1, 2); kv("wrote", (unsigned char)~r0, 2); emit('\n'); }
}

/* CR23 Read/Write, «For this to be effective, A5H must first be programmed into
 * CR39» (델타 2506-2513).  CR26 (델타 2522-2535): «Read Only» and yet «The BIOS
 * must write 00H to this register» — SILENT, observed only. */
static void case_cr23_26(void)
{
    unsigned char o23 = crtc_r(0x23), r1, r2, o26, a, b, c;
    crtc_w(0x23, 0x01); r1 = crtc_r(0x23); crtc_w(0x23, o23);
    crtc_w(0x39, 0x00); crtc_w(0x23, (unsigned char)(o23 ^ 0x01)); r2 = crtc_r(0x23);
    crtc_w(0x39, 0xA5); crtc_w(0x23, o23);
    want8("d27_cr23_rw", r1, 0x01);
    if (r2 == o23) r_pass("d27_cr23_a5_gate");
    else { r_fail("d27_cr23_a5_gate"); kv("cr39", 0, 2); kv("wrote", (unsigned char)(o23 ^ 0x01), 2); kv("got", r2, 2); kv("want", o23, 2); emit('\n'); }

    o26 = crtc_r(0x26);
    crtc_w(0x26, 0x00); a = crtc_r(0x26);           /* the BIOS step, CR23 = 00 */
    g_sink = in_byte(0x3DA); out_byte(0x3C0, 0x31);  /* AR index 11h, PAS on, AFF = data */
    b = crtc_r(0x26);
    g_sink = in_byte(0x3DA); out_byte(0x3C0, 0x20); g_sink = in_byte(0x3DA);
    c = crtc_r(0x26);
    r_silent("d28_cr26"); kv("cr23", o23, 2); kv("rd0", o26, 2); kv("after_wr00", a, 2);
    kv("ar_idx31_aff1", b, 2); kv("ar_idx20_aff0", c, 2);
    say("(Read Only vs «BIOS must write 00H» 델타 2522-2530; reserved content unspecified)\n");
}

/* CR69 b3-0 (11570-11583) vs the old start bits CR31 b5-4 (17733) and CR51
 * b1-0 (10983-10986): three R/W registers; «ignored» is about the display start,
 * not about what the registers read. */
static void case_cr69(void)
{
    unsigned char o31 = crtc_r(0x31), o51 = crtc_r(0x51), o69 = crtc_r(0x69), r;
    crtc_w(0x69, 0x0A);
    r = (unsigned char)(crtc_r(0x69) & 0x0F);
    want8("cr69_rw", r, 0x0A);
    crtc_w(0x31, (unsigned char)((o31 & ~0x30) | 0x30));
    r = (unsigned char)(crtc_r(0x69) & 0x0F);
    want8("cr69_vs_cr31", r, 0x0A);
    crtc_w(0x69, 0x05);
    r = (unsigned char)((crtc_r(0x31) >> 4) & 3u);
    want8("cr31_b54_rw", r, 3);
    crtc_w(0x51, (unsigned char)((o51 & ~0x03) | 0x02));
    crtc_w(0x69, 0x05);
    r = (unsigned char)(crtc_r(0x51) & 3u);
    want8("cr51_b10_rw", r, 2);
    crtc_w(0x69, 0x00); crtc_w(0x31, o31); crtc_w(0x51, o51); crtc_w(0x69, o69);
}

/* Clock test (§9.4 3705-3725, SR14 9855-9889, SR16/SR17 10004-10037). */
static unsigned int clk_rd(void)
{
    unsigned int hi = sr_r(0x16);
    return (hi << 8) | sr_r(0x17);
}
static void spin(unsigned int n) { unsigned int i; for (i = 0; i < n; i++) g_sink = in_byte(0x3DA); }
static void case_clk(void)
{
    unsigned char o14 = sr_r(0x14), base = (unsigned char)((o14 & ~0x1C) | 0x08);  /* b3 = 1: MCLK */
    unsigned char s10 = sr_r(0x10), s11 = sr_r(0x11);
    unsigned int c0, c1, c2, c3;
    unsigned int n, rr, m;
    sr_w(0x14, base);
    sr_w(0x14, (unsigned char)(base | 0x10));       /* toggle CLR CNT */
    sr_w(0x14, base);
    c0 = clk_rd();
    spin(2000);
    c1 = clk_rd();
    irq_off();
    sr_w(0x14, (unsigned char)(base | 0x04));       /* EN CNT for Δt */
    spin(20);
    sr_w(0x14, base);
    irq_on();
    c2 = clk_rd();
    spin(2000);
    c3 = clk_rd();
    sr_w(0x14, (unsigned char)(base | 0x10)); sr_w(0x14, base);
    sr_w(0x14, o14);
    if (c0 == 0) r_pass("clk_clr"); else { r_fail("clk_clr"); kv("count", c0, 4); kv("want", 0, 4); emit('\n'); }
    if (c1 == 0) r_pass("clk_hold"); else { r_fail("clk_hold"); kv("count", c1, 4); kv("want", 0, 4); emit('\n'); }
    if (c2 != 0) r_pass("clk_count"); else { r_fail("clk_count"); kv("count", c2, 4); say("want=nonzero\n"); }
    if (c3 == c2) r_pass("clk_frozen"); else { r_fail("clk_frozen"); kv("first", c2, 4); kv("later", c3, 4); emit('\n'); }
    n = s10 & 0x1Fu; rr = (s10 >> 5) & 3u; m = s11 & 0x7Fu;
    r_silent("clk_mclk"); kv("sr14", o14, 2); kv("sr10", s10, 2); kv("sr11", s11, 2); kd("count_20_3da_reads", c2);
    kd("mclk_khz_at_14318", (unsigned long)(m + 2u) * 14318UL / ((unsigned long)(n + 2u) << rr));
    say("(Δt not measurable exactly; spec tolerance 2-3 counts 3722-3725)\n");
}

/* PCI 04 b0 (16792-16794, DX: ANDed with CR37 b0, 델타 2428-2429).  The GR index
 * register (3CE) is the probe: a write made while I/O is off must not land. */
static void case_pci_io(void)
{
    unsigned int cmd;
    unsigned char o, pre, obs, r;
    o = in_byte(0x3CE);
    out_byte(0x3CE, 0x05); pre = (unsigned char)(in_byte(0x3CE) & 0x0F);
    if (pre != 0x05) {
        out_byte(0x3CE, o);
        r_silent("pci04_io_gate"); kv("gr_idx_rd", pre, 2); say("(3CE index does not read back — no probe)\n");
        return;
    }
    cmd = (unsigned int)(pci_r32(0x04) & 0xFFFFUL);
    irq_off();
    pci_cmd_w(cmd & ~1u);
    out_byte(0x3CE, 0x08);
    obs = in_byte(0x3CE);
    pci_cmd_w(cmd);
    r = (unsigned char)(in_byte(0x3CE) & 0x0F);
    irq_on();
    out_byte(0x3CE, o);
    if (r == 0x05) r_pass("pci04_io_gate");
    else { r_fail("pci04_io_gate"); kv("cmd", cmd, 4); kv("gr_idx", r, 2); kv("want", 5, 2); kv("rd_while_off", obs, 2); emit('\n'); }
}

/* PCI subsystem ID (델타 2045-2104, CR81-84 2597-2662). */
static unsigned long cr8x(void)
{
    return ((unsigned long)crtc_r(0x84) << 24) | ((unsigned long)crtc_r(0x83) << 16) |
           ((unsigned long)crtc_r(0x82) << 8) | crtc_r(0x81);
}
static void cr8x_w(unsigned long v)
{
    crtc_w(0x81, (unsigned char)v); crtc_w(0x82, (unsigned char)(v >> 8));
    crtc_w(0x83, (unsigned char)(v >> 16)); crtc_w(0x84, (unsigned char)(v >> 24));
}
static void case_subsys(void)
{
    unsigned char c37 = crtc_r(0x37), r81;
    unsigned long s = cr8x(), p, p2, rom, v, a;
    if (c37 & 0x04) {
        r_silent("d10_mirror"); kv("cr37", c37, 2); say("(CR37 b2 = 1 after POST — chip-register path not selected)\n");
    } else {
        p = pci_r32(0x2C);
        want32("d10_mirror", p, s);
        cr8x_w(0xC33CA55AUL);
        p2 = pci_r32(0x2C);
        r81 = crtc_r(0x81);
        cr8x_w(s);
        want32("d10_mirror_wr", p2, 0xC33CA55AUL);
        want8("d10_cr81_rw", r81, 0x5A);
    }
    /* CR37 b2 = 1: «Video ROM BIOS locations C0040-C0043 are read … automatically
     * copied into the ID registers (CR81-CR84 and the mirrored PCI2C-PCI2F)».
     * The ROM bytes are taken from C000:0040 as the CPU sees them (the shadow of
     * the option ROM). */
    rom = *(unsigned long __far *)MK_FP(0xC000, 0x0040);
    crtc_w(0x37, (unsigned char)(c37 | 0x04));
    v = pci_r32(0x2C);
    a = cr8x();
    crtc_w(0x37, c37);
    cr8x_w(s);
    say(TAG); kv("cr37", c37, 2); kv("cr81_84", s, 8); kv("rom_c0040", rom, 8); emit('\n');
    want32("d9_pci2c_rom", v, rom);
    want32("d9_cr8x_copy", a, rom);
}

/* ================================================================ B
 * VBE 0x101. */

static unsigned long bar0;
static unsigned char cr58o, cr66o;
static unsigned long o850;
static unsigned char sv31, sv35, sv51, sv6a, sv40;

static void la_set(unsigned char v) { crtc_w(0x58, (unsigned char)((cr58o & ~0x13) | v)); }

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
    mmio_on();
    o850 = mm_r(MM_ADVF);
    mm_w(MM_ADVF, o850 & 0x03UL);       /* MM850C b4 ORed with CR58 b4 (15732-15736): hold 0 */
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

/* --- B1: A0000 64K page — CR31 b0 gate (10233-10240) and CR6A precedence over
 * CR35 b3-0 (11603-11606: «When a non-zero value is programmed in this field,
 * bits 3-0 of CR35 and 3-2 of CR51 … are ignored»). */
#define BX 0x1230u
static void case_bank(void)
{
    unsigned char c31 = crtc_r(0x31), c35 = (unsigned char)(crtc_r(0x35) & 0xF0);
    unsigned long r1, r2, r3;
    vw32(0x00000UL + BX, 0x0A0B0C0DUL);
    vw32(0x20000UL + BX, 0x2A2B2C2DUL);
    vw32(0x30000UL + BX, 0x3A3B3C3DUL);
    crtc_w(0x6A, 3);
    crtc_w(0x35, (unsigned char)(c35 | 0x02));       /* written AFTER CR6A */
    r1 = a000_r32(BX);
    crtc_w(0x6A, 0);
    crtc_w(0x35, (unsigned char)(c35 | 0x02));
    r2 = a000_r32(BX);
    crtc_w(0x35, c35);
    crtc_w(0x31, (unsigned char)(c31 & ~0x01));
    crtc_w(0x6A, 3);
    r3 = a000_r32(BX);
    crtc_w(0x6A, 0);
    crtc_w(0x31, c31);
    g_page = 0xFFFFu;
    want32("bank_cr6a_over_cr35", r1, 0x3A3B3C3DUL);
    want32("bank_cr35_if_cr6a0", r2, 0x2A2B2C2DUL);
    want32("bank_cr31b0_off", r3, 0x0A0B0C0DUL);
}

/* --- B2: «All of these registers are enabled only if bit 0 of CR40 is set to
 * 1» (18031-18032).  CR40 b0 is changed with the screen off (델타 2175-2177). */
static void case_cr40(void)
{
    unsigned long r, obs;
    unsigned char c40 = crtc_r(0x40);
    mmio_on();
    wait_idle();
    mm_w(R_SRC_BASE, 0x00011110UL);
    screen_off();
    crtc_w(0x40, (unsigned char)(c40 & ~0x01));
    mm_w(R_SRC_BASE, 0x00022220UL);
    obs = mm_r(R_SRC_BASE);
    crtc_w(0x40, c40);
    screen_on();
    r = mm_r(R_SRC_BASE) & R_MASK;
    mmio_off();
    if (r == 0x00011110UL) r_pass("cr40_gate");
    else { r_fail("cr40_gate"); kv("got", r, 8); kv("want", 0x00011110UL, 8); kv("rd_while_off", obs, 8); emit('\n'); }
}

/* --- B3: CR53 b5 = 1 «places the MMIO window at B8000H - BFFFFH … leaves
 * A0000H - B7FFFH free for VGA memory» (5768-5774); the window holds the
 * offsets of Table 15-1 (PCI config at B8000H, 5772-5774 → offset 8000h at
 * B8000h, so A4D4h is B800:24D4). */
static void b53_row(const char *idr, const char *ida, unsigned char v, unsigned long pv, unsigned long val)
{
    unsigned long rr, ra, rx;
    vw32(0x2340UL, pv);                 /* page 0 (fbp sets CR6A = 0) */
    cr53x(v);
    g_v32 = val; mm_st(0xB800, 0x24D4);
    mm_ld(0xB800, 0x24D4); rr = g_v32 & R_MASK;
    ra = a000_r32(0x2340);
    cr53x(0x10);
    rx = mm_r(R_SRC_BASE) & R_MASK;
    cr53x(0x00);
    if (rr == val && rx == val) r_pass(idr);
    else { r_fail(idr); kv("b800_rd", rr, 8); kv("a000_mmio_rd", rx, 8); kv("want", val, 8); emit('\n'); }
    want32(ida, ra, pv);
}
static void case_cr53b5(void)
{
    b53_row("cr53b5_10_reg", "cr53b5_10_a000", 0x30, 0x11223344UL, 0x00034560UL);
    b53_row("cr53b5_11_reg", "cr53b5_11_a000", 0x38, 0x55667788UL, 0x00078900UL);
}

/* --- B4: CR65 b2 RAMDAC MMIO access.  11394-11398 says 1 = enabled (default),
 * §8.3 3484-3487 says «CR65_2 must be cleared to 0 to enable MMIO access» — the
 * polarity is contradicted, the existence of the gate is not: exactly one of
 * the two settings may let an MMIO DAC write (83C8/83C9) land. */
static void case_cr65(void)
{
    static const unsigned char K[3] = { 0x05, 0x06, 0x07 };
    unsigned char c65 = crtc_r(0x65), c33 = crtc_r(0x33), sv[3], got[3];
    unsigned int b, landed[2];
    crtc_w(0x33, (unsigned char)(c33 & ~0x50));    /* LOCK DACW / LOCK PLTW off (10359-10366) */
    dac_rd(0xFD, sv);
    for (b = 0; b < 2u; b++) {
        dac_wr(0xFD, K);
        crtc_w(0x65, (unsigned char)((c65 & ~0x04) | (b << 2)));
        mmio_on();
        mm8_w(0x83C8, 0xFD);
        mm8_w(0x83C9, (unsigned char)(0x11 + b));
        mm8_w(0x83C9, 0x22);
        mm8_w(0x83C9, 0x33);
        mmio_off();
        crtc_w(0x65, c65);
        dac_rd(0xFD, got);
        landed[b] = (got[0] == (unsigned char)(0x11 + b) && got[1] == 0x22 && got[2] == 0x33);
    }
    dac_wr(0xFD, sv);
    crtc_w(0x33, c33);
    if (landed[0] != landed[1]) {
        r_pass("cr65_b2_gate");
        say(TAG); say("cr65_b2 enabling value = "); emit(landed[1] ? '1' : '0'); emit('\n');
    } else {
        r_fail("cr65_b2_gate"); kd("landed_b2_0", landed[0]); kd("landed_b2_1", landed[1]);
        kv("cr65", c65, 2); say("(one setting must disable MMIO RAMDAC access)\n");
    }
}

/* --- B5: RAMDAC signature (§8.7 3489-3575, SR18 10041-10075, CR6E 11669-11682).
 *   Qnext[k-1] = XNOR(IN[k], Q[k]), k = 1..7
 *   Qnext[7]   = XNOR(XNOR(IN[0], Q[0]), XNOR(IN[3], Q[3]))
 *   start Q = 0 (reset, 3562-3565), signature = NOT Q (3532, 3567-3569).
 * The stream is a black screen: VRAM 0, DAC entry 0 = 000, AR11 = 0, CR33 b5 = 1
 * (no border, 3501-3507) — so every channel's IN is 0 whatever the DAC width.
 * Clocking runs from one VSYNC to the next (3509-3514, 3540-3544): one frame of
 * active pixels = CRTC display width × height. */
static unsigned char sig_step(unsigned char q, unsigned char in)
{
    unsigned char x = (unsigned char)(in ^ q);
    unsigned char nq = (unsigned char)(((unsigned char)~x) >> 1);
    if (((x ^ (x >> 3)) & 1u) == 0u) nq |= 0x80;        /* XNOR(~x0, ~x3) = 1 iff x0 == x3 */
    return nq;
}
static unsigned char sig_want(unsigned long n)
{
    unsigned char q = 0;
    unsigned long i;
    for (i = 0; i < n; i++) q = sig_step(q, 0);
    return (unsigned char)~q;
}
static void sig_read(unsigned char base, unsigned char *rgb)
{
    unsigned int k;
    for (k = 0; k < 3u; k++) {
        sr_w(0x18, (unsigned char)(base | (0x04 << k)));
        sr_w(0x18, base);
        rgb[k] = crtc_r(0x6E);
    }
}
static void sig_report(const char *id, const unsigned char *rgb, unsigned char want)
{
    if (rgb[0] == want && rgb[1] == want && rgb[2] == want) { r_pass(id); return; }
    r_fail(id); kv("r", rgb[0], 2); kv("g", rgb[1], 2); kv("b", rgb[2], 2); kv("want", want, 2);
}
static void case_sig(void)
{
    unsigned char s18 = sr_r(0x18), base = (unsigned char)(s18 & ~0x1F);
    unsigned char c33 = crtc_r(0x33), c45 = crtc_r(0x45), ar11 = ar1_r(0x11), d0[3];
    static const unsigned char Z[3] = { 0, 0, 0 };
    unsigned char rgb[3], w;
    unsigned int hd, vd;
    unsigned long n, nt;
    unsigned int ok;

    /* reset only, no clocking */
    sr_w(0x18, base);
    sr_w(0x18, (unsigned char)(base | 0x02));
    sr_w(0x18, base);
    sig_read(base, rgb);
    sig_report("sig_reset_ff", rgb, 0xFF);
    if (!(rgb[0] == 0xFF && rgb[1] == 0xFF && rgb[2] == 0xFF)) emit('\n');

    /* black frame */
    g_tmo_case = 0;
    mmio_on(); setup();
    w32(R_PAT_FG, 0);
    rect(K_FILL | C_DE | C_XP | C_YP | C_MP | ROP(0xF0), 0, 0, 640, 480, 0, 0);
    wait_idle(); w32(R_CMD, K_NOP); mmio_off();
    dac_rd(0, d0); dac_wr(0, Z);
    ar1_w(0x11, 0);
    if (c45 & 0x01) crtc_w(0x45, (unsigned char)(c45 & ~0x01));
    crtc_w(0x33, (unsigned char)(c33 | 0x20));
    hd = (crtc_r(0x01) + 1u + ((crtc_r(0x5D) & 0x02) ? 256u : 0u)) * 8u;
    vd = crtc_r(0x12) + ((crtc_r(0x07) & 0x02) ? 256u : 0u) + ((crtc_r(0x07) & 0x40) ? 512u : 0u) +
         ((crtc_r(0x5E) & 0x02) ? 1024u : 0u) + 1u;
    nt = ((unsigned long)crtc_r(0x00) + 5u) * 8UL *
         ((unsigned long)crtc_r(0x06) + ((crtc_r(0x07) & 0x01) ? 256u : 0u) + ((crtc_r(0x07) & 0x20) ? 512u : 0u) + 2u);
    irq_off();
    ok = vs_rise();                                     /* VSYNC active */
    sr_w(0x18, (unsigned char)(base | 0x02));           /* reset */
    sr_w(0x18, base);
    sr_w(0x18, (unsigned char)(base | 0x01));           /* clock */
    ok = ok && vs_rise();                               /* next VSYNC active */
    sr_w(0x18, base);
    irq_on();
    sig_read(base, rgb);
    sr_w(0x18, s18);
    crtc_w(0x33, c33);
    if (c45 & 0x01) crtc_w(0x45, c45);
    ar1_w(0x11, ar11);
    dac_wr(0, d0);
    n = (unsigned long)hd * vd;
    w = sig_want(n);
    say(TAG); kd("sig_hd", hd); kd("sig_vd", vd); kd("pixels", n); kv("want_active", w, 2);
    kv("if_total_clocked", sig_want(nt), 2); kv("sr18", s18, 2); emit('\n');
    if (!ok) { r_silent("sig_frame_black"); say("(no VSYNC edge seen)\n"); return; }
    sig_report("sig_frame_black", rgb, w);
    if (!(rgb[0] == w && rgb[1] == w && rgb[2] == w)) emit('\n');
}

/* --- B6: XP/YP on a fill and on CPU-source BitBLTs (8 bpp). */
static void fill_dir(const char *id, unsigned int x, unsigned long dir)
{
    g_col = 0x99; geo(x, 64, 8, 2);
    cbegin(x - 10u, 60, 28, 10);
    w32(R_PAT_FG, g_col);
    rect(K_FILL | C_DE | dir | C_MP | ROP(0xF0), x, 64, 8, 2, 0, 0);
    cend();
    judge(id, x - 10u, 60, 28, 10, want_fill);
}
static void img_dir(const char *id, unsigned int mono)
{
    unsigned int n;
    g_mono = mono;
    n = layout(g_w, g_h, mono);
    cbegin(g_x0 - 34u, g_y0 - 3u, g_w + 68u, g_h + 6u);
    w32(R_SRC_FG, g_fg);
    w32(R_SRC_BG, g_bg);
    rect(K_BLT | FD | C_IDS | (mono ? C_MS : 0) | ITA(2) | ROP(0xCC), g_x0, g_y0, g_w, g_h, 0, 0);
    img_send(n);
    cend();
    /* SILENT: RDEST is «the destination for a BitBLT» (12505-12530) without a
     * corner, and the CPU-source examples (6219-6240, 6312-6330) only show
     * XP=YP=0 — where the picture goes with XP/YP=0 is not stated. */
    r_silent(id); kd("upper_left_mismatch", scan(g_x0 - 34u, g_y0 - 3u, g_w + 68u, g_h + 6u, want_img));
    say("(CPU-source BitBLT direction unstated)\n");
}
static void case_dir(void)
{
    unsigned int k;
    fill_dir("fill_xy00", 300, 0);
    fill_dir("fill_xy10", 340, C_XP);
    fill_dir("fill_xy01", 380, C_YP);
    g_dir = 0;
    fill_imgb();
    geo(200, 140, 5, 2); img_dir("img_xy00", 0);
    for (k = 0; k < 4u; k++) { g_img[k] = (unsigned char)(0xA5A5A5A5UL >> (k * 8u)); g_img[4u + k] = (unsigned char)(0x81818181UL >> (k * 8u)); }
    g_fg = 0x3E; g_bg = 0xE4;
    geo(300, 140, 32, 2); img_dir("mono_xy00", 1);
    g_dir = C_XP | C_YP;
}

/* --- B7: image transfer port and its alternate range (12325-12329), through
 * the new MMIO window (CR53 b4-3 = 11, 5768-5770) at BAR0 + 100 xxxx. */
static void alt_row(const char *id, unsigned int x, unsigned long a0, unsigned long a1)
{
    unsigned int t = 0;
    g_mono = 0; geo(x, 200, 8, 2);
    fill_imgb();
    layout(8, 2, 0);
    prefill(x - 4u, 198, 16, 6);
    g_tmo_case = 0;
    cr53x(0x18);
    setup();
    rect(K_BLT | FD | C_IDS | ITA(2) | ROP(0xCC), x, 200, 8, 2, 0, 0);
    while (fifo_free(st_rd()) == 0u) if (++t == 0u) { g_tmo_case = 1; break; }
    fl_w(bar0 + a0, img_dw(0));
    fl_w(bar0 + a0 + 4u, img_dw(1));
    fl_w(bar0 + a1, img_dw(2));
    fl_w(bar0 + a1 + 4u, img_dw(3));
    wait_idle();
    w32(R_CMD, K_NOP);
    cr53x(0x00);
    judge(id, x - 4u, 198, 16, 6, want_img);
}
static void case_alt(const char *flat)
{
    if (flat) { r_silent("altport"); say("(no flat access: "); say(flat); say(")\n"); return; }
    alt_row("altport_ctl", 420, 0x01000000UL, 0x01000100UL);
    alt_row("altport_d000", 460, 0x0100D000UL, 0x0100EFF8UL);
}

/* --- B8: MMIO registers. */
static void case_mmregs(void)
{
    unsigned long o, r0 = 0, r1, w, a, b, oc;
    unsigned char c3 = in_byte(0x3C3), c66;
    mmio_on();

    /* MM8510 b0 (델타 2941-2956) */
    o = mm_r(0x8510);
    mm_w(0x8510, (o & ~1UL) | 1UL); r1 = mm_r(0x8510);
    if (c3 & 1u) { mm_w(0x8510, o & ~1UL); r0 = mm_r(0x8510); }
    mm_w(0x8510, o);
    if ((r1 & 1UL) && (!(c3 & 1u) || !(r0 & 1UL))) r_pass("mm8510_rw");
    else { r_fail("mm8510_rw"); kv("wr1_rd", r1, 8); kv("wr0_rd", r0, 8); kv("3c3", c3, 2); emit('\n'); }
    if (c3 & 1u) { r_silent("mm8510_or"); kv("3c3", c3, 2); kv("mm8510", o, 8); say("(3C3 b0 = 1 — OR not exercised)\n"); }
    else if (o & 1UL) r_pass("mm8510_or");
    else { r_fail("mm8510_or"); kv("3c3", c3, 2); kv("mm8510", o, 8); say("(chip runs with 3C3 b0 = 0 and MM8510 b0 = 0)\n"); }

    /* MM8204 (15300-15349; DX b30 «Reserved = 1», b31 SGRAM mode set never written) */
    o = mm_r(0x8204);
    w = (o ^ 0x200UL) & 0x7FFFFFFFUL;
    mm_w(0x8204, w); r1 = mm_r(0x8204);
    mm_w(0x8204, o & 0x7FFFFFFFUL);
    if ((r1 & 0x787UL) == (w & 0x787UL)) r_pass("mm8204_rw");
    else { r_fail("mm8204_rw"); kv("orig", o, 8); kv("wrote", w, 8); kv("got", r1, 8); say("(mask 787)\n"); }
    if (o & 0x40000000UL) r_pass("mm8204_b30");
    else { r_fail("mm8204_b30"); kv("mm8204", o, 8); say("(DX b30 Reserved = 1, 델타 2273)\n"); }

    /* MM81CC b7 with CR66 b5 = 1 (델타 2194-2199, 2209-2213) */
    oc = mm_r(0x81CC);
    c66 = crtc_r(0x66);
    crtc_w(0x66, (unsigned char)(c66 | 0x20));
    mm_w(0x81CC, (oc & ~0x80UL) | 0x80UL);
    a = mm_r(0x81CC);
    irq_off(); vs_rise(); vs_rise(); irq_on();
    b = mm_r(0x81CC);
    mm_w(0x81CC, oc & ~0x80UL);
    crtc_w(0x66, c66);
    if (!(b & 0x80UL)) r_pass("mm81cc_b7_clr");
    else { r_fail("mm81cc_b7_clr"); kv("right_after", a, 8); kv("after_2_vsync", b, 8); say("(b7 must self-clear)\n"); }

    /* MM8588 / MM859C are R/W enables (15862-15881, 15988-16005) */
    mm_w(0x8588, 0); r1 = mm_r(0x8588);
    if (!(r1 & 1UL)) r_pass("vdma_en_rd0"); else { r_fail("vdma_en_rd0"); kv("mm8588", r1, 8); say("(wrote 0)\n"); }
    mm_w(0x859C, 0); r1 = mm_r(0x859C);
    if (!(r1 & 1UL)) r_pass("cdma_en_rd0"); else { r_fail("cdma_en_rd0"); kv("mm859c", r1, 8); say("(wrote 0)\n"); }
    mmio_off();
}

/* --- B9: serial port I/O address (CR6F b2-1, 11711-11723; MMFF20 16473-16520).
 * Written value 11h = SPE, SCW tri-state, SDW driven low → SDR (b3) must read 0
 * (16498-16500 «0 = Pin 206 is low»); 12h = SPE, SDW tri-state, SCW low → SCR
 * (b2) = 0.  Judged: b4/b1/b0 (R/W) and the driven-low read bit. */
#define SER_M11 0x1BUL      /* b4 b3 b1 b0 for 11h: SDR must be 0 */
#define SER_M12 0x17UL      /* b4 b2 b1 b0 for 12h: SCR must be 0 */
static void ser_judge(const char *id, unsigned long got, unsigned long val, unsigned long m)
{
    if ((got & m) == (val & m)) r_pass(id);
    else { r_fail(id); kv("got", got, 8); kv("want", val & m, 2); kv("mask", m, 2); emit('\n'); }
}
static void case_ser(void)
{
    unsigned char c6f = crtc_r(0x6F), e;
    unsigned long o, r;
    mmio_on();
    o = mm_r(0xFF20);
    crtc_w(0x6F, (unsigned char)(c6f & ~0x06));               /* E8h */
    mm_w(0xFF20, 0);
    out_byte(0xE8, 0x11);
    r = mm_r(0xFF20);
    ser_judge("ser_e8_wr", r, 0x11, SER_M11);
    mm_w(0xFF20, 0x12);
    e = in_byte(0xE8);
    ser_judge("ser_e8_rd", e, 0x12, SER_M12);

    crtc_w(0x6F, (unsigned char)((c6f & ~0x06) | 0x02));      /* E2h */
    mm_w(0xFF20, 0);
    out_byte(0xE2, 0x11);
    r = mm_r(0xFF20);
    ser_judge("ser_e2_wr", r, 0x11, SER_M11);
    mm_w(0xFF20, 0x11);
    out_byte(0xE8, 0x12);
    r = mm_r(0xFF20);
    ser_judge("ser_e2_not_e8", r, 0x11, SER_M11);

    crtc_w(0x6F, (unsigned char)((c6f & ~0x06) | 0x04));      /* MMIO only */
    mm_w(0xFF20, 0x11);
    out_byte(0xE2, 0x12);
    out_byte(0xE8, 0x12);
    r = mm_r(0xFF20);
    ser_judge("ser_mmio_only", r, 0x11, SER_M11);

    mm_w(0xFF20, o & 0x13UL);
    crtc_w(0x6F, c6f);
    mmio_off();
}

/* --- B10: command DMA (§15.6.2 7424-7477, MM8590-859C 15895-16005).
 * 4 KB buffer (MM8590 b1 = 0, base b31-12).  Header (7455-7462): b15-0 = count
 * (1), b29-16 = A4D4h >> 2, b31 = 0 register data; then the value. */
static unsigned char g_dbuf[8192];
static void case_cdma(void)
{
    unsigned long lin = ((unsigned long)read_ds() << 4) + (unsigned int)g_dbuf;
    unsigned long base = (lin + 0xFFFUL) & ~0xFFFUL;
    unsigned long *bp = (unsigned long *)(g_dbuf + (unsigned int)(base - lin));
    unsigned long en, reg, rp, st, reg2, rp2;
    unsigned int cmd, t;
    if (!pci_addr) { r_silent("cdma"); say("(no PCI function)\n"); return; }
    cmd = (unsigned int)(pci_r32(0x04) & 0xFFFFUL);
    pci_cmd_w(cmd | 0x04);                                   /* bus master on (16800-16802) */
    mmio_on();
    wait_idle();
    mm_w(R_SRC_BASE, 0);
    mm_w(0x859C, 0);
    mm_w(0x8590, base);                                      /* BS = 0: 4 KB */
    mm_w(0x8598, 0);
    mm_w(0x8594, 0);
    mm_w(MM_SUBSYS, 0x0020UL);                               /* clear CD DON (W1C, 15622-15624) */
    bp[0] = 1UL | ((unsigned long)((R_SRC_BASE >> 2) & 0x3FFFu) << 16);
    bp[1] = 0x00056780UL;
    bp[2] = 1UL | ((unsigned long)((R_SRC_BASE >> 2) & 0x3FFFu) << 16);
    bp[3] = 0x00099990UL;
    mm_w(0x859C, 1);
    en = mm_r(0x859C);
    mm_w(0x8594, 8UL | 0x10000UL);                           /* WP + WPU (15929-15950) */
    for (t = 0; t < 60000u; t++) if ((mm_r(0x8598) & 0xFFCUL) == 8UL) break;
    reg = mm_r(R_SRC_BASE) & R_MASK;
    rp = mm_r(0x8598);
    st = st_rd();
    /* bus master off: the second block must not be fetched */
    pci_cmd_w(cmd & ~0x04u);
    mm_w(0x8594, 16UL | 0x10000UL);
    spin(3000);
    reg2 = mm_r(R_SRC_BASE) & R_MASK;
    rp2 = mm_r(0x8598);
    mm_w(0x859C, 0);
    mm_w(MM_SUBSYS, 0x0020UL);
    mm_w(R_SRC_BASE, 0);
    mmio_off();
    pci_cmd_w(cmd);
    say(TAG); kv("cdma_base", base, 8); kv("pci_cmd", cmd, 4); emit('\n');
    if (en & 1UL) r_pass("cdma_en_rd"); else { r_fail("cdma_en_rd"); kv("mm859c", en, 8); say("(wrote 1)\n"); }
    want32("cdma_reg", reg, 0x00056780UL);
    want32("cdma_rp", rp & 0xFFCUL, 8UL);
    r_silent("cdma_cddon"); kv("mm8504", st, 8); say("(b5 latch without CDD ENB unspecified 15569-15571, 15648)\n");
    if (reg2 == reg && (rp2 & 0xFFCUL) == (rp & 0xFFCUL)) r_pass("cdma_bm_off");
    else { r_fail("cdma_bm_off"); kv("reg", reg2, 8); kv("want", reg, 8); kv("rp", rp2, 8); emit('\n'); }
}

/* --- B11: SILENT observations. */
static void case_silent_mm(void)
{
    unsigned long a, b, o, r, st0, st1, st2;
    unsigned int i, mn = 31u, f;
    mmio_on();
    wait_idle();
    /* pattern RAM narrow writes (11833-11862 / 18036-18046 describe dword registers only) */
    mm_w(R_PAT, 0x44332211UL); mm_w(R_PAT + 4u, 0x88776655UL);
    mm8_w(R_PAT + 1u, 0xEE);
    mm16_w(R_PAT + 6u, 0xBBAAu);
    a = mm_r(R_PAT); b = mm_r(R_PAT + 4u);
    r_silent("pat_narrow"); kv("a100", a, 8); kv("a104", b, 8);
    say("(dword 44332211/88776655 then byte A101=EE, word A106=BBAA; width unspecified)\n");
    /* streams register narrow writes (no access-width sentence in §20) */
    o = mm_r(0x8194);
    mm_w(0x8194, 0);
    mm8_w(0x8195, 0x5A);
    mm16_w(0x8196, 0x1234u);
    r = mm_r(0x8194);
    mm_w(0x8194, o);
    r_silent("str_narrow"); kv("m8194", r, 8); say("(dword 0 then byte 8195=5A, word 8196=1234)\n");
    /* FIFO overflow (15557-15560): no definition of when it is raised */
    g_tmo_case = 0;
    setup();
    st0 = st_rd();
    w32(R_PAT_FG, 0x55);
    rect(K_FILL | C_DE | C_XP | C_YP | C_MP | ROP(0xF0), 0, 300, 640, 180, 0, 0);
    for (i = 0; i < 24u; i++) {
        f = fifo_free(st_rd());
        if (f < mn) mn = f;
        mm_w(R_SRC_FG, (unsigned long)i);
    }
    st1 = st_rd();
    wait_idle();
    mm_w(MM_SUBSYS, 0x0004UL);                               /* clear FIFO OVF (15610-15612) */
    st2 = st_rd();
    w32(R_CMD, K_NOP);
    mmio_off();
    r_silent("fifo_ovf"); kv("st_before", st0, 8); kv("st_after_24", st1, 8); kv("st_cleared", st2, 8);
    kd("min_free", mn); kd("tmo", g_tmo_case); say("(overflow condition unspecified)\n");
}

/* --- B11a: S3d engine software reset (MM8504 b15-14 15693-15699, CR66 b1
 * 11438-11442 «same effect as … 10b»).  A CPU-source 8x4 colour BitBLT (ITA 10:
 * 2 dwords a line, 8 in all, 12357-12370) is given its first 4 dwords (lines
 * 0-1), the FIFO is let drain, the reset is taken, and the last 4 dwords go to
 * the image port.  The reset must abort the BLT: lines 2-3 keep the prefill,
 * lines 0-1 are drawn, nothing outside changes.  Whether the engine is held
 * after 10b until 01 is written is unstated — both paths write 01 before the
 * next command (CR66 path: b1 = 1, b1 = 0, then MM8504 = 01). */
#define RST_Y 240u
static void rst_row(const char *id, unsigned int path, unsigned int x0)
{
    unsigned int x, y, t, nf = 0, ns = 0, no = 0;
    unsigned long st0, st1;
    unsigned char c66 = 0;
    g_mono = 0;
    /* every image byte differs from the prefill under it: «drawn» is exact */
    for (x = 0; x < 32u; x++) g_img[x] = (unsigned char)(dv(x0 + (x & 7u), RST_Y + (x >> 3)) ^ 0x80u);
    cbegin(x0 - 2u, RST_Y - 1u, 12, 6);
    rect(K_BLT | FD | C_IDS | ITA(2) | ROP(0xCC), x0, RST_Y, 8, 4, 0, 0);
    img_send(4);
    for (t = 1; t != 0u && fifo_free(st_rd()) != 16u; t++) ;
    spin(200);
    st0 = st_rd();
    if (path == 0) mm_w(MM_SUBSYS, 0x8000UL);
    else {
        crtc_w(0x66, (unsigned char)(cr66o | 0x02));
        c66 = crtc_r(0x66);
        crtc_w(0x66, cr66o);
    }
    mm_w(MM_SUBSYS, 0x4000UL);
    st1 = st_rd();
    for (x = 4; x < 8u; x++) w32((x * 4u) & 0x7FFCu, img_dw(x));
    wait_idle();
    w32(R_CMD, K_NOP);
    mmio_off();
    for (y = RST_Y - 1u; y < RST_Y + 5u; y++)
        for (x = x0 - 2u; x < x0 + 10u; x++) {
            if (x < x0 || x >= x0 + 8u || y < RST_Y || y >= RST_Y + 4u) {
                if (px_rd(x, y) != dv(x, y)) no++;
            } else if (y < RST_Y + 2u) {
                if (px_rd(x, y) != g_img[(y - RST_Y) * 8u + (x - x0)]) nf++;
            } else if (px_rd(x, y) != dv(x, y)) ns++;
        }
    if (ns || no) { r_fail(id); kd("second_changed", ns); kd("outside_changed", no); kd("first_not_drawn", nf); }
    else if (nf) { r_silent(id); kd("first_not_drawn", nf); say("(second half kept, but lines 0-1 did not land — precondition missing) "); }
    else { say(id); say(" PASS"); n_pass++; }
    if (ns || no || nf) {
        kv("st_pending", (st0 >> 8) & 0x3FUL, 2); kv("st_after", (st1 >> 8) & 0x3FUL, 2);
        if (path) kv("cr66_while_set", c66, 2);
    }
    if (g_tmo_case) { say(" TMO"); n_tmo++; }
    emit('\n');
}
static void case_rst(void)
{
    rst_row("rst_8504_abort", 0, 500);
    rst_row("rst_cr66_abort", 1, 530);
    /* the engine runs again after the release */
    g_col = 0x6D; geo(564, RST_Y, 8, 2);
    cbegin(560, RST_Y - 2u, 16, 6);
    w32(R_PAT_FG, g_col);
    rect(K_FILL | FD | C_MP | ROP(0xF0), 564, RST_Y, 8, 2, 0, 0);
    cend();
    judge("rst_engine_runs", 560, RST_Y - 2u, 16, 6, want_fill);
}

/* --- B11b: CR45 b4 HWGC 1280 (10816-10822): «For 8 bits/pixel, the last 512
 * bytes in each 2-KByte line of the hardware cursor start address become the
 * hardware graphics cursor storage area … bits 1-0 of CR4D must be 11b».
 * S = 80C00h (CR4C = 02, CR4D = 03; 1 KB units 10913-10926, 7372-7376).
 * VRAM 80000-9FFFF: in each 2 KB line bytes 0-511 / 1024-1535 = FF and
 * 512-1023 / 1536-2047 = 00.  Words are AND/XOR interleaved (7369-7371);
 * MS-Windows decode (CR55 b4 = 0, 11130-11132; table 7308-7312):
 * AND=XOR=0 → cursor background, AND=XOR=1 → NOT screen.
 *   b4 = 0 (contiguous 1 KB at S = bytes 1024-2047 of the line): rows 0-31
 *     from FF (NOT screen), rows 32-63 from 00 (background) — precondition;
 *   b4 = 1: the storage is bytes 1536-2047 of two 2 KB lines — all 00, so
 *     all 64 rows are cursor background.
 * Screen is read through the Unit Tester (READ_RECT, BGRX).  The colour
 * stacks CR4A/4B have no read-back rule (10870-10908) and are left; the cursor
 * is switched off again. */
#define HWC_S   0x80C00UL
#define HWC_X   200u
#define HWC_Y   100u
static int g_ut;
static unsigned char g_px[64u * 4u];
static unsigned int dims[6];
static void bgr(unsigned long c)
{ hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2); }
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
    for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) px_wr(x, y, v);
}
/* count of pixels in row y, x0..x0+n-1 (n <= 64), that differ from c */
static unsigned int row_ne(unsigned int x0, unsigned int y, unsigned int n, unsigned long c,
                           unsigned int *fx, unsigned long *fg)
{
    unsigned int i, k = 0;
    if (!rd_row(x0, y, n)) return 0xFFFFu;
    for (i = 0; i < n; i++)
        if (gotpx(i) != c) { if (!k) { *fx = x0 + i; *fg = gotpx(i); } k++; }
    return k;
}
static void hwc_col(unsigned char fg, unsigned char bg)
{
    g_sink = crtc_r(0x45);                  /* stack pointer reset (10880-10884) */
    crtc_w(0x4A, fg); crtc_w(0x4A, fg); crtc_w(0x4A, fg);
    g_sink = crtc_r(0x45);
    crtc_w(0x4B, bg); crtc_w(0x4B, bg); crtc_w(0x4B, bg);
}
static void case_hwc1280(void)
{
    static const unsigned char IX[] = { 0x45, 0x46, 0x47, 0x48, 0x49, 0x4C, 0x4D, 0x4E, 0x4F, 0x55 };
    static const unsigned char C21[3] = { 12, 40, 20 }, C14[3] = { 5, 5, 5 }, CDE[3] = { 51, 23, 43 };
    unsigned char sv[sizeof IX], d21[3], d14[3], dde[3], pm;
    unsigned long a, ref_bg, fg = 0;
    unsigned int i, y, n, nb, fx = 0, bad = 0;

    for (i = 0; i < sizeof IX; i++) sv[i] = crtc_r(IX[i]);
    pm = in_byte(0x3C6);
    dac_rd(0x21, d21); dac_rd(0x14, d14); dac_rd(0xDE, dde);
    out_byte(0x3C6, 0xFF);
    dac_wr(0x21, C21); dac_wr(0x14, C14); dac_wr(0xDE, CDE);
    for (a = 0x80000UL; a < 0xA0000UL; a++) {
        unsigned int m = (unsigned int)a & 0x7FFu;
        *fbp(a) = (unsigned char)(((m >= 512u && m < 1024u) || m >= 1536u) ? 0x00 : 0xFF);
    }
    fill_rows(HWC_Y - 4u, HWC_Y + 68u, HWC_X - 8u, HWC_X + 72u, 0x21);
    fill_rows(300, 304, 16, 24, 0x14);
    hwc_col(0x28, 0x14);
    crtc_w(0x4C, (unsigned char)(HWC_S >> 18)); crtc_w(0x4D, (unsigned char)(HWC_S >> 10));
    crtc_w(0x46, 0); crtc_w(0x47, (unsigned char)HWC_X); crtc_w(0x49, (unsigned char)HWC_Y);
    crtc_w(0x4E, 0); crtc_w(0x4F, 0);
    crtc_w(0x48, 0);                        /* position registered on CR48 (10864) */
    crtc_w(0x55, (unsigned char)(sv[9] & ~0x10));      /* MS-Windows decode (11130-11132) */
    crtc_w(0x45, (unsigned char)((sv[0] & ~0x11) | 0x01));
    if (!cap() || !rd_row(16, 301, 8)) { r_silent("hwc_1280"); say("(capture failed)\n"); goto out; }
    ref_bg = gotpx(4);
    /* precondition (b4 = 0): rows 32..63 background, rows 0..31 not */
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
    if (!cap()) { r_fail("hwc_1280"); say("capture\n"); goto out; }
    a = 0; i = 0;
    for (y = 0, nb = 0; y < 64u; y++) {
        n = row_ne(HWC_X, HWC_Y + y, 64, ref_bg, &fx, &fg);
        if (n == 0xFFFFu) { if (!nb) { bad = y; a = 0; i = 0xFFFFu; } nb += 64u; continue; }
        if (n && !nb) { bad = y; a = fg; i = fx; }
        nb += n;
    }
    if (!nb) r_pass("hwc_1280");
    else { r_fail("hwc_1280"); kd("x", i); kd("y", HWC_Y + bad); say("got="); bgr(a); say(" want="); bgr(ref_bg);
           kd(" nbad", nb); emit('\n'); }
out:
    crtc_w(0x45, (unsigned char)(sv[0] & ~0x01));
    for (i = 1; i < sizeof IX; i++) if (IX[i] != 0x48) crtc_w(IX[i], sv[i]);
    crtc_w(0x48, sv[3]);
    crtc_w(0x45, sv[0]);
    dac_wr(0x21, d21); dac_wr(0x14, d14); dac_wr(0xDE, dde);
    out_byte(0x3C6, pm);
}

/* --- B12: PCI 04 b1 «Response to memory space accesses is disabled» (16796-16798). */
static void case_pci_mem(void)
{
    unsigned int cmd;
    unsigned long r;
    if (!pci_addr) { r_silent("pci04_mem"); say("(no PCI function)\n"); return; }
    cmd = (unsigned int)(pci_r32(0x04) & 0xFFFFUL);
    vw32(0x3450UL, 0x13572468UL);        /* page 0 */
    irq_off();
    pci_cmd_w(cmd & ~0x02u);
    *(volatile unsigned long __far *)MK_FP(0xA000, 0x3450) = 0xDEADBEEFUL;
    pci_cmd_w(cmd);
    irq_on();
    r = vr32(0x3450UL);
    want32("pci04_mem_a000", r, 0x13572468UL);

    mmio_on();
    wait_idle();
    mm_w(R_SRC_BASE, 0x00011110UL);
    irq_off();
    pci_cmd_w(cmd & ~0x02u);
    mm_w(R_SRC_BASE, 0x00022220UL);
    pci_cmd_w(cmd);
    irq_on();
    r = mm_r(R_SRC_BASE) & R_MASK;
    mm_w(R_SRC_BASE, 0);
    mmio_off();
    want32("pci04_mem_mmio", r, 0x00011110UL);
}

/* --- B13: DX I/O access control — «If CR37_0 AND PCI04_0 = 0, I/O accesses
 * are disabled» (델타 2168-2170, 2428-2429).  CR37 b0 is cleared through I/O,
 * a 3CE write is tried, and I/O is restored through the MMIO alias of 3D4/3D5
 * (83D4/83D5, Table 15-1 5820-5822 — memory, not I/O). */
static void case_cr37io(void)
{
    unsigned char c37 = crtc_r(0x37), o, obs, r, back;
    o = in_byte(0x3CE);
    out_byte(0x3CE, 0x05);
    if ((in_byte(0x3CE) & 0x0F) != 0x05) {
        out_byte(0x3CE, o);
        r_silent("d8_cr37_io_gate"); say("(3CE index does not read back — no probe)\n");
        return;
    }
    if (!(c37 & 0x01)) {
        out_byte(0x3CE, o);
        r_fail("d8_cr37_io_gate"); kv("cr37", c37, 2); say("(CR37 b0 = 0 yet I/O answers)\n");
        return;
    }
    irq_off();
    mmio_on();
    crtc_w(0x37, (unsigned char)(c37 & ~0x01));
    out_byte(0x3CE, 0x08);
    obs = in_byte(0x3CE);
    mm8_w(0x83D4, 0x37);
    mm8_w(0x83D5, c37);
    r = (unsigned char)(in_byte(0x3CE) & 0x0F);
    back = crtc_r(0x37);
    mmio_off();
    irq_on();
    out_byte(0x3CE, o);
    if (back != c37) { crtc_w(0x37, c37); back = crtc_r(0x37); }
    if (r == 0x05) r_pass("d8_cr37_io_gate");
    else { r_fail("d8_cr37_io_gate"); kv("gr_idx", r, 2); kv("want", 5, 2); kv("rd_while_off", obs, 2); kv("cr37_after", back, 2); emit('\n'); }
}

/* ------------------------------------------------------------------ main */

int main(void)
{
    unsigned char k38, k39, k08;
    unsigned int rc, i;
    const char *flat = 0;
    int gdt_saved = 0;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    k38 = crtc_r(0x38); k39 = crtc_r(0x39); k08 = sr_r(0x08);
    crtc_w(0x38, 0x48); crtc_w(0x39, 0xA5); sr_w(0x08, 0x06);
    say(TAG); kv("cr38", k38, 2); kv("cr39", k39, 2); kv("sr08", k08, 2); emit('\n');
    g_ut = ut_arm();
    say(TAG); kd("ut", g_ut); emit('\n');
    if (!pci_find_vga()) pci_addr = 0;
    say(TAG); kv("pci", pci_addr, 8); emit('\n');

    /* A: text mode 3 */
    case_cr3f();
    case_cr23_26();
    case_cr69();
    case_clk();
    if (pci_addr) { case_pci_io(); case_subsys(); }
    else { r_silent("pci"); say("(no PCI function — pci04_io_gate / d9 / d10 not run)\n"); }

    /* B: VBE 0x101 */
    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu) {
        r_silent("vbe_0101"); kv("rc", rc, 4); say("(part B not run)\n");
    } else {
        vbe_enter();
        if (!pci_addr) flat = "no-pci";
        else {
            bar0 = pci_r32(0x10) & 0xFFFFFFF0UL;
            if (!(pci_r32(0x04) & 0x02UL)) flat = "pci-mem-off";
            else if (get_msw() & 1u) flat = "v86";
            else { gdtr_save(); gdt_saved = 1; flat = flat_init(bar0); }
        }
        say(TAG); kv("bar0", bar0, 8); say("flat="); say(flat ? flat : "ok"); emit('\n');

        case_bank();
        case_cr40();
        case_cr53b5();
        case_cr65();
        case_sig();
        case_dir();
        case_alt(flat);
        case_mmregs();
        case_ser();
        case_cdma();
        case_silent_mm();
        case_rst();
        if (g_ut) case_hwc1280();
        else { r_silent("hwc_1280"); say("(unittester absent)\n"); }
        case_pci_mem();
        case_cr37io();
        vbe_leave();
    }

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
