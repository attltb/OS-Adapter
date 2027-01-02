#include "tools/gtime.h"   /* guest_now — §engine-live (gt_start 가 시계 G 에서 이어진다) */
/* ── ★§one-pass — 블록의 명령 레코드 (jit_plan.inc) 와 페이서 ── */

static jplan_insn_t g_plan[JIT_MAX_INSN];
static UINT32       g_plan_n;                     /* 이 블록에서 적은 레코드 수 */
/* §pacer — 번역 상수로 정해지는 사건 비용(겹이 `jit_pace_ev` 로 내던 것)을 그 명령의 레코드에 — proc 꼴이 C 꼴과 같은 장부를 갖게 */
static void jit_plan_add_cyc(UINT32 k, UINT32 cyc) { if (g_pace_on && k < g_plan_n) g_plan[k].cyc_cum += cyc; }
/* §pacer — 출구 표(UINT16) 의 여유: 명령 하나가 이보다 «덜» 들어야 한다 (P6 표의 최댓값은 두 자릿수 — FSQRT·DIV 류). */
#define JPLAN_CYC_CAP  0xF000u

/* ── ★§pacer — 출구 사이클 (docs/cpu/DESIGN-PACER.md §5.1 · §5.4) ──────────────────────────────────────────────
 *
 * 번역이 명령마다 적은 `cyc_cum`(시작부터 그 명령까지)·`cyc_exit_extra`(그 뒤에서 떠나면 더 드는 몫)에서 유도한다.
 *   출구 «명령 k 개 커밋»   = cyc_cum[k-1]   (k = 0 이면 0)
 *   «뛴» 출구               = 위 + extra (채우던 디코드 묶음 — P6 는 분기가 뛰면 목표에서 디코드를 다시 시작한다)
 *   되돌기 k → kt 한 바퀴  = 모델을 «새로 시작해» kt..k 를 훑은 값 + extra   ← 몸통 (뛴 분기다)
 * ★덤(extra)은 «뛴 분기» 에만 (사용자 2026-10-09: 실기에는 블록이 없다).  86Box 도 `jump_cycles` 를 «뛰면 적용, 안 뛰면 되돌림»
 *   으로 쓴다.  안 뛴 조건 분기의 폴스루 팔 · 크기·페이지로 자른 경계(soft-edge)는 JIT 이 만든 경계라 디코드가 끊기지 않는다 —
 *   덤도 끝 flush(`g_plan_cyc_tail`)도 안 붙인다 (남은 묶음은 다음 블록의 첫 디코드 클럭과 겹친다고 본다).  예: Cosmo 루프는
 *   우리가 [test·jne] + [loop] 로 끊는다 — 폴스루 팔에 덤을 붙이면 3 + 4 = 7, 안 붙이면 2 + 4 = 6 (86Box 6.0).
 * 경로가 «0..k → (kt..k) × m → 출구 e» 이면 합 = 출구 e 의 값 + m × 몸통이다 (되돌기마다 위치를 감는 몫).
 * ★몸통을 `cyc_cum[k] − cyc_cum[kt-1]` 로 뽑으면 루프 «앞» 명령과 같은 디코드 묶음에 걸친 스케줄이 섞인다 — 실측: Cosmo 루프가
 *   블록 중간에서 시작하면 한 바퀴 7 (86Box 6.0).  86Box 는 루프 한 바퀴가 블록 한 번이라 새 스케줄로 센다 — 그대로 따른다.
 * ★명령 레코드가 있는 방출(블록 번역)에서만 값이 선다 — 레코드 없는 방출(부팅 굽기 · proc 굽기)은 0. */
static BOOLEAN jit_pace_plan_ok(UINT32 n) { return n <= g_plan_n; }
static UINT32 jit_pace_after(UINT32 k, BOOLEAN taken)   /* 명령 k 를 마치고 떠날 때 (시작부터) — 뛴 출구면 덤 */
{ return g_plan[k].cyc_cum + (taken ? g_plan[k].cyc_exit_extra : 0u); }
/* ★§gl — 칸 출구가 스스로 청구할 값 (엣지 팔과 같은 식: ninsn 개를 마치고 떠난다) */
static UINT32 jit_gl_cyc(UINT32 ninsn, BOOLEAN taken)
{ return (ninsn && jit_pace_plan_ok(ninsn)) ? jit_pace_after(ninsn - 1u, taken) : 0u; }
static UINT32 jit_pace_inblk_body(UINT32 k, UINT32 kt)
{
    UINT32 i, sum = 0;
    if (!jit_pace_plan_ok(k + 1u) || kt > k) return 0u;   /* 기록 없음(굽기) — 바이트 모양만 같으면 된다 */
    cpu_timing_save();                                    /* 블록 안 되돌기는 블록 «중간» 에도 있다 — 블록의 스케줄은 이어 간다 */
    cpu_timing_block_start();
    for (i = kt; i <= k; i++) sum += cpu_timing_run(&g_plan[i].td);   /* §p6-desc — 디코드는 번역이 이미 했다 */
    sum += cpu_timing_exit_extra();
    cpu_timing_restore();
    return sum;
}
/* ★§pacer — 출구 즉치의 사이클 칸 (`g_je_exit_cyc`, 페이서가 켜질 때 건다).  값은 출구 표와 같은 식이다: 명령 done 개를
 *   커밋하고 떠난 값, «뛴» 출구(종결자가 rip 을 썼다 · 뛴 팔)만 덤.  엣지 종류는 팔이 이미 청구했고 STALE 은 아무것도 안
 *   돌았다 — 0.  기록이 없으면(굽기) 0 — 즉치 폭이 같아 모양은 안 갈린다. */
static UINT32 jit_pace_exit_cyc(UINT32 v, BOOLEAN taken)
{
    UINT32 done = JIT_RET_DONE(v), kind = JIT_RET_KIND(v), cy;
    if (kind == JIT_RET_KIND_EDGE0 || kind == JIT_RET_KIND_EDGE1 || kind == JIT_RET_KIND_STALE) return 0u;
    if (!done || !jit_pace_plan_ok(done)) return 0u;
    cy = jit_pace_after(done - 1u, taken);
    return cy > JIT_RET_CYC_MAX ? JIT_RET_CYC_MAX : cy;
}
static UINT16 g_xlate_cyc[JIT_MAX_INSN + 1u];
/* 번역이 끝난 블록의 출구 표를 `g_xlate_cyc[0..ninsn]` 에 채운다.  `taken_end` = 마지막 출구가 «뛴» 출구 (종결자가 rip 을 썼다 —
 *   ret·간접 분기·far 등; 엣지 팔은 스스로 청구하므로 이 칸을 안 쓴다).  중간 출구(bail·창·JUMPED)는 덤 없이 — 폴트·인터럽트의
 *   방향 전환 비용은 사건 비용이 따로 낸다. */
