/*
 * tools/tests/perf/perf_lib.h — 케이스별 성능 벤치의 공용 골격 (docs/cpu/DESIGN-PERF-CASES.md)
 *
 * 세 가지만 한다:
 *   · 시간 — 게스트가 스스로 잰다.  BIOS 틱(0040:006C) + PIT ch0 래치.  두 축(우리 · DOSBox)이 같은 채널.
 *     ch0 을 모드 2(분주 65536)로 다시 건다 — BIOS 기본 모드 3 은 카운터가 한 주기에 두 번 내려가 틱 안의 위치가
 *     안 갈린다.  IRQ 주기는 그대로(18.2 Hz).  읽는 순간 카운터가 넘어갔는데 IRQ0 가 아직 안 들어왔으면(IRR0)
 *     틱을 하나 더 센다.
 *   · 출력 — 0xE9 (우리 축 로그) + DOS 표준출력 (DOSBox 는 0xE9 가 없다 — 러너가 파일로 돌린다).
 *   · 국면 경계 — 디버그 포트 PERF_PHASE: 우리 축 계측 판에서 JIT_STATS 델타를 그 자리에서 찍는다.
 *     다른 축에서는 모르는 포트 쓰기 한 번이라 무해하다.
 * 이 셋은 국면 «경계» 에서만 돈다 — 시간 구간 안에는 IO 가 없다.
 */
#ifndef PERF_LIB_H
#define PERF_LIB_H

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned long  u32;

#if defined(__NT__)
/* Win32 콘솔 (wcc386 -bt=nt — PERFW.EXE) — 같은 커널을 Win95 위 링 3 에서.  포트·BDA·DOS 호출이 없다: 시간 = QueryPerformanceCounter
 *   (Win95 VTD 는 PIT 1193182 Hz 를 그대로 낸다 — 첫 줄 `qpf=` 로 확인), 출력 = 표준출력 (러너가 파일로 돌린다), 국면 경계 = 없음. */
#include <windows.h>
static void log_char(char c) { (void)c; }
static void w32_put(char c) { DWORD n; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), &c, 1, &n, 0); }
#define dos_putch(c) w32_put(c)
static void irq_off(void) {}
static void irq_on(void) {}
static void out_byte(unsigned int port, unsigned char val) { (void)port; (void)val; }   /* 포트 커널은 표에서 빠진다 — 몸만 컴파일 */
static unsigned char in_byte(unsigned int port) { (void)port; return 0; }
#else
#ifdef __386__
/* PM32 (wcc386 + DOS/4GW) — 16 비트 test_lib 은 못 쓴다.  같은 포트·같은 명령만 32 비트로 둔다.
 * 선형 1 MB 아래는 DOS/4GW 가 물리와 같게 매핑한다 — BDA 는 선형 0x46C 에서 바로 읽는다. */
#define DBG_IODEBUG        0x8A00
#define DBG_PERF_PHASE_CMD 0x8AE7     /* src/guest/debug/guest_debug_port.h 와 짝 */
extern void out_byte(unsigned int port, unsigned char val);
#pragma aux out_byte = "out dx, al" parm [edx] [al] modify exact [];
extern void out_word(unsigned int port, unsigned int val);
#pragma aux out_word = "out dx, ax" parm [edx] [eax] modify [edx eax];
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [edx] value [al] modify exact [eax];
extern void irq_off(void);
#pragma aux irq_off = "cli" modify exact [];
extern void irq_on(void);
#pragma aux irq_on = "sti" modify exact [];
static void log_char(char c) { out_byte(0xE9, (unsigned char)c); }
static unsigned int peek_bda16(unsigned int off) { return *(volatile u16 *)(0x400u + off); }
extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [eax];
#else
#include "test_lib.h"
extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern unsigned int peek_bda16(unsigned int off);
#pragma aux peek_bda16 = "push es" "mov ax, 0x40" "mov es, ax" "mov ax, es:[bx]" "pop es" \
    parm [bx] value [ax] modify exact [ax];
#endif
#endif   /* __NT__ */

static void p_char(char c)
{
    log_char(c);
    if (c == '\n') dos_putch('\r');
    dos_putch(c);
}
static void p_str(const char *s) { while (*s) p_char(*s++); }
static void p_hex32(unsigned long v)
{
    int sh;
    for (sh = 28; sh >= 0; sh -= 4) p_char("0123456789abcdef"[(unsigned int)((v >> sh) & 0xFu)]);
}
static void p_dec(unsigned long v)
{
    char buf[12]; int n = 0;
    if (!v) { p_char('0'); return; }
    while (v) { buf[n++] = (char)('0' + (unsigned int)(v % 10ul)); v /= 10ul; }
    while (n--) p_char(buf[n]);
}

#if defined(__NT__)
/* 시각 = QPC 카운트 (1/qpf s — Win95 는 1193182) */
typedef struct { LARGE_INTEGER q; } ptime_t;
static void pit_mode2(void) {}
static void pit_mode3(void) {}
static void ptime_now(ptime_t *t) { QueryPerformanceCounter(&t->q); }
static unsigned long ptime_diff(const ptime_t *a, const ptime_t *b) { return (unsigned long)(b->q.QuadPart - a->q.QuadPart); }
static void perf_phase_mark(void) {}
#else
/* 시각 = (틱, 틱 안의 PIT 카운트 1/1193182 s) */
typedef struct { unsigned long tick; u16 in; } ptime_t;

static void pit_mode2(void)
{
    irq_off();
    out_byte(0x43, 0x34);           /* ch0 · lo/hi · 모드 2 · 이진 */
    out_byte(0x40, 0x00);
    out_byte(0x40, 0x00);           /* 분주 65536 — BIOS 와 같은 18.2 Hz */
    irq_on();
}
static void pit_mode3(void)
{
    irq_off();
    out_byte(0x43, 0x36);
    out_byte(0x40, 0x00);
    out_byte(0x40, 0x00);
    irq_on();
}
static void ptime_now(ptime_t *t)
{
    unsigned int lo, hi, c;
    unsigned char irr;
    irq_off();
    lo = peek_bda16(0x6c); hi = peek_bda16(0x6e);
    out_byte(0x43, 0x00);                       /* ch0 래치 */
    c = in_byte(0x40); c |= (unsigned int)in_byte(0x40) << 8;
    out_byte(0x20, 0x0A);                       /* OCW3: 다음 읽기 = IRR */
    irr = in_byte(0x20);
    irq_on();
    t->tick = ((unsigned long)hi << 16) | lo;
    t->in = (u16)(0u - c);                      /* 65536 − c (c = 0 이면 0) — 16 비트로 접는다 (PM32 는 int 가 32) */
    if ((irr & 1u) && t->in < 0x8000u) t->tick++;   /* 넘어갔는데 IRQ0 가 아직 — 틱 하나 더 */
}
/* 두 시각 사이 PIT 단위 (1/1193182 s).  자정(0x1800B0 틱) 넘김을 접는다.  32 비트 = 최대 약 1 시간. */
static unsigned long ptime_diff(const ptime_t *a, const ptime_t *b)
{
    unsigned long dt = (b->tick >= a->tick) ? b->tick - a->tick : b->tick + 0x1800B0ul - a->tick;
    return (dt << 16) + b->in - a->in;
}

static void perf_phase_mark(void) { out_word(DBG_IODEBUG, DBG_PERF_PHASE_CMD); }
#endif   /* __NT__ */

#endif
