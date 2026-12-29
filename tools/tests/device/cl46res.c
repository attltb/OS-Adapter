/*
 * tools/tests/device/cl46res.c
 *
 * Cirrus Logic CL-GD5446 «잔여» 적합성 스위트 — 스펙 적합성 트랙 Cirrus 다리의 잔여
 * 항목 (docs/device/CONFORMANCE-GD5446.md 끝 절 «남은 없음·부분»).
 * 앞선 스위트(cl46rb · cl46blt · cl46scn · cl46bx · cl46irq · cl46ovl)가 다루지 않은
 * Cirrus 고유 항목 중 TRM 이 결과를 «정확히» 정하고 .COM 이 관측할 수 있는 것만 다룬다.
 *
 * ★판정자는 스펙이다 — CL-GD5446 Technical Reference Manual (1996-11,
 * docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt, 아래 «TRM NNNN» 은 그 txt 의 줄 번호).
 * 에뮬레이터 출력은 어떤 행의 기준으로도 쓰지 않는다.  86Box 축은 분류용 — 우리 Cirrus
 * 는 대부분 86Box 포팅이라 86Box 일치는 독립 증거가 아니다.
 *
 * 행:  <id> PASS
 *      <id> FAIL <k=v ...>
 *      <id> SILENT <관측>   — 스펙이 결과를 정하지 않거나 전제가 서지 않았다
 *
 * 환경.  ini 는 video_bios = real — 카드 자신의 VBIOS 가 VBE 0x101(640x480x8)을
 * 설정하고 모든 행이 그 모드에서 돈다.  SR6 = 12h 로 확장 잠금 해제.  VRAM 은 VBE 창
 * 뱅크 0(4F05) 으로만 — 모든 영역이 첫 64 KB 안이다.  그림 판독은 86Box Unit Tester
 * (READ_RECT, BGRX) 이고 LUT 색은 상위 6 비트(FCFCFC)만 비교한다 (cl46scn 과 같은 규칙,
 * LUT P(i) = (i&3F, ((i>>6)&3)*21, (i&3F)^2A)).  ini 는 overscan = on — 테두리 색
 * 행(SR12[7])은 캡처에 테두리가 있어야 판정된다(없으면 SILENT).  JEMMEX(V86) 아래라
 * 평면 주소·선형 애퍼처는 못 쓴다.  끝에서 INT 10h 모드 3 뒤 행을 화면에 다시 찍는다.
 * 손댄 레지스터는 행마다 되돌린다 (CR3 · CR10 · CR11 · CR1A · CR1B · CR1C · CR5E · CRC/CRD ·
 * SR2 · SR10/SR11 · SR12 · SR17 · GRB · GRE · GR17 · GR20 · GR2F-GR33 · PCI04 · PIC ·
 * DAC 확장 엔트리).
 *
 * 판정하는 것 (행 · TRM 줄)
 *  ① cr3b7_cr10_rd · cr3b7_cr11_rd — CR3[7]=0 이면 CR10/CR11 은 write-only (5659-5660):
 *     두 값을 써서 둘 다 그대로 읽히면 FAIL.  CR3[7]=1 에서 되읽힘이 전제 (아니면 SILENT).
 *     CR11[7] 은 그동안 0 (CR3 이 CR0-7 보호 안에 있다).
 *  ② sr10_lo_rd · sr11_lo_rd — 16 비트 OUT 으로 저장된 커서 위치 하위 3 비트는 «3C4 에
 *     10h(11h) 바이트를 쓴 뒤 3C4 읽기» 로 돌아온다 (11000-11002, SR11 은 11040-11041).
 *     바이트 안 위치는 스펙 침묵이라 «다른 두 저장값 → 다른 두 읽기» 만 판정한다.
 *  ③ extlut_rd — SR12[1]=1 이면 3C7=00h/0Fh/02h 로 확장 엔트리 256/257/258 을 3C9 로
 *     읽는다 (11087-11092, Palette_Read 18742-18769).  6 비트 비교.
 *     extlut_apart — 같은 쓰기 뒤 SR12[1]=0 의 엔트리 0/15/2 는 표시 LUT 값 그대로.
 *  ④ sr12b7_border — SR12[7]=1 → 테두리 = 엔트리 258, =0 → AR11 이 가리키는 팔레트
 *     (11076-11080).  캡처에 테두리가 없으면 SILENT.  CR1B[5]=0 에서 잰다 — 실 ROM 의
 *     SVGA 모드는 CR1B=22h 이고, 그 b5 가 테두리를 블랭크한다(아래 cr1b5_border).
 *     cr1b5_border — CR1B[5]=1 이면 «The DAC is blanked during the time when the border
 *     is normally displayed» (TRM 8.32, 12323-12331) → SR12[7] 과 무관하게 테두리 = 검정.
 *  ⑤ cr1c_ht_p4 · cr1c_ht_m3 — CR1C[5:3] = 111 (+4 VCLK) / 001 (−3 VCLK) 가 줄마다 한
 *     문자를 늘이고 줄인다 (12430-12452) → 프레임 주기 비 = (L±a)/L, L = (CR0+5) × 문자
 *     폭(SR1[0]: 8/9 점).  PIT 2 로 12 프레임 × 3 판, 허용 ±1.5 ‰ (1.000 과 갈린다).
 *  ⑥ cr1a_ilace_irq — CR1A[0]=1 이면 «IRQ# 는 홀수 필드 끝에서만» (12273-12276) → 필드마다
 *     지우고 다시 무장하면 3C2[7] 이 한 필드 걸러 선다.  비월이 아닐 때 필드(=프레임)마다
 *     서는 것이 전제 (CR11 6355-6362, FEAT[7] 4795-4808 — cl46scn ⑦ 과 같은 폴링: GR17[2]=0 ·
 *     PCI 라인 · IRQ 2/9 를 PIC 에서 가림).  CR9[7]=1 이면 SILENT (12277-12278).
 *  ⑦ cr25_b7_6 — CR25 는 읽기 전용이고 리셋 값 b7=0 b6=1 (12558-12575).
 *  ⑧ cr5e_buf1 · cr5e_buf2 — CR5E[2:0]=010 은 그래픽 버퍼 1(프레임 버퍼 0) 강제, 011 은
 *     버퍼 2(Screen Start A) 강제 (9876-9894).  start A 의 단위는 스펙 침묵이라 CR5E=000
 *     에서 1/2/4/8 바이트 중 «잰다» (cl46scn 과 같은 방법).
 *     gr33b4_flip — CR5E[2:0]=111 + GR33[4]=1 이면 BitBLT 끝마다 표시 버퍼가 바뀐다 (8386-
 *     8389, 14361-14365): 블릿 1 뒤 다른 버퍼, 블릿 2 뒤 처음 버퍼.  처음 버퍼는 스펙
 *     침묵 — 둘 중 하나이기만 하면 된다.
 *  ⑨ blt_rd_sys · blt_rd_sys_img — 데이터를 기다리는 시스템→화면 블릿 도중의 A0000 읽기는
 *     유효한 VRAM 값을 돌려주고 블릿은 그대로 이어진다 (8212 «Reads are always permitted
 *     and return valid data», 13950-13954).
 *  ⑩ pause_wr · pause_img — GR31[5]=1 이면 A0000 쓰기는 일반 표시 메모리 쓰기이고 블릿
 *     엔진은 무시한다; 0 으로 되돌리면 다시 블릿 데이터 (8207-8216, 13990-13997).  GR31[1]
 *     은 쓰지 않는다 (8215-8216).
 *  ⑪ sr2_zero_blt — GRB[2]=1 이면 SR2 가 8 바이트 데이터 경로의 바이트 쓰기 보호 —
 *     BitBLT 쓰기도 (5211-5213, 14354-14359).  SR2=00h 면 블릿이 아무 바이트도 못 쓴다
 *     (비트↔바이트 대응과 무관하게 정해진다).  sr2_0f_blt — SR2[7:4] 는 Reserved 이고 보호는
 *     SR2[3:0] 만 한다 (5211-5213) — SR2=0Fh 면 네 비트가 다 켜져 블릿이 전부 쓴다 (어떤
 *     대응이든; 10-26 Win95 Cirrus 드라이버가 GR0B=24h · SR2=0Fh 로 칠한다).  sr2_lanes 는
 *     SILENT — 네 비트를 여덟 바이트에 어떻게 배정하는지는 스펙에 그려져 있지 않다.
 *  ⑫ mmio_alias_* — SR17[2]=1 · SR17[6]=0 이면 256 B 블록이 B8000-BBF00 에서 256 B 마다
 *     별칭 (12953-12955; 11236-11238 — 선형이 꺼져 있으면 SR17[6] 은 무시되니 어느 읽기로도
 *     B8000).  GR31 은 MMIO 0x40 에서 읽기/쓰기 (12958-12959): B8140 · BBF40 읽기는
 *     GR31[7]=1 과 =0 두 상태를 따라가야 하고 (뜬 버스 FFh 는 못 통과), BAA40 쓰기는
 *     I/O 로 확인.  mmio_noalias_bc040 — 범위 밖 BC040 쓰기는 GR31 을 안
 *     바꾼다 (GR31[6]=0, 8178-8182).
 *  ⑬ gre_b4_read_off — GRE[4]=1 은 «host access to the display memory is disabled (see
 *     MISC[1])» (11821-11823), MISC[1]=0 은 «does not respond to any access» (4731-4733):
 *     TRM 절차(11826-11831)대로 내린 뒤 두 VRAM 바이트(5Ah/A5h)를 읽어 둘 다 그대로면
 *     FAIL.  gre_b3_static — 이어서 GRE[3]=1 이면 VCLK·MCLK 가 멈춘다 (11853-11856) →
 *     3DA[3]·3DA[0] 이 ~4 틱 동안 안 바뀐다 (3DA 는 팔레트가 아닌 I/O — 유효).  절차대로
 *     올린다 (11832-11838).
 *  ⑭ pci04_b0_wr · pci04_b0_rd — PCI04[0]=0 이면 I/O 응답 없음 (10099-10101): 그동안의
 *     GR20 쓰기는 사라지고, 두 값의 읽기가 둘 다 그대로면 FAIL.  pci04_b1_wr · pci04_b1_rd
 *     · pci04_b1_mmio — PCI04[1]=0 이면 메모리 응답 없음, MMIO 도 이 비트를 따른다 (10094-
 *     10097): A0000 쓰기는 사라지고, 두 값 읽기 규칙, B8008(GR20) MMIO 쓰기도 사라진다.
 *     설정 공간은 언제나 응답 (10101).  창 동안 인터럽트는 막는다.
 *  ⑯ sr8_ddc_pins — SR8[6]=1 (DDC2B): SR8[7]/SR8[2] 은 DDCDAT/DDCCLK 핀 (10745-10746, 10786-
 *     10805, B8 표 B8-1) — 열린 컬렉터라 SR8[1]/[0] 이 0 이면 낮게, 1 이면 끌어올림 (버스에
 *     다른 구동자 없음).  sr8_ee_b7 — SR8[6]=0 · SR8[1]=0 이면 b7 = 0 (10747-10748).
 *  ⑰ sg_one_frame — SR18[0]=1 은 다음 VSYNC 에서 시작, 한 프레임 누적 뒤 0 으로 (11339-11342).
 *     서명 값(SR19/SR1A)은 판정 안 함 — 이 TRM 의 부록 B6 에 다항식이 없다 (23300-23322).
 *  ⑱ bc000_a0000_wr · bc000_img — GR31[6]=1 (Rev A, 8176-8179 · 13280-13284 · 13976-13986):
 *     색 확장 시스템→화면 블릿 데이터는 BC000-BFFFF 로만, 그 사이 A0000 쓰기는 일반 쓰기.
 *  ⑲ vbepm_caps · vbepm_standby/_suspend/_off/_on · vbepm_bad_state — INT 10h AX=4F10h (TRM §9.10
 *     15923-15947, 표 9-41): 대기 = 정적 HSYNC (GRE[1]) · 일시 중지 = 정적 VSYNC (GRE[2]) · 꺼짐 = 둘 다.
 *     카드 ROM 과 우리 VBIOS(cl46res-open.ini) 둘 다 이 행으로 판정한다.
 *  ⑳ cr3f_ro — CR3F b7/b6/b2 은 읽기 전용 (9163-9168, 9197-9205): 반전해 써도 읽기가 그대로.
 *  ⑮ grc_reset — SILENT: 리셋 값 FFh (11722-11729) 는 정해져 있지만 VBIOS POST 뒤의 값은
 *     리셋 값이 아니다 — 관측값만.
 *
 * 다루지 않는 것 (이유)
 *  - 표준 VGA 항목 (MISC b1/b5/b6-7 · FC · 3DA b5-4 · SR3/SR4 · CR3 b6-5 · CR4/5 · CR14 ·
 *    CR16 · CR17 · GR6 · AR10 · AR12): 다른 스위트.
 *  - 보류 행 (SR6 · SR7[7:4] 선형 게이트 · WM4/5 · GRB[4] · GR10-15 CPU 경로 · CR1A/CR1B
 *    보류분): 위 총계 노트.  같은 이유로 SR17[6]=1 의 두 행 (선형 끝 배치 · 무시 조건) —
 *    «linear addressing enabled» 가 SR7[7:4] 보류 해석에 달렸다.
 *  - SR 인덱스 b7-5 디코드 · SR 인덱스 > 1Fh 별칭 (5066-5084): 3C4[7:5] 는 Reserved —
 *    TRM 817 «Reserved bits must be written as '0'» 이 그 쓰기 자체를 막는다 → 결과 스펙 밖.
 *  - PCI04 b8 (10085, 10092): Reserved «must be programmed to '0'» — 같은 이유.
 *  - 예약 HDR 조합 11xx1111 (12706-12720): Reserved.
 *  - CR1A[1] 이중 버퍼 시작 주소 (12267-12271): «다음 VSYNC 에 반영» 과 «즉시» 는 프레임을
 *    기다리는 캡처로 구별되지 않고, 표시 중인 시작 주소를 읽는 레지스터가 없다.
 *  - CR19 (12189-12196) · CR1C[2:0] · CR1A[0] 의 동기 모양: 핀 타이밍 — 관측 불가.
 *  - CR1D[2:1] DAC 모드 전환 (12527-12538): 오버레이 스위치(P 버스/EVIDEO#) 입력 없음.
 *  - GRC 리셋 FFh: POST 뒤라 리셋 상태를 못 본다 (⑮ SILENT 관측만).
 *  - SR13 플레이너 규칙 (11130): 실측 규칙 vs 스펙 모순 — 판정 불가.
 *  - AutoStart 트리거 바이트 (13903-13904 «offset 10h last» vs 그림 9-16 «GR2A WRITTEN»):
 *    바이트 단위 트리거가 정해지지 않았다 — 두 읽기가 같은 순서(10·11·12h)는 cl46bx 가 본다.
 *  - GR33[1] 불투명 반전 (8401-8403 vs 14221-14222 모순) — cl46blt SILENT 행이 있다.
 *  - 패턴 정렬 (8068-8069, 14247-14265): «must be aligned» — 어긴 경우의 결과는 스펙 밖.
 *  - dword 색 확장 비트 순서 (GR33[0]=1, 8062-8063): 바이트 순서 침묵 — cl46blt SILENT.
 *  - GR31[6] System Source Location: Rev A (BC000 창) / Rev B (PCI10 둘째 창) 가 갈리고
 *    Rev B 경로는 V86 에서 못 닿는다.
 *  - GRE[4] 의 BAR0 차단 · 바이트 스왑/비디오 애퍼처 · YUV12 · V-Port 캡처 · DDC · VBE/PM
 *    · 시그니처 생성기 · VCLK 리셋 값 · PCI30: 선형 애퍼처/장치·펌웨어 쪽 — .COM 밖.
 *
 *   tools/verify-vga.sh cl46res          (양축)
 *   tools/verify-vga.sh --ours cl46res   (우리 축만)
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"

#define TAG "[CL46RES] "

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

unsigned int g_pm_bx;
extern unsigned int vbe_pm(unsigned int bxv);      /* AX=4F10h, ES:DI = 0 */
#pragma aux vbe_pm = "push es" "xor di, di" "mov es, di" "mov ax, 4F10h" "int 10h" \
    "mov word ptr g_pm_bx, bx" "pop es" parm [bx] value [ax] modify [bx cx dx si di];

extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = "push es" "mov ax, ds" "mov es, ax" \
    "mov ax, 4F01h" "int 10h" "pop es" parm [cx] [di] value [ax] \
    modify [bx cx dx si di];

extern void cli_(void);
#pragma aux cli_ = "cli";
extern void sti_(void);
#pragma aux sti_ = "sti";

/* 32-bit stores / port accesses without -3: 66h prefix on 16-bit forms. */
unsigned long g_v32;
extern void a0_st32(unsigned int off);
#pragma aux a0_st32 = "push es" "mov ax, 0A000h" "mov es, ax" \
    "db 66h" "mov ax, word ptr g_v32" "db 66h" "mov es:[bx], ax" "pop es" \
    parm [bx] modify [ax];
extern void pd_out(unsigned int port);
#pragma aux pd_out = "db 66h" "mov ax, word ptr g_v32" "db 66h" "out dx, ax" \
    parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "db 66h" "in ax, dx" "db 66h" "mov word ptr g_v32, ax" \
    parm [dx] modify [ax];

/* ------------------------------------------------------------------ report */

static char line[200];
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
    do { b[n++] = (char)('0' + (unsigned int)(v % 10UL)); v /= 10UL; } while (v);
    while (n) emit(b[--n]);
}
static void kv(const char *k, unsigned long v, unsigned int d)
{ say(k); emit('='); hex(v, d); emit(' '); }
static void bgr(unsigned long c)
{
    hex(c & 0xFFUL, 2); hex((c >> 8) & 0xFFUL, 2); hex((c >> 16) & 0xFFUL, 2);
}

