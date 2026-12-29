/* tools/tests/cpu/real/dshsem.c
 *
 * §dshift-sem — SHLD/SHRD 의 «글로 쓴 의미론» 을 맞댄다.
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *
 * 판정은 체크섬 **둘**이고 «비교 대상이 다르다»:
 *   def=  ★규격이 **정의한** 것만.
 *           · 마스킹된 카운트 0 → 값도 플래그도 안 바뀐다 (여섯 비트 전부 정의)
 *           · CF/SF/ZF/PF 는 언제나 정의.  AF 는 언제나 미정의
 *           · OF 는 마스킹된 카운트가 1 일 때만 정의
 *           · ★폭 2 에서 마스킹된 카운트 > 16 → **결과 자체가 미정의** (SDM).
 *             그 칸은 def 에서 통째로 뺀다
 *   all=  전 플래그 + 전 결과 (미정의 영역 포함).  SEM 판정은 줄을 통째로 대조하므로
 *         이것도 실리콘과 같아야 통과한다 — def 만 갈리면 정의된 규칙의 결함, all 만
 *         갈리면 미정의 영역의 무늬 차이다.  ★def 를 따로 찍는 까닭이 그 구분이다.
 *         폭 2 의 n>16 갈래는 **여기서만** 재진다.
 *
 * ★축 커버리지의 «구멍» 을 정직하게 적는다: 폭 4 의 MEM 목적지는 **imm 카운트만**
 *   돈다.  16비트 실모드에서 포인터로 쓸 수 있는 레지스터(bx/si/di/bp)를 원천·씨앗·
 *   카운트가 이미 다 쓰기 때문이다.  CL 폼과 MEM 폼이 **갈리는 것은 헬퍼 선택뿐**
 *   이고 그 둘은 폭 2 에서 함께 태워진다.
 *
 * Build:  make build/tests/dshsem.com && tools/build-testcpu-fixture.sh dshsem
 * Run:    experiments/ini/cpu/dshiftsem-rm.ini
 */
#include "test_lib.h"

/* ── 폭 2 · REG 목적지 · CL 카운트 ─────────────────────────────────────────── */
unsigned long shld16(unsigned int d, unsigned int s, unsigned int n, unsigned int sd);
#pragma aux shld16 = "mov cl,bl" "push dx" "popf" "shld ax,si,cl" "pushf" "pop dx" \
    parm [ax] [si] [bx] [dx] value [dx ax] modify [ax bx cx dx si];
unsigned long shrd16(unsigned int d, unsigned int s, unsigned int n, unsigned int sd);
#pragma aux shrd16 = "mov cl,bl" "push dx" "popf" "shrd ax,si,cl" "pushf" "pop dx" \
    parm [ax] [si] [bx] [dx] value [dx ax] modify [ax bx cx dx si];

/* ── 폭 2 · MEM 목적지 · CL 카운트 ─────────────────────────────────────────── */
unsigned long shld16m(void *p, unsigned int s, unsigned int n, unsigned int sd);
#pragma aux shld16m = "mov cl,bl" "push dx" "popf" "shld word ptr [di],si,cl" \
    "pushf" "pop dx" "mov ax,[di]" \
    parm [di] [si] [bx] [dx] value [dx ax] modify [ax bx cx dx si di];
unsigned long shrd16m(void *p, unsigned int s, unsigned int n, unsigned int sd);
#pragma aux shrd16m = "mov cl,bl" "push dx" "popf" "shrd word ptr [di],si,cl" \
    "pushf" "pop dx" "mov ax,[di]" \
    parm [di] [si] [bx] [dx] value [dx ax] modify [ax bx cx dx si di];

/* ── 폭 2 · imm8 카운트 — ★즉치는 «코드 안의 값» 이라 카운트마다 함수가 하나다.
 *    대표 둘: 1(OF 가 정의되는 유일한 칸) · 17(폭 2 의 «잇댄» 갈래). ───────── */
unsigned long shld16i1(unsigned int d, unsigned int s, unsigned int sd);
#pragma aux shld16i1 = "push dx" "popf" "shld ax,si,1" "pushf" "pop dx" \
    parm [ax] [si] [dx] value [dx ax] modify [ax dx si];
unsigned long shld16i17(unsigned int d, unsigned int s, unsigned int sd);
#pragma aux shld16i17 = "push dx" "popf" "shld ax,si,17" "pushf" "pop dx" \
    parm [ax] [si] [dx] value [dx ax] modify [ax dx si];
unsigned long shrd16i1(unsigned int d, unsigned int s, unsigned int sd);
#pragma aux shrd16i1 = "push dx" "popf" "shrd ax,si,1" "pushf" "pop dx" \
    parm [ax] [si] [dx] value [dx ax] modify [ax dx si];
