/*
 * tools/tests/perf/v86cost.c — V86(과 리얼) «전환·트랩» 한 번당 비용 (2026-11-02)
 *
 * 왜: V86 에서 우리가 비싼 몫은 세그먼트 검사보다 «모드 전환» 쪽이라는 의심 — 어느 전환이 실기보다 느린지
 *   종류별 단가를 잰다.  같은 .COM 을 우리 · 86Box · (가능하면) 실기에서 돌려 표로 비교하고, 고칠 때마다 전후를 같은 커널로 잰다.
 *   돌리는 곳: Win3.1 386 확장 · Win9x 의 DOS 박스 · EMM386 아래 (V86) — 같은 바이너리를 맨 DOS (리얼) 에서 돌리면 대조 축이 된다.
 *
 * 모양 (pm16cost 와 같은 꼴): 커널 = `mov di,L ; top: <같은 명령 16 개> ; dec di ; jnz top ; ret`.
 *   한 번당 값 = (커널 − 짝 대조 커널) / 연산 수.  커널은 시작할 때 «전부» 짓고 다시 쓰지 않는다 (실행한 페이지를 다시 쓰면 SMC 판정에
 *   걸린다 — pm16cost 의 10-22 교훈) · 코드 버퍼는 4 KB 정렬 페이지 (스택 · 데이터와 다른 페이지).
 *
 * ★시각 = RDTSC.  DOS 박스 안에서는 Windows (VTD · VPICD) 가 PIT 와 BIOS 틱을 가상화하고 포트 접근이 트랩된다 — perf_lib.h 의
 *   PIT/PIC 시계는 그 자체가 «재는 대상» 이라 못 쓴다.  TSC 주파수는 축마다 다르므로 시작할 때 BIOS 틱 36 개 (≈ 2 s) 동안의 TSC 를
 *   한 번 재서 같이 찍는다 (`tsc36` = 틱 36 개의 TSC — MHz = tsc36 × 18.2065 / 36 / 10⁶).  틱은 평균으로는 맞다 (가상화돼도 18.2 Hz 를 지킨다).
 *   IF 는 켠 채로 잰다 (CLI 자체가 트랩 대상) — 타이머 반사가 섞이지만 대조 커널에도 같은 비율로 섞인다.
 *
 * 출력 (0xE9 + DOS 표준출력):
 *   [v86] pe=<CR0.PE> iopl=<EFLAGS.IOPL 이 보이는 값> tsc36=<틱 36 개의 TSC 16진>
 *   [v86] k=<이름> ctl=<대조 커널> ops=<연산 수> tsc=<16진 64 비트>
 *   [v86] end
 *   tools/v86cost-report.py 가 대조 커널을 빼서 ns/op 표를 낸다.
 *
 * 인자: 없으면 전부 · `<커널 이름> [배수]` 면 그 커널만 (프로파일 판).
 */
#include "perf_lib.h"

/* ── TSC · 모드 읽기 ── (wcc -3: 16 비트 코드 안의 32 비트 레지스터 — 위 절반을 컴파일러가 쓸 수 있으니 저장한다) */
extern void tsc_read(unsigned long *p);
#pragma aux tsc_read = \
    "push eax" "push edx" \
    0x0F 0x31 \
    "mov [bx], eax" "mov [bx+4], edx" \
    "pop edx" "pop eax" \
    parm [bx] modify exact [];
extern unsigned int smsw_ax(void);
#pragma aux smsw_ax = 0x0F 0x01 0xE0 value [ax] modify exact [ax];      /* smsw ax — V86 에서도 된다 (UMIP 없음) */
extern unsigned int pushf_ax(void);
#pragma aux pushf_ax = "pushf" "pop ax" value [ax] modify exact [ax];
extern unsigned int cs_ax(void);
#pragma aux cs_ax = "mov ax, cs" value [ax] modify exact [ax];

#define INTV 0x65u                          /* 사용자 벡터 (0x60–0x67) — 끝날 때 되돌린다 */

static unsigned char  g_codebuf[3u * 4096u + 4096u];
static unsigned int   g_word = 0x1234u;     /* ldw 의 원본 */
#define KSLOT 256u                          /* 커널 한 칸 (가장 긴 iret ≈ 16 × 6 + 30 B) */
#define KTOP  18u                           /* 머리 (push 7 · mov ax,ds · mov si · mov dx · mov di) 길이 = 루프 머리 오프셋 */

