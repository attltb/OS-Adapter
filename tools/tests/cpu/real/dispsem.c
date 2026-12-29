/* tools/tests/cpu/real/dispsem.c
 *
 * §disp-patch — 「이미 번역된 루틴의 **변위(disp)** 를 바깥 코드가 데이터 저장으로 덮은 뒤 다시 부르면, 새 변위로 도는가」.
 *
 * 왜 이 시험이 있나 (2026-10-23):
 *   Second Reality PLZPART 의 `setplzparas` 는 `plzline` 의 표 조회 336 개의 disp16 을 프레임마다 덮는다.  JIT 은 그 쓰기를
 *   블록을 죽이는 대신 호스트 코드의 변위 자리만 고친다 (§disp-patch — jit_immpatch.inc).  자리의 «꼴» 이 셋이다:
 *     SX32 — disp32 칸 (부호 확장)          · a16 이면 뒤의 movzx 가 64 K 로 감싼다
 *     ZX32 — a16 상수 주소 `[disp16]` (0 확장, movzx 없음)
 *     SX8  — 값이 작아 호스트가 disp8 로 인코딩한 칸 — 새 값이 −128..127 밖이면 못 고친다 → 블록을 죽인다
 *   smcflag 는 «블록이 자기 바이트를 고치는» 꼴이고, 이 시험은 «남이 덮고 다시 부르는» 꼴이다 (plzline 과 같은 모양).
 *
 * 설계.  케이스마다 코드 버퍼에 루틴 하나를 짓고 → 두 번 불러 번역시킨 뒤 → C 의 데이터 저장으로 disp (또는 imm) 만 덮고 →
 *   다시 두 번 부른다.  각 호출의 결과 (읽은 값 · 쓴 자리 · 계산한 주소) 를 한 줄씩 찍는다.  판정 = HV 레그와 JIT 레그의
 *   `[dispsem] ` 줄이 같다 (캠페인의 `*sem` 규칙).  HV 엔 블록이 없으므로 언제나 규격대로다.
 *
 * ★JIT 레그가 패치 길을 «탔는지» 는 이 출력이 말하지 않는다 — 맞게 나와도 블록이 죽고 재번역됐을 수 있다.  탔는지는
 *   `JIT_STATS=inval:1` 의 `§imm-patch 즉치살림` 이 0 이 아닌지로 본다.
 *
 * Build:  make build/tests/dispsem.com && tools/build-testcpu-fixture.sh dispsem
 * Run:    experiments/ini/cpu/dispsem-rm.ini
 */
#include "test_lib.h"

static unsigned char cb[96];                 /* 코드 버퍼 (tiny — CS=DS=SS) */
static unsigned char tbl[512];               /* 읽기 표 — tbl[i] = 위치를 알려 주는 값 */
static unsigned char out[512];               /* 쓰기 목적지 */
static unsigned char g_al;
static unsigned int  g_ax, g_w;
static int dsp_at, imm_at;                   /* 지금 루틴의 disp · imm 바이트 자리 */

#define HIMARK 0xC000u                       /* bit 15 가 선 상수 주소 — ZX32 를 가른다 (부호 확장이면 다른 곳을 읽는다) */

static int put16(int n, unsigned int v) { cb[n++] = (unsigned char)v; cb[n++] = (unsigned char)(v >> 8); return n; }
static unsigned int A(void *p) { return (unsigned int)p; }

/* 루틴 머리: push si/di/bx · si = di = bx = base · (a32) esi = base.  꼬리: mov [g_al],al · mov [g_ax],ax · pop · ret */
static int head(unsigned int base, int a32)
{
    int n = 0;
    cb[n++] = 0x56; cb[n++] = 0x57; cb[n++] = 0x53;               /* push si ; push di ; push bx */
    cb[n++] = 0xB8; n = put16(n, 0x3C00u);                        /* mov ax, 3C00h (al = 0 · ah = 표식) */
    if (a32) { cb[n++] = 0x66; cb[n++] = 0xBE; n = put16(n, base); n = put16(n, 0u); }   /* mov esi, base */
    else     { cb[n++] = 0xBE; n = put16(n, base); }              /* mov si, base */
    cb[n++] = 0xBF; n = put16(n, base);                           /* mov di, base */
    cb[n++] = 0xBB; n = put16(n, base);                           /* mov bx, base */
    return n;
}
static void tail(int n)
{
    cb[n++] = 0xA2; n = put16(n, A(&g_al));                       /* mov [g_al], al */
    cb[n++] = 0xA3; n = put16(n, A(&g_ax));                       /* mov [g_ax], ax */
    cb[n++] = 0x5B; cb[n++] = 0x5F; cb[n++] = 0x5E;               /* pop bx ; pop di ; pop si */
    cb[n++] = 0xC3;
}

