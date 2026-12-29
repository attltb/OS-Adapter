/*
 * jit_bridge_test.c — 스텐실 «브릿지» 전용 단위 검증기 (M2).
 *
 * ★왜 전용인가.  브릿지는 거의 모든 스텐실 쌍 사이에 들어가는 «엄청나게 핫한»
 * 코드인데, 기존 오라클이 **구조적으로 못 본다**: SWEEP(markverify)은 블록을
 * 1 명령으로 강제하므로(jit.c `max_insn`) 스텐실2 가 없고 따라서 브릿지가 존재할
 * 수 없다.  남는 건 HYPERVISOR 빌드의 CKSUM 뿐이고 그건 느리고 간접적이다.
 *
 * ★열거 축은 «명령 조합» 이 아니라 «상태 차» 다.  브릿지는 순수 함수
 * `(before, after) → 바이트열` 이라 명령이 무엇이었는지는 안 들어간다.  명령 쌍을
 * 열거하면 같은 상태 차를 여러 번 재고 정작 드문 상태 차는 안 나온다.
 *
 * ★★그리고 브릿지에는 «절대» 오라클이 있다 — 비교가 아니라.  브릿지는 계산이
 * 아니라 «데이터 이동» 이므로, 정답을 두 서술자만으로 계산할 수 있다:
 *   · 게스트 슬롯마다 서로 다른 센티넬을 심고
 *   · 더티인 슬롯은 «메모리를 낡게» 만들어 두고 (플러시 누락이 보이게)
 *   · 브릿지를 실기 CPU 에서 돌린 뒤
 *   · 값이 안 변했는가 · after 가 말한 자리에 있는가 · 메모리가 최신인가 를 본다
 *
 * ★조합에서만 터지는 고전적 구멍이 «순열 사이클» 이다 (A→B 이면서 B→A).  순진한
 * mov 열은 정확히 거기서만, 그리고 반드시 값을 뭉갠다.  그래서 구조화 케이스에
 * 2-사이클·3-사이클을 명시적으로 넣는다.
 *
 * 지금 단계(1+2)는 **순진한 브릿지**(전부 플러시 → 전부 재로드)까지다 — 사이클이
 * 원리적으로 불가능해 «명백히 옳고», 하니스를 정본 축에서 먼저 완주시키는 것이
 * 목적이다 (feedback_validate_the_harness_on_the_reference_axis_first).
 * 최적화된 브릿지는 **같은 하니스가 게이트**한다.
 *
 * 게스트 없음 / KVM 없음.  리포 루트에서:
 *   cc -O2 -Wall -Wextra -I src src/guest/cpu/x86/jit/jit_bridge_test.c -o /tmp/jbt && /tmp/jbt
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <sys/mman.h>

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int8_t    INT8;
typedef uintptr_t UINTN;
typedef int       BOOLEAN;
#define TRUE 1
#define FALSE 0

#define JIT_RA_CENSUS_OFF 1          /* L0 계측 훅 없이 쓴다 */
#include "jit_emit.h"

/* ── 검증기가 보는 기계 ────────────────────────────────────────────────────
 * RBX 가 이 구조체를 가리킨다(je_prologue 규약).  변위가 INT8 이므로 128B 안에. */
typedef struct {
    UINT64 gpr[8];      /*  0.. 63  게스트 레지스터 파일 */
    UINT64 flags;       /* 64       pushfq 결과를 받아 둘 자리 */
    UINT64 out[4];      /* 72..103  풀 레지스터 덤프 */
} tregs_t;

#define D_GPR(k)   ((INT8)(offsetof(tregs_t, gpr)  + (k) * 8))
#define D_FLAGS    ((INT8) offsetof(tregs_t, flags))
#define D_OUT(i)   ((INT8)(offsetof(tregs_t, out)  + (i) * 8))

/* 할당 풀 — r12..r15.  ★SysV 콜리-세이브라 CALL 을 넘어 살고, 전부 REX.B 가 붙는
 * «균일» 풀이라 레지스터 필드가 길이 불변 구멍이 된다 (배정이 바뀌어도 바이트 길이가 같다). */
#define NPOOL 4
static const UINT8 POOL[NPOOL] = { 12, 13, 14, 15 };