unsigned long shrd16i17(unsigned int d, unsigned int s, unsigned int sd);
#pragma aux shrd16i17 = "push dx" "popf" "shrd ax,si,17" "pushf" "pop dx" \
    parm [ax] [si] [dx] value [dx ax] modify [ax dx si];
unsigned long shld16mi7(void *p, unsigned int s, unsigned int sd);
#pragma aux shld16mi7 = "push dx" "popf" "shld word ptr [di],si,7" \
    "pushf" "pop dx" "mov ax,[di]" \
    parm [di] [si] [dx] value [dx ax] modify [ax dx si di];
unsigned long shrd16mi7(void *p, unsigned int s, unsigned int sd);
#pragma aux shrd16mi7 = "push dx" "popf" "shrd word ptr [di],si,7" \
    "pushf" "pop dx" "mov ax,[di]" \
    parm [di] [si] [dx] value [dx ax] modify [ax dx si di];

/* ── 폭 4 — ★48비트를 못 돌려주므로 «결과 함수와 플래그 함수» 로 나눈다
 *    (imulsem 의 관용구).  16비트 타겟이라 확장 레지스터 «이름» 을 인수 표기에
 *    못 쓴다 — DX:AX / CX:BX 로 받아 명령 안에서 붙인다. ────────────────────── */
#define D32_COMPOSE  "shl edx,16" "and eax,0FFFFh" "or eax,edx"
#define S32_COMPOSE  "shl ecx,16" "and ebx,0FFFFh" "or ebx,ecx"
#define R32_SPLIT    "mov edx,eax" "shr edx,16"

unsigned long shld32r(unsigned long d, unsigned long s, unsigned int n, unsigned int sd);
#pragma aux shld32r = D32_COMPOSE S32_COMPOSE "mov cx,di" "push si" "popf" \
    "shld eax,ebx,cl" R32_SPLIT \
    parm [ax dx] [bx cx] [di] [si] value [ax dx] modify [ax bx cx dx si di];
unsigned int  shld32f(unsigned long d, unsigned long s, unsigned int n, unsigned int sd);
#pragma aux shld32f = D32_COMPOSE S32_COMPOSE "mov cx,di" "push si" "popf" \
    "shld eax,ebx,cl" "pushf" "pop ax" \
    parm [ax dx] [bx cx] [di] [si] value [ax] modify [ax bx cx dx si di];
unsigned long shrd32r(unsigned long d, unsigned long s, unsigned int n, unsigned int sd);
#pragma aux shrd32r = D32_COMPOSE S32_COMPOSE "mov cx,di" "push si" "popf" \
    "shrd eax,ebx,cl" R32_SPLIT \
    parm [ax dx] [bx cx] [di] [si] value [ax dx] modify [ax bx cx dx si di];
unsigned int  shrd32f(unsigned long d, unsigned long s, unsigned int n, unsigned int sd);
#pragma aux shrd32f = D32_COMPOSE S32_COMPOSE "mov cx,di" "push si" "popf" \
    "shrd eax,ebx,cl" "pushf" "pop ax" \
    parm [ax dx] [bx cx] [di] [si] value [ax] modify [ax bx cx dx si di];

/* 폭 4 · MEM 목적지 · imm 카운트 (위 머리말의 «구멍» 을 그대로 적은 자리). */
unsigned long shld32mr(void *p, unsigned long s, unsigned int sd);
#pragma aux shld32mr = S32_COMPOSE "push si" "popf" \
    "shld dword ptr [di],ebx,13" "mov eax,[di]" R32_SPLIT \
    parm [di] [bx cx] [si] value [ax dx] modify [ax bx cx dx si di];
unsigned int  shld32mf(void *p, unsigned long s, unsigned int sd);
#pragma aux shld32mf = S32_COMPOSE "push si" "popf" \
    "shld dword ptr [di],ebx,13" "pushf" "pop ax" \
    parm [di] [bx cx] [si] value [ax] modify [ax bx cx dx si di];
unsigned long shrd32mr(void *p, unsigned long s, unsigned int sd);
#pragma aux shrd32mr = S32_COMPOSE "push si" "popf" \
    "shrd dword ptr [di],ebx,13" "mov eax,[di]" R32_SPLIT \
    parm [di] [bx cx] [si] value [ax dx] modify [ax bx cx dx si di];
unsigned int  shrd32mf(void *p, unsigned long s, unsigned int sd);
#pragma aux shrd32mf = S32_COMPOSE "push si" "popf" \
    "shrd dword ptr [di],ebx,13" "pushf" "pop ax" \
    parm [di] [bx cx] [si] value [ax] modify [ax bx cx dx si di];

#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
#define F_ALL (F_CF|F_PF|F_AF|F_ZF|F_SF|F_OF)