enum { K_LD16 = 0, K_LD8, K_CONST, K_ST16, K_RMW16, K_MOVI, K_LD32, K_LEA, K_FILD };

static void build(int k, unsigned int base, unsigned long d)
{
    int n;
    switch (k) {
    case K_LD16:  n = head(base, 0); cb[n++] = 0x8A; cb[n++] = 0x84; dsp_at = n; n = put16(n, (unsigned)d); break;        /* mov al,[si+d16] */
    case K_LD8:   n = head(base, 0); cb[n++] = 0x8A; cb[n++] = 0x44; dsp_at = n; cb[n++] = (unsigned char)d; break;      /* mov al,[si+d8]  */
    case K_CONST: n = head(base, 0); cb[n++] = 0x8A; cb[n++] = 0x06; dsp_at = n; n = put16(n, (unsigned)d); break;        /* mov al,[d16]    */
    case K_ST16:  n = head(base, 0); cb[n++] = 0xB0; cb[n++] = 0x5A;                                                        /* mov al,5Ah      */
                  cb[n++] = 0x88; cb[n++] = 0x85; dsp_at = n; n = put16(n, (unsigned)d); break;                           /* mov [di+d16],al */
    case K_RMW16: n = head(base, 0); cb[n++] = 0xB0; cb[n++] = 0x11;                                                        /* mov al,11h      */
                  cb[n++] = 0x00; cb[n++] = 0x87; dsp_at = n; n = put16(n, (unsigned)d); break;                           /* add [bx+d16],al */
    case K_MOVI:  n = head(base, 0); cb[n++] = 0xC6; cb[n++] = 0x87; dsp_at = n; n = put16(n, (unsigned)d);               /* mov byte [bx+d16], imm8 */
                  imm_at = n; cb[n++] = 0x66; break;
    case K_LD32:  n = head(base, 1); cb[n++] = 0x67; cb[n++] = 0x8A; cb[n++] = 0x86; dsp_at = n;                         /* mov al,[esi+d32] */
                  n = put16(n, (unsigned)d); n = put16(n, (unsigned)(d >> 16)); break;
    case K_LEA:   n = head(base, 0); cb[n++] = 0x8D; cb[n++] = 0x87; dsp_at = n; n = put16(n, (unsigned)d); break;        /* lea ax,[bx+d16] (손 C 길) */
    default:      n = head(base, 0); cb[n++] = 0xDB; cb[n++] = 0xE3;                                                      /* fninit */
                  cb[n++] = 0xDF; cb[n++] = 0x84; dsp_at = n; n = put16(n, (unsigned)d);                                   /* fild word [si+d16] */
                  cb[n++] = 0xDF; cb[n++] = 0x1E; n = put16(n, A(&g_w));                                                   /* fistp word [g_w] */
                  break;
    }
    tail(n);
}

static unsigned int sum_out(void)            /* 쓰기 케이스 — 어느 칸이 바뀌었나를 한 수로 (칸 번호 × 값) */
{
    unsigned int i, s = 0;
    for (i = 0; i < sizeof out; i++) if (out[i]) s += (i + 1u) * out[i];
    return s;
}

static void call(const char *tag, int step)
{
    unsigned int i;
    for (i = 0; i < sizeof out; i++) out[i] = (unsigned char)((i & 1u) ? 1u : 0u);
    g_al = 0xAAu; g_ax = 0xAAAAu; g_w = 0xAAAAu;
    ((void (*)(void))(void *)cb)();
    log_str("[dispsem] "); log_str(tag);
    log_str(" #");     log_hex8((unsigned char)step);
    log_str(" al=");   log_hex8(g_al);
    log_str(" ax=");   log_hex16(g_ax);
    log_str(" w=");    log_hex16(g_w);
    log_str(" out=");  log_hex16(sum_out());
    log_nl();
}

