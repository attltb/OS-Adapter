/* tools/tests/cpu/real/divsem.c
 *
 * §div-sem — DIV/IDIV 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *
 * ★이 부류는 **다른 *sem 과 판정이 다르다**.  규격이 플래그 여섯을 **다 미정의**로
 *   두므로 「규격이 정의한 비트」가 **없다**.  ∴ 체크섬을 이렇게 가른다:
 *
 *     val=  몫 · 나머지 · (#DE 가 났나)      → 규격이 정의한 것 전부.  두 레그가 같아야
 *     flg=  거기에 결과 플래그까지            → 실리콘과 같으면 「우리 고정 무늬 = 이
 *           호스트 실리콘」의 **재확인**이다 (divprobe 가 잰 주장을 다시 재는 자리)
 *
 * ★★그리고 **거절 경로를 반드시 태운다** — 그게 이 부류에만 있는 갈래다.  DIV 는
 *   못 하는 입력(제수 0 · 몫 넘침)에서 #DE 를 내고, 우리 구현은
 *   **아무 자리도 안 건드린 채 거절**해 VM 이 폴트를 내게 한다.  「안 건드렸나」는
 *   폴트 뒤의 AX/DX 로만 관측된다 — 그래서 #DE 를 잡아 **그 명령만 건너뛰는** 최소
 *   ISR 을 깔고, 폴트 뒤 상태를 체크섬에 넣는다.
 *   ★건너뛰기 길이가 틀리면 조용히 엉뚱한 바이트를 실행하므로, div 바로 뒤에서
 *     **매직을 쓴다**.  매직이 없으면 그 판은 FAIL 로 찍힌다
 *     ([[prefer_the_failure_you_can_see]]).
 *
 * ★축 커버리지의 «구멍» 을 정직하게 적는다: 원천이 MEM 인 폼은 **BX 기반 disp8**
 *   하나만 돈다 (EA 모양 열여덟은 이 셰이프의 축이 아니라 `offset` 의 축이다).
 *
 * Build:  make build/tests/divsem.com && tools/build-testcpu-fixture.sh divsem
 * Run:    experiments/ini/cpu/divsem-rm.ini
 */
#include "test_lib.h"

/* ── 한 판의 입출력.  ★구조체가 아니라 **long 배열**이다 — 정렬/패딩 규약에 기대지
 *    않고 오프셋이 4 의 배수로 결정된다 (pragma 가 `[bx+N]` 으로 집는다). */
static unsigned long g_dc[8];
/*  [0] lo 피제수 아래 (폭 1 이면 AX)   [4] q  몫
 *  [1] hi 피제수 위                    [5] r  나머지
 *  [2] d  제수                          [6] fl 결과 플래그
 *  [3] seed 씨앗 플래그                 [7] magic — div 바로 뒤에서 쓴다        */

static volatile unsigned char g_de;      /* #DE 가 났나 */
static unsigned int  g_ilen;             /* ISR 이 건너뛸 바이트 수 */
static unsigned char g_isr[32];
static unsigned int  g_ivt0[2];

unsigned int read_ds_(void);
#pragma aux read_ds_ = "mov ax, ds" value [ax] modify exact [ax];

/* ── #DE ISR — «그 명령만» 건너뛴다 ────────────────────────────────────────
 * 실모드 INT 는 세그먼트를 보존하므로 DS 가 우리 tiny 모델 세그먼트다.
 *   push bp / mov bp,sp / push ax / mov ax,[g_ilen] / add [bp+2],ax
 *   / mov byte [g_de],1 / pop ax / pop bp / iret
 * ★`[bp+2]` 가 저장된 IP 다 (bp+0=저장된 bp · bp+4=CS · bp+6=FLAGS).  `add` 가
 *   플래그를 건드리지만 `iret` 이 프레임에서 복원하므로 관측되지 않는다. */
static void install_de(void)
{
    unsigned int __far *ivt = (unsigned int __far *)0;   /* 0000:0000 */
    unsigned int off, seg = read_ds_();
    int n = 0;
    g_isr[n++] = 0x55;                                   /* push bp        */
    g_isr[n++] = 0x8B; g_isr[n++] = 0xEC;                /* mov bp,sp      */
    g_isr[n++] = 0x50;                                   /* push ax        */
    g_isr[n++] = 0xA1;                                   /* mov ax,[imm16] */
    off = (unsigned int)&g_ilen; g_isr[n++] = off & 0xFF; g_isr[n++] = off >> 8;
    g_isr[n++] = 0x01; g_isr[n++] = 0x46; g_isr[n++] = 0x02;  /* add [bp+2],ax */
    g_isr[n++] = 0xC6; g_isr[n++] = 0x06;                /* mov byte [imm16],1 */
    off = (unsigned int)&g_de; g_isr[n++] = off & 0xFF; g_isr[n++] = off >> 8;
    g_isr[n++] = 0x01;
    g_isr[n++] = 0x58;                                   /* pop ax         */
    g_isr[n++] = 0x5D;                                   /* pop bp         */
    g_isr[n++] = 0xCF;                                   /* iret           */
    irq_off();
    g_ivt0[0] = ivt[0]; g_ivt0[1] = ivt[1];
    ivt[0] = (unsigned int)(void *)g_isr;
    ivt[1] = seg;
}
static void restore_de(void)
{
    unsigned int __far *ivt = (unsigned int __far *)0;
    ivt[0] = g_ivt0[0]; ivt[1] = g_ivt0[1];
}