static unsigned int n_pass, n_fail, n_silent;
static void r_pass(const char *id) { say(id); say(" PASS\n"); n_pass++; }
static void r_fail(const char *id) { say(id); say(" FAIL "); n_fail++; }      /* caller ends the line */
static void r_silent(const char *id) { say(id); say(" SILENT "); n_silent++; }
static void r_bool(const char *id, int ok, const char *why)
{
    if (ok) r_pass(id);
    else { r_fail(id); say(why); emit('\n'); }
}

/* -------------------------------------------------------------- registers */

static void ir_w(unsigned int port, unsigned char idx, unsigned char v)
{ out_byte(port, idx); out_byte(port + 1u, v); }
static unsigned char ir_r(unsigned int port, unsigned char idx)
{ out_byte(port, idx); return in_byte(port + 1u); }
static void crtc_w(unsigned char i, unsigned char v) { ir_w(0x3D4, i, v); }
static unsigned char crtc_r(unsigned char i) { return ir_r(0x3D4, i); }
static void sr_w(unsigned char i, unsigned char v) { ir_w(0x3C4, i, v); }
static unsigned char sr_r(unsigned char i) { return ir_r(0x3C4, i); }
static void gr_w(unsigned char i, unsigned char v) { ir_w(0x3CE, i, v); }
static unsigned char gr_r(unsigned char i) { return ir_r(0x3CE, i); }

static unsigned char ar_r(unsigned char idx)
{
    unsigned char v;
    (void)in_byte(0x3DA);
    out_byte(0x3C0, (unsigned char)(idx | 0x20));
    v = in_byte(0x3C1);
    (void)in_byte(0x3DA);
    out_byte(0x3C0, 0x20);
    return v;
}

static unsigned int ticks(void)
{ return *(volatile unsigned int __far *)MK_FP(0x0040, 0x006C); }

volatile unsigned char g_sink;

/* ------------------------------------------------- PCI mechanism #1 (32-bit) */

static unsigned long pci_addr;
static unsigned long pci_r32(unsigned int off)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC);
    return g_v32;
}
static void pci_w32(unsigned int off, unsigned long v)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    g_v32 = v; pd_out(0xCFC);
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

/* ------------------------------------------------------------ framebuffer
 * Bank 0 of the VBE window only — every region below is in the first 64 KB. */

static unsigned int g_pitch;
static unsigned char fb_get(unsigned int off)
{
    g_sink = *(volatile unsigned char far *)MK_FP(0xA000, off);
    return g_sink;
}
static void fb_put(unsigned int off, unsigned char v)
{ *(volatile unsigned char far *)MK_FP(0xA000, off) = v; }
static unsigned int LIN(unsigned int x, unsigned int y) { return y * g_pitch + x; }

/* 8-bpp content: a pure function of the address (cl46scn f8). */
static unsigned char f8(unsigned long a)
{
    unsigned int lo = (unsigned int)a & 0xFFu;
    unsigned int hi = (unsigned int)(a >> 8);
    return (unsigned char)((lo + hi * 0x9Du + (hi >> 7) * 0x3Bu) & 0xFFu);
}
/* Destination prefill (cl46bx dval). */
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
            fb_put(LIN(x, y), dval(x, y));
}

/* ------------------------------------------------------------- colours */

static unsigned char pr(unsigned int i) { return (unsigned char)(i & 63u); }
static unsigned char pg(unsigned int i) { return (unsigned char)(((i >> 6) & 3u) * 21u); }
static unsigned char pb(unsigned int i) { return (unsigned char)((i & 63u) ^ 0x2Au); }
static unsigned long x6(unsigned int r, unsigned int g, unsigned int b)
{
    return ((unsigned long)(r << 2) << 16) | ((unsigned long)(g << 2) << 8) | (b << 2);
}
static unsigned long lut(unsigned int i) { i &= 0xFFu; return x6(pr(i), pg(i), pb(i)); }
#define M6  0xFCFCFCUL
static void load_lut(void)
{
    unsigned int i;
    (void)in_byte(0x3C8);
    out_byte(0x3C6, 0xFF);
    out_byte(0x3C8, 0);
    for (i = 0; i < 256u; i++) {
        out_byte(0x3C9, pr(i)); out_byte(0x3C9, pg(i)); out_byte(0x3C9, pb(i));
    }
}
static void dac_rd(unsigned char idx, unsigned char *c)
{
    out_byte(0x3C7, idx);
    c[0] = (unsigned char)(in_byte(0x3C9) & 0x3F);
    c[1] = (unsigned char)(in_byte(0x3C9) & 0x3F);
    c[2] = (unsigned char)(in_byte(0x3C9) & 0x3F);
}
static void dac_wr(unsigned char idx, const unsigned char *c)
{
    out_byte(0x3C8, idx);
    out_byte(0x3C9, c[0]); out_byte(0x3C9, c[1]); out_byte(0x3C9, c[2]);
}

/* ---------------------------------------------------------------- capture */

static unsigned char g_px[1024];
static unsigned int dims[6];

static int grab(int x0, int y0, unsigned int w, unsigned int h)
{
    ut_settle(4);
    if (!ut_capture(0x01, dims)) return 0;
    return ut_read_rect(w, h, x0, y0);
}
static unsigned long got(const unsigned char *p, unsigned int i)
{
    return ((unsigned long)p[i * 4u + 2u] << 16)
         | ((unsigned long)p[i * 4u + 1u] << 8) | p[i * 4u];
}

/* ------------------------------------------------------------ vsync helpers */

static int wait_vs(unsigned int level)
{
    unsigned int t0 = ticks();
    while (((in_byte(0x3DA) & 0x08) ? 1u : 0u) != level)
        if ((unsigned int)(ticks() - t0) > 20u) return 0;
    return 1;
}
/* Bounded by a poll count, not the BIOS tick: it also runs with interrupts off. */
static void wait_de(unsigned int n)
{
    unsigned int last = in_byte(0x3DA) & 1u, s;
    unsigned long guard = 0;
    while (n) {
        s = in_byte(0x3DA) & 1u;
        if (s && !last) n--;
        last = s;
        if (++guard > 4000000UL) return;
    }
}

/* ======================================================= ① CR3[7] */

static void case_cr3(void)
{
    unsigned char c3 = crtc_r(0x03), c11o = crtc_r(0x11), c10 = crtc_r(0x10), c11 = c11o;
    unsigned char a, b, r1, r2, ok;
    unsigned int k;
    static const char *const id[2] = { "cr3b7_cr10_rd", "cr3b7_cr11_rd" };

    crtc_w(0x11, (unsigned char)(c11 & 0x7F));                 /* CR0-7 writable */
    c11 &= 0x7F;
    for (k = 0; k < 2u; k++) {
        unsigned char ix = (unsigned char)(0x10 + k), o = k ? c11 : c10;
        a = (unsigned char)(o ^ 0x01); b = o;                       /* VRS / VRE low bit only */
        crtc_w(0x03, (unsigned char)(c3 | 0x80));
        crtc_w(ix, a); r1 = crtc_r(ix);
        crtc_w(ix, b); r2 = crtc_r(ix);
        ok = (unsigned char)(r1 == a && r2 == b);
        if (!ok) {
            r_silent(id[k]); kv("cr3b7_1_r1", r1, 2); kv("r2", r2, 2);
            say("(not readable with CR3[7]=1: precondition)\n");
            continue;
        }
        crtc_w(0x03, (unsigned char)(c3 & 0x7F));
        crtc_w(ix, a); r1 = crtc_r(ix);
        crtc_w(ix, b); r2 = crtc_r(ix);
        crtc_w(0x03, (unsigned char)(c3 | 0x80));
        crtc_w(ix, o);
        if (!(r1 == a && r2 == b)) r_pass(id[k]);
        else { r_fail(id[k]); kv("w1", a, 2); kv("r1", r1, 2); kv("w2", b, 2); kv("r2", r2, 2);
               say("(CR3[7]=0: register read back — write-only, 5659-5660)\n"); }
    }
    crtc_w(0x10, c10);
    crtc_w(0x03, c3);
    crtc_w(0x11, c11o);
}

/* ======================================================= ② SR10/SR11 low bits */

static void case_curlo(void)
{
    unsigned int k;
    unsigned char r1, r2, s;
    static const char *const id[2] = { "sr10_lo_rd", "sr11_lo_rd" };
    for (k = 0; k < 2u; k++) {
        unsigned char ix = (unsigned char)(0x10 + k);
        s = sr_r(ix);
        out_word(0x3C4, (unsigned int)((s << 8) | 0xA0u | ix));   /* low bits 101b */
        out_byte(0x3C4, ix); r1 = in_byte(0x3C4);
        out_word(0x3C4, (unsigned int)((s << 8) | 0x40u | ix));   /* low bits 010b */
        out_byte(0x3C4, ix); r2 = in_byte(0x3C4);
        out_word(0x3C4, (unsigned int)((s << 8) | ix));
        if (r1 != r2) { say(id[k]); say(" PASS "); kv("rd101", r1, 2); kv("rd010", r2, 2); emit('\n'); n_pass++; }
        else { r_fail(id[k]); kv("rd101", r1, 2); kv("rd010", r2, 2);
               say("(stored low bits not returned by 3C4, 11001-11002)\n"); }
    }
}

/* ======================================================= SR8 DDC2B · SR18 signature status */

