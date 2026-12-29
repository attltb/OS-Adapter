/* tools/tests/cpu/real/striosem.c
 *
 * §strio-sem — INS/OUTS 의 «우리 경로들» 이 같은 일을 하는가.
 *
 *   골든 레그 → VM 의 IOIO 종료 경로
 *   JIT 레그  → DSL 이 낸 «원소»(strio.dsl) + `do_insouts` 의 루프
 *   (두 레그의 자기 줄을 통째로 대조 — tools/testcpu-pivot-campaign.sh 의 SEM 판정)
 *
 * ★`iosem` 과 같은 이유로 **«실리콘 축» 이 없다**: 포트의 상대는 실리콘이 아니라
 *   **우리 장치**다.  ∴ 재는 것은 「경로가 장치에 같은 요청을 보내고, 메모리·인덱스·
 *   누산기를 같이 다루는가」이고 표적은 여섯이다:
 *
 *     ① 버퍼 내용        — 전송이 실제로 일어났나 · 폭이 맞나
 *     ② 인덱스(DI/SI)    — ★DF 방향 · 주소 크기 접기 · REP 횟수만큼 전진
 *     ③ CX               — REP 가 다 돌았나
 *     ④ ★**AX**          — INS/OUTS 는 누산기를 **안 바꾼다**.  포트 스크래치가
 *                          새어 나오면 여기서만 보인다 (씨앗 0x5A5A)
 *     ⑤ 플래그           — 하나도 안 낸다
 *     ⑥ ★OUTS 의 «보낸 값» — 포트 0x70(CMOS 인덱스)으로 내보낸 **마지막 바이트**를
 *                          0x71 에서 되읽어 확인한다.  안 그러면 「메모리를 읽고
 *                          인덱스만 굴렸다」와 구분이 안 된다
 *
 * ★표적 포트는 **CMOS**(0x70/0x71) — `iosem` 과 같은 이유다: 실제 장치이고
 *   인덱스 0x10 이상은 결정적이다 (0~9 는 시각이라 비결정).
 *
 * Build:  make build/tests/striosem.com && tools/build-testcpu-fixture.sh striosem
 * Run:    experiments/ini/cpu/striosem-rm.ini
 */
#include "test_lib.h"

#define SEED 0x5A5Au        /* AX 씨앗 — 살아남아야 한다 */

/* out[0]=인덱스 후 · out[1]=CX 후 · out[2]=AX 후 · out[3]=플래그 후 */

void ins_f(void *out, void *dst, unsigned int n, unsigned int port);
#pragma aux ins_f = "mov ax, 5A5Ah" "cld" "rep insb" \
    "mov [bx], di" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [di] [cx] [dx] modify [ax cx dx di];
void ins_b(void *out, void *dst, unsigned int n, unsigned int port);
#pragma aux ins_b = "mov ax, 5A5Ah" "std" "rep insb" "cld" \
    "mov [bx], di" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [di] [cx] [dx] modify [ax cx dx di];
void insw_f(void *out, void *dst, unsigned int n, unsigned int port);
#pragma aux insw_f = "mov ax, 5A5Ah" "cld" "rep insw" \
    "mov [bx], di" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [di] [cx] [dx] modify [ax cx dx di];
/* ★REP 없는 한 원소 — DSL 이 «소유하는» 바로 그 단위다. */
void ins1(void *out, void *dst, unsigned int port);
#pragma aux ins1 = "mov ax, 5A5Ah" "cld" "insb" \
    "mov [bx], di" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [di] [dx] modify [ax cx dx di];

void outs_f(void *out, void *src, unsigned int n, unsigned int port);
#pragma aux outs_f = "mov ax, 5A5Ah" "cld" "rep outsb" \
    "mov [bx], si" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [si] [cx] [dx] modify [ax cx dx si];
void outs_b(void *out, void *src, unsigned int n, unsigned int port);
#pragma aux outs_b = "mov ax, 5A5Ah" "std" "rep outsb" "cld" \
    "mov [bx], si" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [si] [cx] [dx] modify [ax cx dx si];