/* ── 폼 열둘 — 전부 «g_dc 를 가리키는 BX» 하나만 받는다 ────────────────────
 * ★그래서 인수 전달이 폼마다 안 갈린다: 32비트 값을 16비트 규약으로 쪼개 넘기는
 *   관용구(imulsem)가 여기서는 필요 없고, 폭 셋이 **같은 모양**으로 읽힌다. */
#define TAIL_MAGIC "mov word ptr [bx+28],0A5A5h"

void d_u8r(void *p);
#pragma aux d_u8r = "mov ax,[bx]" "mov cl,[bx+8]" "push word ptr [bx+12]" "popf" \
    "div cl" "pushf" "pop dx" TAIL_MAGIC "mov [bx+16],ax" "mov [bx+24],dx" \
    parm [bx] modify [ax bx cx dx];
void d_s8r(void *p);
#pragma aux d_s8r = "mov ax,[bx]" "mov cl,[bx+8]" "push word ptr [bx+12]" "popf" \
    "idiv cl" "pushf" "pop dx" TAIL_MAGIC "mov [bx+16],ax" "mov [bx+24],dx" \
    parm [bx] modify [ax bx cx dx];
void d_u8m(void *p);
#pragma aux d_u8m = "mov ax,[bx]" "push word ptr [bx+12]" "popf" \
    "div byte ptr [bx+8]" "pushf" "pop dx" TAIL_MAGIC "mov [bx+16],ax" "mov [bx+24],dx" \
    parm [bx] modify [ax bx cx dx];
void d_s8m(void *p);
#pragma aux d_s8m = "mov ax,[bx]" "push word ptr [bx+12]" "popf" \
    "idiv byte ptr [bx+8]" "pushf" "pop dx" TAIL_MAGIC "mov [bx+16],ax" "mov [bx+24],dx" \
    parm [bx] modify [ax bx cx dx];

void d_u16r(void *p);
#pragma aux d_u16r = "mov ax,[bx]" "mov dx,[bx+4]" "mov cx,[bx+8]" \
    "push word ptr [bx+12]" "popf" "div cx" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],ax" "mov [bx+20],dx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];
void d_s16r(void *p);
#pragma aux d_s16r = "mov ax,[bx]" "mov dx,[bx+4]" "mov cx,[bx+8]" \
    "push word ptr [bx+12]" "popf" "idiv cx" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],ax" "mov [bx+20],dx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];
void d_u16m(void *p);
#pragma aux d_u16m = "mov ax,[bx]" "mov dx,[bx+4]" \
    "push word ptr [bx+12]" "popf" "div word ptr [bx+8]" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],ax" "mov [bx+20],dx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];
void d_s16m(void *p);
#pragma aux d_s16m = "mov ax,[bx]" "mov dx,[bx+4]" \
    "push word ptr [bx+12]" "popf" "idiv word ptr [bx+8]" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],ax" "mov [bx+20],dx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];

void d_u32r(void *p);
#pragma aux d_u32r = "mov eax,[bx]" "mov edx,[bx+4]" "mov ecx,[bx+8]" \
    "push word ptr [bx+12]" "popf" "div ecx" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],eax" "mov [bx+20],edx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];
void d_s32r(void *p);
#pragma aux d_s32r = "mov eax,[bx]" "mov edx,[bx+4]" "mov ecx,[bx+8]" \
    "push word ptr [bx+12]" "popf" "idiv ecx" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],eax" "mov [bx+20],edx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];
void d_u32m(void *p);
#pragma aux d_u32m = "mov eax,[bx]" "mov edx,[bx+4]" \
    "push word ptr [bx+12]" "popf" "div dword ptr [bx+8]" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],eax" "mov [bx+20],edx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];
void d_s32m(void *p);
#pragma aux d_s32m = "mov eax,[bx]" "mov edx,[bx+4]" \
    "push word ptr [bx+12]" "popf" "idiv dword ptr [bx+8]" "pushf" "pop cx" \
    TAIL_MAGIC "mov [bx+16],eax" "mov [bx+20],edx" "mov [bx+24],cx" \
    parm [bx] modify [ax bx cx dx];

typedef void (*dfn_t)(void *);
#define WRAPD(N) static void w_##N(void *p) { N(p); }
WRAPD(d_u8r)  WRAPD(d_s8r)  WRAPD(d_u8m)  WRAPD(d_s8m)
WRAPD(d_u16r) WRAPD(d_s16r) WRAPD(d_u16m) WRAPD(d_s16m)
WRAPD(d_u32r) WRAPD(d_s32r) WRAPD(d_u32m) WRAPD(d_s32m)