/* SR8 (TRM 10728-10805, B8 24285-24320): SR8[6] = 1 is the DDC2B configuration.
 * DDCDAT/DDCCLK are open-collector: SR8[1]/SR8[0] = 0 drive the pin low, 1 is
 * high-impedance with a pull-up; SR8[7]/SR8[2] read the pins back.  Nothing
 * else drives the bus here (no monitor answers unless addressed), so the pins
 * read what we drive.  EEPROM configuration (SR8[6] = 0): SR8[7] reads 0 while
 * SR8[1] = 0 (10747-10748). */
static void case_sr8(void)
{
    unsigned char s8 = sr_r(0x08), r11, r00, r10, re;
    sr_w(0x08, 0x43); r11 = sr_r(0x08);
    sr_w(0x08, 0x40); r00 = sr_r(0x08);
    sr_w(0x08, 0x42); r10 = sr_r(0x08);
    sr_w(0x08, 0x00); re  = sr_r(0x08);
    sr_w(0x08, s8);
    if ((r11 & 0x84) == 0x84 && (r00 & 0x84) == 0x00 && (r10 & 0x84) == 0x80) r_pass("sr8_ddc_pins");
    else { r_fail("sr8_ddc_pins"); kv("rd43", r11, 2); kv("rd40", r00, 2); kv("rd42", r10, 2);
           say("(want b7/b2 = pin levels: 43->84 40->00 42->80)\n"); }
    if (!(re & 0x80)) r_pass("sr8_ee_b7");
    else { r_fail("sr8_ee_b7"); kv("rd00", re, 2); say("(EEPROM config, SR8[1]=0: b7 reads 0)\n"); }
}

/* SR18[0] (TRM 11339-11342): set to 1, the SG starts on the next VSYNC,
 * accumulates one display frame and stops, forcing the bit to 0.  The
 * signature value itself (SR19/SR1A) is not judged: Appendix B6 in this TRM
 * carries no polynomial (23300-23322). */
static void case_sg(void)
{
    unsigned char s18 = sr_r(0x18), a, b, c;
    unsigned int k;
    sr_w(0x18, (unsigned char)((s18 & ~0x03) | 0x02));      /* reset */
    sr_w(0x18, (unsigned char)(s18 & ~0x03));
    if (!wait_vs(0) || !wait_vs(1)) { r_silent("sg_one_frame"); say("(no VSYNC)\n"); sr_w(0x18, s18); return; }
    sr_w(0x18, (unsigned char)((s18 & ~0x03) | 0x01));      /* start: just after a VSYNC edge */
    a = sr_r(0x18);
    wait_vs(0); wait_vs(1);                                  /* the next VSYNC: it starts here */
    for (k = 0; k < 200u; k++) g_sink = in_byte(0x3DA);
    b = sr_r(0x18);
    wait_vs(0); wait_vs(1);                                  /* one frame later: done */
    for (k = 0; k < 2000u; k++) g_sink = in_byte(0x3DA);
    c = sr_r(0x18);
    sr_w(0x18, s18);
    if ((a & 1) && (b & 1) && !(c & 1)) r_pass("sg_one_frame");
    else { r_fail("sg_one_frame"); kv("set", a, 2); kv("after_vs1", b, 2); kv("after_vs2", c, 2);
           say("(want 1,1,0 — start at next VSYNC, one frame, self-clear)\n"); }
}

/* ======================================================= ⑲ VBE/PM (INT 10h 4F10h) */

/* TRM §9.10 15923-15947: «the best way to program the power-management
 * functions is to use the VESA VBE/PM BIOS functions»; the BIOS drives GRE[2:1]
 * (Table 9-41: GRE[1] static HSYNC, GRE[2] static VSYNC, both power the DAC
 * down).  VBE/PM 1.0 states: BH = 0 on, 1 standby, 2 suspend, 4 off.  The
 * mapping is the card ROM's (CL-GD5436/46 PCI VGA BIOS 1.25): standby = static
 * HSYNC, suspend = static VSYNC, off = both — the DPMS convention.  Runs on
 * both firmwares (cl46res = card ROM, cl46res-open = our VBIOS). */
static void case_vbepm(void)
{
    static const unsigned char ST[4] = { 1, 2, 4, 0 };
    static const unsigned char GR[4] = { 0x02, 0x04, 0x06, 0x00 };
    static const char *const id[4] = { "vbepm_standby", "vbepm_suspend", "vbepm_off", "vbepm_on" };
    unsigned int ax, k;
    unsigned char gre, bh;
    ax = vbe_pm(0x0000);
    if (ax == 0x004Fu && (g_pm_bx >> 8) == 0x07u && (g_pm_bx & 0xFFu) == 0x10u) r_pass("vbepm_caps");
    else { r_fail("vbepm_caps"); kv("ax", ax, 4); kv("bx", g_pm_bx, 4); say("(want AX=004F, BH=07 standby/suspend/off, BL=10 v1.0)\n"); }
    for (k = 0; k < 4u; k++) {
        ax = vbe_pm((unsigned int)(((unsigned int)ST[k] << 8) | 0x01u));
        gre = (unsigned char)(gr_r(0x0E) & 0x06u);
        (void)vbe_pm(0x0002); bh = (unsigned char)(g_pm_bx >> 8);
        if (ax == 0x004Fu && gre == GR[k] && bh == ST[k]) r_pass(id[k]);
        else { r_fail(id[k]); kv("ax", ax, 4); kv("gre21", gre, 2); kv("want", GR[k], 2); kv("get_bh", bh, 2);
               say("(Table 9-41: standby=HSYNC, suspend=VSYNC, off=both)\n"); }
    }
    ax = vbe_pm(0x0301);                               /* 3 is not a VBE/PM state */
    if (ax == 0x014Fu) r_pass("vbepm_bad_state");
    else { r_fail("vbepm_bad_state"); kv("ax", ax, 4); say("(BH=03: want AX=014F failed)\n"); }
    (void)vbe_pm(0x0001);                              /* back on */
}

/* CR3F b7 (VREF state) · b6 (field ID) · b2 (current capture buffer) are
 * read-only (TRM 9163-9168, 9197-9205): writing their inverse must not change
 * what reads back.  What they read without a V-Port source is not judged. */
static void case_cr3f(void)
{
    unsigned char c = crtc_r(0x3F), r1, r2;
    r1 = (unsigned char)(c & 0xC4u);
    crtc_w(0x3F, (unsigned char)(c ^ 0xC4u));
    r2 = (unsigned char)(crtc_r(0x3F) & 0xC4u);
    crtc_w(0x3F, (unsigned char)(c & ~0x02u));       /* b1 = 0 clears GR17[4]; then restore */
    crtc_w(0x3F, c);
    if (r1 == r2) r_pass("cr3f_ro");
    else { r_fail("cr3f_ro"); kv("before", r1, 2); kv("after_write", r2, 2); say("(b7/b6/b2 read-only)\n"); }
}

/* ======================================================= ③④ extended DAC entries */

static const unsigned char XBG[3] = { 5, 40, 20 }, XFG[3] = { 60, 10, 50 }, XBD[3] = { 33, 17, 44 };

static int c3eq(const unsigned char *a, const unsigned char *b)
{ return a[0] == b[0] && a[1] == b[1] && a[2] == b[2]; }