enum {
    K_MOVREG, K_MOVSREG, K_PUSHPOPR, K_PUSHPOPS, K_LDW,          /* 트랩 없는 것 — 세그 적재 · 메모리 접근 비교용 */
    K_CLCCMC, K_CLISTI, K_PUSHFPOPF,                              /* IOPL 민감 (IOPL < 3 이면 #GP → V86 모니터) */
    K_PUSH3ADD, K_IRET,                                           /* IRET (IOPL < 3 이면 #GP) · 대조 = 같은 세 push + add sp,6 */
    K_INTIRET, K_INT11,                                           /* INT n → (V86) 링 0 IDT → 반사 · 빈 핸들러 iret / BIOS INT 11h */
    K_IN21, K_IN40, K_IN61, K_IN3DA, K_OUT80,                     /* 포트 — 트랩될 수도 안 될 수도 (Windows 의 VxD 가 정한다) */
    K_N
};
static const char *const g_kname[K_N] = {
    "movreg", "movsreg", "pushpopr", "pushpops", "ldw",
    "clccmc", "clisti", "pushfpopf",
    "push3add", "iret",
    "intiret", "int11",
    "in21", "in40", "in61", "in3da", "out80"
};
/* 대조 커널 (보고 스크립트가 뺀다) — 같은 커널이면 자기 자신 */
static const unsigned char g_kctl[K_N] = {
    K_MOVREG, K_MOVREG, K_MOVREG, K_PUSHPOPR, K_MOVREG,
    K_MOVREG, K_CLCCMC, K_PUSHPOPR,
    K_MOVREG, K_PUSH3ADD,
    K_MOVREG, K_MOVREG,
    K_MOVREG, K_MOVREG, K_MOVREG, K_MOVREG, K_MOVREG
};
/* 바퀴 수 (16 연산 × L) · 반복 R — 트랩 커널은 한 번이 µs 단위라 적게 */
static unsigned int g_kL[K_N], g_kR[K_N];
static unsigned char *g_kcode[K_N];
static unsigned char *g_iret_handler;

static void w16(unsigned char *p, unsigned int v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }

static void build(int k, unsigned char *p, unsigned int L)
{
    unsigned int n = 0, top, i;
    p[n++] = 0x53; p[n++] = 0x51; p[n++] = 0x52; p[n++] = 0x56; p[n++] = 0x57; p[n++] = 0x55; p[n++] = 0x06;  /* push bx cx dx si di bp es */
    p[n++] = 0x8C; p[n++] = 0xD8;                                 /* mov ax,ds */
    p[n++] = 0xBE; w16(&p[n], (unsigned int)(void *)&g_word); n += 2;   /* mov si,&g_word */
    p[n++] = 0xBA; w16(&p[n], 0x3DAu); n += 2;                   /* mov dx,3DAh */
    p[n++] = 0xBF; w16(&p[n], L); n += 2;                         /* mov di,L */
    top = n;                                                      /* = KTOP */
    for (i = 0; i < 16u; i++) switch (k) {
    case K_MOVREG:    p[n++] = 0x89; p[n++] = 0xC3; break;        /* mov bx,ax */
    case K_MOVSREG:   p[n++] = 0x8E; p[n++] = 0xC0; break;        /* mov es,ax */
    case K_PUSHPOPR:  p[n++] = 0x50; p[n++] = 0x5B; break;        /* push ax ; pop bx */
    case K_PUSHPOPS:  p[n++] = 0x06; p[n++] = 0x07; break;        /* push es ; pop es */
    case K_LDW:       p[n++] = 0x8B; p[n++] = 0x1C; break;        /* mov bx,[si] */
    case K_CLCCMC:    p[n++] = 0xF8; p[n++] = 0xF5; break;        /* clc ; cmc */
    case K_CLISTI:    p[n++] = 0xFA; p[n++] = 0xFB; break;        /* cli ; sti */
    case K_PUSHFPOPF: p[n++] = 0x9C; p[n++] = 0x9D; break;        /* pushf ; popf */
    case K_PUSH3ADD: case K_IRET:
        p[n++] = 0x9C; p[n++] = 0x0E;                             /* pushf ; push cs */
        p[n++] = 0x68; w16(&p[n], (unsigned int)(void *)(p + n + 2u + (k == K_IRET ? 1u : 3u))); n += 2;   /* push 다음 IP */
        if (k == K_IRET) p[n++] = 0xCF;                           /* iret */
        else { p[n++] = 0x83; p[n++] = 0xC4; p[n++] = 0x06; }     /* add sp,6 */
        break;
    case K_INTIRET:   p[n++] = 0xCD; p[n++] = (unsigned char)INTV; break;   /* int 65h → iret */
    case K_INT11:     p[n++] = 0xCD; p[n++] = 0x11; break;        /* int 11h (BIOS 장비 목록 — 부수효과 없음) */
    case K_IN21:      p[n++] = 0xE4; p[n++] = 0x21; break;        /* in al,21h (PIC 마스크) */
    case K_IN40:      p[n++] = 0xE4; p[n++] = 0x40; break;        /* in al,40h (PIT ch0) */
    case K_IN61:      p[n++] = 0xE4; p[n++] = 0x61; break;        /* in al,61h (포트 B) */
    case K_IN3DA:     p[n++] = 0xEC; break;                       /* in al,dx (3DAh — VGA 상태) */
    case K_OUT80:     p[n++] = 0xE6; p[n++] = 0x80; break;        /* out 80h,al (POST) */
    }
    p[n++] = 0x4F;                                                /* dec di */
    p[n++] = 0x0F; p[n++] = 0x85; w16(&p[n], (unsigned int)(top - (n + 2u))); n += 2;   /* jnz top */
    p[n++] = 0xFC;                                                /* cld (clc/cmc 류가 DF 는 안 건드리지만 버릇) */
    p[n++] = 0x07; p[n++] = 0x5D; p[n++] = 0x5F; p[n++] = 0x5E; p[n++] = 0x5A; p[n++] = 0x59; p[n++] = 0x5B;  /* pop es bp di si dx cx bx */
    p[n++] = 0xC3;                                                /* ret */
}

