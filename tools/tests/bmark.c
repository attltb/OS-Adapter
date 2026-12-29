/*
 * tools/tests/bmark.c — BMARK.COM: 벤치 앱 앞뒤에 끼우는 «시각 마커».
 *
 *   BMARK begin dhry
 *   DHRY32 10000000 > C:\BOUT\DHRY.TXT
 *   BMARK end dhry
 *
 * 명령 꼬리를 그대로 한 줄로 내보내고 게스트 시계(BIOS 틱 0040:006C)를 붙인다:
 *   0xE9 : `[BMARK] <꼬리> tick=XXXXXXXX`  — 호스트(tools/bench-app.sh)가 로그를
 *          폴링하며 도착한 벽시계를 같이 찍는다.  우리 축은 게스트 시간 = 벽시계여야
 *          하므로 두 구간 길이의 일치 자체가 검사다.
 *   0x80 : 마커 0xB8 뒤 틱 니블 8개(C0/E0 번갈아) — 0xE9 콘솔이 없는 86Box 축의
 *          채널.  bench.c 의 tick_stamp 와 같은 모양이고 국면 마커(0xB0..0xB7)와
 *          겹치지 않는다.
 *   DOS : 같은 줄을 표준 출력으로도 낸다 — 러너가 C:\BOUT\BEGIN.TXT·END.TXT 로
 *          리다이렉트해 디스크에 남긴다.  86Box 헤드리스는 IOLOG 를 켜면 모든 포트
 *          접근이 로그에 쌓여(Doom 한 판에 수 GB) 못 쓰고, 화면은 한글 도스(TB35)가
 *          그래픽으로 그려 tools/shot-text.py 로 못 읽는다 — 그래서 그 축의 끝 판정과
 *          게스트 틱은 이 파일이다(tools/verify-vga.sh 의 «보고 파일» 방식).
 * 앱이 끝나지 않으면 end 줄이 안 온다 — 호스트는 그걸 «막힘» 으로 판정한다.
 */
#include "test_lib.h"

extern unsigned int peek_bda16(unsigned int off);
#pragma aux peek_bda16 =  \
    "push es"             \
    "mov  ax, 0x40"       \
    "mov  es, ax"         \
    "mov  ax, es:[bx]"    \
    "pop  es"             \
    parm [bx] value [ax] modify exact [ax];

/* rdtsc ; mov [bx],eax ; mov [bx+4],edx (tscrate.c 와 같다) — BIOS 틱과 무관한 둘째 게스트 시계 (2026-11-30: 앱이 INT 8 을
 * 가로채 BIOS 틱이 게임의 체인 빈도를 따르는지 86Box 축에서 대조하려고).  TSC 가 없는 486 축에선 쓰지 않는다 — 아래 cpuid 검사. */
extern void rdtsc_to(unsigned long *out);
#pragma aux rdtsc_to =                  \
    "db 0x0F, 0x31"                     \
    "db 0x66, 0x89, 0x07"               \
    "db 0x66, 0x89, 0x57, 0x04"         \
    parm [bx] modify exact [ax dx];
/* CPUID 가 있고 (EFLAGS.ID 토글) leaf 1 EDX bit 4 (TSC) 면 1 */
extern int has_tsc(void);
#pragma aux has_tsc =                                   \
    "db 0x66, 0x9C"             /* pushfd */            \
    "db 0x66, 0x58"             /* pop eax */           \
    "db 0x66, 0x89, 0xC1"       /* mov ecx, eax */      \
    "db 0x66, 0x35, 0x00, 0x00, 0x20, 0x00" /* xor eax, 200000h */ \
    "db 0x66, 0x50"             /* push eax */          \
    "db 0x66, 0x9D"             /* popfd */             \
    "db 0x66, 0x9C"             /* pushfd */            \
    "db 0x66, 0x58"             /* pop eax */           \
    "db 0x66, 0x31, 0xC8"       /* xor eax, ecx */      \
    "db 0x66, 0xA9, 0x00, 0x00, 0x20, 0x00" /* test eax, 200000h */ \
    "jz no"                                             \
    "db 0x66, 0xB8, 0x01, 0x00, 0x00, 0x00" /* mov eax, 1 */ \
    "db 0x0F, 0xA2"             /* cpuid */             \
    "mov ax, dx"                                        \
    "and ax, 16"                                        \
    "jmp done"                                          \
    "no: xor ax, ax"                                    \
    "done:"                                             \
    value [ax] modify [bx cx dx];

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];

static void both(char c) { log_char(c); dos_putch(c); }
static void both_str(const char *s) { while (*s) both(*s++); }

int main(void)
{
    /* tiny 모델: DS = PSP, 명령 꼬리는 80h(길이)·81h(본문, CR 로 끝) */
    const unsigned char *tail = (const unsigned char *)0x81;
    unsigned int  n  = *(const unsigned char *)0x80, i;
    unsigned int  lo = peek_bda16(0x6c), hi = peek_bda16(0x6e);
    unsigned long t  = ((unsigned long)hi << 16) | lo;
    int sh;

    out_byte(0x80, 0xB8);
    for (sh = 28; sh >= 0; sh -= 4)
        out_byte(0x80, (unsigned char)(((sh & 4) ? 0xC0u : 0xE0u) | ((t >> sh) & 0xFu)));

    both_str("[BMARK]");
    for (i = 0; i < n && tail[i] != '\r'; i++) both((char)tail[i]);
    both_str(" tick=");
    for (sh = 28; sh >= 0; sh -= 4) both("0123456789ABCDEF"[(unsigned int)((t >> sh) & 0xFu)]);
    if (has_tsc()) {
        unsigned long ts[2]; int w;
        rdtsc_to(ts);
        both_str(" tsc=");
        for (w = 1; w >= 0; w--)
            for (sh = 28; sh >= 0; sh -= 4) both("0123456789ABCDEF"[(unsigned int)((ts[w] >> sh) & 0xFu)]);
    }
    log_nl(); dos_putch('\r'); dos_putch('\n');
    return 0;
}