static void case_extlut(void)
{
    unsigned char s12 = sr_r(0x12), sv[3][3], c[3], ar11, c1b;
    unsigned int bad = 0, i;
    static const unsigned char IX[3] = { 0x00, 0x0F, 0x02 };
    const unsigned char *W[3];
    W[0] = XBG; W[1] = XFG; W[2] = XBD;

    sr_w(0x12, (unsigned char)((s12 & ~0x81) | 0x02));
    for (i = 0; i < 3u; i++) dac_rd(IX[i], sv[i]);
    for (i = 0; i < 3u; i++) dac_wr(IX[i], W[i]);
    say("extlut_rd");
    for (i = 0; i < 3u; i++) {
        dac_rd(IX[i], c);
        if (!c3eq(c, W[i]) && !bad) {
            bad = 1; say(" FAIL entry="); dec(256u + i);
            say(" got="); hex(c[0], 2); hex(c[1], 2); hex(c[2], 2);
            say(" want="); hex(W[i][0], 2); hex(W[i][1], 2); hex(W[i][2], 2);
        }
    }
    if (!bad) { say(" PASS"); n_pass++; } else n_fail++;
    emit('\n');

    sr_w(0x12, (unsigned char)(s12 & ~0x83));
    bad = 0;
    say("extlut_apart");
    for (i = 0; i < 3u; i++) {
        unsigned char w[3];
        w[0] = pr(IX[i]); w[1] = pg(IX[i]); w[2] = pb(IX[i]);
        dac_rd(IX[i], c);
        if (!c3eq(c, w) && !bad) {
            bad = 1; say(" FAIL entry="); dec(IX[i]);
            say(" got="); hex(c[0], 2); hex(c[1], 2); hex(c[2], 2);
            say(" want="); hex(w[0], 2); hex(w[1], 2); hex(w[2], 2);
        }
    }
    if (!bad) { say(" PASS"); n_pass++; } else n_fail++;
    emit('\n');

    /* ④ border: SR12[7]=1 -> entry 258, 0 -> palette[AR11] (11076-11080) — with
     * CR1B[5] clear, since b5 blanks the border (12323-12331; cr1b5_border below). */
    ar11 = ar_r(0x11);
    c1b = crtc_r(0x1B);
    crtc_w(0x1B, (unsigned char)(c1b & ~0x20));
    sr_w(0x12, (unsigned char)((s12 & ~0x03) | 0x80));
    ut_settle(4);
    if (!ut_capture(0x01, dims)) { r_fail("sr12b7_border"); say("capture\n"); }
    else if (!dims[4] && !dims[5]) {
        r_silent("sr12b7_border"); say("(capture has no border: overscan off on this axis)\n");
        r_silent("cr1b5_border"); say("(capture has no border: overscan off on this axis)\n");
    } else {
        int bx, by;
        unsigned long g1, g0;
        if (dims[5]) { bx = (int)(dims[0] / 2u); by = -1; }
        else { bx = -1; by = (int)(dims[1] / 2u); }
        g_px[0] = g_px[1] = g_px[2] = 0;
        if (ut_read_rect(1, 1, bx, by)) ut_read_bytes(g_px, 4);
        g1 = got(g_px, 0);
        sr_w(0x12, (unsigned char)(s12 & ~0x83));
        g_px[0] = g_px[1] = g_px[2] = 0;
        if (grab(bx, by, 1, 1)) ut_read_bytes(g_px, 4);
        g0 = got(g_px, 0);
        if ((g1 & M6) == (x6(XBD[0], XBD[1], XBD[2]) & M6) && (g0 & M6) == (lut(ar11) & M6))
            r_pass("sr12b7_border");
        else {
            r_fail("sr12b7_border"); say("b7=1 got="); bgr(g1); say(" want="); bgr(x6(XBD[0], XBD[1], XBD[2]));
            say(" b7=0 got="); bgr(g0); say(" want="); bgr(lut(ar11)); kv(" ar11", ar11, 2); emit('\n');
        }

        /* CR1B[5]=1: the border is blanked whatever SR12[7] selects. */
        crtc_w(0x1B, (unsigned char)(c1b | 0x20));
        sr_w(0x12, (unsigned char)((s12 & ~0x03) | 0x80));
        g_px[0] = g_px[1] = g_px[2] = 0xFF;
        if (grab(bx, by, 1, 1)) ut_read_bytes(g_px, 4);
        g1 = got(g_px, 0);
        sr_w(0x12, (unsigned char)(s12 & ~0x83));
        g_px[0] = g_px[1] = g_px[2] = 0xFF;
        if (grab(bx, by, 1, 1)) ut_read_bytes(g_px, 4);
        g0 = got(g_px, 0);
        if (!(g1 & M6) && !(g0 & M6))
            r_pass("cr1b5_border");
        else {
            r_fail("cr1b5_border"); say("b7=1 got="); bgr(g1); say(" b7=0 got="); bgr(g0);
            say(" want=000000"); kv(" cr1b", (unsigned)(c1b | 0x20), 2); emit('\n');
        }
    }
    crtc_w(0x1B, c1b);

    sr_w(0x12, (unsigned char)((s12 & ~0x81) | 0x02));
    for (i = 0; i < 3u; i++) dac_wr(IX[i], sv[i]);
    sr_w(0x12, s12);
}

/* ======================================================= ⑤ CR1C[5:3] */

static unsigned int pit2(void)
{
    unsigned int lo;
    out_byte(0x43, 0x80);
    lo = in_byte(0x42);
    return lo | ((unsigned int)in_byte(0x42) << 8);
}
#define NFR 12u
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
        if ((unsigned int)(ticks() - t0) > 120u) return 0;
    }
    return acc;
}
static void judge_r4(const char *id, unsigned long before, unsigned long after, unsigned long exp)
{
    unsigned long r;
    if (!before || !after) { r_fail(id); say("tmo "); kv("before", before, 8); kv("after", after, 8); emit('\n'); return; }
    r = after * 10000UL / before;
    if (r + 15u >= exp && r <= exp + 15u) { r_pass(id); return; }
    r_fail(id); say("ratio="); dec(r); say(" want="); dec(exp); say(" (x1e-4, +-15)");
    say(" before="); dec(before); say(" after="); dec(after); emit('\n');
}
static void case_htadj(void)
{
    unsigned char p61 = in_byte(0x61), c1c = crtc_r(0x1C), c0 = crtc_r(0x00);
    unsigned int cw = (sr_r(0x01) & 1u) ? 8u : 9u;
    unsigned long L = ((unsigned long)c0 + 5u) * cw, p0, pp, pm;

    say(TAG); kv("cr0", c0, 2); kv("cr1c", c1c, 2); say("charw="); dec(cw); say(" L="); dec(L); emit('\n');
    out_byte(0x61, (unsigned char)((p61 & ~0x02) | 0x01));
    out_byte(0x43, 0xB4); out_byte(0x42, 0); out_byte(0x42, 0);
    wait_vs(1); crtc_w(0x1C, (unsigned char)(c1c & ~0x38)); p0 = vper();
    wait_vs(1); crtc_w(0x1C, (unsigned char)((c1c & ~0x38) | 0x38)); pp = vper();   /* 111: +4 */
    wait_vs(1); crtc_w(0x1C, (unsigned char)((c1c & ~0x38) | 0x08)); pm = vper();   /* 001: -3 */
    wait_vs(1); crtc_w(0x1C, c1c);
    out_byte(0x61, p61);
    judge_r4("cr1c_ht_p4", p0, pp, (L + 4u) * 10000UL / L);
    judge_r4("cr1c_ht_m3", p0, pm, (L - 3u) * 10000UL / L);
}

/* ======================================================= ⑥ CR1A[0] interrupt */

static unsigned char g_c11;
static unsigned int field_hit(void)
{
    unsigned int i;
    unsigned char f = 0;
    if (!wait_vs(0)) return 2;
    crtc_w(0x11, (unsigned char)(g_c11 & ~0x30));           /* clear */
    crtc_w(0x11, (unsigned char)((g_c11 & ~0x30) | 0x10));  /* arm */
    if (!wait_vs(1)) return 2;
    for (i = 0; i < 8u; i++) f |= in_byte(0x3C2);
    return (f & 0x80) ? 1u : 0u;
}
static void case_ilace(void)
{
    unsigned char g17 = gr_r(0x17), m1 = in_byte(0x21), m2 = in_byte(0xA1), c1a = crtc_r(0x1A);
    unsigned int pl = 0xFFu, i, h[6], ok;

    g_c11 = crtc_r(0x11);
    if (crtc_r(0x09) & 0x80) { r_silent("cr1a_ilace_irq"); say("(CR9[7]=1, 12277-12278: not run)\n"); return; }
    if (pci_addr) pl = (unsigned int)(pci_r32(0x3C) & 0xFFUL);
    if (pl >= 3u && pl < 8u) out_byte(0x21, (unsigned char)(m1 | (1u << pl)));
    if (pl >= 8u && pl < 16u) out_byte(0xA1, (unsigned char)(m2 | (1u << (pl - 8u))));
    out_byte(0xA1, (unsigned char)(in_byte(0xA1) | 0x02));
    gr_w(0x17, (unsigned char)(g17 & ~0x04));

    ok = 1;
    for (i = 0; i < 4u; i++) { h[i] = field_hit(); if (h[i] != 1u) ok = 0; }
    if (!ok) {
        r_silent("cr1a_ilace_irq"); say("non-interlaced fields:");
        for (i = 0; i < 4u; i++) { emit(' '); dec(h[i]); }
        say(" (status does not set every frame: precondition, not run)\n");
    } else {
        crtc_w(0x1A, (unsigned char)(c1a | 0x01));
        (void)field_hit(); (void)field_hit();
        for (i = 0; i < 6u; i++) h[i] = field_hit();
        crtc_w(0x1A, c1a);
        ok = 1;
        for (i = 0; i < 6u; i++) if (h[i] > 1u || (i && h[i] == h[i - 1u])) ok = 0;
        say("cr1a_ilace_irq");
        if (ok) { say(" PASS"); n_pass++; } else { say(" FAIL"); n_fail++; }
        say(" fields:");
        for (i = 0; i < 6u; i++) { emit(' '); dec(h[i]); }
        if (!ok) say(" (want alternate: IRQ only at end of odd fields, 12275-12276)");
        emit('\n');
    }
    crtc_w(0x11, g_c11);
    gr_w(0x17, g17);
    out_byte(0x21, m1); out_byte(0xA1, m2);
}

/* ======================================================= ⑦ CR25 · ⑮ GRC */

static void case_misc(void)
{
    unsigned char v = crtc_r(0x25), g = gr_r(0x0C);
    if ((v & 0xC0) == 0x40) r_pass("cr25_b7_6");
    else { r_fail("cr25_b7_6"); kv("cr25", v, 2); say("(read-only; b7=0 b6=1, 12558-12566)\n"); }
    r_silent("grc_reset"); kv("grc", g, 2); say("(reset FFh 11722-11729; POST state is not reset state)\n");
}