static void run(int k) { ((void (*)(void))(void *)g_kcode[k])(); }

static unsigned long g_t0[2], g_t1[2];
static void p_tsc_diff(void)
{
    unsigned long lo = g_t1[0] - g_t0[0];
    unsigned long hi = g_t1[1] - g_t0[1] - (g_t1[0] < g_t0[0] ? 1ul : 0ul);
    p_hex32(hi); p_hex32(lo);
}

static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

void main(int argc, char **argv)
{
    int k, only = -1;
    unsigned int r, x, rep = 1, t;
    unsigned long far *ivt = (unsigned long far *)0x00000000ul;
    unsigned long old_vec;
    unsigned char *pg;
    {   unsigned long lin = ((unsigned long)cs_ax() << 4) + (unsigned int)(void *)g_codebuf;
        pg = g_codebuf + (unsigned int)((0x1000ul - (lin & 0xFFFul)) & 0xFFFul); }
    for (k = 0; k < K_N; k++) {
        g_kL[k] = 2000u; g_kR[k] = 50u;                           /* 160 만 연산 */
        if (k == K_CLISTI || k == K_PUSHFPOPF || k == K_IRET || k >= K_INTIRET) { g_kL[k] = 200u; g_kR[k] = 10u; }   /* 3.2 만 연산 */
        g_kcode[k] = pg + (unsigned int)k * KSLOT;
        build(k, g_kcode[k], g_kL[k]);
    }
    g_iret_handler = pg + (unsigned int)K_N * KSLOT;
    g_iret_handler[0] = 0xCF;                                     /* iret */
    if (argc > 1) for (k = 0; k < K_N; k++) if (streq(argv[1], g_kname[k])) only = k;
    if (argc > 2) { rep = 0; for (x = 0; argv[2][x]; x++) rep = rep * 10u + (unsigned int)(argv[2][x] - '0'); }

    old_vec = ivt[INTV];
    ivt[INTV] = ((unsigned long)cs_ax() << 16) | (unsigned int)(void *)g_iret_handler;

    /* SMC 판정이 식기를 기다리며 (pm16cost 와 같다) TSC 주파수를 잰다: 틱 경계에서 시작해 36 틱 */
    t = peek_bda16(0x6c); while (peek_bda16(0x6c) == t) ;
    tsc_read(g_t0); t = peek_bda16(0x6c);
    while ((unsigned int)(peek_bda16(0x6c) - t) < 36u) ;
    tsc_read(g_t1);
    {   unsigned int fl = pushf_ax();
        p_str("[v86] pe="); p_dec(smsw_ax() & 1u); p_str(" iopl="); p_dec((fl >> 12) & 3u);
        p_str(" tsc36="); p_tsc_diff(); p_char('\n');
        /* 커널 선형 주소 (JIT_DUMP 용) — 커널 k 의 루프 머리 = code + k × slot + top */
        p_str("[v86] code="); p_hex32(((unsigned long)cs_ax() << 4) + (unsigned int)(void *)g_kcode[0]);
        p_str(" slot="); p_dec(KSLOT); p_str(" top="); p_dec(KTOP); p_char('\n'); }

    for (k = 0; k < K_N; k++) {
        unsigned long ops;
        if (only >= 0 && k != only) continue;
        run(k);                                                   /* 데우기 — 번역 */
        tsc_read(g_t0);
        for (x = 0; x < rep; x++) for (r = 0; r < g_kR[k]; r++) run(k);
        tsc_read(g_t1);
        ops = 16ul * (unsigned long)g_kL[k] * (unsigned long)g_kR[k] * (unsigned long)rep;
        p_str("[v86] k="); p_str(g_kname[k]); p_str(" ctl="); p_str(g_kname[g_kctl[k]]);
        p_str(" ops="); p_dec(ops); p_str(" tsc="); p_tsc_diff(); p_char('\n');
    }
    ivt[INTV] = old_vec;
    p_str("[v86] end\n");
}
