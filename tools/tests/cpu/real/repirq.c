/* tools/tests/cpu/real/repirq.c
 *
 * §again-if0 — IF=0 인데 IRQ 하나가 걸린 채 도는 REP / `loop $` 의 «호스트» 비용 (2026-11-29).
 *   JIT 의 REP 원소 되돌기 (DSL `again`) 와 `loop $` (§loop-self) 는 원소마다 IRQ 초인종 (`__pic_irq_dirty`) 을 본다.  초인종은
 *   «배달 못 하면 소비하지 않는다» (run.c §irq-doorbell) 라 IF=0 이면 서 있는 채로 남고, 고치기 전에는 원소마다 C 로 나갔다 돌아왔다.
 *
 * ★측정 도구다 — 판정 클래스가 아니다.  읽는 것은 `[host-mark] <ns>` 쌍 (§host-mark).
 * 판: cli → (가) IRQ0 를 마스크 (안 걸림 — 기준) · (나) 마스크 풀고 PIC IRR 의 IRQ0 이 설 때까지 기다림 (걸림) — 각 판에서
 *   back   std ; rep movsw  (2 K 원소 · 원소 경로) × 64
 *   fwd    cld ; rep movsw  (2 K 원소 · 덩어리 경로 — 대조군) × 64
 *   loop   mov cx,FFFFh ; loop $ × 16
 * 끝에 원래 마스크로 · sti.
 *
 * Build:  make build/tests/repirq.com && bash tools/build-testcpu-fixture.sh repirq
 * Run:    tools/prun.sh once experiments/ini/cpu/repirq-rm.ini 60 → [repirq] · [host-mark] 줄
 */
#include "test_lib.h"

#define N 2048u
static unsigned short g_src[N], g_dst[N];
static unsigned char  g_code[48];

static void put(int *n, unsigned char v) { g_code[(*n)++] = v; }
static void put16(int *n, unsigned v) { g_code[(*n)++] = (unsigned char)(v & 0xFF); g_code[(*n)++] = (unsigned char)(v >> 8); }
static void run(void) { ((void (*)(void))(void *)g_code)(); }

static void build_back(void)
{
    int n = 0;
    put(&n, 0x1E); put(&n, 0x07);                                     /* push ds ; pop es — rep movs 는 ES:DI 에 쓴다 */
    put(&n, 0xFD);                                                    /* std */
    put(&n, 0xB9); put16(&n, N);                                      /* mov cx,N */
    put(&n, 0xBE); put16(&n, (unsigned)(void *)&g_src[N - 1]);        /* mov si,&src[N-1] */
    put(&n, 0xBF); put16(&n, (unsigned)(void *)&g_dst[N - 1]);        /* mov di,&dst[N-1] */
    put(&n, 0xF3); put(&n, 0xA5);                                     /* rep movsw */
    put(&n, 0xFC); put(&n, 0xC3);                                     /* cld ; ret */
}
static void build_fwd(void)
{
    int n = 0;
    put(&n, 0x1E); put(&n, 0x07);                                     /* push ds ; pop es */
    put(&n, 0xFC);                                                    /* cld */
    put(&n, 0xB9); put16(&n, N);
    put(&n, 0xBE); put16(&n, (unsigned)(void *)&g_src[0]);
    put(&n, 0xBF); put16(&n, (unsigned)(void *)&g_dst[0]);
    put(&n, 0xF3); put(&n, 0xA5);
    put(&n, 0xC3);
}
static void build_loop(void)
{
    int n = 0;
    put(&n, 0xB9); put16(&n, 0xFFFFu);                                /* mov cx,FFFFh */
    put(&n, 0xE2); put(&n, 0xFE);                                     /* loop $ */
    put(&n, 0xC3);
}
#define TIMED(LABEL, BUILD, REPS) do { unsigned r_; BUILD(); run(); log_str("[repirq] " LABEL); log_nl(); \
        out_byte(0xE9, 0x01); for (r_ = 0; r_ < (REPS); r_++) run(); out_byte(0xE9, 0x01); } while (0)
static int irq0_pending(void) { out_byte(0x20, 0x0A); return (in_byte(0x20) & 1) != 0; }   /* OCW3 — IRR 읽기 */

void main(void)
{
    unsigned i;
    unsigned char mask;
    for (i = 0; i < N; i++) { g_src[i] = (unsigned short)(i * 7u + 3u); g_dst[i] = 0; }
    testcpu_arm();
    log_str("[repirq] begin"); log_nl();
    irq_off();
    mask = in_byte(0x21);
    /* (가) 안 걸림 — IRQ0 마스크 */
    out_byte(0x21, (unsigned char)(mask | 1u));
    log_str("[repirq] phase=clean pending="); log_dec((unsigned)irq0_pending()); log_nl();
    TIMED("clean back", build_back, 64); TIMED("clean fwd", build_fwd, 64); TIMED("clean loop", build_loop, 16);
    /* (나) 걸림 — 마스크 풀고 IRR 의 IRQ0 이 설 때까지 (IF=0 이라 배달 안 됨) */
    out_byte(0x21, (unsigned char)(mask & ~1u));
    {   unsigned t_;   /* 틱 (55 ms) 하나를 넉넉히 기다린다 */
        for (t_ = 0; t_ < 40u && !irq0_pending(); t_++) for (i = 0; i < 60000u && !irq0_pending(); i++) { } }
    log_str("[repirq] phase=pending pending="); log_dec((unsigned)irq0_pending()); log_nl();
    TIMED("pend back", build_back, 64); TIMED("pend fwd", build_fwd, 64); TIMED("pend loop", build_loop, 16);
    log_str("[repirq] still-pending="); log_dec((unsigned)irq0_pending()); log_nl();
    out_byte(0x21, mask);
    irq_on();
    log_str("[repirq] end"); log_nl();
    halt_guest();
}