/* ── 잔류 상태 (jitstatics 의 GPR 부분) ───────────────────────────────────── */
typedef struct {
    INT8  host[8];      /* 게스트 슬롯 k 를 들고 있는 호스트 레지스터, -1 = 메모리에만 */
    UINT8 dirty;        /* 비트 k: 호스트 쪽이 메모리보다 «새롭다» */
} ra_state_t;

/* ── 64비트 emit 보조 (jit_emit.h 의 je_load/je_store 는 REX 를 안 붙인다) ── */
static void t_load64(jit_emit_t *e, UINT8 hr, INT8 disp)      /* mov hr, [rbx+disp] */
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2)));
  je_u8(e, 0x8B); je_u8(e, (UINT8)(0x40u | ((hr & 7u) << 3) | 3u)); je_u8(e, (UINT8)disp); }
static void t_store64(jit_emit_t *e, UINT8 hr, INT8 disp)     /* mov [rbx+disp], hr */
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2)));
  je_u8(e, 0x89); je_u8(e, (UINT8)(0x40u | ((hr & 7u) << 3) | 3u)); je_u8(e, (UINT8)disp); }

/* ══════════════════════════════════════════════════════════════════════════
 * 브릿지 ① — 순진한 것.  전부 플러시 → 전부 재로드.
 *
 * ★사이클이 «원리적으로» 불가능하다: 모든 값이 메모리를 경유하므로 두 호스트
 *   레지스터가 서로를 덮을 수 없다.  그래서 명백히 옳고, 하니스의 정본 축이다.
 *   옳지만 느리므로 최적화기가 오기 전의 «프로덕션 폴백» 으로도 쓸 수 있다.
 * 반환값 = 브릿지가 남긴 더티 집합 (여기선 언제나 0 — 전부 메모리와 일치).
 * ══════════════════════════════════════════════════════════════════════════ */
static UINT8 bridge_naive(jit_emit_t *e, const ra_state_t *before, const ra_state_t *after)
{
    for (int k = 0; k < 8; k++)                          /* 플러시 */
        if (before->host[k] >= 0 && (before->dirty & (1u << k)))
            t_store64(e, (UINT8)before->host[k], D_GPR(k));
    for (int k = 0; k < 8; k++)                          /* 재로드 */
        if (after->host[k] >= 0)
            t_load64(e, (UINT8)after->host[k], D_GPR(k));
    return 0;
}

/* ── xchg r64, r64 — 87 /r.  ★플래그를 안 건드린다(사이클 처리에 중요). ───── */
static void t_xchg64(jit_emit_t *e, UINT8 a, UINT8 b)
{ je_u8(e, (UINT8)(0x48u | (((a >> 3) & 1u) << 2) | ((b >> 3) & 1u)));
  je_u8(e, 0x87); je_u8(e, (UINT8)(0xC0u | ((a & 7u) << 3) | (b & 7u))); }
static void t_mov64_fwd(jit_emit_t *e, UINT8 dst, UINT8 src);   /* 아래 정의 */

/* ══════════════════════════════════════════════════════════════════════════
 * 브릿지 ② — 최적화된 것.
 *
 *   ② 플러시  — 더티인데 after 에 «상주하지 않는» 슬롯만.  (순진한 것은 전부 플러시)
 *   ③ 이동    — 레지스터→레지스터 «병렬 이동».  메모리를 안 거친다.
 *   ④ 로드    — after 상주인데 before 에 없던 슬롯만.
 *   ⑤ 더티 계승 — 더티인 채 상주가 유지되면 «더티인 채로 넘긴다»(플러시 안 함).
 *
 * ★③ 이 이 브릿지의 전부다.  이동 그래프는 목적지도 출처도 서로 다르므로
 *   «부분 순열» — 사슬과 사이클로만 이루어진다.
 *   · 사슬: 목적지가 다른 이동의 «출처가 아닌» 것부터 내보내면 안전하다.
 *   · 사이클: 그렇게 못 빼는 것이 남는다.  `xchg` 로 돌린다 — n-사이클에 n-1 개.
 *     ★xchg 는 레지스터-레지스터면 LOCK 이 없고 **플래그를 안 건드린다**.
 *
 * ★순진한 브릿지가 «명백히 옳은» 이유(모든 값이 메모리를 경유)가 여기서 사라진다.
 *   그래서 이 브릿지는 하니스가 게이트한다 — 정본 축이 먼저 완주해 있다.
 * ══════════════════════════════════════════════════════════════════════════ */
