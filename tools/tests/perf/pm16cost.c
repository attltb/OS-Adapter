/*
 * tools/tests/perf/pm16cost.c — 16 비트 보호 모드의 «세그먼트 적재 · far 호출/복귀» 한 번당 비용 (2026-10-22)
 *
 * 왜: WinBench 96 CPUmark16 (PT16.EXE, Win16) 이 CPUmark32 의 절반쯤이다.  우리 축 계측 (bench-results/20261022-pt16-mode):
 *   PT16 은 명령의 2.8 % 가 세그먼트 적재 (mov sreg · pop ds · les) · 1.7 % 가 far 호출/복귀 — PT32 는 둘 다 ~0.
 *   두 판 다 C 진입은 같다 (드라이버·체인 안에서 치른다).  그 «한 번» 이 얼마인지 잰다.
 *
 * 모양: 실모드 .COM 이 GDT 를 짓고 (모든 세그 base = COM 세그 << 4 — tcpupm16 과 같은 «PM16 이 실모드를 비춘다» 꼴)
 *   pm_entry.h 스텁으로 PM16 (CPL 0 · 페이징 꺼짐 · IF=0) 에 들어가 커널 기계어 버퍼를 near 호출한다.
 *   커널 = `mov cx,L ; top: <같은 명령 16 개> ; dec cx ; jnz top ; ret`.  PM 구간 하나 = 커널 한 번 (수 ms — IF=0 이라
 *   55 ms 를 넘기면 BIOS 틱이 빠진다), 그것을 R 번 드나든 합을 실모드에서 BIOS 틱 + PIT 로 잰다 (perf_lib.h — 게스트 시간 =
 *   벽시계, 페이서 끈 판에서만 뜻이 있다).
 *   한 번당 값 = (커널 − 짝 대조 커널) / 연산 수.  대조 = 같은 바이트 길이 근처의 «세그 아닌» 명령 (mov reg · push/pop reg · near call).
 * ★PT16 과 다른 점: CPL 0 · 페이징 꺼짐 (PT16 은 CPL 3 · 페이징 켬 · 모드 0xFA).  부류는 같다 (EU16 — SS 가 16 비트 expand-up).
 * 출력: `[perf] k=<이름> ops=<수> pit=<PIT 단위>` (0xE9 + DOS) · 끝에 `[perf] end`.
 */
#include "perf_lib.h"
#include "../cpu/pm/pm_entry.h"

#define SEL_CODE  0x08
#define SEL_DATA  0x10
#define SEL_DATA2 0x18        /* data16 별칭 (같은 base) — 다른 선택자로 번갈아 싣기 */
#define SEL_CODE2 0x20        /* code16 별칭 — 다른 CS 로 far 호출 */

static unsigned char  g_gdt[5 * 8];
static unsigned char  g_idt[8];
static unsigned char  g_gdtr[6], g_idtr[6];
static unsigned char  g_stub[96];
static unsigned char  g_codebuf[16384];    /* ★커널 코드는 이 안의 4 KB 정렬 페이지들에만 — Watcom .COM 의 스택은 BSS 바로 뒤라,
                                            *   버퍼가 스택·데이터와 한 페이지면 push 가 코드 페이지 쓰기(SMC)가 된다 (10-22 첫 판: push/pop 21 ns 는 그 탓).
                                            * ★★커널은 시작할 때 «전부» 지어 두고 다시 쓰지 않는다 — 실행한 페이지를 다시 쓰면 그 페이지가 SMC 판정
                                            *   (`win_selfkill_hot`) 에 걸려 창 없이 번역된다 = 메모리 접근이 전부 비창 스텁 call (10-22 둘째·셋째 판의 숫자는 그 조건) */
#define KSLOT 512u                          /* 커널 한 칸 (가장 긴 callf ≈ 120 B) */
static unsigned char *g_code;               /* 지금 돌릴 커널 */
static unsigned char *g_kcode[16];
static unsigned short g_farptr[2];       /* les 원본: off · sel */
static unsigned long  g_linbase;
static int            g_dbg = 0;   /* 1 = 커널 진입·끝 · 실모드 단계에 0xE9 표식 */

static void run_kernel(void) { ((void (*)(void))(void *)g_code)(); }   /* PM16 에서 스텁이 near 호출 */

