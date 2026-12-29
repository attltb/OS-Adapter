/*
 * tools/tests/bench.c — BENCH.COM: 게스트 실행 «처리량» 을 양축에서 같은 조건으로
 * 재기 위한 워크로드.
 *
 * 왜 이게 필요한가 (2026-08-24):
 *   설치 국면의 벽시계로 우리와 86Box 를 비교하려 했더니 세 가지가 한꺼번에 섞였다 —
 *   (1) 86Box 는 실시간 부채 스케줄러로 속도를 «목표치»(cpu_speed=120 MHz)에 묶는다
 *       (qt_main.cpp:445-508), 그래서 그쪽 벽시계는 처리량이 아니라 페이싱이다;
 *   (2) 오라클 디스크는 speed_preset 0(ramdisk)이라 시크·전송 모델이 아예 없다;
 *   (3) 게스트가 대화상자에서 HLT 로 노는 구간이 «느려졌다» 로 읽힌다.
 *   고정된 명령 작업량을 IO 없이 돌리면 셋 다 사라진다.
 *
 * 설계 규칙:
 *   · 시간 구간 안에서 **IO 를 하지 않는다** — 장치 에뮬 비용이 섞이면 CPU 를 재는 게
 *     아니다.  국면 경계에서만 0xE9 한 줄 + 포트 0x80 코드 하나.
 *   · **타이밍 루프를 쓰지 않는다** — 게스트 시계는 에뮬된 것이라, 그걸로 재면 타이밍
 *     모델을 재게 된다.  작업량은 고정 반복수로 못 박는다.
 *   · 결과값을 마지막에 찍는다 — 컴파일러가 일을 통째로 지우지 못하게.
 *
 * ★국면 구성은 «명령 종류별 마이크로벤치» 가 아니라 **당대 코드가 실제로 하는 모양**을
 * 고른 것이다.  그리고 마지막 phase 는 일부러 **코드 발자국이 큰** 형태다: 작은 뜨거운
 * 루프 하나만 돌리면 재컴파일러(양축 다 JIT — 86Box 는 cpu_use_dynarec=1)에 지나치게
 * 유리해서 실제 워크로드를 대표하지 못한다.
 */
#include "test_lib.h"

/* `BENCH /D` — 같은 줄을 DOS 표준 출력에도 내고 끝나면 DOS 로 돌아간다.  0xE9 콘솔이
 * 없는 축(DOSBox)에서 러너가 C:\BOUT\BENCH.TXT 로 리다이렉트해 읽는다 (BMARK.COM 과 같은
 * 방식).  인자가 없으면 예전 그대로 0xE9 만 쓰고 halt_guest 로 멈춘다. */
static unsigned char g_dos;
extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