#define F_ALL 0x08D5u        /* CF PF AF ZF SF OF */

/* 폼 하나 — 함수 · 이름 · 폭 · 부호 · ★ISR 이 건너뛸 바이트 수 */
struct form { dfn_t fn; const char *tag; unsigned int w, sgn, ilen; };
static const struct form FORMS[12] = {
    { w_d_u8r,  "div  r8 ", 1, 0, 2 },  { w_d_s8r,  "idiv r8 ", 1, 1, 2 },
    { w_d_u8m,  "div  m8 ", 1, 0, 3 },  { w_d_s8m,  "idiv m8 ", 1, 1, 3 },
    { w_d_u16r, "div  r16", 2, 0, 2 },  { w_d_s16r, "idiv r16", 2, 1, 2 },
    { w_d_u16m, "div  m16", 2, 0, 3 },  { w_d_s16m, "idiv m16", 2, 1, 3 },
    { w_d_u32r, "div  r32", 4, 0, 3 },  { w_d_s32r, "idiv r32", 4, 1, 3 },
    { w_d_u32m, "div  m32", 4, 0, 4 },  { w_d_s32m, "idiv m32", 4, 1, 4 },
};

/* 피제수·제수 표본.  ★넘치는 쌍과 안 넘치는 쌍이 **둘 다** 있어야 거절 규칙이
 *   실제로 재진다 — 제수 0 · 몫 넘침 · 경계 바로 아래. */
static const unsigned long LO[8] = {
    0x00000000UL, 0x00000001UL, 0x0000FFFFUL, 0x12345678UL,
    0x80000000UL, 0xFFFFFFFFUL, 0x00007FFFUL, 0xABCD1234UL
};
static const unsigned long HI[6] = {
    0x00000000UL, 0x00000001UL, 0x00000002UL,
    0x0000FFFFUL, 0x80000000UL, 0xFFFFFFFFUL
};
static const unsigned long DV[7] = {
    0x00000000UL,                       /* ★제수 0 — 반드시 거절 */
    0x00000001UL, 0x00000002UL, 0x0000007FUL,
    0x000000FFUL, 0x00001234UL, 0xFFFFFFFFUL
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    h = (h ^ (v & 0xFFFFUL)) * 16777619UL;
    return (h ^ ((v >> 16) & 0xFFFFUL)) * 16777619UL;
}

static void run(const struct form *f)
{
    unsigned long hval = 2166136261UL, hflg = 2166136261UL;
    unsigned long nde = 0, nok = 0;
    int li, hi_, di, si;
    g_ilen = f->ilen;
    for (li = 0; li < 8; li++)
      for (hi_ = 0; hi_ < 6; hi_++)
        for (di = 0; di < 7; di++)
          for (si = 0; si < 2; si++) {
            unsigned long q, r, fl;
            g_dc[0] = LO[li]; g_dc[1] = HI[hi_]; g_dc[2] = DV[di];
            g_dc[3] = si ? 0x0203UL : 0x0202UL;
            g_dc[4] = 0; g_dc[5] = 0; g_dc[6] = 0; g_dc[7] = 0;
            g_de = 0;
            f->fn((void *)g_dc);
            if (g_dc[7] != 0xA5A5UL) {           /* ★건너뛰기가 틀렸다 */
                log_str("[divsem] "); log_str(f->tag);
                log_str(" MAGIC-FAIL"); log_nl();
                return;
            }
            q = g_dc[4]; r = g_dc[5]; fl = g_dc[6] & F_ALL;
            if (f->w == 1) { r = (q >> 8) & 0xFFUL; q &= 0xFFUL; }
            else if (f->w == 2) { q &= 0xFFFFUL; r &= 0xFFFFUL; }
            if (g_de) { nde++; }
            else      { nok++; }
            /* ★거절한 판은 «몫/나머지» 가 아니라 **안 바뀌었나** 를 잰다 — 그게
             *   이 부류의 계약이다.  폴트 뒤의 자리 값이 곧 그 관측이다. */
            hval = h_(hval, g_de ? 1UL : 0UL);
            hval = h_(hval, q); hval = h_(hval, r);
            hflg = h_(hflg, g_de ? 1UL : 0UL);
            hflg = h_(hflg, q); hflg = h_(hflg, r); hflg = h_(hflg, fl);
          }
    log_str("[divsem] "); log_str(f->tag);
    log_str(" val="); log_hex32(hval);
    log_str(" flg="); log_hex32(hflg);
    log_str(" de=");  log_dec((unsigned int)nde);
    log_str(" ok=");  log_dec((unsigned int)nok); log_nl();
}

void main(void)
{
    int i;
    irq_off();
    install_de();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[divsem] begin"); log_nl();
    for (i = 0; i < 12; i++) run(&FORMS[i]);
    log_str("[divsem] end"); log_nl();
    restore_de();
    halt_guest();
}