static UINT8 bridge_opt(jit_emit_t *e, const ra_state_t *before, const ra_state_t *after)
{
    /* ② 값이 갈 곳이 메모리뿐인 것만 플러시한다 */
    for (int k = 0; k < 8; k++)
        if (before->host[k] >= 0 && (before->dirty & (1u << k)) && after->host[k] < 0)
            t_store64(e, (UINT8)before->host[k], D_GPR(k));

    /* ③ 병렬 이동 — src_of[dst] = 출처 호스트 레지스터 (-1 = 대기 이동 없음) */
    INT8  src_of[16];
    UINT8 is_src[16];
    for (int i = 0; i < 16; i++) { src_of[i] = -1; is_src[i] = 0; }
    for (int k = 0; k < 8; k++) {
        if (before->host[k] < 0 || after->host[k] < 0) continue;
        if (before->host[k] == after->host[k]) continue;      /* 이미 제자리 */
        src_of[(int)after->host[k]] = before->host[k];
        is_src[(int)before->host[k]] = 1;
    }
    for (int progress = 1; progress; ) {                       /* 사슬 먼저 */
        progress = 0;
        for (int d = 0; d < 16; d++) {
            if (src_of[d] < 0 || is_src[d]) continue;          /* d 가 남의 출처면 아직 못 덮는다 */
            t_mov64_fwd(e, (UINT8)d, (UINT8)src_of[d]);
            is_src[(int)src_of[d]] = 0;
            src_of[d] = -1;
            progress = 1;
        }
    }
    for (int start = 0; start < 16; start++) {                 /* 남은 것은 전부 사이클 */
        if (src_of[start] < 0) continue;
        int cur = start;
        while (src_of[cur] != start) {
            int nxt = src_of[cur];
            t_xchg64(e, (UINT8)cur, (UINT8)nxt);
            src_of[cur] = -1;
            cur = nxt;
        }
        src_of[cur] = -1;
    }

    /* ④ 메모리에서 올려야 하는 것 */
    for (int k = 0; k < 8; k++)
        if (before->host[k] < 0 && after->host[k] >= 0)
            t_load64(e, (UINT8)after->host[k], D_GPR(k));

    /* ⑤ 더티인 채 상주가 유지되면 더티를 «넘긴다» — 플러시하지 않는다 */
    UINT8 outdirty = 0;
    for (int k = 0; k < 8; k++)
        if ((before->dirty & (1u << k)) && before->host[k] >= 0 && after->host[k] >= 0)
            outdirty |= (UINT8)(1u << k);
    return outdirty;
}

/* ══════════════════════════════════════════════════════════════════════════
 * ★알려진 «나쁜» 브릿지 셋 — 하니스가 실제로 무는지 증명하기 위한 것.
 *
 * 통과는 「잡을 수 있다」의 증거가 아니다.  아래 셋을 매 실행마다 돌려 **반드시
 * 실패해야** 통과로 친다.  그래야 "PASS" 가 「좋은 브릿지가 옳다」와 「하니스가
 * 살아 있다」를 동시에 뜻한다.
 * ══════════════════════════════════════════════════════════════════════════ */

/* ✗ mov 만 쓰는 «순진한 최적화기» — 메모리를 안 거치고 곧바로 옮긴다.
 * ★순열 사이클에서만, 그리고 반드시 값을 뭉갠다.  사용자가 지목한 바로 그 부류다. */
static void t_mov64(jit_emit_t *e, UINT8 dst, UINT8 src)      /* mov dst, src */
{ je_u8(e, (UINT8)(0x48u | (((src >> 3) & 1u) << 2) | ((dst >> 3) & 1u)));
  je_u8(e, 0x89); je_u8(e, (UINT8)(0xC0u | ((src & 7u) << 3) | (dst & 7u))); }
static void t_mov64_fwd(jit_emit_t *e, UINT8 dst, UINT8 src) { t_mov64(e, dst, src); }