static const unsigned int V16[8] = {
    0x0000u, 0x0001u, 0x8000u, 0xFFFFu, 0xAAAAu, 0x5555u, 0x3C3Cu, 0x8001u
};
static const unsigned long V32[6] = {
    0x00000000UL, 0x00000001UL, 0x80000000UL, 0xFFFFFFFFUL,
    0xAAAA5555UL, 0x12345678UL
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    h = (h ^ (v & 0xFFFFu)) * 16777619UL;
    return (h ^ ((v >> 16) & 0xFFFFu)) * 16777619UL;
}

/* 규격이 «정의한» 플래그 — 카운트가 정한다 (shiftsem 의 defmask 와 같은 자리). */
static unsigned int defmask(unsigned int n)
{
    unsigned int mn = n & 0x1Fu;
    if (mn == 0u) return F_ALL;                 /* 아무것도 안 바뀐다 */
    return (unsigned int)(F_CF | F_PF | F_ZF | F_SF | ((mn == 1u) ? F_OF : 0u));
}

/* ── 폭 2 · CL — 카운트를 0..33 전부 돈다 ─────────────────────────────────── */
typedef unsigned long (*f16_t)(unsigned int, unsigned int, unsigned int, unsigned int);
#define W16(N) static unsigned long w_##N(unsigned int d, unsigned int s, \
            unsigned int n, unsigned int sd) { return N(d, s, n, sd); }
W16(shld16) W16(shrd16)

static unsigned int membuf;

static unsigned long w_shld16m(unsigned int d, unsigned int s,
                               unsigned int n, unsigned int sd)
{ membuf = d; return shld16m(&membuf, s, n, sd); }
static unsigned long w_shrd16m(unsigned int d, unsigned int s,
                               unsigned int n, unsigned int sd)
{ membuf = d; return shrd16m(&membuf, s, n, sd); }

static void run16(const char *tag, f16_t fn)
{
    unsigned long hall = 2166136261UL, hdef = 2166136261UL;
    int di_, si_, sd_; unsigned int n;
    for (di_ = 0; di_ < 8; di_++)
      for (si_ = 0; si_ < 8; si_++)
        for (sd_ = 0; sd_ < 2; sd_++) {
            unsigned int seed = sd_ ? 0x0203u : 0x0202u;
            for (n = 0; n < 34u; n++) {
                unsigned long r = fn(V16[di_], V16[si_], n, seed);
                unsigned int res = (unsigned int)r;
                unsigned int fl  = (unsigned int)(r >> 16) & F_ALL;
                hall = h_(hall, res); hall = h_(hall, fl);
                /* ★폭 2 에서 마스킹 카운트 > 16 은 **결과가 미정의**다 (SDM) —
                 *   그 칸은 def 에서 통째로 뺀다 (all 에는 남는다). */
                if ((n & 0x1Fu) <= 16u) {
                    hdef = h_(hdef, res);
                    hdef = h_(hdef, fl & defmask(n));
                }
            }
        }
    log_str("[dshsem] "); log_str(tag);
    log_str(" all="); log_hex32(hall);
    log_str(" def="); log_hex32(hdef); log_nl();
}

/* ── 폭 2 · imm — 카운트가 코드에 구워져 있다 (폼마다 한 값) ───────────────── */
typedef unsigned long (*i16_t)(unsigned int, unsigned int, unsigned int);
#define I16(N) static unsigned long w_##N(unsigned int d, unsigned int s, \
            unsigned int sd) { return N(d, s, sd); }
I16(shld16i1) I16(shld16i17) I16(shrd16i1) I16(shrd16i17)
static unsigned long w_shld16mi7(unsigned int d, unsigned int s, unsigned int sd)
{ membuf = d; return shld16mi7(&membuf, s, sd); }
static unsigned long w_shrd16mi7(unsigned int d, unsigned int s, unsigned int sd)
{ membuf = d; return shrd16mi7(&membuf, s, sd); }

static void run16i(const char *tag, i16_t fn, unsigned int n)
{
    unsigned long hall = 2166136261UL, hdef = 2166136261UL;
    int di_, si_, sd_;
    for (di_ = 0; di_ < 8; di_++)
      for (si_ = 0; si_ < 8; si_++)
        for (sd_ = 0; sd_ < 2; sd_++) {
            unsigned int seed = sd_ ? 0x0203u : 0x0202u;
            unsigned long r = fn(V16[di_], V16[si_], seed);
            unsigned int res = (unsigned int)r;
            unsigned int fl  = (unsigned int)(r >> 16) & F_ALL;
            hall = h_(hall, res); hall = h_(hall, fl);
            if ((n & 0x1Fu) <= 16u) {
                hdef = h_(hdef, res);
                hdef = h_(hdef, fl & defmask(n));
            }
        }
    log_str("[dshsem] "); log_str(tag);
    log_str(" all="); log_hex32(hall);
    log_str(" def="); log_hex32(hdef); log_nl();
}