/* ======================================================= BitBLT frame (cl46bx) */

static unsigned char g_sr2, g_grb, g_sr17;
static unsigned int g_tmo;

static void eng_reset(void) { gr_w(0x31, 0x04); gr_w(0x31, 0x00); }
static unsigned char wait_idle(void)
{
    unsigned int t = 0;
    unsigned char s;
    for (;;) {
        s = gr_r(0x31);
        if (!(s & 0x03)) return s;
        if (++t == 0u) break;
    }
    g_tmo = 1;
    eng_reset();
    return s;
}
static void gr33_w(unsigned char v)
{
    unsigned char gre = gr_r(0x0E), cr5e = crtc_r(0x5E);
    unsigned int t;
    gr_w(0x30, 0x00);
    gr_w(0x32, 0x06);
    gr_w(0x0E, (unsigned char)(gre | 0x20));
    crtc_w(0x5E, (unsigned char)(cr5e | 0x20));
    gr_w(0x31, 0x80);
    gr_w(0x33, v);
    gr_w(0x31, 0x00);
    crtc_w(0x5E, cr5e);
    gr_w(0x0E, gre);
    for (t = 1; t && (gr_r(0x31) & 0x03u); t++) ;
}
static void eng_on(void)
{
    g_sr2 = sr_r(0x02);
    g_grb = gr_r(0x0B);
    sr_w(0x02, 0xFF);
    gr_w(0x0B, (unsigned char)(g_grb | 0x04));
    g_tmo = 0;
}
static void eng_off(void)
{
    gr_w(0x00, 0); gr_w(0x01, 0); gr_w(0x10, 0); gr_w(0x11, 0);
    gr_w(0x12, 0); gr_w(0x13, 0); gr_w(0x14, 0); gr_w(0x15, 0);
    gr_w(0x2F, 0);
    gr_w(0x0B, g_grb);
    sr_w(0x02, g_sr2);
}
static unsigned char g_gr31x;          /* extra GR31 bits written with START */
static void blt(unsigned int wb, unsigned int h, unsigned int dp, unsigned int sp,
                unsigned long dst, unsigned long src, unsigned char mode, unsigned char rop)
{
    wb--; h--;
    gr_w(0x20, (unsigned char)wb); gr_w(0x21, (unsigned char)(wb >> 8));
    gr_w(0x22, (unsigned char)h);  gr_w(0x23, (unsigned char)(h >> 8));
    gr_w(0x24, (unsigned char)dp); gr_w(0x25, (unsigned char)(dp >> 8));
    gr_w(0x26, (unsigned char)sp); gr_w(0x27, (unsigned char)(sp >> 8));
    gr_w(0x28, (unsigned char)dst); gr_w(0x29, (unsigned char)(dst >> 8));
    gr_w(0x2A, (unsigned char)(dst >> 16));
    gr_w(0x2C, (unsigned char)src); gr_w(0x2D, (unsigned char)(src >> 8));
    gr_w(0x2E, (unsigned char)(src >> 16));
    gr_w(0x2F, 0);
    gr_w(0x30, mode);
    gr_w(0x32, rop);
    gr_w(0x31, (unsigned char)(0x02 | g_gr31x));
}
#define ROP_SRC 0x0D       /* SRCCOPY (Table 9-10) */

static void mm_w(unsigned int off, unsigned char v)
{ *(volatile unsigned char far *)MK_FP(0xB800, off) = v; }
static unsigned char mm_r(unsigned int off)
{ return *(volatile unsigned char far *)MK_FP(0xB800, off); }
static void mmio_on(void)
{
    g_sr17 = sr_r(0x17);
    sr_w(0x17, (unsigned char)((g_sr17 & ~0x40u) | 0x04u));
}
static void mmio_off(void) { sr_w(0x17, g_sr17); }

/* ------------------------------------------------------------- judging */

typedef unsigned int (*wantfn)(unsigned int x, unsigned int y);
static unsigned int f_x, f_y, f_want;
static unsigned char f_got;
static unsigned int scan(unsigned int x0, unsigned int y0, unsigned int w, unsigned int h, wantfn f)
{
    unsigned int x, y, want, n = 0;
    unsigned char g;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) {
            want = f(x, y);
            g = fb_get(LIN(x, y));
            if (g != (unsigned char)want) {
                if (!n) { f_x = x; f_y = y; f_got = g; f_want = want; }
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
        say(" nbad="); dec(n); n_fail++;
    }
    if (g_tmo) say(" TMO");
    emit('\n');
}

/* ------------------------------------------------- system-source copy */

static unsigned int g_x0, g_y0, g_w, g_h, g_stride, g_ox, g_oy, g_sr2lanes;
static unsigned char g_img[64];
static unsigned char sysb(unsigned int k)
{ return (unsigned char)(k * 0x3Bu + 0x11u + (k >> 2) * 0x50u); }
#define SYS_PORT 0xFF00u
static void send_dw(unsigned int i)
{
    g_v32 = g_img[i * 4u] | ((unsigned long)g_img[i * 4u + 1u] << 8) |
            ((unsigned long)g_img[i * 4u + 2u] << 16) | ((unsigned long)g_img[i * 4u + 3u] << 24);
    a0_st32(SYS_PORT + ((i * 4u) & 0xFCu));
}
static int in_rect(unsigned int x, unsigned int y)
{ return x >= g_x0 && x < g_x0 + g_w && y >= g_y0 && y < g_y0 + g_h; }
static unsigned int want_sys(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    return g_img[(y - g_y0) * g_stride + (x - g_x0)];
}
static unsigned int want_none(unsigned int x, unsigned int y) { return dval(x, y); }
static unsigned int want_copy(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y)) return dval(x, y);
    return dval(x + g_ox, y + g_oy);
}
/* SILENT reading for SR2 = 0Fh: byte k of each qword written iff SR2 bit k */
static unsigned int want_lanes(unsigned int x, unsigned int y)
{
    if (!in_rect(x, y) || !((g_sr2lanes >> (LIN(x, y) & 7u)) & 1u)) return dval(x, y);
    return dval(x + g_ox, y + g_oy);
}

/* ======================================================= ⑨⑩ stream rows */

static void case_stream(void)
{
    unsigned int k;
    unsigned char r0, r1, pv;
    const unsigned int RX = 200, RY = 72, PX = 220, PY = 72;

    /* ⑨ read during a system-to-screen BitBLT waiting for data */
    g_x0 = 100; g_y0 = 70; g_w = 8; g_h = 2; g_stride = 8;
    for (k = 0; k < 16u; k++) g_img[k] = sysb(k);
    prefill(96, 69, 16, 4);
    prefill(RX, RY, 2, 1);
    eng_on();
    blt(8, 2, g_pitch, 0, LIN(100, 70), 0, 0x04, ROP_SRC);
    send_dw(0);
    r0 = fb_get(LIN(RX, RY)); r1 = fb_get(LIN(RX + 1u, RY));
    send_dw(1); send_dw(2); send_dw(3);
    wait_idle();
    eng_off();
    if (r0 == dval(RX, RY) && r1 == dval(RX + 1u, RY)) r_pass("blt_rd_sys");
    else { r_fail("blt_rd_sys"); kv("got0", r0, 2); kv("want0", dval(RX, RY), 2);
           kv("got1", r1, 2); kv("want1", dval(RX + 1u, RY), 2); say("(8212, 13950-13954)\n"); }
    judge("blt_rd_sys_img", 96, 69, 16, 4, want_sys);

    /* ⑩ Pause: GR31[5]=1 -> A0000 writes are ordinary, then back to the engine */
    g_x0 = 140; g_y0 = 70;
    for (k = 0; k < 16u; k++) g_img[k] = (unsigned char)(sysb(k) ^ 0xA5u);
    prefill(136, 69, 16, 4);
    prefill(PX, PY, 1, 1);
    pv = (unsigned char)(dval(PX, PY) ^ 0xFFu);
    eng_on();
    blt(8, 2, g_pitch, 0, LIN(140, 70), 0, 0x04, ROP_SRC);
    send_dw(0); send_dw(1);
    gr_w(0x31, 0x20);                         /* Pause, bit 1 = 0 (8215-8216) */
    fb_put(LIN(PX, PY), pv);
    gr_w(0x31, 0x00);
    send_dw(2); send_dw(3);
    wait_idle();
    eng_off();
    r0 = fb_get(LIN(PX, PY));
    if (r0 == pv) r_pass("pause_wr");
    else { r_fail("pause_wr"); kv("got", r0, 2); kv("want", pv, 2); say("(GR31[5]=1 write did not land, 8207-8211)\n"); }
    judge("pause_img", 136, 69, 16, 4, want_sys);
}

/* ======================================================= ⑱ GR31[6] BC000 */

/* GR31[6] = 1 (Revision A, 8176-8179; §9.2.7.5 13280-13284; §9.4.4.3
 * 13976-13986): a colour-expand system-to-screen BitBLT takes its data ONLY
 * at 000BC000h-000BFFFFh, and other display-memory writes stay ordinary.
 * 32x2 colour expand (8 bpp: fg GR1, bg GR0): exactly one mask dword per
 * line (byte granularity, MSB first), so no line padding is involved. */