static UINT8 bridge_bad_movonly(jit_emit_t *e, const ra_state_t *before, const ra_state_t *after)
{
    for (int k = 0; k < 8; k++) {
        if (after->host[k] < 0) {
            if (before->host[k] >= 0 && (before->dirty & (1u << k)))
                t_store64(e, (UINT8)before->host[k], D_GPR(k));
            continue;
        }
        if (before->host[k] == after->host[k]) continue;
        if (before->host[k] >= 0) t_mov64(e, (UINT8)after->host[k], (UINT8)before->host[k]);
        else                      t_load64(e, (UINT8)after->host[k], D_GPR(k));
    }
    return 0;
}
/* ✗ 플러시를 빠뜨린다 — 더티 슬롯의 낡은 메모리가 그대로 남는다. */
static UINT8 bridge_bad_noflush(jit_emit_t *e, const ra_state_t *before, const ra_state_t *after)
{
    (void)before;
    for (int k = 0; k < 8; k++)
        if (after->host[k] >= 0) t_load64(e, (UINT8)after->host[k], D_GPR(k));
    return 0;
}
/* ✗ 재로드를 빠뜨린다 — after 배치가 안 선다. */
static UINT8 bridge_bad_noload(jit_emit_t *e, const ra_state_t *before, const ra_state_t *after)
{
    (void)after;
    for (int k = 0; k < 8; k++)
        if (before->host[k] >= 0 && (before->dirty & (1u << k)))
            t_store64(e, (UINT8)before->host[k], D_GPR(k));
    return 0;
}

typedef UINT8 (*bridge_fn)(jit_emit_t *, const ra_state_t *, const ra_state_t *);

/* ── 실행 하니스 ──────────────────────────────────────────────────────────── */
static UINT8 *g_page;
static int    g_fail, g_ran;
static bridge_fn g_bridge = bridge_naive;
static int       g_quiet;          /* 변종 검사 중에는 실패를 «기대» 한다 */

static void t_prologue(jit_emit_t *e)
{   /* push rbx,r12..r15 ; mov rbx,rdi — 풀이 콜리-세이브라 우리가 지켜야 한다 */
    je_u8(e, 0x53);
    je_u8(e, 0x41); je_u8(e, 0x54);  je_u8(e, 0x41); je_u8(e, 0x55);
    je_u8(e, 0x41); je_u8(e, 0x56);  je_u8(e, 0x41); je_u8(e, 0x57);
    je_u8(e, 0x48); je_u8(e, 0x89); je_u8(e, 0xFB);
}
static void t_epilogue(jit_emit_t *e)
{   je_u8(e, 0x41); je_u8(e, 0x5F);  je_u8(e, 0x41); je_u8(e, 0x5E);
    je_u8(e, 0x41); je_u8(e, 0x5D);  je_u8(e, 0x41); je_u8(e, 0x5C);
    je_u8(e, 0x5B); je_u8(e, 0xC3); }

/* 플래그 센티넬 — 브릿지가 플래그를 깨는지 본다(최적화기가 xchg/push 를 쓰면 문제). */
#define FLAG_SEED 0x8D5u                     /* CF PF AF ZF SF OF 를 다 세운 조합 */
static void t_flags_set(jit_emit_t *e)
{ je_movabs(e, JR_RAX, (UINT64)(FLAG_SEED | 2u)); je_u8(e, 0x50); je_u8(e, 0x9D); } /* push rax; popfq */
static void t_flags_get(jit_emit_t *e)
{ je_u8(e, 0x9C); je_u8(e, 0x58); t_store64(e, JR_RAX, D_FLAGS); }                  /* pushfq; pop rax */

static void run(jit_emit_t *e, tregs_t *c)
{
    memcpy(g_page, e->buf, e->len);
    __builtin___clear_cache((char *)g_page, (char *)g_page + e->len);
    ((void (*)(tregs_t *))(void *)g_page)(c);
}