static BOOLEAN jit_pace_fill(UINT32 ninsn, BOOLEAN taken_end)
{
    UINT32 k;
    if (!jit_pace_plan_ok(ninsn)) return FALSE;
    g_xlate_cyc[0] = 0u;
    for (k = 1; k <= ninsn; k++) {
        UINT32 v = jit_pace_after(k - 1u, (BOOLEAN)(k == ninsn && taken_end));
        g_xlate_cyc[k] = (UINT16)(v > 0xFFFFu ? 0xFFFFu : v);
    }
    return TRUE;
}

/* ★§pacer — C 가 블록 반환을 받은 자리의 청구.  `direct` = 드라이버 없이 C 가 불렀다 (드라이버는 나온 블록까지 홉마다 이미
 *   청구했다).  엣지 종류는 팔이 스스로 청구했고, STALE 은 아무것도 안 돌았다.  자기수정 bail 은 그 store 명령까지 끝났다
 *   (rip 전진과 같은 판정) — 드라이버도 그 몫은 모른다. */
static UINT64 g_pace_rep_tsc, g_pace_rep_cyc, g_pace_rep_gtsc, g_pace_rep_hlt;
/* ★§pacer (JIT_PACE=2) — C 의 페이서 (docs/cpu/DESIGN-PACER.md §3).  단위는 «모델 클럭 사이클».  벽시계는 `tsc_now()`
 *   (일시정지를 뺀 호스트 시계)를 모델 클럭으로 환산한 W 다 — 게스트 TSC 와 같은 원천·같은 기울기 (TSC 스케일링이 없는
 *   호스트에서도 W 는 모델 클럭이다).  장부 위치 pos = cyc − off:
 *     pos > W            → 앞섰다: W 가 따라올 때까지 기다린다 (스핀)
 *     W − pos > 빚 상한  → 넘는 몫은 탕감 (off 를 당긴다) — 느린 구간 뒤 폭주하지 않는다 (§2.2)
 *     한도 = off + W + 퀀텀  → 낸 코드·드라이버가 장부가 이것을 넘으면 C 로 나온다. */
static UINT64 g_pace_off, g_pace_waits, g_pace_wait_cyc, g_pace_forgiven;
UINT64 g_pace_forgiven_all_us;   /* 누적 탕감 (us) — 진단 (S3_CMD_LOG) */
static BOOLEAN g_pace_started;
static inline UINT64 pace_wall(UINT64 mhz) { return (UINT64)(((unsigned __int128)tsc_now() * mhz) / tsc_per_us); }
/* 낸 코드·드라이버·C 가 `cyc_left` 에서 뺀 몫을 장부 `cyc` 로 옮긴다 (C 진입마다). */
static inline void pace_sync(jit_cpu_t *c)
{
    c->cyc += (UINT64)(c->cyc_mark - c->cyc_left);
    c->cyc_mark = c->cyc_left;
}
static void jit_pace_wait(jit_cpu_t *c)
{
    UINT64 mhz = cpu_clock()->mhz, w = pace_wall(mhz), pos;
    UINT64 q = (UINT64)g_pace_quant_us * mhz, debt = (UINT64)g_pace_debt_us * mhz;
    pace_sync(c);
    if (!g_pace_started) { g_pace_off = c->cyc - w; g_pace_started = TRUE; }
    pos = c->cyc - g_pace_off;
    if ((INT64)(w - pos) > (INT64)debt) {                 /* 뒤처짐이 상한을 넘었다 — 넘는 몫은 탕감 */
        UINT64 f = (w - pos) - debt;
        g_pace_off -= f; pos += f; g_pace_forgiven += f;
    }
    if ((INT64)(pos - w) > 0) {                           /* 앞섰다 — 기다린다 (상한 20 ms: 그보다 앞설 수 없다 — 그물) */
        UINT64 w0 = w, lim = 20000u * mhz;
        g_pace_waits++;
        while ((INT64)(pos - (w = pace_wall(mhz))) > 0 && w - w0 < lim && !tsc_paused)
            __builtin_ia32_pause();
        g_pace_wait_cyc += w - w0;
    }
    {   /* 예산 = 뒤처진 몫 + 퀀텀 (빚 상한 + 퀀텀 < 2^31 — 낸 코드의 상위 32 비트 판정) */
        INT64 bud = (INT64)(w - pos) + (INT64)q;
        if (bud < 0) bud = 0;
        if (bud > 0x7FFFFFFF) bud = 0x7FFFFFFF;
        c->cyc_left = bud; c->cyc_mark = bud;
    }
}
/* ★§pacer 2 안 (JIT_PACE=4) — G = 장부 (docs/cpu/DESIGN-PACER.md §9).  1 안과 달리 «벽시계를 따라 예산을 거는» 게 아니라
 *   게스트 시간 자체가 사이클이다: G = base + 틱(cyc − cyc0).  장치 마감은 vCPU 가 쥐고(`timer_vcpu_fire_due`) 예산은
 *   min(다음 마감 − G, 동기 간격).  벽시계 W 와는 페이서 자리에서만 맞춘다 (§9.5):
 *     G − W > 여유(퀀텀)  → 기다린다 (W 가 G 에 닿을 때까지)
 *     W − G > 빚 상한     → 넘는 몫을 G 에 더한다 (탕감 — 게스트에겐 «CPU 가 잠깐 멈췄다»)
 *   base/cyc0 는 vCPU 만 쓴다 (탕감 · 정지 · HLT 에서 다시 잡는다).  다른 스레드는 공개값 `g_gt_pub` 만 읽는다. */