/* 케이스 하나 — d0 로 지어 두 번 → 변위만 d1 → 두 번 → d2 → 두 번.  `w32` 면 disp32 의 아래 워드만 덮는다 (위 워드 0). */
static void run(const char *tag, int k, unsigned int base, unsigned long d0, unsigned long d1, unsigned long d2)
{
    build(k, base, d0);
    call(tag, 0); call(tag, 1);
    if (k == K_LD8) cb[dsp_at] = (unsigned char)d1;
    else            *(unsigned int *)(void *)&cb[dsp_at] = (unsigned int)d1;          /* ★데이터 저장 — 변위 바이트만 */
    call(tag, 2); call(tag, 3);
    if (k == K_LD8) cb[dsp_at] = (unsigned char)d2;
    else            *(unsigned int *)(void *)&cb[dsp_at] = (unsigned int)d2;
    call(tag, 4); call(tag, 5);
}

void main(void)
{
    unsigned int i, it;
    unsigned int t = A(tbl), o = A(out);

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    for (i = 0; i < sizeof tbl; i++) tbl[i] = (unsigned char)(i * 7u + 3u);
    *(unsigned char *)(void *)HIMARK = 0xC5u;                                     /* bit 15 상수 주소의 표식 */
    log_str("[dispsem] begin"); log_nl();

    for (it = 0; it < 3; it++) {
        /* SX32 (disp32 칸) — 양수 → 양수 → 음수 (base+0x100 에서 −0x80 = 표 안) */
        run("ld16-sx   ", K_LD16, t + 0x100u, 0x0090u, 0x00F0u, 0xFF80u);
        /* SX8 (작은 값 → 호스트 disp8) — 범위 안 (0x20) → 범위 밖 (0x150 — 못 고친다 → 죽이고 재번역) */
        run("ld16-d8   ", K_LD16, t + 0x100u, 0x0010u, 0x0020u, 0x0150u);
        /* 게스트 disp8 — 양수 → 음수 */
        run("ld8       ", K_LD8,  t + 0x100u, 0x10u,   0x70u,   0xF0u);
        /* ZX32 (a16 상수 주소) — 표 안 → 표 안 → bit 15 (HIMARK) */
        run("const     ", K_CONST, 0u, t + 5u, t + 0x1F0u, HIMARK);
        /* 저장 · RMW */
        run("st16      ", K_ST16,  o + 0x100u, 0x0090u, 0x00F0u, 0xFF80u);
        run("rmw16     ", K_RMW16, o + 0x100u, 0x0090u, 0x0010u, 0xFF80u);
        /* disp + imm 이 한 명령 — disp 만 · imm 만 · 둘 다 (두 저장) */
        build(K_MOVI, o + 0x100u, 0x0090u);
        call("movi      ", 0); call("movi      ", 1);
        *(unsigned int *)(void *)&cb[dsp_at] = 0x00F0u;           call("movi      ", 2); call("movi      ", 3);
        cb[imm_at] = 0x77u;                                        call("movi      ", 4); call("movi      ", 5);
        *(unsigned int *)(void *)&cb[dsp_at] = 0xFF80u; cb[imm_at] = 0x22u; call("movi      ", 6); call("movi      ", 7);
        /* a32 disp32 — 아래 워드만 덮는다 */
        run("ld32      ", K_LD32, t + 0x100u, 0x00000090ul, 0x000000F0ul, 0x00000010ul);
        /* LEA — 손 C 길 (자리를 안 만든다 → 죽이고 재번역이어야 맞다) */
        run("lea       ", K_LEA, 0x1234u, 0x0090u, 0x7FF0u, 0xFF80u);
        /* x87 메모리 피연산자 */
        run("fild      ", K_FILD, t + 0x100u, 0x0090u, 0x00F0u, 0xFF80u);
    }

    log_str("[dispsem] end"); log_nl();
    halt_guest();
}
