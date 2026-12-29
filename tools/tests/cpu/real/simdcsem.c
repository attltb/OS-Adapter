/* tools/tests/cpu/real/simdcsem.c
 *
 * §simd-cost — SSE/MMX 명령 하나의 «호스트» 비용을 잰다 (DESIGN-P4-CLASS · XMM 상주 뒤 게이트 비용).
 *
 * ★측정 도구다 — 판정 클래스가 아니다 (기본 캠페인 목록에 없다).  이름이 `*sem` 인 것은 캠페인의
 *   자기검사형 실행 (끝 마커 `[simdcsem] end`) 을 그대로 타려는 것뿐이고, 두 레그의 줄은 시간이라
 *   SEM 대조는 당연히 갈린다.  읽는 것은 JIT 레그 로그의 `[host-mark]` 줄이다.
 * ★시각은 호스트 TSC (`outb 0xE9, 0x01` → VMM 이 `[host-mark] <ns>` 를 찍는다 · §host-mark) — 게스트 RDTSC 는
 *   페이서 시간이라 호스트 비용을 못 잰다.
 *
 * 판마다: 같은 명령 64 개 × ITERS 바퀴 (블록 한 덩어리) — 앞뒤로 표식.  꼴:
 *   int    add eax,ebx            (기준 — 정수 명령 하나의 JIT 비용)
 *   addps  addps xmm0,xmm1        (SSE reg-reg)
 *   paddd  paddd xmm0,xmm1        (SSE2 reg-reg)
 *   ldaps  movaps xmm0,[m128]     (SSE 16 B 정렬 읽기 — §xmm-r2 빠른 길 · 정렬 검사가 있어 A 판)
 *   ldups  movups xmm0,[m128]     (SSE 16 B 비정렬 폼 읽기 — B 판 (플래그 중립))
 *   paddb  paddb mm0,mm1          (MMX reg-reg)
 *   mix    addps 1 개 + add eax,ebx 7 개 를 8 번 (SSE 가 정수 사이에 드문드문)
 * 각 꼴을 두 번 돈다 (첫 판 = 번역 포함 · 둘째 판을 읽는다).
 *
 * Build:  make build/tests/simdcsem.com && bash tools/build-testcpu-fixture.sh simdcsem
 * Run:    LEGS=i tools/testcpu-pivot-campaign.sh simdcsem → /tmp/tcpu-campaign/simdcsem.i.log
 */
#include "test_lib.h"

#define ITERS 20000u

static unsigned long  g_cr0s, g_cr4s;
static unsigned char  g_code[640];
static unsigned char  g_mraw[16 + 15];
static unsigned int   g_m;

unsigned long get_cr0_(void);
#pragma aux get_cr0_ = "mov eax, cr0" "mov edx, eax" "shr edx, 16" value [dx ax] modify exact [ax dx];
unsigned long get_cr4_(void);
#pragma aux get_cr4_ = "mov eax, cr4" "mov edx, eax" "shr edx, 16" value [dx ax] modify exact [ax dx];
void call_near_(unsigned int off);
#pragma aux call_near_ = "call ax" parm [ax] modify [ax bx cx dx si di];

static void put16(unsigned char *b, int *n, unsigned int v) { b[(*n)++] = (unsigned char)(v & 0xFF); b[(*n)++] = (unsigned char)(v >> 8); }
static void ld_cr(unsigned char *b, int *n, unsigned long *src, unsigned char crmod)
{
    b[(*n)++] = 0x66; b[(*n)++] = 0xA1; put16(b, n, (unsigned int)src);   /* mov eax,[src] */
    b[(*n)++] = 0x0F; b[(*n)++] = 0x22; b[(*n)++] = crmod;               /* mov crN,eax   */
}
static unsigned long g_cr0v, g_cr4v;