#define GT_SYNC_US 1000u            /* §9.5 동기 간격 */
#define GT_MAX_WIN_US 20000u        /* §pace-max — 처리량을 재는 벽시계 창 */
static UINT32 g_pace_max_cap = 50000u, g_pace_max_floor = 8u;   /* §pace-max — MHz 안전 그물 (JIT_PACE_MAX_MHZ · JIT_PACE_MIN_MHZ) */
static BOOLEAN g_mx_spin_skip = TRUE;   /* §spin-skip (JIT_PACE_SPIN_SKIP=0 이면 끔) — gt_max_adjust */
static jit_cpu_t *g_gt_cpu;          /* NULL = 아직 안 켜짐 */
static UINT64 g_gt_base, g_gt_cyc0, g_gt_k;      /* k = 틱/사이클 (32.32 고정소수) */
static UINT64 g_gt_pub;                          /* 공개 G — 단조 */
static __thread BOOLEAN t_gt_vcpu;
static UINT64 g_gt_ahead_max, g_gt_behind_max, g_gt_syncs;   /* 보고 — |G − W| 분포의 끝 (틱) */
static inline UINT64 gt_ticks(UINT64 dcyc) { return (UINT64)(((unsigned __int128)dcyc * g_gt_k) >> 32); }
static inline UINT64 gt_at(UINT64 cyc) { return g_gt_base + gt_ticks(cyc - g_gt_cyc0); }
static inline void gt_rebase(UINT64 g, UINT64 cyc) { g_gt_base = g; g_gt_cyc0 = cyc; }
/* ★Fast Forward ×N (§10 · 코드 이름 turbo) — 페이서가 따르는 벽시계 W 를 N 배로 돌린다: W = base + N·(tsc_now − t0).
 *   그 밖은 평상 그대로다 — 앞서면 기다리고 (그래서 «×N» 이 상한), 뒤처지면 탕감한다.  max 모드 (§11) 는 클럭 ≈ 호스트
 *   처리량이라 클럭을 ÷N 해야 G 가 N 배로 간다 (조정기도 처리량 ÷ N 을 겨눈다).  실시간 모드는 클럭이 모델 그대로이고 호스트가
 *   N 배를 못 내면 탕감이 메운다 — 어느 쪽이든 «게스트가 보는 CPU = min(모델, 처리량 ÷ N)», 시간은 N 배.
 *   W 는 켤 때 · 배율을 바꿀 때 · 끌 때 연속이다 (끄면 lead = W − tsc_now 로 이어진다).
 *   요청은 콘솔 · Setup · 핫키가, 적용은 vCPU 가 페이서 자리에서 (`gt_ff_apply`).  CPU Speed (실시간 ↔ max) 도 같은 자리. */
extern volatile int g_turbo;                     /* gtime.h — 장치 쪽 «빨리 감기 중» (프레임 건너뛰기 · 디스크 · 키 반복) */
static volatile UINT32 g_ff_req = 1u, g_ff_n = 1u;   /* 배율 · 1 = 끔 */
static volatile int g_speed_req = -1;            /* CPU Speed 요청: -1 없음 · 값 = setup_cfg 의 cpu_speed (1 실시간 · 2 max · 3 … 1/2 …) */
static UINT64 g_gt_lead, g_w_base, g_w_t0;
UINT64 gtime_wall_lead(void) { return g_gt_lead; }
static inline UINT64 gt_wall(void)
{
    UINT64 t = tsc_now();
    return g_ff_n > 1u ? g_w_base + (t - g_w_t0) * g_ff_n : t + g_gt_lead;
}
/* 페이서 2 안이 실제로 게스트를 돌리나 — JIT_PACE 4·5 이고 엔진이 JIT (HV 엔진 · JIT_BUDGET 뒤엔 페이서가 안 돈다). */
static BOOLEAN gt_live_ok(void)
{
    extern int vcpu_cpu_is_jit(void);
    return g_pace_on == 4u && vcpu_cpu_is_jit() && !g_gt_hyb;   /* §mode-g — HYBRID 는 G 가 시계 */
}
/* G 가 장부가 아닌 판 — HV 엔진 · 페이서 없는 JIT (JIT_PACE 0·1): Fast Forward 는 게스트 시계 자체를 ×N
 *   (gtime.h gtime_ff_set — 장치 시계 · 타이머 바퀴).  CPU 는 제 속도라 게스트에겐 CPU 가 1/N 로 보인다 (장부 판과 같은 결과).
 *   JIT_PACE 2·3 (옛 페이서 · 검사만) 은 벽시계를 직접 따르므로 제외. */