void outsw_f(void *out, void *src, unsigned int n, unsigned int port);
#pragma aux outsw_f = "mov ax, 5A5Ah" "cld" "rep outsw" \
    "mov [bx], si" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [si] [cx] [dx] modify [ax cx dx si];
void outs1(void *out, void *src, unsigned int port);
#pragma aux outs1 = "mov ax, 5A5Ah" "cld" "outsb" \
    "mov [bx], si" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [si] [dx] modify [ax cx dx si];
/* ★세그먼트 오버라이드 — `si_place` 의 `seg_num` 축을 태운다.  tiny 모델이라
 *   ES==DS 여서 «값» 은 같지만, 경로가 그 값을 **어디서 얻는지** 가 갈린다:
 *   DSL 원소는 `opw` 에 실려 온 디코더의 값을 읽고, 정본은 lop 에서 읽는다. */
void outs_es(void *out, void *src, unsigned int n, unsigned int port);
#pragma aux outs_es = "mov ax, 5A5Ah" "cld" "db 026h" "rep outsb" \
    "mov [bx], si" "mov [bx+2], cx" "mov [bx+4], ax" "pushf" "pop dx" "mov [bx+6], dx" \
    parm [bx] [si] [cx] [dx] modify [ax cx dx si];

unsigned int cmos_rd(unsigned int idx);
#pragma aux cmos_rd = "out 070h, al" "in al, 071h" "xor ah, ah" \
    parm [ax] value [ax] modify [ax];
/* ★인덱스를 «안 건드리고» 데이터만 읽는다.  OUTS 가 포트 0x70 으로 내보낸 마지막
 *   바이트가 인덱스로 남아 있는지 보려면 이게 필요하다 — `cmos_rd` 는 자기가 먼저
 *   인덱스를 덮어써서 그 증거를 지운다 (첫 판에서 실제로 그랬다). */
/* ★★**포트 번호의 «상위 바이트»** 를 태우는 자리.  CMOS(0x70/0x71)는 둘 다
 *   0x100 미만이라 「DX 를 바이트로 읽었다」는 결함이 **원리적으로 안 보인다** —
 *   실제로 이 파일의 첫 판이 그것을 못 재고 있었고, `portplace<w>` 를 `<2>` 로
 *   고친 그 수정도 오라클 밖이었다.  ∴ 0x100 이상 포트를 하나씩 넣는다:
 *     0x3CC = VGA Misc Output (읽기 전용 · 결정적)
 *     0x3C4 = VGA 시퀀서 «인덱스» (쓰고 되읽을 수 있다) */
unsigned int vga_sidx(void);
#pragma aux vga_sidx = "mov dx, 03C4h" "in al, dx" "xor ah, ah" value [ax] modify [ax dx];
unsigned int cmos_data(void);
#pragma aux cmos_data = "in al, 071h" "xor ah, ah" value [ax] modify [ax];
/* CMOS 한 칸에 «우리가» 값을 심는다 — 표본이 0 이면 전송 경로를 아무것도 못 잰다.
 * ★0x38~0x3F 는 시각도 체크섬도 아닌 자리다. */
void cmos_wr(unsigned int idx, unsigned int val);
#pragma aux cmos_wr = "out 070h, al" "mov al, bl" "out 071h, al" \
    parm [ax] [bx] modify [ax bx];

#define F_ALL 0x08D5u
static unsigned int  g_out[4];
static unsigned char g_buf[64];

static unsigned long h_(unsigned long h, unsigned long v)
{
    h = (h ^ (v & 0xFFFFUL)) * 16777619UL;
    return (h ^ ((v >> 16) & 0xFFFFUL)) * 16777619UL;
}
static unsigned long hbuf(unsigned long h, int n)
{
    int i;
    for (i = 0; i < n; i++) h = (h ^ (unsigned long)g_buf[i]) * 16777619UL;
    return h;
}
static void clr(void) { int i; for (i = 0; i < 64; i++) g_buf[i] = 0; }
static void report(const char *tag, unsigned long h)
{
    log_str("[striosem] "); log_str(tag);
    log_str(" h="); log_hex32(h); log_nl();
}

