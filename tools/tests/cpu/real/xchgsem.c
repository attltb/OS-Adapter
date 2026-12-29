/* tools/tests/cpu/real/xchgsem.c
 *
 * §xchg-sem — XCHG 의 «글로 쓴 의미론» 을 실리콘과 맞댄다.
 *
 * 두 자리를 맞바꾸는 일 — 특히 두 자리가 겹칠 때와 메모리 목적지일 때의 순서 —
 * 는 우리 번역의 몫이다.  이 시험이 그 번역을 실리콘과 맞댄다.
 *
 * ★축 — 같은 .COM 을 두 레그에서 돌려 자기 줄을 통째로 대조한다
 *   (tools/testcpu-pivot-campaign.sh 의 SEM 판정):
 *   골든 레그 → HV 가 게스트 명령을 직접 실행 = **실리콘**   (정본)
 *   JIT 레그  → JIT 이 번역한 코드 = **우리 번역**
 *
 * ★★★**겹치는 자리가 이 셰이프의 함정이다.**  `XCHG AL, AH` 는 두 자리가 **같은
 *   레지스터**(EAX)의 다른 부분이다.  「둘을 다 읽은 뒤 쓴다」를 안 지키면 둘째
 *   읽기가 이미 덮인 값을 본다 — 그리고 **쓰기도 겹친다**: 부분 폭 쓰기가 서로를
 *   건드리면 안 된다.  일반 폼(다른 레지스터)만 재면 그 부류가 통째로 안 잡힌다.
 *
 * ★XCHG 는 플래그를 하나도 안 낸다 — 씨앗 플래그가 그대로 돌아오는지가 그 검산이다.
 *
 * Build:  make build/tests/xchgsem.com && tools/build-testcpu-fixture.sh xchgsem
 * Run:    experiments/ini/cpu/xchgsem-rm.ini
 */
#include "test_lib.h"

/* ── 서로 «다른» 레지스터 — 일반 폼 ─────────────────────────────────────── */
unsigned long x16_axbx(unsigned int a, unsigned int b);
#pragma aux x16_axbx = "xchg ax, bx" parm [ax] [bx] value [ax bx] modify [ax bx];
unsigned long x16_bxcx(unsigned int a, unsigned int b);
#pragma aux x16_bxcx = "xchg bx, cx" parm [bx] [cx] value [bx cx] modify [bx cx];
unsigned long x8_blcl(unsigned int a, unsigned int b);
#pragma aux x8_blcl = "xchg bl, cl" parm [bx] [cx] value [bx cx] modify [bx cx];

/* ── ★**겹치는 자리** — 두 피연산자가 같은 레지스터의 다른 부분이다 ────────── */
unsigned int x8_alah(unsigned int a);
#pragma aux x8_alah = "xchg al, ah" parm [ax] value [ax] modify [ax];
unsigned int x8_blbh(unsigned int a);
#pragma aux x8_blbh = "xchg bl, bh" parm [bx] value [bx] modify [bx];

/* ── ★**자기 자신** — 두 자리가 완전히 같다 (87 DB) ────────────────────────── */
unsigned int x16_bxbx(unsigned int a);
#pragma aux x16_bxbx = "xchg bx, bx" parm [bx] value [bx] modify [bx];

/* ── 32비트 폼 ────────────────────────────────────────────────────────────── */
unsigned long x32_eaxebx(unsigned long a, unsigned long b);
#pragma aux x32_eaxebx = "shl edx, 16" "and eax, 0FFFFh" "or eax, edx" \
    "shl ecx, 16" "and ebx, 0FFFFh" "or ebx, ecx" \
    "xchg eax, ebx" \
    "mov edx, eax" "shr edx, 16" \
    parm [ax dx] [bx cx] value [ax dx] modify [ax bx cx dx];

/* ── ★**메모리 목적지** — 축의 나머지 절반 ─────────────────────────────────
 *
 * ★`xchg [bx], cx` 는 일반 폼이고, `xchg [bx], bh` 는 **레지스터 피연산자가 EA 의
 *   base 안에 산다**.  정본이 그 순서를 못박은 이유가 그것이다 (레지스터를 먼저
 *   쓰면 base 가 오염돼 store 가 **틀린 주소**로 간다 — Win3.1 KRNL386 크래시).
 *   일반 폼만 재면 그 부류가 통째로 안 잡힌다. */
unsigned long xm_16(void *p, unsigned int b);
#pragma aux xm_16 = "xchg [bx], cx" "mov ax, [bx]" \
    parm [bx] [cx] value [ax cx] modify [ax bx cx];
unsigned long xm_8(void *p, unsigned int b);
#pragma aux xm_8 = "xchg [bx], cl" "mov al, [bx]" "mov ah, 0" \
    parm [bx] [cx] value [ax cx] modify [ax bx cx];

/* ★★자기 base 를 건드리는 폼 — 반환은 **최종 BX** 이고, 메모리는 C 쪽에서 읽는다.
 *   (XCHG 뒤 `[bx]` 를 읽으면 이미 다른 주소다 — 그 자체가 이 폼의 사실이다.) */
