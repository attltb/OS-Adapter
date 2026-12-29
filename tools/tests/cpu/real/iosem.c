/* tools/tests/cpu/real/iosem.c
 *
 * §inout-sem — IN/OUT 의 «우리 세 경로» 가 같은 장치 동작을 내는가.
 *
 * ★★**이 셰이프에는 바이트 게이트가 없다.**  정본 emit 30 줄의 대부분이 장치
 *   프로토콜과 블록 정책이라 emitter 를 DSL 로 안 냈다 (헬퍼 C 까지다).  ∴ 이
 *   시험이 **유일한 판정자**다.
 *
 * ★그리고 «실리콘 축» 이 없다 — 포트 I/O 의 상대는 실리콘이 아니라 **우리 장치**다.
 *   세 축이 전부 `ioport_dispatch` 로 간다.  그래서 재는 것은 「경로가 장치에 같은
 *   요청을 보내나」이고, 그 요청의 필드가 곧 이 시험의 표적이다:
 *
 *     ① **전송 폭** — `IN AL, DX` 는 오퍼랜드 크기가 2·4 여도 데이터가 1 바이트다.
 *        ★폭을 오퍼랜드 크기에서 읽으면 여기서 갈리고 POST 가 멈춘다.
 *     ② **imm ↔ DX** — 포트 번호의 출처.  e9 마커 판정이 이 비트를 본다.
 *     ③ **누산기 갱신** — IN 은 쓰고 OUT 은 안 쓴다.
 *
 * ★표적 포트는 **CMOS**(0x70/0x71)다: 실제 장치이고 인덱스 0x10 이상은 결정적이다
 *   (0~9 는 시각이라 비결정 — 일부러 피한다).
 *
 * Build:  make build/tests/iosem.com && tools/build-testcpu-fixture.sh iosem
 * Run:    experiments/ini/cpu/iosem-rm.ini
 */
#include "test_lib.h"

/* ── imm8 폼 (E6/E4) — 포트가 «코드 안» 의 값 ─────────────────────────────── */
unsigned int cmos_imm(unsigned int idx);
/* ★AH 를 «지우지 않는다» — 씨앗을 넣어 두고 IN 뒤에도 남아 있는지 본다.
 *   「장치를 부르기 전에 누산기를 0 으로 지운다」 부류의 결함이 정확히 여기서만
 *   보인다: `IN AL` 은 AL 만 바꿔야 하고 AH 는 그대로여야 한다. */
#pragma aux cmos_imm = "mov ah, 5Ah" "out 070h, al" "in al, 071h" \
    parm [ax] value [ax] modify [ax];

/* ── DX 폼 (EE/EC) — 포트가 **런타임 값** ────────────────────────────────── */
unsigned int cmos_dx(unsigned int idx);
#pragma aux cmos_dx = "mov ah, 5Ah" "mov dx, 070h" "out dx, al" "mov dx, 071h" "in al, dx" \
    parm [ax] value [ax] modify [ax dx];

/* ── ★**폭** — 같은 포트를 16비트로 읽는다.  데이터 폭이 «축» 이 아니라 자리에서
 *   와야 한다.  세 경로가 같은 폭을 보내는지가 표적이다. */
unsigned int cmos_w16(unsigned int idx);
#pragma aux cmos_w16 = "mov dx, 070h" "out dx, al" "mov dx, 071h" "in ax, dx" \
    parm [ax] value [ax] modify [ax dx];

/* ── ★누산기 갱신 — OUT 은 AL 을 «안» 바꾼다 (그 사실이 값으로 보인다). */
unsigned int out_keeps_al(unsigned int v);
#pragma aux out_keeps_al = "mov ah, 5Ah" "out 080h, al" parm [ax] value [ax] modify [ax];

/* ── 플래그 — IN/OUT 은 플래그를 하나도 안 낸다 ──────────────────────────── */
unsigned int io_fl(unsigned int idx, unsigned int sd);
#pragma aux io_fl = "push dx" "popf" "out 070h, al" "in al, 071h" "pushf" "pop ax" \
    parm [ax] [dx] value [ax] modify [ax dx];

#define F_ALL 0x08D5u

/* ★인덱스 0x10 이상 — 0~9 는 시각이라 비결정이다. */
static const unsigned int IDX[12] = {
    0x10u, 0x11u, 0x12u, 0x14u, 0x15u, 0x16u,
    0x17u, 0x18u, 0x2Eu, 0x2Fu, 0x30u, 0x31u
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

/* ★★**코드를 «뜨겁게» 만든다**.  JIT 은 번역 임계를 넘은 코드만
 *   번역한다 — 12 회짜리 루프는 그 아래라 **전부 VM 으로 실행**되고, 그러면 이
 *   시험이 DSL 경로를 **한 번도 안 태운다**.  극단적인 변종(IN 이 누산기를 안 쓴다)
 *   을 넣어도 결과가 안 변해서 드러났다.
 * ★워밍업 결과는 해시에 «안» 넣는다 — 재는 것은 그대로 두고 경로만 데운다. */
static void warm_(void)
{
    int n;
    for (n = 0; n < 400; n++) {
        (void)cmos_imm(0x10u);
        (void)cmos_dx(0x10u);
        (void)cmos_w16(0x10u);
        (void)out_keeps_al(0x10u);
        (void)io_fl(0x10u, 0x0202u);
    }
}

void main(void)
{
    unsigned long h;
    int i;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[iosem] begin"); log_nl();
    warm_();

    h = 2166136261UL;
    for (i = 0; i < 12; i++) h = h_(h, (unsigned long)cmos_imm(IDX[i]));
    log_str("[iosem] imm8  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 12; i++) h = h_(h, (unsigned long)cmos_dx(IDX[i]));
    log_str("[iosem] dx    def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 12; i++) h = h_(h, (unsigned long)cmos_w16(IDX[i]));
    log_str("[iosem] w16   def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 12; i++) h = h_(h, (unsigned long)out_keeps_al(IDX[i]));
    log_str("[iosem] outal def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 12; i++) {
        h = h_(h, (unsigned long)(io_fl(IDX[i], 0x0202u) & F_ALL));
        h = h_(h, (unsigned long)(io_fl(IDX[i], 0x0AD7u) & F_ALL));
    }
    log_str("[iosem] flags def="); log_hex32(h); log_nl();

    log_str("[iosem] end"); log_nl();
    halt_guest();
}