static const unsigned char CXM[2][4] = { { 0xF0, 0x0F, 0x81, 0x7E }, { 0xA5, 0x3C, 0x00, 0xFF } };
#define CX_FG 0xE7
#define CX_BG 0x12
static unsigned int want_cx(unsigned int x, unsigned int y)
{
    unsigned int dx, dy;
    if (!in_rect(x, y)) return dval(x, y);
    dx = x - g_x0; dy = y - g_y0;
    return ((CXM[dy][dx >> 3] >> (7u - (dx & 7u))) & 1u) ? CX_FG : CX_BG;
}
static void case_bc000(void)
{
    const unsigned int PX = 330, PY = 74;
    unsigned char pv, r0, g31;
    unsigned int k;
    volatile unsigned char far *bc = (volatile unsigned char far *)MK_FP(0xBC00, 0);

    g_x0 = 300; g_y0 = 70; g_w = 32; g_h = 2;
    prefill(296, 69, 40, 4);
    prefill(PX, PY, 1, 1);
    pv = (unsigned char)(dval(PX, PY) ^ 0xFFu);
    eng_on();
    gr_w(0x00, CX_BG); gr_w(0x01, CX_FG);
    g_gr31x = 0x40;
    blt(32, 2, g_pitch, 0, LIN(300, 70), 0, 0x84, ROP_SRC);
    g_gr31x = 0;
    for (k = 0; k < 4u; k++) bc[k] = CXM[0][k];      /* line 0 through BC000 */
    fb_put(LIN(PX, PY), pv);                          /* an ordinary A0000 write meanwhile */
    for (k = 0; k < 4u; k++) bc[4u + k] = CXM[1][k];
    wait_idle();
    g31 = gr_r(0x31);
    gr_w(0x31, 0x00);
    eng_off();
    r0 = fb_get(LIN(PX, PY));
    if (r0 == pv) r_pass("bc000_a0000_wr");
    else { r_fail("bc000_a0000_wr"); kv("got", r0, 2); kv("want", pv, 2);
           say("(GR31[6]=1: display-memory write is ordinary, 13976-13980)\n"); }
    judge("bc000_img", 296, 69, 40, 4, want_cx);
    if (g31 & 0x01) { say("bc000 note: still busy gr31="); hex(g31, 2); emit('\n'); }
}

/* ======================================================= ⑪ SR2 on BitBLT */

static void case_sr2(void)
{
    /* 16x2 copy (8,80) -> (8,84); destination starts at a qword boundary or not —
     * SR2 = 00h must keep every byte whatever the lane map. */
    prefill(4, 79, 24, 8);
    eng_on();
    sr_w(0x02, 0x00);
    blt(16, 2, g_pitch, g_pitch, LIN(8, 84), LIN(8, 80), 0x00, ROP_SRC);
    wait_idle();
    eng_off();
    g_x0 = 8; g_y0 = 84; g_w = 16; g_h = 2;
    judge("sr2_zero_blt", 4, 83, 24, 4, want_none);

    prefill(36, 79, 24, 8);
    eng_on();
    sr_w(0x02, 0x0F);
    blt(16, 2, g_pitch, g_pitch, LIN(40, 84), LIN(40, 80), 0x00, ROP_SRC);
    wait_idle();
    eng_off();
    g_x0 = 40; g_y0 = 84; g_w = 16; g_h = 2; g_ox = 0; g_oy = (unsigned int)-4; g_sr2lanes = 0x0F;
    judge("sr2_0f_blt", 36, 83, 24, 4, want_copy);
    {
        unsigned int n = scan(36, 83, 24, 4, want_lanes), nc;
        nc = scan(36, 83, 24, 4, want_copy);
        r_silent("sr2_lanes"); say("SR2=0F lane_k_is_addr&7=");
        say(n ? "no" : "yes"); say(" unprotected_copy="); say(nc ? "no" : "yes");
        say(" (bit<->byte map not stated, 5211-5213 / 14356-14359)\n");
    }
}

/* ======================================================= ⑧ CR5E / GR33[4] */

static unsigned int g_u;              /* start-address unit, bytes */
#define SA 0x1000u                    /* Screen Start A in its own unit */

static void f8_region(unsigned long base)
{
    unsigned int x, y;
    for (y = 0; y < 4u; y++)
        for (x = 0; x < 64u; x++) {
            unsigned long a = base + (unsigned long)y * g_pitch + x;
            fb_put((unsigned int)a, f8(a));
        }
}
/* Which buffer is displayed: 1 = base 0, 2 = base SA*g_u (or, before g_u is
 * known, the unit of the first matching base is stored), 0 = neither. */
static unsigned int shown(void)
{
    static const unsigned char us[4] = { 1, 2, 4, 8 };
    unsigned int x, y, k, bad;
    unsigned long base;
    if (!grab(0, 0, 64, 4)) return 9;
    ut_read_bytes(g_px, 1024);
    for (k = 0; k < 5u; k++) {
        base = k ? (unsigned long)SA * us[k - 1u] : 0UL;
        if (k && g_u && us[k - 1u] != g_u) continue;
        bad = 0;
        for (y = 0; y < 4u && !bad; y++)
            for (x = 0; x < 64u && !bad; x++)
                if ((got(g_px, y * 64u + x) & M6) != (lut(f8(base + (unsigned long)y * g_pitch + x)) & M6)) bad = 1;
        if (!bad) {
            if (!k) return 1;
            g_u = us[k - 1u];
            return 2;
        }
    }
    return 0;
}
static void flip_blt(unsigned int y)
{
    eng_on();
    blt(8, 1, g_pitch, g_pitch, LIN(300, y + 1u), LIN(300, y), 0x00, ROP_SRC);
    wait_idle();
    eng_off();
}
static void case_cr5e(void)
{
    unsigned char c0c = crtc_r(0x0C), c0d = crtc_r(0x0D), c1b = crtc_r(0x1B), c1d = crtc_r(0x1D);
    unsigned char c5e = crtc_r(0x5E);
    unsigned int s0, s1, s2, k;
    static const unsigned char us[4] = { 1, 2, 4, 8 };

    if (c0c || c0d || (c1b & 0x0D) || (c1d & 0x80)) {
        r_silent("cr5e_buf1"); say("(VBIOS start address not 0: CR5E rows not run)\n");
        return;
    }
    f8_region(0);
    for (k = 0; k < 4u; k++) f8_region((unsigned long)SA * us[k]);
    prefill(296, 94, 16, 4);
    crtc_w(0x0C, (unsigned char)(SA >> 8)); crtc_w(0x0D, (unsigned char)SA);

    g_u = 0;
    crtc_w(0x5E, (unsigned char)(c5e & ~0x07));
    s0 = shown();
    if (s0 != 2u) {
        r_silent("cr5e_buf1"); kv("shown", s0, 1); say("(CR5E=000 start A=1000h matches no unit of 1/2/4/8: rows not run)\n");
        goto out;
    }
    say(TAG); say("start unit = "); dec(g_u); say(" bytes (TRM silent; measured)\n");

    crtc_w(0x5E, (unsigned char)((c5e & ~0x07) | 0x02));
    s1 = shown();
    if (s1 == 1u) r_pass("cr5e_buf1");
    else { r_fail("cr5e_buf1"); kv("shown", s1, 1); say("(CR5E[2:0]=010 forces buffer 1 = offset 0, 9884)\n"); }
    crtc_w(0x5E, (unsigned char)((c5e & ~0x07) | 0x03));
    s1 = shown();
    if (s1 == 2u) r_pass("cr5e_buf2");
    else { r_fail("cr5e_buf2"); kv("shown", s1, 1); say("(CR5E[2:0]=011 forces buffer 2 = Screen Start A, 9886)\n"); }

    /* GR33[4] + CR5E[2:0] = 111: GR33 written first (gr33_w briefly sets GR31[7]) */
    crtc_w(0x5E, (unsigned char)(c5e & ~0x07));
    gr33_w(0x10);
    crtc_w(0x5E, (unsigned char)((c5e & ~0x07) | 0x07));
    s0 = shown();
    flip_blt(94); s1 = shown();
    flip_blt(95); s2 = shown();
    crtc_w(0x5E, (unsigned char)(c5e & ~0x07));
    gr33_w(0x00);
    if ((s0 == 1u || s0 == 2u) && s1 == 3u - s0 && s2 == s0) r_pass("gr33b4_flip");
    else { r_fail("gr33b4_flip"); kv("before", s0, 1); kv("after1", s1, 1); kv("after2", s2, 1);
           say("(1/2 = buffer, 0 = neither; each BitBLT end switches, 8386-8389 9894)\n"); }
out:
    crtc_w(0x5E, c5e);
    crtc_w(0x0C, c0c); crtc_w(0x0D, c0d);
}

/* ======================================================= ⑫ MMIO aliases */