/* ── 폭 4 · CL — 결과와 플래그를 따로 부른다 ──────────────────────────────── */
typedef unsigned long (*r32_t)(unsigned long, unsigned long, unsigned int, unsigned int);
typedef unsigned int  (*f32_t)(unsigned long, unsigned long, unsigned int, unsigned int);
/* ★`#pragma aux` 는 «인라인 시퀀스» 라 주소를 못 준다 — 함수 포인터로 부르려면
 *   진짜 함수로 한 겹 싸야 한다 (shiftsem·imulsem 과 같은 이유). */
#define WR32(N) static unsigned long w_##N(unsigned long d, unsigned long s, \
            unsigned int n, unsigned int sd) { return N(d, s, n, sd); }
#define WF32(N) static unsigned int  w_##N(unsigned long d, unsigned long s, \
            unsigned int n, unsigned int sd) { return N(d, s, n, sd); }
WR32(shld32r) WR32(shrd32r)
WF32(shld32f) WF32(shrd32f)

static void run32(const char *tag, r32_t rf, f32_t ff)
{
    unsigned long hall = 2166136261UL, hdef = 2166136261UL;
    int di_, si_, sd_; unsigned int n;
    for (di_ = 0; di_ < 6; di_++)
      for (si_ = 0; si_ < 6; si_++)
        for (sd_ = 0; sd_ < 2; sd_++) {
            unsigned int seed = sd_ ? 0x0203u : 0x0202u;
            for (n = 0; n < 34u; n++) {
                unsigned long res = rf(V32[di_], V32[si_], n, seed);
                unsigned int  fl  = ff(V32[di_], V32[si_], n, seed) & F_ALL;
                hall = h_(hall, res); hall = h_(hall, fl);
                hdef = h_(hdef, res);            /* 폭 4 는 카운트 마스크가 폭이다 */
                hdef = h_(hdef, fl & defmask(n));
            }
        }
    log_str("[dshsem] "); log_str(tag);
    log_str(" all="); log_hex32(hall);
    log_str(" def="); log_hex32(hdef); log_nl();
}

/* 폭 4 · MEM · imm=13 */
static unsigned long mem32;
typedef unsigned long (*mr32_t)(void *, unsigned long, unsigned int);
typedef unsigned int  (*mf32_t)(void *, unsigned long, unsigned int);
#define WMR32(N) static unsigned long w_##N(void *p, unsigned long s, \
            unsigned int sd) { return N(p, s, sd); }
#define WMF32(N) static unsigned int  w_##N(void *p, unsigned long s, \
            unsigned int sd) { return N(p, s, sd); }
WMR32(shld32mr) WMR32(shrd32mr)
WMF32(shld32mf) WMF32(shrd32mf)

static void run32m(const char *tag, mr32_t rf, mf32_t ff)
{
    unsigned long hall = 2166136261UL, hdef = 2166136261UL;
    int di_, si_, sd_;
    for (di_ = 0; di_ < 6; di_++)
      for (si_ = 0; si_ < 6; si_++)
        for (sd_ = 0; sd_ < 2; sd_++) {
            unsigned int seed = sd_ ? 0x0203u : 0x0202u;
            unsigned long res, fl;
            mem32 = V32[di_]; res = rf(&mem32, V32[si_], seed);
            mem32 = V32[di_]; fl  = ff(&mem32, V32[si_], seed) & F_ALL;
            hall = h_(hall, res); hall = h_(hall, fl);
            hdef = h_(hdef, res); hdef = h_(hdef, fl & defmask(13u));
        }
    log_str("[dshsem] "); log_str(tag);
    log_str(" all="); log_hex32(hall);
    log_str(" def="); log_hex32(hdef); log_nl();
}

void main(void)
{
    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[dshsem] begin"); log_nl();
    run16("shld16 r,cl ", w_shld16);
    run16("shrd16 r,cl ", w_shrd16);
    run16("shld16 m,cl ", w_shld16m);
    run16("shrd16 m,cl ", w_shrd16m);
    run16i("shld16 r,i1 ", w_shld16i1,  1u);
    run16i("shrd16 r,i1 ", w_shrd16i1,  1u);
    run16i("shld16 r,i17", w_shld16i17, 17u);
    run16i("shrd16 r,i17", w_shrd16i17, 17u);
    run16i("shld16 m,i7 ", w_shld16mi7, 7u);
    run16i("shrd16 m,i7 ", w_shrd16mi7, 7u);
    run32("shld32 r,cl ", w_shld32r, w_shld32f);
    run32("shrd32 r,cl ", w_shrd32r, w_shrd32f);
    run32m("shld32 m,i13", w_shld32mr, w_shld32mf);
    run32m("shrd32 m,i13", w_shrd32mr, w_shrd32mf);
    log_str("[dshsem] end"); log_nl();
    halt_guest();
}