/* ── ★절대 오라클 ────────────────────────────────────────────────────────── */
static void check(const char *name, const ra_state_t *before, const ra_state_t *after)
{
    static UINT8 buf[512];
    jit_emit_t e = { buf, 0, sizeof buf, 0, 0 , 0 };
    tregs_t c;
    UINT64 truth[8];

    /* 슬롯마다 서로 다른 «참값».  더티인 슬롯은 메모리를 낡게 둔다 —
     * 플러시를 빠뜨리면 그 낡은 값이 그대로 남아 즉시 보인다. */
    for (int k = 0; k < 8; k++) {
        truth[k] = 0xC0FFEE0000000000ull | (UINT64)(k + 1) * 0x0102030405ull;
        int resident = (before->host[k] >= 0);
        int dirty    = resident && (before->dirty & (1u << k));
        c.gpr[k] = dirty ? (0xDEAD0000DEAD0000ull ^ (UINT64)k) : truth[k];
    }
    c.flags = 0;
    for (int i = 0; i < 4; i++) c.out[i] = 0;

    t_prologue(&e);
    for (int k = 0; k < 8; k++)                 /* before 상태를 기계에 세운다 */
        if (before->host[k] >= 0) je_movabs(&e, (UINT8)before->host[k], truth[k]);
    t_flags_set(&e);
    UINT8 outdirty = g_bridge(&e, before, after);
    t_flags_get(&e);
    for (int i = 0; i < NPOOL; i++) t_store64(&e, POOL[i], D_OUT(i));
    t_epilogue(&e);
    if (e.overflow) { if (!g_quiet) printf("FAIL %-34s emit overflow\n", name); g_fail++; return; }
    run(&e, &c);
    g_ran++;

    for (int k = 0; k < 8; k++) {
        if (after->host[k] >= 0) {              /* after 가 말한 자리에 참값이 있나 */
            int slot = -1;
            for (int i = 0; i < NPOOL; i++) if (POOL[i] == (UINT8)after->host[k]) slot = i;
            if (slot < 0) { if (!g_quiet) printf("FAIL %-34s after.host[%d] 가 풀 밖\n", name, k); g_fail++; return; }
            if (c.out[slot] != truth[k]) {
                if (!g_quiet) printf("FAIL %-34s 슬롯 %d: r%d = %016llx, 참값 %016llx\n", name, k,
                       after->host[k], (unsigned long long)c.out[slot],
                       (unsigned long long)truth[k]); g_fail++; return;
            }
        } else if (outdirty & (1u << k)) {      /* 상주 안 하는데 더티 = 값이 갈 곳이 없다 */
            if (!g_quiet) printf("FAIL %-34s 슬롯 %d 가 더티인데 상주하지 않는다\n", name, k);
            g_fail++; return;
        }
        if (!(outdirty & (1u << k)) && c.gpr[k] != truth[k]) {   /* 메모리가 최신인가 */
            if (!g_quiet) printf("FAIL %-34s 슬롯 %d 메모리 = %016llx, 참값 %016llx\n", name, k,
                   (unsigned long long)c.gpr[k], (unsigned long long)truth[k]);
            g_fail++; return;
        }
    }
    if ((c.flags & FLAG_SEED) != FLAG_SEED) {
        if (!g_quiet) printf("FAIL %-34s 플래그가 깨졌다: %04llx\n", name, (unsigned long long)(c.flags & 0xFFF));
        g_fail++; return;
    }
}

/* ── 상태 차 열거 ────────────────────────────────────────────────────────── */
static ra_state_t st_empty(void)
{ ra_state_t s; for (int k = 0; k < 8; k++) s.host[k] = -1; s.dirty = 0; return s; }

static UINT32 g_rnd = 12345u;
static UINT32 rnd(UINT32 n) { g_rnd = g_rnd * 1103515245u + 12345u; return (g_rnd >> 16) % n; }

/* 풀 레지스터 하나가 두 슬롯을 동시에 들 수 없다는 제약을 지키며 무작위 상태를 만든다. */
static ra_state_t st_random(int maxres)
{
    ra_state_t s = st_empty();
    UINT8 used = 0;
    int n = (int)rnd((UINT32)maxres + 1);
    for (int i = 0; i < n; i++) {
        int k = (int)rnd(8);
        if (s.host[k] >= 0) continue;
        int p = (int)rnd(NPOOL);
        if (used & (1u << p)) continue;
        used |= (UINT8)(1u << p);
        s.host[k] = (INT8)POOL[p];
        if (rnd(2)) s.dirty |= (UINT8)(1u << k);
    }
    return s;
}