int    gtime_ff_set(UINT32 n);       /* tools/gtime.h */
UINT32 gtime_ff_rate(void);
void   gtime_clock_resume(UINT64 g);   /* tools/gtime.h — §gt-leave */
static BOOLEAN ff_on_clock(void)
{
    extern volatile int g_gtime_cyc;
    extern int vcpu_cpu_is_jit(void);
    return !g_gtime_cyc && (!vcpu_cpu_is_jit() || g_pace_on <= 1u || g_gt_hyb);
}
int jit_ff_set(UINT32 n)             /* 1 = 끔 · 2 / 4 / 8 — 반환 = 요청값 · 못 하면 -1 */
{
    if (n != 2u && n != 4u && n != 8u) n = 1u;
    if (gt_live_ok()) { g_ff_req = n; return (int)n; }
    if (ff_on_clock()) return gtime_ff_set(n);
    return -1;
}
UINT32 jit_ff_get(void) { return gt_live_ok() ? g_ff_req : gtime_ff_rate(); }
int jit_ff_available(void) { return gt_live_ok() || ff_on_clock(); }
void jit_speed_set(UINT8 speed)      /* CPU Speed — (auto) 를 푼 값 · 못 바꾸는 판이면 아무것도 안 한다 */
{
    if (g_pace_on == 4u) g_speed_req = speed;   /* §next-start — HV · Hybrid 구간이면 페이서가 다시 돌 때 받는다 */
}
BOOLEAN jit_speed_pacer(void) { return g_pace_on == 4u; }   /* 이 판의 JIT 에 CPU Speed 를 받을 페이서가 있나 (엔진과 무관) */
BOOLEAN jit_speed_available(void) { return gt_live_ok(); }
static inline void gt_publish(UINT64 g)
{
    if (g > g_gt_pub) __atomic_store_n(&g_gt_pub, g, __ATOMIC_RELEASE);
}
UINT64 gtime_cyc_now(void)
{
    jit_cpu_t *c = g_gt_cpu;
    if (!t_gt_vcpu || !c || tsc_paused) return __atomic_load_n(&g_gt_pub, __ATOMIC_ACQUIRE);
    {   UINT64 g = gt_at(c->cyc + (UINT64)(c->cyc_mark - c->cyc_left));   /* 블록 한복판 — 장부는 메모리에 있다 */
        return g > g_gt_pub ? g : g_gt_pub; }
}
static void gt_start(jit_cpu_t *c)
{
    UINT64 mhz = cpu_clock()->mhz;
    {   /* 그물은 늘 읽는다 — CPU Speed 를 라이브로 max 로 바꿀 수 있다 */
        const char *hi = getenv("JIT_PACE_MAX_MHZ"), *lo = getenv("JIT_PACE_MIN_MHZ");
        if (hi && atoi(hi) > 0) g_pace_max_cap = (UINT32)atoi(hi);
        if (lo && atoi(lo) > 0) g_pace_max_floor = (UINT32)atoi(lo);
        /* §max-floor — exact-speed boards (486): Max never slower than the part (machine.h). */
        else if (machine_get()->max_floor_part_clock) g_pace_max_floor = (UINT32)mhz;
        {   const char *sk = getenv("JIT_PACE_SPIN_SKIP"); g_mx_spin_skip = !(sk && sk[0] == '0'); } }
    if (g_pace_max) {                 /* §pace-max — 모델 클럭에서 출발해 처리량을 따라간다 */
        g_pace_mhz = (UINT32)mhz;
        serial_printf("[pace-max] 켬 — 클럭 %u MHz 에서 출발 · 그물 %u~%u MHz · 창 %u us\n", (UINT64)mhz,
                      (UINT64)g_pace_max_floor, (UINT64)g_pace_max_cap, (UINT64)GT_MAX_WIN_US);
    } else if (g_pace_slow) {         /* §cpu-slow */
        mhz = cpu_clock_slowed((UINT32)mhz, g_pace_slow);
        g_pace_mhz = (UINT32)mhz;
        serial_printf("[cpu-speed] 1/%u — %u MHz\n", (UINT64)(1u << g_pace_slow), mhz);
    }
    g_gt_k = (UINT64)(((unsigned __int128)tsc_per_us << 32) / (mhz ? mhz : 1u));
    {   /* 시계 원천의 지금 G 에서 이어진다 — 부팅 땐 G = tsc_now (끄는 판과 연속) · HV 엔진에서 넘어오면 (§engine-live) 그 판의
         *   G (탕감·Fast Forward 로 tsc_now 와 어긋나 있을 수 있다).  W 도 같은 자리에서 출발한다 (앞섬·뒤처짐 0). */
        const UINT64 t = tsc_now(), g = guest_now();
        gt_rebase(g, c->cyc);
        g_gt_lead = g - t;
    }
    g_gt_pub = g_gt_base;
    t_gt_vcpu = TRUE;
    g_gt_cpu = c;
    timer_vcpu_mode(TRUE, GT_SYNC_US);  /* 여기서 guest_now() 의 원천이 바뀐다 */
    gtsc_follow_g(TRUE);              /* RDTSC 도 G 를 따른다 (I1) — 원천이 바뀐 «뒤» 에 이어 붙인다 */
    { extern volatile UINT32 g_gtime_lag_us; __atomic_store_n(&g_gtime_lag_us, g_pace_debt_us, __ATOMIC_RELAXED); }   /* §audio-lag-debt — G 는 W 보다 이만큼까지 뒤처진다 */
    serial_printf("[pace] 2 안: G = 장부 · 동기 1 ms · 여유 %u us · 빚 상한 %u us\n",
                  (UINT64)g_pace_quant_us, (UINT64)g_pace_debt_us);
}
/* 예산 = min(다음 마감 − G, 동기 간격) 사이클 (올림 — 마감 «에» 닿거나 넘어서 나온다). */
static void gt_arm(jit_cpu_t *c, UINT64 g, UINT64 next)
{
    UINT64 mhz = cpu_pace_mhz(), lim = (UINT64)GT_SYNC_US * tsc_per_us;   /* §pace-max — 예산은 지금 클럭으로 */
    if (next != ~0ull && next - g < lim) lim = next - g;
    {   UINT64 cyc = (lim * mhz + tsc_per_us - 1u) / tsc_per_us;
        if (!cyc) cyc = 1u;
        if (cyc > 0x7FFFFFFFu) cyc = 0x7FFFFFFFu;
        c->cyc_left = (INT64)cyc; c->cyc_mark = (INT64)cyc; }
}
/* ★§pace-max (JIT_PACE=5 · DESIGN-PACER §11) — DOSBox 의 cycles=max 와 같은 생각.  청구는 모두 4 와 같다 (CPU · 포트 · VRAM ·
 *   MMIO 를 모델 사이클로 장부에).  바뀌는 것은 «사이클 → G» 환산 (= 페이서 클럭) 하나다: 기계 전체가 한 비율로 빨라지거나
 *   느려진다.  벽시계 창 (GT_MAX_WIN_US) 마다 처리량 = 장부 증가 ÷ 실행 시간 (경과 − HLT − 기다림) 을 재서 클럭을 그쪽으로
 *   1/4 씩 옮긴다.  청구가 클럭과 무관하니 되먹임이 없다 — 하나만 뺀다: 시간을 재는 루프 관용구는 «남은 예산까지» 한 번에
 *   청구하는데 예산이 클럭에 비례하고 호스트 시간은 안 든다 (DOSBox 가 HLT 로 남은 사이클을 빼는 것과 같다).
 *   ★바쁜 창만 쓴다 (HLT 가 창의 1/5 미만): 반쯤 쉬는 장면의 깨어 있는 시간은 인터럽트·C 경로가 차지해 처리량이 0.1 배로
 *   잡힌다 (2026-11-12 첫 판 — 33 MHz 로 내려앉았다).  G − W 어긋남에 직접 반응하는 안은 기각 (둘째 판 — 쉬다 깨는 버스트가
 *   클럭을 수천 MHz 로 올리고 정체 구간이 바닥까지 내렸다).
 *   클럭이 바뀌면 G 를 그 자리에서 다시 잡고 k 를 바꾼다 — G 는 연속이고 기울기만 바뀐다.  게스트 TSC 는 G 를 모델 클럭으로
 *   읽으므로 기울기가 안 바뀐다. */