/* 커널 짓기 — op 바이트 n 개를 16 번, 바깥 L 바퀴.  pre = 루프 앞 · post = 루프 뒤 (DS 복원 등).  far 호출 표적은 ret 뒤. */
enum { K_MOVREG, K_MOVDS, K_MOVDS2, K_PUSHPOPR, K_PUSHPOPDS, K_LES, K_LEAREG, K_CALLN, K_CALLF, K_CALLF2, K_N };
static const char *const g_kname[K_N] = { "movreg", "movds", "movds2", "pushpopr", "pushpopds", "les", "learg", "calln", "callf", "callf2" };

static unsigned build(int k, unsigned L)
{
    unsigned char *p = g_code;   /* 부르는 쪽이 g_code = g_kcode[k] 로 둔다 */ int n = 0, i, top, tgt_fix[16], nfix = 0;
    if (g_dbg) { p[n++] = 0xB0; p[n++] = 'K'; p[n++] = 0xE6; p[n++] = 0xE9; }      /* 디버그: mov al,'K' ; out e9,al */
    p[n++] = 0x53; p[n++] = 0x51; p[n++] = 0x52;          /* push bx/cx/dx — Watcom 호출 규약은 AX 만 깨도 된다 (안 지키면 바깥 루프 변수가 깨져 끝없이 돈다) */
    p[n++] = 0xB8; w16(&p[n], SEL_DATA);  n += 2;         /* mov ax,SEL_DATA */
    p[n++] = 0xBA; w16(&p[n], SEL_DATA2); n += 2;         /* mov dx,SEL_DATA2 */
    p[n++] = 0xB9; w16(&p[n], L);         n += 2;         /* mov cx,L */
    top = n;
    for (i = 0; i < 16; i++) switch (k) {
    case K_MOVREG:    p[n++] = 0x89; p[n++] = 0xC3; break;                         /* mov bx,ax */
    case K_MOVDS:     p[n++] = 0x8E; p[n++] = 0xD8; break;                         /* mov ds,ax (같은 선택자) */
    case K_MOVDS2:    p[n++] = 0x8E; p[n++] = (i & 1) ? 0xD8 : 0xDA; break;        /* mov ds,dx / mov ds,ax 번갈아 */
    case K_PUSHPOPR:  p[n++] = 0x50; p[n++] = 0x5B; break;                         /* push ax ; pop bx */
    case K_PUSHPOPDS: p[n++] = 0x1E; p[n++] = 0x1F; break;                         /* push ds ; pop ds */
    case K_LES:       p[n++] = 0xC4; p[n++] = 0x1E; w16(&p[n], (unsigned)(void *)g_farptr); n += 2; break;  /* les bx,[g_farptr] */
    case K_LEAREG:    p[n++] = 0x8B; p[n++] = 0x1E; w16(&p[n], (unsigned)(void *)g_farptr); n += 2; break;  /* mov bx,[g_farptr] — les 의 대조 */
    case K_CALLN:     p[n++] = 0xE8; tgt_fix[nfix++] = n; n += 2; break;           /* call near tgt */
    case K_CALLF: case K_CALLF2:
        p[n++] = 0x9A; tgt_fix[nfix++] = n; n += 2; w16(&p[n], k == K_CALLF ? SEL_CODE : SEL_CODE2); n += 2; break;  /* call far sel:tgt */
    }
    p[n++] = 0x49;                                                                 /* dec cx */
    p[n++] = 0x0F; p[n++] = 0x85; w16(&p[n], (unsigned)(top - (n + 2))); n += 2;   /* jnz top (rel16) */
    p[n++] = 0x8E; p[n++] = 0xD8;                                                  /* mov ds,ax — DS 를 SEL_DATA 로 */
    p[n++] = 0x5A; p[n++] = 0x59; p[n++] = 0x5B;          /* pop dx/cx/bx */
    if (g_dbg) { p[n++] = 0xB0; p[n++] = 'k'; p[n++] = 0xE6; p[n++] = 0xE9; }
    p[n++] = 0xC3;                                                                 /* ret */
    {   unsigned tgt = (unsigned)(void *)g_code + n;                               /* 표적: near → ret · far → retf */
        p[n++] = (k == K_CALLN) ? 0xC3 : 0xCB;
        for (i = 0; i < nfix; i++) {
            unsigned at = (unsigned)tgt_fix[i];
            if (k == K_CALLN) w16(&p[at], tgt - ((unsigned)(void *)g_code + at + 2));
            else              w16(&p[at], tgt);
        }
    }
    return (unsigned)n;
}