/* 스위트 하나 — 구조화 케이스 + 무작위 스윕.  실패 수를 돌려준다. */
static int suite(int nrandom)
{
    ra_state_t a, b;
    g_fail = 0;

    /* ① 항등 — 브릿지가 아무것도 안 해야 하는 자리 */
    a = st_empty(); check("identity(empty)", &a, &a);
    a = st_empty(); a.host[0] = 12; a.host[3] = 13; check("identity(resident)", &a, &a);

    /* ② 단순 이동 / 플러시 / 로드 */
    a = st_empty(); a.host[0] = 12; a.dirty = 1u;
    b = st_empty(); b.host[0] = 13;                    check("move r12->r13(dirty)", &a, &b);
    a = st_empty(); a.host[0] = 12; a.dirty = 1u;
    b = st_empty();                                    check("flush-only", &a, &b);
    a = st_empty();
    b = st_empty(); b.host[5] = 14;                    check("load-only", &a, &b);

    /* ③ ★순열 사이클 — mov 만 쓰는 브릿지가 정확히 여기서만 터진다 */
    a = st_empty(); a.host[0] = 12; a.host[1] = 13; a.dirty = 3u;
    b = st_empty(); b.host[0] = 13; b.host[1] = 12;    check("swap 2-cycle(dirty)", &a, &b);
    a = st_empty(); a.host[0] = 12; a.host[1] = 13;
    b = st_empty(); b.host[0] = 13; b.host[1] = 12;    check("swap 2-cycle(clean)", &a, &b);
    a = st_empty(); a.host[0] = 12; a.host[1] = 13; a.host[2] = 14; a.dirty = 7u;
    b = st_empty(); b.host[0] = 13; b.host[1] = 14; b.host[2] = 12; check("3-cycle(dirty)", &a, &b);
    a = st_empty(); a.host[0] = 12; a.host[1] = 13; a.host[2] = 14; a.host[3] = 15; a.dirty = 15u;
    b = st_empty(); b.host[0] = 13; b.host[1] = 12; b.host[2] = 15; b.host[3] = 14;
                                                       check("two 2-cycles(full pool)", &a, &b);
    /* ④ 같은 호스트 레지스터가 «다른» 슬롯을 들게 되는 경우 */
    a = st_empty(); a.host[0] = 12; a.dirty = 1u;
    b = st_empty(); b.host[7] = 12;                    check("host reuse(0->7 in r12)", &a, &b);
    /* ⑤ 사이클 + 여유 레지스터 */
    a = st_empty(); a.host[0] = 12; a.host[1] = 13; a.dirty = 3u;
    b = st_empty(); b.host[0] = 13; b.host[1] = 12; b.host[2] = 14;
                                                       check("2-cycle + spare", &a, &b);

    /* ⑥ 무작위 스윕 */
    g_rnd = 12345u;
    for (int i = 0; i < nrandom; i++) {
        a = st_random(NPOOL); b = st_random(NPOOL);
        char nm[48]; snprintf(nm, sizeof nm, "random#%d", i);
        check(nm, &a, &b);
        if (g_fail && !g_quiet) break;
    }
    return g_fail;
}

/* ★변종 자가검사 — 알려진 나쁜 브릿지는 «반드시» 걸려야 한다.
 * 통과는 「잡을 수 있다」의 증거가 아니므로 매 실행마다 확인한다. */
static int mutants(void)
{
    static const struct { const char *name; bridge_fn fn; const char *why; } M[] = {
        { "mov-only (사이클 미처리)", bridge_bad_movonly,
          "순열 사이클에서 값을 뭉갠다 — 조합에서만 터지는 부류" },
        { "no-flush",                bridge_bad_noflush,
          "더티 슬롯의 낡은 메모리가 남는다" },
        { "no-load",                 bridge_bad_noload,
          "after 배치가 서지 않는다" },
    };
    int bad = 0;
    g_quiet = 1;
    for (unsigned m = 0; m < sizeof M / sizeof M[0]; m++) {
        g_bridge = M[m].fn;
        int n = suite(2000);
        printf("  변종 %-26s → 실패 %5d   %s\n", M[m].name, n, M[m].why);
        if (n == 0) { printf("  ★★하니스가 이 변종을 «못 잡는다» — 검증기가 죽어 있다\n"); bad++; }
    }
    g_quiet = 0; g_bridge = bridge_naive;
    return bad;
}

/* ★실제 블록이 내는 모양 — 이웃한 두 스텐실의 상태는 강하게 «상관» 된다.
 * before 를 조금 흔들어 after 를 만든다(한 슬롯을 옮기거나 · 올리거나 · 내리거나).
 * 무작위 쌍은 공유하는 게 거의 없어 최적화기에 불리하다 — 정확성 열거에는 맞지만
 * 크기 측정의 분포로는 틀렸다. */