unsigned int xm_self(void *p);
#pragma aux xm_self = "xchg [bx], bh" "mov ax, bx" parm [bx] value [ax] modify [ax bx];

static unsigned int mbuf_[8];

/* ── 플래그 — 「하나도 안 낸다」의 검산 ──────────────────────────────────── */
unsigned int x16_fl(unsigned int a, unsigned int sd);
#pragma aux x16_fl = "push dx" "popf" "xchg ax, bx" "pushf" "pop ax" \
    parm [ax] [dx] value [ax] modify [ax bx dx];
unsigned int x8_alah_fl(unsigned int a, unsigned int sd);
#pragma aux x8_alah_fl = "push dx" "popf" "xchg al, ah" "pushf" "pop ax" \
    parm [ax] [dx] value [ax] modify [ax dx];

#define F_ALL 0x08D5u

static const unsigned int V16[10] = {
    0x0000u, 0x0001u, 0x1234u, 0xFFFFu, 0xAA55u, 0x00FFu, 0xFF00u,
    0x8000u, 0x7FFFu, 0xC3A5u
};
static const unsigned long V32[6] = {
    0x00000000UL, 0x00000001UL, 0x12345678UL, 0xFFFFFFFFUL,
    0xDEADBEEFUL, 0xAA55AA55UL
};

static unsigned long h_(unsigned long h, unsigned long v)
{
    return (h ^ v) * 16777619UL;
}

void main(void)
{
    unsigned long h;
    int i, j;

    irq_off();
    testcpu_arm();                      /* ★BREAK 로 오라클 모드(JIT 레그)를 무장 — test_lib.h */
    log_str("[xchgsem] begin"); log_nl();

    /* 서로 다른 레지스터 — 값 쌍을 다 지난다. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++) h = h_(h, x16_axbx(V16[i], V16[j]));
    log_str("[xchgsem] ax,bx  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++) h = h_(h, x16_bxcx(V16[i], V16[j]));
    log_str("[xchgsem] bx,cx  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++) h = h_(h, x8_blcl(V16[i], V16[j]));
    log_str("[xchgsem] bl,cl  def="); log_hex32(h); log_nl();

    /* ★겹치는 자리 — 같은 레지스터의 두 부분. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++) h = h_(h, (unsigned long)x8_alah(V16[i]));
    log_str("[xchgsem] al,ah  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 10; i++) h = h_(h, (unsigned long)x8_blbh(V16[i]));
    log_str("[xchgsem] bl,bh  def="); log_hex32(h); log_nl();

    /* ★자기 자신 — 두 자리가 완전히 같다. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++) h = h_(h, (unsigned long)x16_bxbx(V16[i]));
    log_str("[xchgsem] bx,bx  def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 6; i++)
        for (j = 0; j < 6; j++) h = h_(h, x32_eaxebx(V32[i], V32[j]));
    log_str("[xchgsem] eax,ebx def="); log_hex32(h); log_nl();

    /* ★메모리 목적지 — 일반 폼. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++) {
            mbuf_[0] = V16[i];
            h = h_(h, xm_16(&mbuf_[0], V16[j]));
            h = h_(h, (unsigned long)mbuf_[0]);
        }
    log_str("[xchgsem] [m],cx def="); log_hex32(h); log_nl();

    h = 2166136261UL;
    for (i = 0; i < 10; i++)
        for (j = 0; j < 10; j++) {
            mbuf_[0] = V16[i];
            h = h_(h, xm_8(&mbuf_[0], V16[j]));
            h = h_(h, (unsigned long)mbuf_[0]);
        }
    log_str("[xchgsem] [m],cl def="); log_hex32(h); log_nl();

    /* ★★레지스터가 EA base 안에 사는 폼 — 순서를 어기면 store 가 틀린 주소로 간다. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++) {
        mbuf_[0] = V16[i];
        h = h_(h, (unsigned long)xm_self(&mbuf_[0]));
        h = h_(h, (unsigned long)mbuf_[0]);
    }
    log_str("[xchgsem] [m],bh def="); log_hex32(h); log_nl();

    /* 플래그 — 씨앗이 그대로 돌아와야 한다. */
    h = 2166136261UL;
    for (i = 0; i < 10; i++) {
        h = h_(h, (unsigned long)(x16_fl(V16[i], 0x0202u) & F_ALL));
        h = h_(h, (unsigned long)(x16_fl(V16[i], 0x0AD7u) & F_ALL));
        h = h_(h, (unsigned long)(x8_alah_fl(V16[i], 0x0202u) & F_ALL));
        h = h_(h, (unsigned long)(x8_alah_fl(V16[i], 0x0AD7u) & F_ALL));
    }
    log_str("[xchgsem] flags  def="); log_hex32(h); log_nl();

    log_str("[xchgsem] end"); log_nl();
    halt_guest();
}