extern UINT64 g_pace_spin_cyc;
extern INT64  g_pace_io_extra;   /* §io-ns (jit.c jit_pace_ns) */
static INT64  g_mx_iox0;
static UINT64 g_mx_t0, g_mx_cyc0, g_mx_spin0, g_mx_hlt0, g_mx_wait, g_mx_changes, g_mx_lo, g_mx_hi, g_mx_busy, g_mx_idle;
static void gt_max_adjust(jit_cpu_t *c, UINT64 g)
{
    UINT64 now = tsc_now(), hw = jit_hlt_wall(), sp = g_pace_spin_cyc;
    if (!g_mx_t0 || tsc_paused) { g_mx_t0 = now; g_mx_cyc0 = c->cyc; g_mx_spin0 = sp; g_mx_hlt0 = hw; g_mx_wait = 0; g_mx_iox0 = g_pace_io_extra; return; }
    {   UINT64 el = now - g_mx_t0, hl = hw - g_mx_hlt0;
        if (el < (UINT64)GT_MAX_WIN_US * tsc_per_us) return;
        {   UINT64 run = el > hl + g_mx_wait ? el - hl - g_mx_wait : 0, dc = c->cyc - g_mx_cyc0, ds = sp - g_mx_spin0;
            /* §io-ns — 포트 청구는 모델 클럭 기준으로 본다 (그 위 몫은 클럭을 따라 커지는 «시간» 이지 호스트 처리량이 아니다) */
            INT64  dio = g_pace_io_extra - g_mx_iox0;
            if (dio > 0) dc = (UINT64)dio < dc ? dc - (UINT64)dio : 0; else dc += (UINT64)(-dio);
            UINT64 work = dc > ds ? dc - ds : 0;
            g_mx_t0 = now; g_mx_cyc0 = c->cyc; g_mx_spin0 = sp; g_mx_hlt0 = hw; g_mx_wait = 0; g_mx_iox0 = g_pace_io_extra;
            if (hl * 5u >= el || !run) { g_mx_idle++; return; }   /* 쉬는 창은 처리량이 아니다 (기다림은 빼고 잰다 — 클럭이 낮다는 창이라 써야 한다) */
            /* ★§spin-skip — 지연 루프 관용구가 장부의 절반 이상인 창도 처리량이 아니다: 그 몫은 호스트 시간 없이 예산까지
             *   한 번에 청구되므로 빼고 나면 일이 0 에 가깝다.  이를 처리량으로 쓰면 클럭이 바닥으로 가고, 같은 반복 수의
             *   지연이 벽시계로 길어져 다음 창도 루프만 돈다 (고정점 — Win95 부팅이 8 MHz 에서 수십 초).
             *   `JIT_PACE_SPIN_SKIP=0` 이면 예전처럼 쓴다 (대조축). */
            if (g_mx_spin_skip && ds * 2u >= dc) { g_mx_idle++; return; }
            g_mx_busy++;
            {   UINT64 thr = (UINT64)(((unsigned __int128)work * tsc_per_us) / run) / g_ff_n;   /* Fast Forward ×N — G 가 N 배로 가려면 클럭은 처리량 ÷ N */
                UINT32 old = g_pace_mhz;
                UINT64 nw = ((UINT64)old * 3u + thr + 2u) / 4u;
                if (nw > g_pace_max_cap) nw = g_pace_max_cap;
                if (nw < g_pace_max_floor) nw = g_pace_max_floor;
                if (nw != old) {
                    gt_rebase(g, c->cyc);
                    g_gt_k = (UINT64)(((unsigned __int128)tsc_per_us << 32) / nw);
                    __atomic_store_n(&g_pace_mhz, (UINT32)nw, __ATOMIC_RELAXED);
                    g_mx_changes++;
                }
                if (!g_mx_lo || nw < g_mx_lo) g_mx_lo = nw;
                if (nw > g_mx_hi) g_mx_hi = nw; } } }
}
/* 클럭을 바꾼다 — G 는 그 자리에서 이어지고 기울기만 바뀐다 (gt_max_adjust 와 같은 일). */
static void gt_set_clock(jit_cpu_t *c, UINT64 g, UINT64 mhz)
{
    if (g_pace_max) {                 /* 그물은 처리량을 따르는 클럭의 것 — 사용자가 고른 느린 클럭 (§cpu-slow) 은 그대로 */
        if (mhz > g_pace_max_cap) mhz = g_pace_max_cap;
        if (mhz < g_pace_max_floor) mhz = g_pace_max_floor;
    }
    gt_rebase(g, c->cyc);
    g_gt_k = (UINT64)(((unsigned __int128)tsc_per_us << 32) / mhz);
    __atomic_store_n(&g_pace_mhz, (UINT32)mhz, __ATOMIC_RELAXED);
}
/* 페이서 자리 — CPU Speed · Fast Forward 요청을 적용한다 (vCPU 만). */
static void gt_ff_apply(jit_cpu_t *c, UINT64 g)
{
    int sr = g_speed_req;
    UINT32 n = g_ff_req;
    if (sr >= 0) {
        const BOOLEAN mx = sr == (int)CPU_SPEED_MAX;
        const UINT32 slow = cpu_speed_shift((UINT8)sr);
        g_speed_req = -1;
        if (mx != g_pace_max || slow != g_pace_slow) {
            UINT64 model = cpu_clock()->mhz;
            g_pace_max = mx; g_pace_slow = slow;
            g_mx_t0 = 0;
            if (mx) gt_set_clock(c, g, model / g_ff_n);   /* 모델 클럭에서 출발해 처리량을 따라간다 */
            else {
                gt_set_clock(c, g, cpu_clock_slowed((UINT32)model, slow));
                if (!slow) __atomic_store_n(&g_pace_mhz, 0u, __ATOMIC_RELAXED);   /* 0 = 모델 클럭 */
            }
            serial_printf("[cpu-speed] %a — %u MHz\n", (UINT64)(UINTN)(mx ? "max (클럭 = 호스트 처리량)" : slow ? "느리게 (§cpu-slow)" : "실시간 (모델 클럭)"),
                          (UINT64)cpu_pace_mhz());
            hist_ev(HIST_STATE, HIST_ST_SPEED, cpu_pace_mhz(), 0, 0);
        }
    }
    if (n == g_ff_n) return;
    hist_ev(HIST_STATE, HIST_ST_FF, n, 0, 0);
    {   UINT64 t = tsc_now(), w = gt_wall();            /* 옛 배율의 지금 — W 를 연속으로 */
        UINT32 old = g_ff_n;
        if (n > 1u) { g_w_base = w; g_w_t0 = t; }
        else        g_gt_lead = w - t;
        g_ff_n = n;
        if (g_pace_max) gt_set_clock(c, g, (UINT64)cpu_pace_mhz() * old / n);   /* max — 클럭 ÷ N (조정기가 이어서 맞춘다) */
        g_mx_t0 = 0;
        g_turbo = n > 1u;
        serial_printf("[fast-forward] %a ×%u · 클럭 %u MHz · G−W %d ms\n", (UINT64)(UINTN)(n > 1u ? "켬" : "끔"), (UINT64)n,
                      (UINT64)cpu_pace_mhz(), (INT64)(g - w) / (INT64)tsc_per_us / 1000);
    }
}
/* ★§gt-leave — 엔진이 JIT 를 떠난다 (JIT_BUDGET 핸드오프 · perm-HV — vcpu_cpu_set).  HV 는 사이클을 안 세므로 G 가 장부로
 *   남으면 멎는다: PM 타이머·PIT·RTC 가 서고 GUEST 마감도 아무도 안 쏜다 (SeaBIOS 의 PM 타이머 대기가 영원히 돈다 — 2026-11-21
 *   JIT_BUDGET ≤ 1 M Win98 Trio64).  지금 G 에서 시계 원천으로 연속으로 넘기고, 남은 판에서는 장부를 다시 켜지 않는다 —
 *   핸드오프 뒤에도 A20 때문에 도는 JIT 창은 «검사만» (JIT_PACE=3 모양) 으로 돈다. */