static ra_state_t st_perturb(const ra_state_t *b0)
{
    ra_state_t s = *b0;
    int n = 1 + (int)rnd(2);
    for (int i = 0; i < n; i++) {
        int k = (int)rnd(8);
        int op = (int)rnd(3);
        if (op == 0) {                       /* 내린다 (메모리로) */
            s.host[k] = -1;
        } else if (op == 1) {                /* 다른 레지스터로 옮긴다 */
            if (s.host[k] < 0) continue;
            int p = (int)rnd(NPOOL);
            for (int j = 0; j < 8; j++) if (j != k && s.host[j] == (INT8)POOL[p]) s.host[j] = -1;
            s.host[k] = (INT8)POOL[p];
        } else {                             /* 새로 올린다 */
            if (s.host[k] >= 0) continue;
            int p = (int)rnd(NPOOL);
            for (int j = 0; j < 8; j++) if (s.host[j] == (INT8)POOL[p]) s.host[j] = -1;
            s.host[k] = (INT8)POOL[p];
        }
    }
    return s;
}

/* 같은 상태 차에 대해 두 브릿지가 내는 «바이트» 를 잰다 — 최적화가 실제로
 * 최적화인지 값으로 확인한다(제안서 §5 M3: 시간이 아니라 개수). */
static void measure(int n, int correlated, UINT64 *nai_b, UINT64 *opt_b)
{
    static UINT8 buf[512];
    ra_state_t a, b;
    *nai_b = *opt_b = 0;
    g_rnd = 999u;
    for (int i = 0; i < n; i++) {
        a = st_random(NPOOL);
        b = correlated ? st_perturb(&a) : st_random(NPOOL);
        jit_emit_t e1 = { buf, 0, sizeof buf, 0, 0 , 0 };
        bridge_naive(&e1, &a, &b);
        jit_emit_t e2 = { buf, 0, sizeof buf, 0, 0 , 0 };
        bridge_opt(&e2, &a, &b);
        *nai_b += e1.len; *opt_b += e2.len;
    }
}

int main(void)
{
    g_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_page == MAP_FAILED) { perror("mmap"); return 2; }

    printf("[1] 하니스 자가검사 — 알려진 나쁜 브릿지는 걸려야 한다\n");
    int dead = mutants();

    printf("[2] 정본 축 — 순진한 브릿지(전부 플러시 → 전부 재로드)\n");
    g_bridge = bridge_naive; g_ran = 0;
    int f1 = suite(20000);
    printf("    %d 케이스, 실패 %d\n", g_ran, f1);

    printf("[3] ★최적화 브릿지 — 같은 하니스가 게이트한다\n");
    g_bridge = bridge_opt; g_ran = 0;
    int f2 = suite(20000);
    printf("    %d 케이스, 실패 %d\n", g_ran, f2);

    /* ★상관된 축도 정확성 게이트를 통과해야 한다 — 크기만 재고 끝내지 않는다 */
    printf("[4] 상관된 상태 쌍(실제 블록 모양) — 최적화 브릿지\n");
    g_bridge = bridge_opt; g_ran = 0; g_fail = 0;
    {
        ra_state_t a2, b2; g_rnd = 4242u;
        for (int i = 0; i < 20000; i++) {
            a2 = st_random(NPOOL); b2 = st_perturb(&a2);
            char nm[48]; snprintf(nm, sizeof nm, "corr#%d", i);
            check(nm, &a2, &b2);
            if (g_fail) break;
        }
    }
    int f3 = g_fail;
    printf("    %d 케이스, 실패 %d\n", g_ran, f3);

    printf("[5] 크기 — 두 브릿지가 내는 바이트\n");
    UINT64 nb, ob;
    measure(20000, 0, &nb, &ob);
    printf("    무작위 쌍   : 순진 %llu B · 최적 %llu B → %llu%%\n",
           (unsigned long long)nb, (unsigned long long)ob,
           (unsigned long long)(nb ? ob * 100 / nb : 0));
    measure(20000, 1, &nb, &ob);
    printf("    ★상관된 쌍 : 순진 %llu B · 최적 %llu B → %llu%%  (실제 블록 모양)\n",
           (unsigned long long)nb, (unsigned long long)ob,
           (unsigned long long)(nb ? ob * 100 / nb : 0));

    int ok = (f1 == 0 && f2 == 0 && f3 == 0 && dead == 0);
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