static void o_char(char c)
{
    log_char(c);
    if (g_dos) { if (c == '\n') dos_putch('\r'); dos_putch(c); }
}
static void o_str(const char *s) { while (*s) o_char(*s++); }
static void o_dec(unsigned int v)
{
    char buf[8];
    int  n = 0;
    if (v == 0) { o_char('0'); return; }
    while (v) { buf[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n--) o_char(buf[n]);
}
static void o_hex32(unsigned long v)
{
    int sh;
    for (sh = 28; sh >= 0; sh -= 4) o_char("0123456789abcdef"[(unsigned int)((v >> sh) & 0xFu)]);
}

#define BUFSZ   8192u
#define ARRN    2048u

static unsigned char bufA[BUFSZ];
static unsigned char bufB[BUFSZ];
static unsigned int  arr[ARRN];

static unsigned long sink;          /* 결과 흡수 — 최적화로 사라지지 않게 */

/* ★진짜 문자열 명령.  C 로 쓴 복사 루프는 Watcom 이 `rep movsw` 로 접지 않는다 —
 * 워드마다 주소를 다시 계산하는 11명령 스칼라 루프가 나온다(실측 2026-08-24, wdis).
 * 그래서 「rep movs 가 느리다」를 그 루프로 판정하면 안 된다.  문자열 명령은 한
 * «명령» 이 N 원소를 옮기므로 에뮬레이터가 memcpy 로 접을 수 있는 자리고, 그게
 * 실제로 접히는지는 이렇게 직접 내야만 잴 수 있다.  tiny 모델이라 ES=DS. */
extern void rep_movsw(void *dst, const void *src, unsigned int words);
#pragma aux rep_movsw =  \
    "push ds"            \
    "pop es"             \
    "cld"                \
    "rep movsw"          \
    parm [di] [si] [cx]  \
    modify [di si cx es];

extern void rep_stosw(void *dst, unsigned int val, unsigned int words);
#pragma aux rep_stosw =  \
    "push ds"            \
    "pop es"             \
    "cld"                \
    "rep stosw"          \
    parm [di] [ax] [cx]  \
    modify [di cx es];

/* 국면 경계: 0xE9 한 줄 + 포트 0x80 마커.  둘 다 «한 번» 이라 계측에 안 섞인다.
 *
 * ★마커 값이 0xB0|id 인 이유: 0x80 은 BIOS POST 코드 포트다.  처음엔 값 1..6 을
 * 썼는데 그게 부팅 POST 가 이미 찍는 코드(03/04/05/06)와 충돌해서, 호스트측
 * 감시자가 «벤치가 벌써 끝났다» 고 오독했다(실측 2026-08-24).  86Box 는 포트
 * 0xE9 디버그 콘솔을 구현하지 않아 오라클 축에서는 이 0x80 마커가 유일한 채널이다. */
/* ★게스트 시계 스탬프 (2026-09-20) — BIOS 틱(0040:006C, 18.2 Hz) 을 국면 경계마다 찍는다.
 * 오라클(86Box)은 실시간 페이싱이 목표치를 «못 따라가면» 벽시계가 늘어나므로 그쪽은
 * 벽시계가 아니라 이 게스트 시계로 읽어야 한다(2026-08-24: 200 MHz 가 120 보다 «느렸다»
 * = 호스트 한계).  우리 축은 PIT 가 벽시계라 둘이 같아야 하고, 그게 곧 대조 검사다.
 * 채널: 0xE9 줄 + 포트 0x80 에 니블 8개(상위부터, 태그 C0/E0 번갈아; sink 는 D0/F0) —
 * 86Box 엔 0xE9 콘솔이 없어서 IOLOG 의 outb(0080, Cn/En) 줄로 읽는다(`tools/bench-86.py`).
 * 마커(0xB0|id)·POST 코드와 겹치지 않는 값.
 * 타이밍 루프가 아니라 «읽기 한 번» 이라 bench.c 의 규칙(시계로 작업량을 정하지 않는다)
 * 과 충돌하지 않는다. */
extern unsigned int peek_bda16(unsigned int off);
#pragma aux peek_bda16 =  \
    "push es"             \
    "mov  ax, 0x40"       \
    "mov  es, ax"         \
    "mov  ax, es:[bx]"    \
    "pop  es"             \
    parm [bx] value [ax] modify exact [ax];

static void tick_stamp(void)
{
    unsigned int  lo = peek_bda16(0x6c), hi = peek_bda16(0x6e);
    unsigned long t  = ((unsigned long)hi << 16) | lo;
    int sh;
    /* 태그를 자리마다 C/E 로 번갈아 — 86Box pclog 는 «같은 줄 반복» 을 접어 버린다 */
    for (sh = 28; sh >= 0; sh -= 4)
        out_byte(0x80, (unsigned char)(((sh & 4) ? 0xC0u : 0xE0u) | ((t >> sh) & 0xFu)));
    o_str("[BENCH] tick="); o_hex32(t); o_char('\n');
}

static void phase(const char *name, unsigned char id)
{
    out_byte(0x80, (unsigned char)(0xB0u | id));
    o_str("[BENCH] p");
    o_dec(id);
    o_char(' ');
    o_str(name);
    o_char('\n');
    tick_stamp();
}

/* ── p1: 스칼라 워드 복사 루프 ─────────────────────────────────────────────
 * ★이름 주의 — 이건 문자열 명령이 «아니다».  C 로 쓴 복사 루프가 실제로 컴파일되는
 * 모양(워드당 11명령, 주소 재계산 포함)이고, 당대 컴파일 코드의 흔한 형태다.
 * 진짜 `rep movsw` 는 아래 p_repmov 가 잰다. */
static void p_movs(unsigned int reps)
{
    unsigned int i;
    for (i = 0; i < reps; i++) {
        unsigned int  n = BUFSZ / 2;
        unsigned int *s = (unsigned int *)bufA;
        unsigned int *d = (unsigned int *)bufB;
        unsigned int  k;
        for (k = 0; k < n; k++) d[k] = s[k];
        sink += bufB[i & (BUFSZ - 1)];
    }
}

/* ── p2: 바이트 루프 + 데이터 의존 분기 ────────────────────────────────────
 * 파서·압축해제·텍스트 처리의 모양.  예측 안 되는 분기가 바이트마다 있다. */
static void p_bytes(unsigned int reps)
{
    unsigned int i, k;
    for (i = 0; i < reps; i++) {
        unsigned long acc = 0;
        for (k = 0; k < BUFSZ; k++) {
            unsigned char c = bufA[k];
            if (c & 1)       acc += c;
            else if (c > 200) acc -= c;
            else              acc ^= c;
            bufB[k] = (unsigned char)acc;
        }
        sink += acc;
    }
}

/* ── p3: 32비트 누산 ────────────────────────────────────────────────────────
 * 곧은 계산 경로.  -0(8086) 코드젠이라 32비트 연산이 16비트 쌍으로 풀리는데,
 * 그것 자체가 당대 코드의 실제 모양이다. */
static void p_csum(unsigned int reps)
{
    unsigned int i, k;
    for (i = 0; i < reps; i++) {
        unsigned long acc = 0x811C9DC5UL;
        unsigned int *w = (unsigned int *)bufA;
        for (k = 0; k < BUFSZ / 2; k++) {
            acc ^= w[k];
            acc += (acc << 5) + 0x01000193UL;
        }
        sink += acc;
    }
}

/* ── p4: 셸 정렬 ────────────────────────────────────────────────────────────
 * 예측 불가 분기 + 흩어진 접근.  루프 하나만 도는 벤치가 못 보는 자리다. */
static void p_sort(unsigned int reps)
{
    unsigned int i, gap, k, j, v;
    for (i = 0; i < reps; i++) {
        for (k = 0; k < ARRN; k++)
            arr[k] = (unsigned int)((k * 2654435761UL) >> 5) ^ i;
        for (gap = ARRN / 2; gap > 0; gap >>= 1)
            for (k = gap; k < ARRN; k++) {
                v = arr[k];
                for (j = k; j >= gap && arr[j - gap] > v; j -= gap)
                    arr[j] = arr[j - gap];
                arr[j] = v;
            }
        sink += arr[i & (ARRN - 1)];
    }
}

/* ── p5: 코드 발자국이 큰 국면 ─────────────────────────────────────────────
 * ★일부러 «작은 뜨거운 루프» 가 아니게 만든다.  본문이 길고 서로 다른 연산이
 * 이어져서 한 바퀴가 수 KB 의 코드를 훑는다.  재컴파일러의 정상 상태 이득이
 * 과대평가되는 것을 막는 국면이다. */
#define STEP(op)  do { a = a op b; b += (unsigned int)(a >> 3) + 1u; } while (0)
static void p_wide(unsigned int reps)
{
    unsigned int i;
    for (i = 0; i < reps; i++) {
        unsigned long a = 0x12345678UL ^ i;
        unsigned int  b = (unsigned int)i + 3u;
        unsigned int  k;
        for (k = 0; k < 64u; k++) {
            STEP(+); STEP(^); STEP(-); STEP(|); STEP(+); STEP(&); STEP(^); STEP(-);
            STEP(+); STEP(^); STEP(-); STEP(|); STEP(+); STEP(&); STEP(^); STEP(-);
            a = (a << 1) | (a >> 31);
            b = (unsigned int)(b * 3u + (unsigned int)a);
            if ((b & 7u) == 0u) a ^= 0xA5A5A5A5UL;
            if ((b & 15u) == 3u) a += b;
            if ((b & 31u) == 7u) a -= (unsigned long)b << 2;
            bufA[(k * 61u + i) & (BUFSZ - 1)] = (unsigned char)a;
        }
        sink += a;
    }
}

/* ── p6: 진짜 문자열 명령 (rep movsw / rep stosw) ───────────────────────────
 * 한 명령이 4096 워드를 옮긴다.  에뮬레이터가 원소마다 주소변환·디스패치를 다시
 * 하면 여기서 드러나고, memcpy 로 접으면 압도적으로 빨라진다 — 양쪽 중 어느
 * 쪽인지가 이 국면의 산출물이다. */
static void p_repmov(unsigned int reps)
{
    unsigned int i;
    for (i = 0; i < reps; i++) {
        rep_movsw(bufB, bufA, BUFSZ / 2);
        rep_stosw(bufA, (unsigned int)i, BUFSZ / 2);
        sink += bufB[i & (BUFSZ - 1)];
    }
}

void main(void)
{
    unsigned int k;

    {   /* tiny 모델: DS = PSP, 명령 꼬리 81h */
        const char *tail = (const char *)0x81;
        unsigned int n = *(const unsigned char *)0x80, j;
        for (j = 0; j < n && tail[j] != '\r'; j++)
            if (tail[j] == '/' && (tail[j + 1] == 'D' || tail[j + 1] == 'd')) g_dos = 1;
    }

    for (k = 0; k < BUFSZ; k++) {
        bufA[k] = (unsigned char)(k * 7u + 13u);
        bufB[k] = 0;
    }

    o_str("[BENCH] begin"); o_char('\n');

    /* 반복수는 «국면당 3~6 초» 가 되도록 잡았다 — 그보다 짧으면 호스트측
     * 폴링 해상도와 부팅 지터가 결과를 지배한다(실측 2026-08-24: 8분의 1
     * 반복으로는 국면이 0.4~0.8 s 라 쓸 수 없었다). */
    phase("movs",  1);  p_movs(9600);
    phase("bytes", 2);  p_bytes(1800);
    phase("csum",  3);  p_csum(4800);
    phase("sort",  4);  p_sort(500);
    phase("wide",  5);  p_wide(20000);
    phase("repmov",6);  p_repmov(9600);
    phase("done",  7);

    o_str("[BENCH] sink="); o_hex32(sink); o_char('\n');
    {   /* sink 도 0x80 니블(0xD0|n)로 — 오라클 축의 «정답» 이 IOLOG 에 남게 */
        int sh;
        for (sh = 28; sh >= 0; sh -= 4)
            out_byte(0x80, (unsigned char)(((sh & 4) ? 0xD0u : 0xF0u) | ((sink >> sh) & 0xFu)));
    }
    o_str("[BENCH] end"); o_char('\n');
    if (g_dos) return;
    halt_guest();
}