/* ── INS — 장치에서 버퍼로 ────────────────────────────────────────────────── */
static void run_ins(void)
{
    unsigned long h = 2166136261UL;
    unsigned int n, idx;
    for (idx = 0x38u; idx <= 0x3Fu; idx++) {
        /* ★표본을 «심는다» — CMOS 를 그냥 읽으면 0 이 나와 전송 경로를 못 잰다
         *   (첫 판이 그랬다: buf 가 전부 0 이라 ①·⑥ 이 아무것도 안 재고 있었다). */
        cmos_wr(idx, (0xA0u + idx) & 0xFFu);
        cmos_rd(idx);                          /* 인덱스를 못박는다 (결정적) */
        for (n = 1; n <= 8u; n++) {
            clr(); ins_f(g_out, g_buf, n, 0x71u);
            h = hbuf(h, 16);
            h = h_(h, g_out[0]); h = h_(h, g_out[1]);
            h = h_(h, g_out[2]); h = h_(h, g_out[3] & F_ALL);
        }
        clr(); ins_b(g_out, g_buf + 32, 4u, 0x71u);   /* ★DF=1 — 뒤로 */
        h = hbuf(h, 40);
        h = h_(h, g_out[0]); h = h_(h, g_out[1]); h = h_(h, g_out[2]);
        clr(); insw_f(g_out, g_buf, 4u, 0x71u);       /* ★폭 2 */
        h = hbuf(h, 16);
        h = h_(h, g_out[0]); h = h_(h, g_out[1]); h = h_(h, g_out[2]);
        clr(); ins1(g_out, g_buf, 0x71u);             /* ★REP 없는 한 원소 */
        h = hbuf(h, 4);
        h = h_(h, g_out[0]); h = h_(h, g_out[2]); h = h_(h, g_out[3] & F_ALL);
        /* ★포트 번호 ≥ 0x100 — DX 의 상위 바이트가 실제로 실려야 한다. */
        clr(); ins_f(g_out, g_buf, 4u, 0x3CCu);
        h = hbuf(h, 8); h = h_(h, g_out[0]); h = h_(h, g_out[2]);
    }
    report("ins ", h);
}

/* ── OUTS — 버퍼에서 장치로.  ★보낸 값을 되읽어 확인한다 ─────────────────── */
static void run_outs(void)
{
    unsigned long h = 2166136261UL;
    unsigned int n, k;
    for (k = 0; k < 6u; k++) {
        int i;
        /* 원천 바이트 = CMOS 인덱스.  0x10 이상만 쓴다 (0~9 는 시각). */
        /* 원천 바이트 = CMOS 인덱스 (0x38~).  ★그 칸마다 다른 값을 심어 두어
         *   「어느 인덱스가 선택됐나」가 되읽기 값으로 **갈리게** 한다. */
        for (i = 0; i < 16; i++) {
            g_buf[i] = (unsigned char)(0x38u + ((k + i) & 7u));
            cmos_wr(g_buf[i], (0x50u + ((k + i) & 7u)) & 0xFFu);
        }
        for (n = 1; n <= 8u; n++) {
            outs_f(g_out, g_buf, n, 0x70u);
            h = h_(h, g_out[0]); h = h_(h, g_out[1]);
            h = h_(h, g_out[2]); h = h_(h, g_out[3] & F_ALL);
            /* ★마지막으로 «보낸» 바이트가 CMOS 인덱스로 남았다 — 되읽어 확인한다.
             *   이 줄이 없으면 「메모리를 읽고 인덱스만 굴렸다」와 구분이 안 된다. */
            h = h_(h, cmos_data());
        }
        outs_b(g_out, g_buf + 15, 4u, 0x70u);        /* ★DF=1 */
        h = h_(h, g_out[0]); h = h_(h, g_out[1]); h = h_(h, g_out[2]);
        outsw_f(g_out, g_buf, 4u, 0x70u);            /* ★폭 2 */
        h = h_(h, g_out[0]); h = h_(h, g_out[1]); h = h_(h, g_out[2]);
        outs1(g_out, g_buf, 0x70u);                  /* ★REP 없는 한 원소 */
        h = h_(h, g_out[0]); h = h_(h, g_out[2]); h = h_(h, g_out[3] & F_ALL);
        outs_es(g_out, g_buf, 4u, 0x70u);            /* ★세그먼트 오버라이드 */
        h = h_(h, g_out[0]); h = h_(h, g_out[1]); h = h_(h, g_out[2]);
        /* ★포트 ≥ 0x100 — 시퀀서 인덱스로 내보내고 **되읽는다**.  전송이 실제로
         *   그 포트에 갔는지와 DX 상위 바이트가 살았는지를 한 줄이 잰다. */
        { unsigned char sv = g_buf[0];
          g_buf[0] = (unsigned char)(1u + (k & 3u));
          outs1(g_out, g_buf, 0x3C4u);
          h = h_(h, g_out[0]); h = h_(h, g_out[2]); h = h_(h, vga_sidx());
          g_buf[0] = sv; }
    }
    report("outs", h);
}