static void build_tables(void)
{
    int i;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE],  g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA],  g_linbase, 0xFFFFul, 0x92, 0x00);
    set_desc(&g_gdt[SEL_DATA2], g_linbase, 0xFFFFul, 0x92, 0x00);
    set_desc(&g_gdt[SEL_CODE2], g_linbase, 0xFFFFul, 0x9A, 0x00);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    for (i = 0; i < (int)sizeof(g_idt); i++) g_idt[i] = 0;
    put_pseudo(g_idtr, 0, g_linbase + (unsigned)(void *)g_idt);      /* 폴트 = 삼중 폴트 (커널은 폴트를 안 낸다) */
    g_farptr[0] = 0x1234; g_farptr[1] = SEL_DATA;
}

#define L_INNER 2000u      /* 바퀴 — 16 × 2000 = 32 000 연산 / PM 구간 */
#define R_OUTER 300u       /* PM 구간 수 — 연산 960 만 / 커널 */

/* 인자: 없으면 전부 · `<커널 이름> [배수]` 면 그 커널만 R × 배수 번 (프로파일 판 — JIT_PROF 주기보다 길게) */
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

void main(int argc, char **argv)
{
    int k, only = -1; unsigned r, rep = 1, x;
    g_linbase = (unsigned long)read_cs() << 4;
    {   unsigned long lin = g_linbase + (unsigned)(void *)g_codebuf;                  /* 다음 4 KB 경계 */
        unsigned char *pg = g_codebuf + (unsigned)((0x1000ul - (lin & 0xFFFul)) & 0xFFFul);
        for (k = 0; k < K_N; k++) { g_kcode[k] = pg + (unsigned)k * KSLOT; g_code = g_kcode[k]; build(k, L_INNER); }   /* 실행 «전» 에 전부 */
        g_code = g_kcode[0]; }
    {   /* ★SMC 판정이 식기를 기다린다 (20 세대 = 2 s) — 적재 무렵 이 페이지들을 쓴 코드가 «자기 블록 죽이기» 판정을 남기면 그 안에서
         *   번역된 커널은 창 없이 (접근마다 비창 스텁 call · 64 B 상한) 선다 (10-22 smc-dbg: pg 0x14 selfkill hot 직후 측정이 그랬다) */
        unsigned t0 = peek_bda16(0x6c);
        while ((unsigned)(peek_bda16(0x6c) - t0) < 60u) ; }
    build_tables();
    pm_build_stub(g_stub, g_gdtr, g_idtr, run_kernel);
    if (argc > 1) for (k = 0; k < K_N; k++) if (streq(argv[1], g_kname[k])) only = k;
    if (argc > 2) { rep = 0; for (x = 0; argv[2][x]; x++) rep = rep * 10u + (unsigned)(argv[2][x] - '0'); }
    pit_mode2();
    {   unsigned sp_; _asm { mov sp_, sp }
        p_str("[perf] lin code="); p_hex32(g_linbase + (unsigned)(void *)g_kcode[0]); p_str(" farptr="); p_hex32(g_linbase + (unsigned)(void *)g_farptr);
        p_str(" sp="); p_hex32(g_linbase + sp_); p_char('\n'); }
    p_str("[perf] pm16cost L="); p_dec(L_INNER); p_str(" R="); p_dec(R_OUTER); p_str(" ops/k="); p_dec(16ul * L_INNER * R_OUTER); p_char('\n');
    for (k = 0; k < K_N; k++) {
        ptime_t t0, t1;
        if (only >= 0 && k != only) continue;
        g_code = g_kcode[k];                               /* 이미 지었다 — 다시 쓰지 않는다 */
        if (g_dbg) p_str("[perf] dbg built\n");
        ((void (*)(void))(void *)g_stub)();                /* 데우기 — 번역 */
        if (g_dbg) p_str("[perf] dbg warm\n");
        ptime_now(&t0);
        for (x = 0; x < rep; x++) for (r = 0; r < R_OUTER; r++) ((void (*)(void))(void *)g_stub)();
        ptime_now(&t1);
        p_str("[perf] k="); p_str(g_kname[k]); p_str(" ops="); p_dec(16ul * L_INNER * R_OUTER * rep);
        p_str(" pit="); p_dec(ptime_diff(&t0, &t1)); p_char('\n');
    }
    pit_mode3();
    p_str("[perf] end\n");
}