static void case_mmio_alias(void)
{
    unsigned char a, b, a0, b0, c, d, e;
    eng_on();
    gr_w(0x30, 0x00); gr_w(0x32, 0x06);       /* an autostart would change nothing */
    mmio_on();
    gr_w(0x31, 0x80);
    a = mm_r(0x0140);                         /* B8140 */
    b = mm_r(0x3F40);                         /* BBF40 */
    gr_w(0x31, 0x00);
    a0 = mm_r(0x0140);                        /* both states: a floating FFh cannot pass */
    b0 = mm_r(0x3F40);
    mm_w(0x2A40, 0x80);                       /* BAA40 */
    c = gr_r(0x31);
    mm_w(0x2A40, 0x00);
    d = gr_r(0x31);
    mm_w(0x4040, 0x80);                       /* BC040: outside B8000-BBFFF */
    e = gr_r(0x31);
    gr_w(0x31, 0x00);
    mmio_off();
    wait_idle();
    eng_off();
    if ((a & 0x80) && !(a0 & 0x80)) r_pass("mmio_alias_rd_b8140");
    else { r_fail("mmio_alias_rd_b8140"); kv("gr31_1", a, 2); kv("gr31_0", a0, 2); say("(GR31[7] not read at B8140, 12953-12955)\n"); }
    if ((b & 0x80) && !(b0 & 0x80)) r_pass("mmio_alias_rd_bbf40");
    else { r_fail("mmio_alias_rd_bbf40"); kv("gr31_1", b, 2); kv("gr31_0", b0, 2); say("(GR31[7] not read at BBF40, 12953-12955)\n"); }
    r_bool("mmio_alias_wr_baa40", (c & 0x80) == 0x80 && !(d & 0x80), "(GR31 not written through BAA40)");
    r_bool("mmio_noalias_bc040", !(e & 0x80), "(BC040 write reached GR31 — outside the alias range)");
}

/* ======================================================= ⑬ GRE[4] / GRE[3] */

static void case_gre(void)
{
    unsigned char g0 = gr_r(0x0E), r0, r1, s, s0;
    const unsigned int A = LIN(400, 90), B = LIN(401, 90);
    unsigned int t0, nch = 0;

    if (g0 & 0x18) { r_silent("gre_b4_read_off"); kv("gre", g0, 2); say("(GRE[4:3] set at entry: not run)\n"); return; }
    fb_put(A, 0x5A); fb_put(B, 0xA5);
    if (fb_get(A) != 0x5A || fb_get(B) != 0xA5) { r_silent("gre_b4_read_off"); say("(VRAM bytes did not read back: not run)\n"); return; }
    cli_();
    gr_w(0x0E, (unsigned char)((g0 & ~0x08) | 0x10));        /* power down 11826-11831 */
    wait_de(2);
    r0 = fb_get(A); r1 = fb_get(B);
    gr_w(0x0E, (unsigned char)(g0 | 0x18));                  /* GRE[3] = 1 */
    s0 = (unsigned char)(in_byte(0x3DA) & 0x09);
    t0 = ticks();
    sti_();
    while ((unsigned int)(ticks() - t0) < 4u) {
        s = (unsigned char)(in_byte(0x3DA) & 0x09);
        if (s != s0) { nch++; s0 = s; }
    }
    cli_();
    gr_w(0x0E, (unsigned char)((g0 & ~0x08) | 0x10));        /* power up 11832-11838 */
    gr_w(0x0E, g0);
    wait_de(2);
    sti_();
    if (!(r0 == 0x5A && r1 == 0xA5)) r_pass("gre_b4_read_off");
    else { r_fail("gre_b4_read_off"); kv("r0", r0, 2); kv("r1", r1, 2); say("(display memory read with GRE[4]=1, 11821-11823 / 4731-4733)\n"); }
    if (!nch) r_pass("gre_b3_static");
    else { r_fail("gre_b3_static"); say("3da_changes="); dec(nch); say(" (VCLK gated off with GRE[3]=1, 11853-11856)\n"); }
}

/* ======================================================= ⑭ PCI04 */

static void case_pci04(void)
{
    unsigned long c4;
    unsigned char g20, r0, r1, v;
    const unsigned int P = LIN(410, 90);

    if (!pci_addr) { r_silent("pci04"); say("(GD5446 not found on PCI bus 0: not run)\n"); return; }
    c4 = pci_r32(0x04) & 0xFFFFUL;
    if ((c4 & 3UL) != 3UL) { r_silent("pci04"); kv("pci04", c4, 4); say("(I/O or memory not enabled at entry: not run)\n"); return; }
    g20 = gr_r(0x20);

    /* b0: I/O */
    cli_();
    gr_w(0x20, 0x33);
    pci_w32(0x04, c4 & ~1UL); gr_w(0x20, 0xCC); pci_w32(0x04, c4);
    v = gr_r(0x20);
    gr_w(0x20, 0x5A);
    pci_w32(0x04, c4 & ~1UL); r0 = gr_r(0x20); pci_w32(0x04, c4);
    gr_w(0x20, 0xA5);
    pci_w32(0x04, c4 & ~1UL); r1 = gr_r(0x20); pci_w32(0x04, c4);
    gr_w(0x20, g20);
    sti_();
    if (v == 0x33) r_pass("pci04_b0_wr");
    else { r_fail("pci04_b0_wr"); kv("got", v, 2); kv("want", 0x33, 2); say("(GR20 written with PCI04[0]=0, 10099-10101)\n"); }
    if (!(r0 == 0x5A && r1 == 0xA5)) r_pass("pci04_b0_rd");
    else { r_fail("pci04_b0_rd"); kv("r0", r0, 2); kv("r1", r1, 2); say("(GR20 read with PCI04[0]=0)\n"); }

    /* b1: memory (frame buffer and MMIO) */
    cli_();
    fb_put(P, 0x3C);
    pci_w32(0x04, c4 & ~2UL); fb_put(P, 0xC3); pci_w32(0x04, c4);
    v = fb_get(P);
    fb_put(P, 0x5A);
    pci_w32(0x04, c4 & ~2UL); r0 = fb_get(P); pci_w32(0x04, c4);
    fb_put(P, 0xA5);
    pci_w32(0x04, c4 & ~2UL); r1 = fb_get(P); pci_w32(0x04, c4);
    sti_();
    if (v == 0x3C) r_pass("pci04_b1_wr");
    else { r_fail("pci04_b1_wr"); kv("got", v, 2); kv("want", 0x3C, 2); say("(A0000 write landed with PCI04[1]=0, 10094-10097)\n"); }
    if (!(r0 == 0x5A && r1 == 0xA5)) r_pass("pci04_b1_rd");
    else { r_fail("pci04_b1_rd"); kv("r0", r0, 2); kv("r1", r1, 2); say("(A0000 read with PCI04[1]=0)\n"); }

    mmio_on();
    cli_();
    gr_w(0x20, 0x11);
    pci_w32(0x04, c4 & ~2UL); mm_w(0x08, 0xEE); pci_w32(0x04, c4);
    v = gr_r(0x20);
    gr_w(0x20, g20);
    sti_();
    mmio_off();
    if (v == 0x11) r_pass("pci04_b1_mmio");
    else { r_fail("pci04_b1_mmio"); kv("got", v, 2); kv("want", 0x11, 2); say("(MMIO GR20 write with PCI04[1]=0, 10096-10097)\n"); }
}

/* ================================================================== main */

static unsigned char mi[256];

int main(void)
{
    unsigned int i, rc;

    rep_h = dos_creat("VGAREP.TXT");
    say(TAG); say("begin\n");

    if (!ut_arm()) {
        say(TAG); say("FAIL unittester absent\n");
        say(TAG); say("end\n");
        if (rep_h > 4u) dos_close(rep_h);
        halt_guest();
        return 1;
    }
    (void)pci_find_vga();

    rc = vbe_set_mode(0x101);
    if (rc != 0x004Fu || vbe_mode_info(0x101, mi) != 0x004Fu) {
        say(TAG); say("FAIL mode 0101 rc="); hex(rc, 4); emit('\n'); n_fail++;
    } else {
        g_pitch = mi[16] | (mi[17] << 8);
        vbe_set_window(0);
        sr_w(0x06, 0x12);
        say(TAG); say("mode=0101 pitch="); dec(g_pitch);
        kv(" SR7", sr_r(0x07), 2); kv("SR12", sr_r(0x12), 2); kv("SR17", sr_r(0x17), 2);
        kv("GRB", gr_r(0x0B), 2); kv("GRE", gr_r(0x0E), 2); kv("CR5E", crtc_r(0x5E), 2);
        kv("pci", pci_addr, 8); emit('\n');
        if (g_pitch < 640u || (unsigned long)g_pitch * 102UL > SYS_PORT) {
            say(TAG); say("FAIL pitch unusable\n"); n_fail++;
        } else {
            load_lut();
            gr_w(0x31, 0x00); gr_w(0x2F, 0x00); gr33_w(0x00);
            case_cr3();
            case_curlo();
            case_sr8();
            case_sg();
            case_vbepm();
            case_cr3f();
            case_extlut();
            case_misc();
            case_cr5e();
            case_stream();
            case_bc000();
            case_sr2();
            case_mmio_alias();
            case_htadj();
            case_ilace();
            case_gre();
            case_pci04();
            gr_w(0x31, 0x00); gr_w(0x2F, 0x00); gr33_w(0x00);
        }
    }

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