static BOOLEAN g_gt_left;
void jit_pace_engine_leave(void)
{
    if (g_gt_left) return;
    g_gt_left = TRUE;
    if (!g_gt_cpu) return;            /* 장부가 안 켜졌다 — G 는 이미 시계 */
    {   UINT64 g = t_gt_vcpu && !tsc_paused ? gt_at(g_gt_cpu->cyc) : g_gt_pub;
        if (g < g_gt_pub) g = g_gt_pub;
        gt_publish(g);
        g_ff_n = 1u; g_ff_req = 1u;
        gtime_clock_resume(g);
        { extern volatile UINT32 g_gtime_lag_us; __atomic_store_n(&g_gtime_lag_us, 0u, __ATOMIC_RELAXED); }
        g_gt_cpu = NULL; t_gt_vcpu = FALSE;
        serial_printf("[pace] 엔진이 JIT 를 떠났다 — G 는 장부에서 시계로 (G−tsc_now %d ms)\n",
                      (INT64)(g - tsc_now()) / (INT64)(tsc_per_us ? tsc_per_us : 1) / 1000);
    }
}
/* §engine-live — 엔진이 JIT 로 돌아온다 (vcpu_cpu_apply_request).  장부는 다음 페이서 자리가 gt_start 로 다시 켠다 — 지금의
 *   시계 G 에서.  HV 판의 Fast Forward (시계 배율) 는 끈다 — 장부 판의 Fast Forward 는 따로 있다 (요청하면 다시 켠다). */
void jit_pace_engine_enter(void)
{
    if (g_gt_hyb) return;             /* §mode-g — HYBRID 의 JIT 구간은 G 가 시계 그대로 (Fast Forward 도 시계 배율 그대로) */
    {   UINT32 n = gtime_ff_rate();   /* Fast Forward 는 엔진과 무관한 한 설정 — 시계 배율을 장부 쪽 요청으로 옮긴다 (gt_ff_apply 가 켠다) */
        if (n > 1u) { (void)gtime_ff_set(1u); g_ff_req = n; } }
    g_gt_left = FALSE;
}
/* ★§mode-g — 실행 모드가 HYBRID 가 되거나 (on) 끝난다 (off).  vCPU 가 루프 머리에서 (hyb_live_apply) · 부팅 땐 JIT 초기화가.
 *   on : G 를 장부에서 시계로 (§gt-leave) — Fast Forward 배율은 시계 배율로 옮긴다.
 *   off: 엔진이 JIT 이면 장부를 다시 켠다 — 다음 페이서 자리가 지금의 시계 G 에서 gt_start 하게 예산을 0 으로 · 배율은 장부 쪽 요청으로.
 *        엔진이 HV 면 그대로 (JIT 로 돌아올 때 jit_pace_engine_enter 가 켠다). */
void jit_pace_set_hybrid(BOOLEAN on)
{
    extern int vcpu_cpu_is_jit(void);
    extern jit_cpu_t *jit_main_cpu(void);
    if (on == g_gt_hyb) return;
    if (on) {
        UINT32 n = g_gt_cpu ? g_ff_n : 1u;
        jit_pace_engine_leave();
        g_gt_left = TRUE;
        g_gt_hyb = TRUE;
        if (n > 1u) (void)gtime_ff_set(n);
    } else {
        g_gt_hyb = FALSE;
        if (vcpu_cpu_is_jit() && g_pace_on == 4u) {
            jit_pace_engine_enter();
            {   jit_cpu_t *c = jit_main_cpu(); c->cyc_left = 0; c->cyc_mark = 0; }
        }
    }
}
#ifdef _WIN32
/* §wheel-vcpu (host/win/compat.c) — HYBRID's JIT stretch: G is the clock and the wheel holds the deadlines, so there is no budget to
 *   keep.  While the wheel waits for a fast guest timer the budget is «three quarters of what is left», in cycles at the rate this
 *   stretch has been running (measured here): the vCPU is back in C ~6 times before a 1 ms deadline and wakes the wheel on it. */