/* 버퍼: CR0/CR4 판 값 → mov cx,ITERS → L: 몸 × … → dec cx → jnz L (rel16) → CR 복구 → ret */
static void run_body(const unsigned char *ins, unsigned int len, unsigned int reps,
                     const unsigned char *ins2, unsigned int len2, unsigned int reps2, unsigned int groups)
{
    int n = 0, top;
    unsigned int g, r, i;
    ld_cr(g_code, &n, &g_cr0v, 0xC0);
    ld_cr(g_code, &n, &g_cr4v, 0xE0);
    g_code[n++] = 0xB9; put16(g_code, &n, ITERS);                         /* mov cx, ITERS */
    top = n;
    for (g = 0; g < groups; g++) {
        for (r = 0; r < reps; r++)  for (i = 0; i < len; i++)  g_code[n++] = ins[i];
        for (r = 0; r < reps2; r++) for (i = 0; i < len2; i++) g_code[n++] = ins2[i];
    }
    g_code[n++] = 0x49;                                                   /* dec cx */
    g_code[n++] = 0x0F; g_code[n++] = 0x85; put16(g_code, &n, (unsigned int)(top - (n + 2)));   /* jnz rel16 top */
    ld_cr(g_code, &n, &g_cr0s, 0xC0);
    ld_cr(g_code, &n, &g_cr4s, 0xE0);
    g_code[n++] = 0xC3;
    out_byte(0xE9, 0x01);                                                 /* §host-mark — 시작 */
    call_near_((unsigned int)(void *)g_code);
    out_byte(0xE9, 0x01);                                                 /* §host-mark — 끝 */
}

void main(void)
{
    static const unsigned char ADD[]   = { 0x66, 0x01, 0xD8 };            /* add eax,ebx      */
    static const unsigned char ADDPS[] = { 0x0F, 0x58, 0xC1 };            /* addps xmm0,xmm1  */
    static const unsigned char PADDD[] = { 0x66, 0x0F, 0xFE, 0xC1 };      /* paddd xmm0,xmm1  */
    static const unsigned char PADDB[] = { 0x0F, 0xFC, 0xC1 };            /* paddb mm0,mm1    */
    static const unsigned char EMMS[]  = { 0x0F, 0x77 };
    unsigned char ldaps[5], ldups[5];
    unsigned int pass;

    g_m = ((unsigned int)(void *)g_mraw + 15u) & ~15u;
    ldaps[0] = 0x0F; ldaps[1] = 0x28; ldaps[2] = 0x06;                    /* movaps xmm0,[disp16] */
    ldaps[3] = (unsigned char)(g_m & 0xFF); ldaps[4] = (unsigned char)(g_m >> 8);
    ldups[0] = 0x0F; ldups[1] = 0x10; ldups[2] = 0x06; ldups[3] = ldaps[3]; ldups[4] = ldaps[4];   /* movups xmm0,[disp16] */
    irq_off();
    g_cr0s = get_cr0_(); g_cr4s = get_cr4_();
    g_cr0v = g_cr0s & ~0x0CUL;                                            /* EM · TS 끔 */
    g_cr4v = g_cr4s | 0x0200UL;                                           /* OSFXSR */
    testcpu_arm();
    log_str("[simdcsem] begin iters="); log_dec(ITERS); log_str(" x64"); log_nl();
    for (pass = 0; pass < 2; pass++) {
        log_str("[simdcsem] int   pass="); log_dec(pass); log_nl();  run_body(ADD, 3, 64, ADD, 0, 0, 1);
        log_str("[simdcsem] addps pass="); log_dec(pass); log_nl();  run_body(ADDPS, 3, 64, ADD, 0, 0, 1);
        log_str("[simdcsem] paddd pass="); log_dec(pass); log_nl();  run_body(PADDD, 4, 64, ADD, 0, 0, 1);
        log_str("[simdcsem] ldaps pass="); log_dec(pass); log_nl();  run_body(ldaps, 5, 64, ADD, 0, 0, 1);
        log_str("[simdcsem] ldups pass="); log_dec(pass); log_nl();  run_body(ldups, 5, 64, ADD, 0, 0, 1);
        log_str("[simdcsem] paddb pass="); log_dec(pass); log_nl();  run_body(PADDB, 3, 64, ADD, 0, 0, 1);
        run_body(EMMS, 2, 1, ADD, 0, 0, 1);
        log_str("[simdcsem] mix   pass="); log_dec(pass); log_nl();  run_body(ADDPS, 3, 1, ADD, 3, 7, 8);
    }
    log_str("[simdcsem] end"); log_nl();
    halt_guest();
}