/* ★진단 — 축이 갈릴 때 «어느 칸» 인지 보려고 한 판을 날것으로 찍는다. */
static void probe(void)
{
    int i;
    cmos_wr(0x39u, 0xC7u); cmos_rd(0x39u);
    clr(); ins_f(g_out, g_buf, 4u, 0x71u);
    log_str("[striosem] P-ins  di="); log_hex16(g_out[0]);
    log_str(" cx="); log_hex16(g_out[1]);
    log_str(" ax="); log_hex16(g_out[2]);
    log_str(" fl="); log_hex16(g_out[3] & F_ALL);
    log_str(" buf=");
    for (i = 0; i < 6; i++) log_hex8(g_buf[i]);
    log_nl();
    clr(); ins_b(g_out, g_buf + 32, 4u, 0x71u);
    log_str("[striosem] P-insb di="); log_hex16(g_out[0]);
    log_str(" ax="); log_hex16(g_out[2]); log_str(" buf=");
    for (i = 29; i < 35; i++) log_hex8(g_buf[i]);
    log_nl();
    clr(); insw_f(g_out, g_buf, 4u, 0x71u);
    log_str("[striosem] P-insw di="); log_hex16(g_out[0]);
    log_str(" ax="); log_hex16(g_out[2]); log_str(" buf=");
    for (i = 0; i < 10; i++) log_hex8(g_buf[i]);
    log_nl();
    clr(); ins1(g_out, g_buf, 0x71u);
    log_str("[striosem] P-ins1 di="); log_hex16(g_out[0]);
    log_str(" ax="); log_hex16(g_out[2]); log_str(" buf=");
    for (i = 0; i < 3; i++) log_hex8(g_buf[i]);
    log_nl();
    for (i = 0; i < 16; i++) { g_buf[i] = (unsigned char)(0x38u + (i & 7u));
                               cmos_wr(g_buf[i], (0x50u + (i & 7u)) & 0xFFu); }
    outs_f(g_out, g_buf, 3u, 0x70u);
    log_str("[striosem] P-outs si="); log_hex16(g_out[0]);
    log_str(" cx="); log_hex16(g_out[1]);
    log_str(" ax="); log_hex16(g_out[2]);
    log_str(" fl="); log_hex16(g_out[3] & F_ALL);
    log_str(" back="); log_hex16(cmos_data());
    log_nl();
}

void main(void)
{
    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[striosem] begin"); log_nl();
    probe();
    run_ins();
    run_outs();
    log_str("[striosem] end"); log_nl();
    halt_guest();
}