extern INT64 osa_wheel_watch(void);
extern void osa_wheel_unwatch(void);
static BOOLEAN wheel_watch_arm(jit_cpu_t *c)
{
    static UINT64 t0, c0, rate = 1u << 16;         /* cycles per TSC tick, 16.16 */
    const INT64 left = osa_wheel_watch();
    const UINT64 now = tsc_rdtsc(), dt = now - t0;
    if (!left) return FALSE;
    if (dt > 20u * tsc_per_us) {
        const UINT64 dc = c->cyc - c0;
        if (dt < 5000u * tsc_per_us && dc < (1ull << 40)) { rate = (rate + ((dc << 16) / dt)) / 2u; if (rate < 256u) rate = 256u; }
        t0 = now; c0 = c->cyc;
    }
    UINT64 w = (UINT64)left * 3u / 4u;
    if (w < 10u * tsc_per_us) w = 10u * tsc_per_us;
    w = (w * rate) >> 16;
    if (w < 500u) w = 500u;
    if (w > 0x7FFFFFFFu) w = 0x7FFFFFFFu;
    c->cyc_left = (INT64)w; c->cyc_mark = c->cyc_left;
    return TRUE;
}
#endif
static void jit_pace_wait_g(jit_cpu_t *c)
{
    UINT64 g, w, slack = (UINT64)g_pace_quant_us * tsc_per_us, debt = (UINT64)g_pace_debt_us * tsc_per_us;
#ifdef _WIN32
    if (g_gt_left && g_gt_hyb && wheel_watch_arm(c)) return;                 /* §wheel-vcpu */
#endif
    if (__builtin_expect(g_gt_left, 0)) { c->cyc_left = 0x7FFFFFFF; c->cyc_mark = c->cyc_left; return; }   /* §gt-leave */
    pace_sync(c);
    if (!g_gt_cpu) gt_start(c);
    if (tsc_paused) { gt_rebase(g_gt_pub, c->cyc); g = g_gt_pub; }   /* 시간이 얼어 있다 — 사이클이 G 를 밀지 않는다 */
    else {
        g = gt_at(c->cyc);
        if (g < g_gt_pub) { g = g_gt_pub; gt_rebase(g, c->cyc); }
    }
    gt_ff_apply(c, g);                    /* CPU Speed · Fast Forward 요청 */
    if (g_pace_max) gt_max_adjust(c, g);   /* §pace-max — 바쁜 창의 처리량으로 클럭을 (G 는 연속) */
    w = gt_wall();
    g_gt_syncs++;
    if ((INT64)(w - g) > (INT64)g_gt_behind_max) g_gt_behind_max = w - g;   /* 탕감 «전» 의 뒤처짐 */
    if ((INT64)(w - g) > (INT64)debt) {                   /* 뒤처짐이 상한을 넘었다 — 넘는 몫은 탕감 */
        UINT64 f = (w - g) - debt;
        g += f; gt_rebase(g, c->cyc);
        g_pace_forgiven += f * cpu_clock()->mhz / tsc_per_us;   /* 보고는 1 안과 같은 단위 (사이클) */
        g_pace_forgiven_all_us += f / tsc_per_us;
        {   /* §pace-flog — PACE_FLOG=<n>: 탕감 n 번을 «얼마 · 게스트 어디 · 그 사이 호스트 시간을 가장 많이 쓴 포트 · MMIO 영역»
             *   과 함께 (JIT_STATS=dev 일 때만 장치 몫이 찍힌다 · 장치 몫이 탕감보다 작으면 나머지는 장치 밖 — 번역 등). */
            static INT64 left = -1; static UINT64 from_tsc;
            if (left < 0) { const char *e = getenv("PACE_FLOG"), *fr = getenv("PACE_FLOG_FROM");   /* FROM = 이 판 시작 뒤 초 */
                            left = e ? atoll(e) : 0; from_tsc = tsc_now() + (UINT64)(fr ? atoll(fr) : 0) * 1000000ull * tsc_per_us; }
            if (left > 0 && f >= 300u * tsc_per_us && tsc_now() >= from_tsc) {
                extern void ioport_host_top(UINT32 *, UINT64 *, UINT64 *); extern void mmio_host_top(UINT32 *, UINT64 *, UINT64 *);
                UINT32 port, mb; UINT64 pt, pa, mt, ma;
                left--;
                ioport_host_top(&port, &pt, &pa); mmio_host_top(&mb, &mt, &ma);
                serial_printf("[flog] 탕감 %lu us · rip %lx · 장치 호스트: 포트 %lu us (최대 %x %lu us) · MMIO %lu us (최대 %x %lu us)\n",
                              f / tsc_per_us, (UINT64)c->rip, pa / tsc_per_us, (UINT64)port, pt / tsc_per_us,
                              ma / tsc_per_us, (UINT64)mb, mt / tsc_per_us);
            }
        }
        g_tv_late_skip = TRUE;                            /* 탕감이 밀어낸 발화는 «지각» 계수에서 뺀다 (§9.3 은 REP·긴 블록을 찾는 계수) */
    }
    gt_publish(g);
    if ((INT64)(g - w) > (INT64)slack) {                  /* 앞섰다 — W 가 G 에 닿을 때까지 (그물 = 벽시계 20 ms · Fast Forward 면 W 가 N 배로 온다) */
        UINT64 t0 = tsc_now(), lim = 20000u * tsc_per_us, dt;
        if (g - w > g_gt_ahead_max) g_gt_ahead_max = g - w;
        g_pace_waits++;
        while ((INT64)(g - (w = gt_wall())) > 0 && tsc_now() - t0 < lim && !tsc_paused)
            __builtin_ia32_pause();
        dt = tsc_now() - t0;
        g_pace_wait_cyc += dt * cpu_clock()->mhz / tsc_per_us;
        g_mx_wait += dt;
    }
    gt_arm(c, g, timer_vcpu_fire_due(g));                 /* 만기를 마감 순서대로 → 다음 마감까지 */
    g_tv_late_skip = FALSE;
}
/* VM 리프가 끝난 자리 (vcpu.c) — 페이서 자리와 같은 일: 탕감으로 G 를 밀고 만기를 발화한다.  VM 은 사이클을 안 세므로 장부에 더할 값은 없다. */
void jit_pace_vm_return(void)
{
    if (g_pace_on == 4u && g_gt_cpu) jit_pace_wait_g(g_gt_cpu);
}
/* HLT (§9.5) — 쉬는 동안 G 는 «다음 마감» 으로 가되 W 를 넘지 않는다.  만기가 있으면 발화하고 0, 없으면 기다릴 ns. */
UINT64 jit_gtime_idle(jit_cpu_t *c)
{
    UINT64 g, w, next;
    if (!g_gt_cpu) return 1000000u;
    pace_sync(c);
    g = gt_at(c->cyc); if (g < g_gt_pub) g = g_gt_pub;
    gt_ff_apply(c, g);
    gt_publish(g);                    /* 작업자로 넘기는 콜백이 «지금» 을 공개값으로 읽는다 */
    w = gt_wall();
    next = timer_vcpu_fire_due(g);
    if (!tsc_paused) {
        UINT64 tgt = next < w ? next : w;
        if (tgt > g) { g = tgt; gt_rebase(g, c->cyc); gt_publish(g); }
    }
    if (next <= g) { next = timer_vcpu_fire_due(g); gt_arm(c, g, next); return 0; }
    gt_arm(c, g, next);
    {   UINT64 ns = (next - w) * 1000u / tsc_per_us / g_ff_n;   /* Fast Forward — W 가 N 배로 온다 */
        return ns > 1000000u ? 1000000u : ns ? ns : 1u; }
}
static void jit_pace_charge(jit_cpu_t *c, const jit_block_t *b, UINT32 raw, BOOLEAN direct)
{
    UINT32 done = JIT_RET_DONE(raw), kind = JIT_RET_KIND(raw);
    const UINT16 *cy = jit_block_cyc(b);
    if (cy && kind != JIT_RET_KIND_EDGE0 && kind != JIT_RET_KIND_EDGE1 && kind != JIT_RET_KIND_STALE) {
        UINT32 d = done > b->ninsn ? b->ninsn : done;
        if (direct) c->cyc_left -= JIT_RET_CYC(raw);   /* 드라이버와 같은 값 — 출구가 실어 왔다 */
        if (g_selfmod_hit && !g_jit_side_exit && d < b->ninsn) c->cyc_left -= (UINT32)(cy[d + 1u] - cy[d]);
    }
    pace_sync(c);
    {   /* §execmap — JIT_EXECMAP=<파일>: 시작 90 초 뒤 한 번, /proc/self/maps 의 실행 가능 익명 매핑마다 범위 + 앞 0x800 바이트 hex
         *   (perf 의 [unknown] 페이지가 무엇인지 맞추려고 — 같은 판의 perf 주소와 대조). */
        static int em = -1; static UINT64 em_at;
        if (em < 0) { em = getenv("JIT_EXECMAP") ? 1 : 0; em_at = tsc_now() + 90000000ull * tsc_per_us; }
        if (em == 1 && tsc_now() >= em_at) {
            em = 2;
            FILE *mf = fopen("/proc/self/maps", "r"), *of = fopen(getenv("JIT_EXECMAP"), "w");
            char line[512];
            while (mf && of && fgets(line, sizeof line, mf)) {
                unsigned long lo, hi; char perm[8] = {0}; char path[256] = {0};
                if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &lo, &hi, perm, path) < 3) continue;
                if (perm[2] != 'x' || (path[0] && path[0] != '[')) continue;
                fprintf(of, "MAP %lx-%lx %s %s\n", lo, hi, perm, path);
                if (perm[0] != 'r') continue;
                unsigned long n = hi - lo <= 0x10000 ? hi - lo : 0x800;
                for (unsigned long i = 0; i < n; i++) fprintf(of, "%02x%s", ((unsigned char *)lo)[i], (i % 32 == 31) ? "\n" : "");
            }
            if (mf) fclose(mf);
            if (of) fclose(of);
        }
    }
    {   /* 보고 — 2 초마다.  속도 = 장부 ÷ 게스트를 실행한 벽시계(경과 − HLT − 페이서 기다림, 모델 클럭 사이클) — 1 = 모델 CPU 와
         *   같은 빠르기.  부하 = HLT 밖에 있던 벽시계 비율.  게스트가 쉬는 장면에서 장부 ÷ 경과는 부하율일 뿐 속도가 아니다. */
        UINT64 now = tsc_now();
        if (!g_pace_rep_tsc) { g_pace_rep_tsc = now; g_pace_rep_cyc = c->cyc; g_pace_rep_gtsc = gtsc_read(); g_pace_rep_hlt = jit_hlt_wall(); }
        else if (now - g_pace_rep_tsc > 2000000ull * tsc_per_us) {
            UINT64 g = gtsc_read(), dc = c->cyc - g_pace_rep_cyc, dg = g - g_pace_rep_gtsc, hw = jit_hlt_wall(), mhz = cpu_clock()->mhz;
            UINT64 el = now - g_pace_rep_tsc, hl = hw - g_pace_rep_hlt;
            UINT64 el_c = (UINT64)(((unsigned __int128)el * mhz) / tsc_per_us), hl_c = (UINT64)(((unsigned __int128)hl * mhz) / tsc_per_us);
            UINT64 run_c = el_c > hl_c + g_pace_wait_cyc ? el_c - hl_c - g_pace_wait_cyc : 0, ld = el ? (el - (hl < el ? hl : el)) * 1000u / el : 0;
            engine_log("[pace] 속도 %lu.%02lu · 부하 %lu.%lu %% · 장부 %lu 사이클 · 실행 %lu · HLT %lu · 기다림 %lu 회 %lu · 탕감 %lu · 게스트 TSC 경과 %lu\n",
                          (UINT64)(run_c ? dc / run_c : 0), (UINT64)(run_c ? (dc * 100u / run_c) % 100u : 0), (UINT64)(ld / 10u), (UINT64)(ld % 10u),
                          (UINT64)dc, (UINT64)run_c, (UINT64)hl_c, (UINT64)g_pace_waits, (UINT64)g_pace_wait_cyc, (UINT64)g_pace_forgiven, (UINT64)dg);
            if (g_gt_cpu) {   /* 2 안 — G 와 W 의 차 끝값 · 마감 발화와 지각 (§9.3 계수) */
                UINT64 pu = tsc_per_us ? tsc_per_us : 1u;
                engine_log("[pace-g] G−W 앞섬 최대 %lu us · 뒤처짐 최대 %lu us · 페이서 자리 %lu · 마감 발화 %lu · 지각 평균 %lu ns 최대 %lu us\n",
                              (UINT64)(g_gt_ahead_max / pu), (UINT64)(g_gt_behind_max / pu), (UINT64)g_gt_syncs, (UINT64)g_tv_fires,
                              (UINT64)(g_tv_fires ? g_tv_late_sum * 1000u / pu / g_tv_fires : 0), (UINT64)(g_tv_late_max / pu));
                if (g_pace_max) {
                    engine_log("[pace-max] 클럭 %u MHz (2 초 안 %lu~%lu · 바쁜 창 %lu 쉬는 창 %lu)\n", (UINT64)g_pace_mhz, (UINT64)g_mx_lo, (UINT64)g_mx_hi, (UINT64)g_mx_busy, (UINT64)g_mx_idle);
                    g_mx_lo = g_mx_hi = g_mx_changes = g_mx_busy = g_mx_idle = 0;
                }
                g_gt_ahead_max = g_gt_behind_max = g_gt_syncs = 0;
                g_tv_fires = g_tv_late_sum = g_tv_late_max = 0;
            }
            g_pace_waits = 0; g_pace_wait_cyc = 0; g_pace_forgiven = 0;
            {   UINT64 o_ = g_pace_cat[0] + g_pace_cat[1] + g_pace_cat[2] + g_pace_cat[3];
                engine_log("[pace-cat] total %lu  mmio %lu  rep %lu  io %lu  event %lu  block(rest) %lu\n", (UINT64)dc,
                              (UINT64)g_pace_cat[0], (UINT64)g_pace_cat[1], (UINT64)g_pace_cat[2], (UINT64)g_pace_cat[3],
                              (UINT64)(dc > o_ ? dc - o_ : 0));
                g_pace_cat[0] = g_pace_cat[1] = g_pace_cat[2] = g_pace_cat[3] = 0; }
            g_pace_rep_tsc = now; g_pace_rep_cyc = c->cyc; g_pace_rep_gtsc = g; g_pace_rep_hlt = hw;
        }
    }
}
